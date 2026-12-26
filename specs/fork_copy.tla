---- MODULE fork_copy ----
(***************************************************************************)
(* A fork's copy of an address space, in pieces (ARCH 6.5; ARCH 28 I-44,    *)
(* I-8, I-9).                                                               *)
(*                                                                          *)
(* cow.tla begins where a fork has ended: every sharer maps the page        *)
(* read-only. This module is the fork itself. The copy lets the space's     *)
(* lock go between two pieces, so other threads of the parent run in the    *)
(* middle of it. What must hold then:                                       *)
(*                                                                          *)
(*   CopyIsTheEnd    the child has the parent's memory and its mappings as  *)
(*                   they were at one instant, the end of the copy.         *)
(*   ChildIsAlone    nothing the parent does after that reaches the child.  *)
(*   FlagHasAFork    a mapping is copy-on-write only if a fork that         *)
(*                   succeeded copied it: a failed one leaves no trace.     *)
(*   WaitersGoOn     whoever waited for a copy goes on.                     *)
(*   WaitsOnce       and does so after that one copy, however many forks    *)
(*                   the program's other threads ask for.                   *)
(*   ForksGoOn       a fork that is asked for begins, whoever is stopped.   *)
(*                                                                          *)
(* THE RULE. While a copy runs (`cur` # 0) the space stands still: a thread *)
(* that would change the mappings, or whose access finds no leaf that       *)
(* admits it, waits asleep until the copy has ended. A store through a leaf *)
(* that is still writable needs no lock and is not stopped: its page has    *)
(* not been copied yet, so the child will have the store. A piece takes the *)
(* leaf out and shares the page in one hold of the lock.                    *)
(*                                                                          *)
(* The parent's mappings are flagged copy-on-write at the end, when the     *)
(* child lives, and in the hold that lets the others go on. Before that no  *)
(* fault can meet a page that is shared and not flagged, and a fork that    *)
(* fails has no flag to take back.                                          *)
(*                                                                          *)
(* Two accesses may not sleep. One under a counted lock is refused, as a    *)
(* page-in is there, and its caller tries again without the lock: no step   *)
(* here. The other is an exiting thread's store to its thread-id word. It   *)
(* cannot be refused, and it must not go on in the middle of a copy: the    *)
(* leaf it puts back would let every thread store to a page that has been   *)
(* copied. So a thread says that it will exit while it may still sleep,     *)
(* which waits for a copy, and a copy waits for `exiting` to be 0.          *)
(*                                                                          *)
(* A copy that ends wakes who waited for it, and the next begins only when  *)
(* each of those has had the lock (`woken` is nobody). Else threads that    *)
(* fork without a pause could keep a sibling from its own memory for good.  *)
(* What a woken thread came for it does in the hold in which it passes;     *)
(* here that is a step of its own, which allows more. But a page fault came *)
(* for an access, which runs when the hold is over. The code has the space  *)
(* rest after it (`copy_rest_until`): that is time, and no step here.       *)
(* A fork that finds such a thread, or an exiting one, waits asleep too     *)
(* (`fork`), and the last of them wakes it. If it waited awake it could     *)
(* keep the thread it waits for from a CPU, and WF(Pass) below would claim  *)
(* too much.                                                                *)
(* A waiter that is stopped (a debugger, a job's stop) may be so for ever,  *)
(* and another Proc may fork the same space. So it is `parked`, and no copy *)
(* waits for it. When it goes on it looks again, and may wait once more.    *)
(*                                                                          *)
(* A page here is the program's own memory. A page-in from a file that      *)
(* began before the copy may end in the middle of it; its leaf is read-only *)
(* on a page that the child shares, and is no step here. A thread that dies *)
(* with a word to clear waits as one that lives, for no death ends that     *)
(* wait: its Wait and Pass come before its ExitSays, with no Die between.   *)
(*                                                                          *)
(* One step is one hold of the address space's lock, or one store in        *)
(* hardware. A page stands for a mapping of one page. Frames are not freed  *)
(* here (cow.tla has that); a share count that reached 0 stays 0.           *)
(*                                                                          *)
(* THE BUGS, one flag each, at most one in a cfg:                           *)
(*   1 BUGGY_FAULT_GOES_ON     a fault does not wait: it puts a writable    *)
(*                             leaf back on a page the child has already,   *)
(*                             and nothing is flagged yet. -> ChildIsAlone  *)
(*   2 BUGGY_CHANGE_GOES_ON    a map or an unmap does not wait.             *)
(*                                                -> CopyIsTheEnd           *)
(*   3 BUGGY_LEAF_STAYS        a piece shares the page and leaves the leaf. *)
(*                                                -> ChildIsAlone           *)
(*   4 BUGGY_FLAG_LATE         the mappings are flagged after the others    *)
(*                             were let go.       -> ChildIsAlone           *)
(*   5 BUGGY_FAIL_FLAGS        a failed fork flags what it copied.          *)
(*                                                -> FlagHasAFork           *)
(*   6 BUGGY_LATE_REGISTER     a waiter looks, and registers in another     *)
(*                             hold: the wake falls between. -> WaitersGoOn *)
(*   7 BUGGY_FAIL_STAYS_SHUT   a failed fork does not let the others go on. *)
(*                                                -> WaitersGoOn            *)
(*   8 BUGGY_EXIT_UNCOUNTED    a copy does not wait for an exiting thread,  *)
(*                             whose fault goes on.  -> ChildIsAlone        *)
(*   9 BUGGY_FORKS_FIRST       a copy begins though a thread that the last  *)
(*                             one woke has not had the lock. -> WaitsOnce  *)
(*  10 BUGGY_STOPPED_HOLDS     a copy waits for a parked thread as well.    *)
(*                                                -> ForksGoOn              *)
(*  11 BUGGY_LAST_IS_SILENT    the last one that held a copy off wakes no   *)
(*                             fork.              -> ForksGoOn              *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS
    N,                      \* pages 1..N, copied in this order
    Threads,                \* the parent's other threads; they may sleep
    MaxFrames,              \* frames 1..MaxFrames
    MaxForks,               \* forks in a run
    MaxStores,              \* stores in a run
    MaxChanges,             \* maps and unmaps in a run
    BUGGY_FAULT_GOES_ON,
    BUGGY_CHANGE_GOES_ON,
    BUGGY_LEAF_STAYS,
    BUGGY_FLAG_LATE,
    BUGGY_FAIL_FLAGS,
    BUGGY_LATE_REGISTER,
    BUGGY_FAIL_STAYS_SHUT,
    BUGGY_EXIT_UNCOUNTED,
    BUGGY_FORKS_FIRST,
    BUGGY_STOPPED_HOLDS,
    BUGGY_LAST_IS_SILENT

Pages  == 1..N
Frames == 1..MaxFrames
Forks  == 1..MaxForks

B(x) == IF x THEN 1 ELSE 0
ASSUME B(BUGGY_FAULT_GOES_ON) + B(BUGGY_CHANGE_GOES_ON) + B(BUGGY_LEAF_STAYS)
     + B(BUGGY_FLAG_LATE) + B(BUGGY_FAIL_FLAGS) + B(BUGGY_LATE_REGISTER)
     + B(BUGGY_FAIL_STAYS_SHUT) + B(BUGGY_EXIT_UNCOUNTED)
     + B(BUGGY_FORKS_FIRST) + B(BUGGY_STOPPED_HOLDS) + B(BUGGY_LAST_IS_SILENT) <= 1
ASSUME MaxFrames >= N

VARIABLES
    slot,       \* [Pages -> Frames \cup {0}]: the parent's page; 0 is not mapped
    leaf,       \* [Pages -> {"no", "ro", "rw"}]: the parent's leaf for it
    cow,        \* [Pages -> BOOLEAN]: the mapping is routed to the break
    val,        \* [Frames -> Nat]: what the frame holds (the number of its last store)
    share,      \* [Frames -> Nat]: how many spaces hold it
    used,       \* Nat: frames 1..used have been given out
    cur,        \* 0: no copy runs; else the next page of it, N + 1 when all are done
    k,          \* the fork that runs, or ran last
    fate,       \* [Forks -> {"none", "copying", "lives", "failed", "drained"}]
    child,      \* [Forks -> [Pages -> Frames \cup {0}]]
    snap,       \* [Forks -> [Pages -> Nat]]: ghost, the child's memory at its end
    good,       \* ghost: every fork's end found the child equal to the parent
    forked,     \* ghost: pages a fork that succeeded has copied and flagged
    owing,      \* pages to flag after the gate opened (bug 4 only)
    pc,         \* [Threads -> {"run", "saw", "wait", "woken", "parked", "exits", "dead"}]
    fork,       \* "asks", or "sleeps": the next fork waits for who holds copies off
    again,      \* ghost: a woken thread found another copy running
    stores,     \* stores so far
    changes     \* maps and unmaps so far

vars == <<slot, leaf, cow, val, share, used, cur, k, fate, child, snap,
          good, forked, owing, pc, fork, again, stores, changes>>

mem  == <<slot, leaf, cow, val, share, used>>
frk  == <<cur, k, fate, child, snap, good, forked, owing>>

Copying == cur # 0
Fate    == IF k = 0 THEN "none" ELSE fate[k]    \* TLC evaluates both sides of an \/
Exiting == \E t \in Threads : pc[t] = "exits"
Passing == \E t \in Threads : pc[t] = "woken" \/ (BUGGY_STOPPED_HOLDS /\ pc[t] = "parked")
Held    == (Exiting /\ ~BUGGY_EXIT_UNCOUNTED) \/ (Passing /\ ~BUGGY_FORKS_FIRST)

\* Every step of a thread ends with this: the hold that leaves nobody who holds copies off,
\* and no copy running, wakes the fork.
Wakes == fork' = IF fork = "sleeps" /\ ~Held' /\ ~Copying /\ ~BUGGY_LAST_IS_SILENT
                   THEN "asks" ELSE fork

Init ==
    /\ slot    = [p \in Pages |-> p]
    /\ leaf    = [p \in Pages |-> "rw"]
    /\ cow     = [p \in Pages |-> FALSE]
    /\ val     = [f \in Frames |-> 0]
    /\ share   = [f \in Frames |-> IF f <= N THEN 1 ELSE 0]
    /\ used    = N
    /\ cur     = 0
    /\ k       = 0
    /\ fate    = [i \in Forks |-> "none"]
    /\ child   = [i \in Forks |-> [p \in Pages |-> 0]]
    /\ snap    = [i \in Forks |-> [p \in Pages |-> 0]]
    /\ good    = TRUE
    /\ forked  = {}
    /\ owing   = {}
    /\ pc      = [t \in Threads |-> "run"]
    /\ fork    = "asks"
    /\ again   = FALSE
    /\ stores  = 0
    /\ changes = 0

(***************************************************************************)
(* The parent's memory.                                                     *)
(***************************************************************************)

\* A store the hardware does by itself. No lock, and no copy can stop it.
Hardware(p) ==
    /\ slot[p] # 0
    /\ leaf[p] = "rw"
    /\ stores < MaxStores
    /\ stores' = stores + 1
    /\ val' = [val EXCEPT ![slot[p]] = stores + 1]
    /\ UNCHANGED <<slot, leaf, cow, share, used>>

\* The write fault's work, in one hold: a flagged page that others hold is
\* copied, any other is taken as it is. The store runs again after it.
Resolve(p) ==
    /\ slot[p] # 0
    /\ leaf[p] # "rw"
    /\ LET f == slot[p] IN
       IF cow[p] /\ share[f] > 1
         THEN /\ used < MaxFrames
              /\ used'  = used + 1
              /\ slot'  = [slot EXCEPT ![p] = used + 1]
              /\ val'   = [val EXCEPT ![used + 1] = val[f]]
              /\ share' = [share EXCEPT ![f] = @ - 1, ![used + 1] = 1]
         ELSE UNCHANGED <<used, slot, val, share>>
    /\ leaf' = [leaf EXCEPT ![p] = "rw"]
    /\ UNCHANGED cow

\* A read fault: a flagged page is mapped read-only.
ReadResolve(p) ==
    /\ slot[p] # 0
    /\ leaf[p] = "no"
    /\ leaf' = [leaf EXCEPT ![p] = IF cow[p] THEN "ro" ELSE "rw"]
    /\ UNCHANGED <<slot, cow, val, share, used>>

\* The two changes of the list. An unmap gives its share back.
Unmap(p) ==
    /\ slot[p] # 0
    /\ slot'  = [slot EXCEPT ![p] = 0]
    /\ leaf'  = [leaf EXCEPT ![p] = "no"]
    /\ cow'   = [cow EXCEPT ![p] = FALSE]
    /\ share' = [share EXCEPT ![slot[p]] = @ - 1]
    /\ UNCHANGED <<val, used>>

Map(p) ==
    /\ slot[p] = 0
    /\ used < MaxFrames
    /\ used'  = used + 1
    /\ slot'  = [slot EXCEPT ![p] = used + 1]
    /\ share' = [share EXCEPT ![used + 1] = 1]
    /\ cow'   = [cow EXCEPT ![p] = FALSE]
    /\ UNCHANGED <<leaf, val>>

(***************************************************************************)
(* The other threads.                                                       *)
(***************************************************************************)

Store(t, p) ==
    /\ pc[t] = "run"
    /\ Hardware(p)
    /\ UNCHANGED <<frk, pc, fork, again, changes>>

Fault(t, p) ==
    /\ pc[t] = "run"
    /\ ~Copying \/ BUGGY_FAULT_GOES_ON
    /\ stores < MaxStores
    /\ Resolve(p) \/ ReadResolve(p)
    /\ UNCHANGED <<frk, pc, fork, again, stores, changes>>

Change(t, p) ==
    /\ pc[t] = "run"
    /\ ~Copying \/ BUGGY_CHANGE_GOES_ON
    /\ changes < MaxChanges
    /\ changes' = changes + 1
    /\ Unmap(p) \/ Map(p)
    /\ forked' = forked \ {p}               \* a new mapping there was never forked
    /\ UNCHANGED <<cur, k, fate, child, snap, good, owing, pc, fork, again, stores>>

\* Finds a copy running: registers and sleeps, all in the hold that looked.
Wait(t) ==
    /\ pc[t] = "run"
    /\ Copying
    /\ pc' = [pc EXCEPT ![t] = IF BUGGY_LATE_REGISTER THEN "saw" ELSE "wait"]
    /\ Wakes
    /\ UNCHANGED <<mem, frk, again, stores, changes>>

\* Bug 6: registers in a second hold, without looking again.
WaitLate(t) ==
    /\ pc[t] = "saw"
    /\ pc' = [pc EXCEPT ![t] = "wait"]
    /\ Wakes
    /\ UNCHANGED <<mem, frk, again, stores, changes>>

\* Has the lock after a wait. It goes on, or waits for a copy that began first.
Pass(t) ==
    /\ pc[t] = "woken"
    /\ pc'    = [pc EXCEPT ![t] = IF Copying THEN "wait" ELSE "run"]
    /\ again' = (again \/ Copying)
    /\ Wakes
    /\ UNCHANGED <<mem, frk, stores, changes>>

\* A stop finds the thread asleep; one that has been woken has the lock first. It
\* may never go on.
Park(t) ==
    /\ pc[t] = "wait"
    /\ pc' = [pc EXCEPT ![t] = "parked"]
    /\ Wakes
    /\ UNCHANGED <<mem, frk, again, stores, changes>>

Resume(t) ==
    /\ pc[t] = "parked"
    /\ pc' = [pc EXCEPT ![t] = IF Copying THEN "wait" ELSE "run"]
    /\ Wakes
    /\ UNCHANGED <<mem, frk, again, stores, changes>>

\* A thread that is to die does not wait for the copy.
Die(t) ==
    /\ pc[t] \in {"wait", "woken", "parked"}
    /\ pc' = [pc EXCEPT ![t] = "dead"]
    /\ Wakes
    /\ UNCHANGED <<mem, frk, again, stores, changes>>

\* An exit: said while the thread may sleep, then a store that may not, then the
\* thread is gone.
ExitSays(t) ==
    /\ pc[t] = "run"
    /\ ~Copying \/ BUGGY_EXIT_UNCOUNTED
    /\ pc' = [pc EXCEPT ![t] = "exits"]
    /\ Wakes
    /\ UNCHANGED <<mem, frk, again, stores, changes>>

ExitFault(t, p) ==
    /\ pc[t] = "exits"
    /\ stores < MaxStores
    /\ Resolve(p)
    /\ UNCHANGED <<frk, pc, fork, again, stores, changes>>

ExitStore(t, p) ==
    /\ pc[t] = "exits"
    /\ Hardware(p)
    /\ pc' = [pc EXCEPT ![t] = "dead"]
    /\ Wakes
    /\ UNCHANGED <<frk, again, changes>>

ExitSkips(t) ==                             \* its word is not mapped any more
    /\ pc[t] = "exits"
    /\ pc' = [pc EXCEPT ![t] = "dead"]
    /\ Wakes
    /\ UNCHANGED <<mem, frk, again, stores, changes>>

(***************************************************************************)
(* The fork.                                                                *)
(***************************************************************************)

\* Somebody holds copies off: the fork registers and sleeps, in the hold that looked.
ForkWaits ==
    /\ ~Copying /\ Held
    /\ k < MaxForks
    /\ fork = "asks"
    /\ fork' = "sleeps"
    /\ UNCHANGED <<mem, frk, pc, again, stores, changes>>

Begin ==
    /\ ~Copying /\ ~Held
    /\ fork = "asks"
    /\ owing = {}
    /\ k < MaxForks
    /\ Fate # "copying"
    /\ k'    = k + 1
    /\ cur'  = 1
    /\ fate' = [fate EXCEPT ![k + 1] = "copying"]
    /\ UNCHANGED <<mem, child, snap, good, forked, owing, pc, fork, again, stores, changes>>

\* One piece, in one hold: the leaf goes and the page is shared.
Piece ==
    /\ Copying /\ cur <= N
    /\ cur' = cur + 1
    /\ IF slot[cur] = 0
         THEN UNCHANGED <<leaf, share, child>>
         ELSE /\ leaf'  = IF BUGGY_LEAF_STAYS THEN leaf ELSE [leaf EXCEPT ![cur] = "no"]
              /\ share' = [share EXCEPT ![slot[cur]] = @ + 1]
              /\ child' = [child EXCEPT ![k][cur] = slot[cur]]
    /\ UNCHANGED <<slot, cow, val, used, k, fate, snap, good, forked, owing, pc, fork, again, stores, changes>>

Woken == [t \in Threads |-> IF pc[t] = "wait" THEN "woken" ELSE pc[t]]

Same(p) == IF slot[p] = 0 THEN child[k][p] = 0
           ELSE child[k][p] # 0 /\ val[child[k][p]] = val[slot[p]]

Copied == {p \in Pages : child[k][p] # 0}
Flagged == [p \in Pages |-> cow[p] \/ p \in Copied]

\* The end: the child lives, what it copied is flagged, and the others go on.
Finish ==
    /\ cur = N + 1
    /\ cur'    = 0
    /\ fate'   = [fate EXCEPT ![k] = "lives"]
    /\ snap'   = [snap EXCEPT ![k] =
                    [p \in Pages |-> IF child[k][p] = 0 THEN 0 ELSE val[child[k][p]]]]
    /\ good'   = (good /\ \A p \in Pages : Same(p))
    /\ forked' = forked \cup Copied
    /\ cow'    = IF BUGGY_FLAG_LATE THEN cow ELSE Flagged
    /\ owing'  = IF BUGGY_FLAG_LATE THEN Copied ELSE {}
    /\ pc'     = Woken
    /\ UNCHANGED <<slot, leaf, val, share, used, k, child, fork, again, stores, changes>>

\* Bug 4: the flags, in a hold after the one that let the others go.
FlagLate ==
    /\ owing # {}
    /\ cow'   = [p \in Pages |-> cow[p] \/ (p \in owing /\ slot[p] # 0)]
    /\ owing' = {}
    /\ UNCHANGED <<slot, leaf, val, share, used, cur, k, fate, child, snap, good,
                   forked, pc, fork, again, stores, changes>>

\* Memory ran out, a mapping cannot be copied, or the thread is to die.
Fail ==
    /\ Copying
    /\ cur'   = IF BUGGY_FAIL_STAYS_SHUT THEN cur ELSE 0
    /\ Fate = "copying"
    /\ fate'  = [fate EXCEPT ![k] = "failed"]
    /\ cow'   = IF BUGGY_FAIL_FLAGS THEN Flagged ELSE cow
    /\ pc'    = IF BUGGY_FAIL_STAYS_SHUT THEN pc ELSE Woken
    /\ UNCHANGED <<slot, leaf, val, share, used, k, child, snap, good, forked,
                   owing, fork, again, stores, changes>>

\* What the failed child held is given back after that, with the lock free.
Drain(i) ==
    /\ fate[i] = "failed"
    /\ fate'  = [fate EXCEPT ![i] = "drained"]
    /\ share' = [f \in Frames |->
                    IF \E p \in Pages : child[i][p] = f THEN share[f] - 1 ELSE share[f]]
    /\ UNCHANGED <<slot, leaf, cow, val, used, cur, k, child, snap, good,
                   forked, owing, pc, fork, again, stores, changes>>

ForkStep == Fate = "copying" /\ (Piece \/ Finish)

Next ==
    \/ \E t \in Threads :
         \/ \E p \in Pages : Store(t, p) \/ Fault(t, p) \/ Change(t, p)
         \/ Wait(t) \/ WaitLate(t) \/ Pass(t) \/ Die(t) \/ Park(t) \/ Resume(t)
         \/ ExitSays(t) \/ ExitSkips(t)
         \/ \E p \in Pages : ExitFault(t, p) \/ ExitStore(t, p)
    \/ ForkWaits \/ Begin \/ ForkStep \/ Fail \/ FlagLate
    \/ \E i \in Forks : Drain(i)

\* The fork is a thread with its CPU to give away and nothing to wait for, and
\* a woken thread is on a run queue, as is one that exits. Forks are asked for
\* without end.
Spec == /\ Init /\ [][Next]_vars
        /\ WF_vars(ForkStep) /\ WF_vars(Begin)
        /\ \A t \in Threads : WF_vars(Pass(t)) /\ WF_vars(ExitSkips(t))

(***************************************************************************)
(* What holds.                                                              *)
(***************************************************************************)

TypeOk ==
    /\ slot  \in [Pages -> Frames \cup {0}]
    /\ leaf  \in [Pages -> {"no", "ro", "rw"}]
    /\ cow   \in [Pages -> BOOLEAN]
    /\ share \in [Frames -> 0..(MaxForks + 1)]
    /\ used  \in Frames
    /\ cur   \in 0..(N + 1)
    /\ k     \in 0..MaxForks
    /\ pc    \in [Threads -> {"run", "saw", "wait", "woken", "parked", "exits", "dead"}]
    /\ fork  \in {"asks", "sleeps"}
    /\ again \in BOOLEAN

CopyIsTheEnd == good

WaitsOnce == ~again

ChildIsAlone ==
    \A i \in Forks : fate[i] = "lives" =>
        \A p \in Pages : child[i][p] # 0 => val[child[i][p]] = snap[i][p]

\* Each frame is held by exactly the spaces that count it.
Holders(f) == Cardinality({p \in Pages : slot[p] = f})
            + Cardinality({i \in Forks : fate[i] \in {"copying", "lives", "failed"}
                                         /\ \E p \in Pages : child[i][p] = f})
ShareIsHolders == \A f \in Frames : share[f] = Holders(f)

FlagHasAFork == ~Copying => \A p \in Pages : cow[p] => p \in forked

Safety == TypeOk /\ CopyIsTheEnd /\ ChildIsAlone /\ ShareIsHolders /\ FlagHasAFork /\ WaitsOnce

WaitersGoOn == \A t \in Threads : (pc[t] = "wait") ~> (pc[t] \notin {"wait", "woken"})

ForksGoOn == <>(k = MaxForks)

====

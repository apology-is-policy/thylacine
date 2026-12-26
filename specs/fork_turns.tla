---- MODULE fork_turns ----
(***************************************************************************)
(* Which of several forks copies the space next (ARCH 6.5; ARCH 28 I-8,     *)
(* I-9). fork_copy.tla is one copy and those who wait for its end; there    *)
(* the forks come one after another. This is how they do.                   *)
(*                                                                          *)
(* THE RULE. A fork joins `turns` behind all that have asked, and only the  *)
(* first may copy. It keeps its turn to the copy's end, so nobody else can  *)
(* begin. Who is not the first sleeps until it is called: whoever leaves    *)
(* the front calls the next, in the same hold of the space's lock.          *)
(*                                                                          *)
(* The first may find that copies are held off, or that the space rests     *)
(* (`held`). Nobody wakes it for the end of that: it naps, and looks again  *)
(* at the next tick. That it copies in the end is so because `held` comes   *)
(* about MaxHolds times and no more. In the kernel nothing bounds them: a   *)
(* fork whose every look falls into a hold goes on looking.                 *)
(*                                                                          *)
(* A stop may be for ever, and the forks behind may be another Proc's. So a *)
(* fork that is stopped in its sleep gives its turn back, parks, and asks   *)
(* anew when it goes on. One that is to die, or is refused, gives it back   *)
(* as well.                                                                 *)
(*                                                                          *)
(* One step is one hold of the address space's lock, but for Falls, which   *)
(* is the sleep's own look at `called`, with that lock let go.              *)
(*                                                                          *)
(*   OneAtATime      one fork copies at a time, and it is the first.        *)
(*   EachHasATurn    a fork that waits copies, or gives up, or is stopped.  *)
(*                                                                          *)
(* THE BUGS, one flag each, at most one in a cfg:                           *)
(*   1 BUGGY_NO_TURNS          a fork does not ask whether it is the first. *)
(*                                                -> OneAtATime             *)
(*   2 BUGGY_END_IS_SILENT     a copy ends and calls nobody.                *)
(*                                                -> EachHasATurn           *)
(*   3 BUGGY_GIVES_UP_SILENTLY nor does one that leaves without a copy.     *)
(*                                                -> EachHasATurn           *)
(*   4 BUGGY_STOPPED_KEEPS     a stopped fork stays in `turns`.             *)
(*                                                -> EachHasATurn           *)
(*   5 BUGGY_CALL_FORGOTTEN    `called` is taken back after the lock is let *)
(*                             go: a call falls between. -> EachHasATurn    *)
(*   6 BUGGY_FIRST_SLEEPS      the first sleeps beside a hold as the others *)
(*                             do, with nobody to call it. -> EachHasATurn  *)
(***************************************************************************)
EXTENDS Naturals, Sequences

CONSTANTS
    Forks,                  \* the threads that fork the space
    MaxAsks,                \* forks of each
    MaxHolds,               \* times that copies are held off, or the space rests
    MaxStops,               \* stops, of any of them
    BUGGY_NO_TURNS,
    BUGGY_END_IS_SILENT,
    BUGGY_GIVES_UP_SILENTLY,
    BUGGY_STOPPED_KEEPS,
    BUGGY_CALL_FORGOTTEN,
    BUGGY_FIRST_SLEEPS

B(x) == IF x THEN 1 ELSE 0
ASSUME B(BUGGY_NO_TURNS) + B(BUGGY_END_IS_SILENT) + B(BUGGY_GIVES_UP_SILENTLY)
     + B(BUGGY_STOPPED_KEEPS) + B(BUGGY_CALL_FORGOTTEN) + B(BUGGY_FIRST_SLEEPS) <= 1

VARIABLES
    turns,      \* Seq(Forks): who is to copy, in the order they asked
    pc,         \* [Forks -> {"runs", "looks", "falls", "sleeps", "naps", "copies", "parked", "dead"}]
    called,     \* [Forks -> BOOLEAN]: it has become the first since it looked
    naps,       \* [Forks -> BOOLEAN]: the sleep that it is about to begin has an end
    held,       \* copies are held off, or the space rests
    asks,       \* [Forks -> Nat]
    holds,      \* Nat
    stops       \* Nat

vars == <<turns, pc, called, naps, held, asks, holds, stops>>

Init ==
    /\ turns  = <<>>
    /\ pc     = [f \in Forks |-> "runs"]
    /\ called = [f \in Forks |-> FALSE]
    /\ naps   = [f \in Forks |-> FALSE]
    /\ held   = FALSE
    /\ asks   = [f \in Forks |-> 0]
    /\ holds  = 0
    /\ stops  = 0

First(f) == turns # <<>> /\ Head(turns) = f
Asleep   == {"sleeps", "naps"}
Without(f) == SelectSeq(turns, LAMBDA g : g # f)

\* f leaves `turns`, and goes to `then`. If it was the first, the next is called.
Leave(f, then, silent) ==
    LET left == Without(f)
        wake == IF First(f) /\ left # <<>> /\ ~silent THEN {Head(left)} ELSE {} IN
    /\ turns'  = left
    /\ called' = [g \in Forks |-> called[g] \/ g \in wake]
    /\ pc'     = [g \in Forks |-> IF g = f THEN then
                                  ELSE IF g \in wake /\ pc[g] \in Asleep THEN "looks" ELSE pc[g]]

Ask(f) ==
    /\ pc[f] = "runs"
    /\ asks[f] < MaxAsks
    /\ asks'  = [asks EXCEPT ![f] = @ + 1]
    /\ turns' = Append(turns, f)
    /\ pc'    = [pc EXCEPT ![f] = "looks"]
    /\ UNCHANGED <<called, naps, held, holds, stops>>

\* Not its turn, or not yet: it takes back what it was told before, and lets the lock go.
MayNot(f) == ~First(f) /\ ~BUGGY_NO_TURNS
Turned(f) ==
    /\ pc[f] = "looks"
    /\ MayNot(f) \/ held
    /\ pc'     = [pc EXCEPT ![f] = "falls"]
    /\ called' = IF BUGGY_CALL_FORGOTTEN THEN called ELSE [called EXCEPT ![f] = FALSE]
    /\ naps'   = [naps EXCEPT ![f] = ~MayNot(f) /\ ~BUGGY_FIRST_SLEEPS]
    /\ UNCHANGED <<turns, held, asks, holds, stops>>

Falls(f) ==
    /\ pc[f] = "falls"
    /\ called' = IF BUGGY_CALL_FORGOTTEN THEN [called EXCEPT ![f] = FALSE] ELSE called
    /\ pc'     = [pc EXCEPT ![f] = IF called'[f] THEN "looks" ELSE IF naps[f] THEN "naps" ELSE "sleeps"]
    /\ UNCHANGED <<turns, naps, held, asks, holds, stops>>

Tick(f) ==
    /\ pc[f] = "naps"
    /\ pc' = [pc EXCEPT ![f] = "looks"]
    /\ UNCHANGED <<turns, called, naps, held, asks, holds, stops>>

Begin(f) ==
    /\ pc[f] = "looks"
    /\ ~MayNot(f) /\ ~held
    /\ pc' = [pc EXCEPT ![f] = "copies"]
    /\ UNCHANGED <<turns, called, naps, held, asks, holds, stops>>

End(f) ==
    /\ pc[f] = "copies"
    /\ Leave(f, "runs", BUGGY_END_IS_SILENT)
    /\ UNCHANGED <<naps, held, asks, holds, stops>>

\* The space maps lent memory: no fork copies it.
Refused(f) ==
    /\ pc[f] = "looks"
    /\ ~MayNot(f) /\ ~held
    /\ Leave(f, "runs", BUGGY_GIVES_UP_SILENTLY)
    /\ UNCHANGED <<naps, held, asks, holds, stops>>

\* A death, or a stop, ends a sleep that has begun or is about to.
Die(f) ==
    /\ pc[f] \in Asleep \cup {"falls", "parked"}
    /\ Leave(f, "dead", BUGGY_GIVES_UP_SILENTLY)
    /\ UNCHANGED <<naps, held, asks, holds, stops>>

Stop(f) ==
    /\ pc[f] \in Asleep \cup {"falls"}
    /\ stops < MaxStops
    /\ stops' = stops + 1
    /\ IF BUGGY_STOPPED_KEEPS
         THEN pc' = [pc EXCEPT ![f] = "parked"] /\ UNCHANGED <<turns, called>>
         ELSE Leave(f, "parked", BUGGY_GIVES_UP_SILENTLY)
    /\ UNCHANGED <<naps, held, asks, holds>>

Resume(f) ==
    /\ pc[f] = "parked"
    /\ turns' = IF BUGGY_STOPPED_KEEPS THEN turns ELSE Append(turns, f)
    /\ pc'    = [pc EXCEPT ![f] = "looks"]
    /\ UNCHANGED <<called, naps, held, asks, holds, stops>>

\* Another thread of the program holds copies off, for a stretch that ends; or it waits for
\* the copy that runs, and then the next is held off until it has had the lock.
Hold ==
    /\ ~held /\ holds < MaxHolds
    /\ held'  = TRUE
    /\ holds' = holds + 1
    /\ UNCHANGED <<turns, pc, called, naps, asks, stops>>

LetGo ==
    /\ held
    /\ held' = FALSE
    /\ UNCHANGED <<turns, pc, called, naps, asks, holds, stops>>

Next ==
    \/ Hold \/ LetGo
    \/ \E f \in Forks : \/ Ask(f) \/ Turned(f) \/ Falls(f) \/ Tick(f) \/ Begin(f) \/ End(f)
                        \/ Refused(f) \/ Die(f) \/ Stop(f) \/ Resume(f)

\* Nobody has to ask, to die, or to be let go on after a stop.
Goes(f) == Turned(f) \/ Falls(f) \/ Tick(f) \/ Begin(f) \/ End(f)
Spec == /\ Init /\ [][Next]_vars
        /\ WF_vars(LetGo) /\ \A f \in Forks : WF_vars(Goes(f))

Waits(f) == pc[f] \in {"looks", "falls"} \cup Asleep

TypeOk ==
    /\ turns  \in Seq(Forks)
    /\ pc     \in [Forks -> {"runs", "looks", "falls", "sleeps", "naps", "copies", "parked", "dead"}]
    /\ called \in [Forks -> BOOLEAN]
    /\ naps   \in [Forks -> BOOLEAN]
    /\ held   \in BOOLEAN
    /\ asks   \in [Forks -> 0..MaxAsks]
    /\ holds  \in 0..MaxHolds
    /\ stops  \in 0..MaxStops

\* Each of those that wait or copy is there once, and nobody else.
TurnsAreTheirs ==
    /\ \A f \in Forks : (Waits(f) \/ pc[f] = "copies") <=> \E i \in 1..Len(turns) : turns[i] = f
    /\ \A i, j \in 1..Len(turns) : turns[i] = turns[j] => i = j

OneAtATime == \A f \in Forks : pc[f] = "copies" => First(f)

EachHasATurn == \A f \in Forks : Waits(f) ~> ~Waits(f)

====

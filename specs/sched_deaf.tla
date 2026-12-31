------------------------------ MODULE sched_deaf ------------------------------
(***************************************************************************)
(* The word that there is work, among CPUs of which some do not come        *)
(* (docs/TICKLESS-IDLE.md 9.12).                                            *)
(*                                                                         *)
(* A virtual CPU that its host does not run stays marked idle and takes no   *)
(* interrupt. sched_rebalance.tla assumes that a CPU that was told comes     *)
(* (WF on Dispatch); here some never do. The re-poll is left out, as there:  *)
(* what holds here holds however long an idle CPU sleeps.                    *)
(*                                                                         *)
(* One CPU (Busy) runs a thread that does not stop. A few more wait, queued  *)
(* behind it or on a peer, run, sleep, and are placed again. A peer that is  *)
(* marked idle is called once, by whoever places a thread on it, by Busy's    *)
(* tick, or by any other CPU (Kick), and the call is noted there until it     *)
(* marks itself again. One that hears comes, looks at every queue, takes      *)
(* what waits, one after the other, and marks itself. When every idle one was *)
(* called, a while ago, and a thread still waits on one of them, Busy takes   *)
(* that queue into its own, where each thread gets its turn.                  *)
(*                                                                         *)
(* A few may also have fallen asleep on a peer, with deadlines that are long  *)
(* past: it does not come since, or comes late. Busy's tick serves those      *)
(* (Serve), and counts that peer as called since then, by its own timer,      *)
(* whoever called it later. A deadline that its own CPU serves is a Wake like *)
(* any other, and one that hears serves its own in the end.                   *)
(*                                                                         *)
(* No step depends on when Busy's tick came before, but SoonTold, which       *)
(* counts them: a host that stops Busy between any two ticks changes nothing. *)
(*                                                                         *)
(*   Deaf               -- the peers that never come.                        *)
(*   Held               -- those of them that run a thread: never marked     *)
(*                         idle, and seen to have no ticks. Such a queue      *)
(*                         moves again when the host runs that CPU, and Busy   *)
(*                         does not take from it: with one of them, some idle  *)
(*                         peer has to hear.                                  *)
(*   BUGGY_CALLS_AGAIN  -- one that was called is called all the same: the    *)
(*                         search ends at the first idle peer for ever.       *)
(*   BUGGY_OWN_ONLY     -- the tick looks at Busy's own queue alone: a thread *)
(*                         placed on a deaf peer waits for that peer.          *)
(*   BUGGY_NOBODY_TAKES -- Busy only calls, and nobody is there who hears.    *)
(*   BUGGY_TAKES_FIRST  -- Busy takes before the others were called.          *)
(*   BUGGY_HASTY        -- Busy takes while one that was called just now may  *)
(*                         be on its way.                                     *)
(*   BUGGY_PLACES       -- a thread is placed on a peer that was called and   *)
(*                         has not come.                                      *)
(*   BUGGY_KEEPS        -- a peer that marks itself idle still counts as      *)
(*                         called.                                            *)
(*   BUGGY_OWN_DEADLINES -- a deadline is served by the CPU that its sleeper   *)
(*                         fell asleep on, and by no other.                   *)
(*                                                                         *)
(*   Fetched            -- whenever a thread waits, or sleeps past its        *)
(*                         deadline, it runs in the end.                     *)
(*   SoonTold           -- a peer that hears is called by tick N - 1; with    *)
(*                         none that hears the thread is taken by tick N, and *)
(*                         one later for each other thread.                   *)
(*   LastResort         -- Busy takes from a peer only when each idle one was *)
(*                         called a while ago and has not come since.         *)
(*   LeftAlone          -- in the end no thread is placed on a deaf peer.     *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS N, Threads, Deaf, Held, BUGGY_CALLS_AGAIN, BUGGY_OWN_ONLY,
          BUGGY_NOBODY_TAKES, BUGGY_TAKES_FIRST, BUGGY_HASTY, BUGGY_PLACES,
          BUGGY_KEEPS, BUGGY_OWN_DEADLINES

CPUs  == 0 .. N - 1
Busy  == 0
Peers == CPUs \ {Busy}
K     == Cardinality(Threads)
ASSUME /\ Deaf \subseteq Peers /\ Held \subseteq Deaf
       /\ Held = {} \/ Deaf # Peers

VARIABLES
    where,     \* for each thread the CPU whose queue holds it, N while it runs, or N + 1 + p
               \* while it sleeps past its deadline on CPU p
    marked,    \* the peers that are marked idle
    called,    \* for each peer: 0 not called since it marked itself; 1 called since Busy's
               \* last tick, or a little before; 2 called by then, a while ago at the next
               \* tick; 3 a while ago
    coming,    \* the peers that hear and were called
    owing,     \* those that were called and have not been by since, in truth
    ticks      \* for each thread Busy's ticks since it was placed, while nobody
               \* that hears was called

vars == <<where, marked, called, coming, owing, ticks>>

Queue(p) == {t \in Threads : where[t] = p}
First(S) == CHOOSE p \in S : \A q \in S : p <= q

Init ==
    /\ where \in [Threads -> CPUs \cup {N + 1 + p : p \in Peers}]
    /\ marked = Peers \ Held
    \* The CPU of a thread was called when that was placed, or has queued it itself: one that
    \* its host stopped there has a thread that nobody called it for.
    /\ called \in [Peers -> {0, 1}]
    /\ \A p \in Peers : called[p] = 1 => p \in marked /\ Queue(p) # {}
    /\ coming = {p \in Peers \ Deaf : Queue(p) # {}}
    /\ owing = {p \in Peers : called[p] = 1}
    /\ ticks = [t \in Threads |-> 0]

\* `old`: those called since the last tick whose call is a while ago already.
Tick ==
    \E old \in SUBSET {p \in Peers : called[p] = 1} :
      LET Away(p) == called[p] \in {2, 3} \/ p \in old
          Late  == IF BUGGY_OWN_ONLY \/ marked = {} THEN {}
                   ELSE {p \in Peers : /\ Queue(p) # {}
                                       /\ IF p \in marked THEN Away(p) ELSE p \in Held}
          Self  == {p \in marked : Queue(p) # {} /\ called[p] = 0}   \* called for its own
          Free  == IF BUGGY_CALLS_AGAIN THEN marked
                   ELSE {p \in marked \ Self : called[p] = 0}
          Word  == IF Free # {} /\ (Late # {} \/ Queue(Busy) # {}) THEN {First(Free)} ELSE {}
          Stuck == Late \cap marked
          Takes == /\ Stuck # {} /\ ~BUGGY_NOBODY_TAKES
                   /\ Word = {} \/ BUGGY_TAKES_FIRST
                   /\ \/ \A p \in marked : Away(p)
                      \/ BUGGY_TAKES_FIRST
                      \/ BUGGY_HASTY /\ \A p \in marked : called[p] # 0
          Now   == IF BUGGY_OWN_ONLY THEN Word ELSE Self \cup Word
      IN
      /\ where' = [t \in Threads |-> IF Takes /\ where[t] = First(Stuck) THEN Busy ELSE where[t]]
      /\ called' = [p \in Peers |-> IF called[p] = 0 THEN (IF p \in Now THEN 2 ELSE 0)
                                    ELSE IF Away(p) THEN 3 ELSE 2]
      /\ coming' = coming \cup (Now \ Deaf)
      /\ owing' = owing \cup Now
      /\ ticks' = [t \in Threads |->
                     IF /\ coming = {} /\ where[t] \in CPUs /\ ticks[t] < 2 * N
                        /\ where[t] \in Peers \/ marked \ Deaf # {}
                     THEN ticks[t] + 1 ELSE ticks[t]]
      /\ UNCHANGED marked

\* Another CPU, for work of its own.
Kick(p) ==
    /\ p \in marked /\ called[p] = 0
    /\ called' = [called EXCEPT ![p] = 1]
    /\ coming' = coming \cup ({p} \ Deaf)
    /\ owing' = owing \cup {p}
    /\ UNCHANGED <<where, marked, ticks>>

\* A peer that was called takes a thread wherever that waits, and looks again behind it.
Come(p, t) ==
    /\ p \in coming /\ where[t] \in CPUs
    /\ where' = [where EXCEPT ![t] = N]
    /\ marked' = marked \ {p}
    /\ ticks' = [ticks EXCEPT ![t] = 0]
    /\ UNCHANGED <<called, coming, owing>>

\* With nothing left it marks itself idle and sleeps.
Rest(p) ==
    /\ p \in coming /\ \A t \in Threads : where[t] \notin CPUs
    /\ coming' = coming \ {p}
    /\ marked' = marked \cup {p}
    /\ called' = IF BUGGY_KEEPS THEN called ELSE [called EXCEPT ![p] = 0]
    /\ owing' = owing \ {p}
    /\ UNCHANGED <<where, ticks>>

\* What waits behind Busy's own thread gets its turn there.
Turn(t) ==
    /\ where[t] = Busy
    /\ where' = [where EXCEPT ![t] = N]
    /\ ticks' = [ticks EXCEPT ![t] = 0]
    /\ UNCHANGED <<marked, called, coming, owing>>

Overdue(t) == where[t] > N /\ where[t] - N - 1 \notin Deaf

\* On the waker's own CPU, or on an idle peer that nobody called. A waker that is late with
\* more sleepers than there are such takes one that was called just now.
Wake(t) ==
    /\ where[t] = N \/ Overdue(t)
    /\ \/ /\ where' = [where EXCEPT ![t] = Busy]
          /\ UNCHANGED <<called, coming, owing>>
       \/ \E p \in marked :
            /\ called[p] # 3 \/ BUGGY_PLACES
            /\ where' = [where EXCEPT ![t] = p]
            /\ called' = [called EXCEPT ![p] = IF called[p] = 0 THEN 1 ELSE called[p]]
            /\ coming' = coming \cup ({p} \ Deaf)
            /\ owing' = owing \cup {p}
    /\ UNCHANGED <<marked, ticks>>

\* A sleeper of a peer that let its deadline pass, served by Busy. The note comes first, and
\* over whatever was noted since: that peer does not get it. One that hears comes, and is by
\* then taken for one that does not.
Serve(t) ==
    /\ where[t] > N /\ ~BUGGY_OWN_DEADLINES
    /\ LET p == where[t] - N - 1
           c == IF p \in marked \/ called[p] # 0 THEN [called EXCEPT ![p] = 3] ELSE called
           o == owing \cup ({p} \cap marked)
           h == coming \cup (({p} \cap marked) \ Deaf)
       IN \/ /\ where' = [where EXCEPT ![t] = Busy]
             /\ called' = c
             /\ owing' = o
             /\ coming' = h
          \/ \E q \in marked :
               /\ c[q] # 3
               /\ where' = [where EXCEPT ![t] = q]
               /\ called' = [c EXCEPT ![q] = IF c[q] = 0 THEN 1 ELSE c[q]]
               /\ coming' = h \cup ({q} \ Deaf)
               /\ owing' = o \cup {q}
    /\ UNCHANGED <<marked, ticks>>

Next == \/ Tick
        \/ \E t \in Threads : Turn(t) \/ Wake(t) \/ Serve(t)
        \/ \E p \in Peers : Kick(p) \/ Rest(p) \/ \E t \in Threads : Come(p, t)

Spec ==
    /\ Init /\ [][Next]_vars
    /\ WF_vars(Tick)
    /\ \A t \in Threads : WF_vars(Turn(t)) /\ WF_vars(Serve(t)) /\ WF_vars(Overdue(t) /\ Wake(t))
    /\ \A p \in Peers : WF_vars(Rest(p))
    /\ \A p \in Peers : \A t \in Threads : WF_vars(Come(p, t))

TypeOK ==
    /\ where \in [Threads -> 0 .. 2 * N]
    /\ marked \subseteq Peers
    /\ called \in [Peers -> 0 .. 3]
    /\ coming \subseteq Peers \ Deaf
    /\ owing \subseteq Peers
    /\ ticks \in [Threads -> 0 .. 2 * N]

SoonTold == \A t \in Threads : ticks[t] <= (IF Deaf # Peers THEN N - 1 ELSE N + K - 1)

LastResort ==
    [][(\E t \in Threads : where[t] \in Peers /\ where'[t] = Busy)
          => \A p \in marked : p \in owing /\ called'[p] = 3]_vars

Fetched == \A t \in Threads : (where[t] # N) ~> (where[t] = N)

LeftAlone == <>[](\A t \in Threads : where[t] \notin Deaf)
===============================================================================

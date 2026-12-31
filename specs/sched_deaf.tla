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
(* One CPU (Busy) runs a thread that does not stop. One more thread waits,   *)
(* queued behind it or on a peer, runs, sleeps, and is placed again. Each    *)
(* tick of Busy may tell one peer that is marked idle, and a peer that hears *)
(* comes, looks at every queue and takes the thread. When each other idle    *)
(* one was told and the thread still waits on one that is marked idle, Busy  *)
(* takes it into its own queue, where it gets its turn.                      *)
(*                                                                         *)
(*   Deaf               -- the peers that never come.                        *)
(*   Held               -- those of them that run a thread: never marked     *)
(*                         idle. Such a queue moves again when the host runs  *)
(*                         that CPU, and Busy does not take from it: with one *)
(*                         of them, some idle peer has to hear.               *)
(*   BUGGY_SAME_FIRST   -- each search begins at the same peer: a deaf one    *)
(*                         there is told for ever, and nobody else.           *)
(*   BUGGY_OWN_ONLY     -- the tick looks at Busy's own queue alone: a thread *)
(*                         placed on a deaf peer waits for that peer.          *)
(*   BUGGY_NOBODY_TAKES -- Busy only tells, and nobody is there who hears.    *)
(*   BUGGY_TAKES_FIRST  -- Busy takes before the others were told.            *)
(*   BUGGY_STAYS_MARKED -- a peer whose queue another emptied stays marked    *)
(*                         idle, and is given the thread at the next wake.    *)
(*                                                                         *)
(*   Fetched            -- whenever the thread waits, it runs in the end.     *)
(*   SoonTold           -- a peer that hears is told by tick N - 1; with none *)
(*                         that hears the thread is taken by tick N.          *)
(*   LastResort         -- Busy takes from a deaf one only when each other    *)
(*                         idle peer was told.                                *)
(*   LeftAlone          -- in the end no thread is placed on a deaf peer.     *)
(*   NotWokenAtOnce     -- a thread placed on a peer that hears wakes no      *)
(*                         other at the first tick.                           *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS N, Deaf, Held, BUGGY_SAME_FIRST, BUGGY_OWN_ONLY, BUGGY_NOBODY_TAKES,
          BUGGY_TAKES_FIRST, BUGGY_STAYS_MARKED

CPUs  == 0 .. N - 1
Busy  == 0
Peers == CPUs \ {Busy}
ASSUME /\ Deaf \subseteq Peers /\ Held \subseteq Deaf
       /\ Held = {} \/ Deaf # Peers

VARIABLES
    where,     \* the CPU whose queue holds the thread, or N while it runs
    marked,    \* the peers that are marked idle
    told,      \* the peer that Busy told last
    seen,      \* the peer in whose queue the last tick saw the thread, or N
    unheard,   \* the ticks that told another one for this queue
    coming,    \* the peers that hear and were told
    asked,     \* the peers told since the thread was placed
    ticks      \* Busy's ticks since then, up to the one that told a peer that hears

vars == <<where, marked, told, seen, unheard, coming, asked, ticks>>

Init ==
    /\ where \in CPUs
    /\ marked = Peers \ Held
    /\ told \in CPUs
    /\ seen = N
    /\ unheard = 0
    /\ coming = {where} \ (Deaf \cup {Busy})      \* placing it told its CPU
    /\ asked = {}
    /\ ticks = 0

From         == IF BUGGY_SAME_FIRST THEN Busy ELSE told
Following(S) == CHOOSE p \in S : \E k \in 1 .. N :
                   /\ p = (From + k) % N
                   /\ \A j \in 1 .. k - 1 : (From + j) % N \notin S
Emptied(p)   == IF BUGGY_STAYS_MARKED THEN marked ELSE marked \ {p}

Others == marked \ {where}
Late   == ~BUGGY_OWN_ONLY /\ where \in Peers /\ seen = where /\ marked # {}
Stuck  == Late /\ where \in marked
Takes  == /\ Stuck /\ ~BUGGY_NOBODY_TAKES
          /\ unheard >= Cardinality(Others) \/ BUGGY_TAKES_FIRST
Tells  == ~Takes /\ (where = Busy \/ Late) /\ Others # {}

Tick ==
    /\ where # N
    /\ seen' = IF where \in Peers THEN where ELSE N
    /\ unheard' = IF ~Stuck \/ Takes THEN 0 ELSE IF unheard < N THEN unheard + 1 ELSE N
    /\ IF Takes
         THEN where' = Busy /\ marked' = Emptied(where)
         ELSE UNCHANGED <<where, marked>>
    /\ IF Tells
         THEN LET p == Following(Others) IN
              /\ told' = p
              /\ coming' = coming \cup ({p} \ Deaf)
              /\ asked' = asked \cup {p}
         ELSE UNCHANGED <<told, coming, asked>>
    /\ ticks' = IF /\ coming = {} /\ ticks <= N
                   /\ where \in Peers \/ marked \ Deaf # {}
                THEN ticks + 1 ELSE ticks

\* A peer that was told: it takes the thread wherever that waits, and marks itself idle
\* again before it sleeps.
Come(p) ==
    /\ p \in coming
    /\ coming' = coming \ {p}
    /\ where' = N
    /\ marked' = (IF where \in Peers THEN Emptied(where) ELSE marked) \cup {p}
    /\ UNCHANGED <<told, seen, unheard, asked, ticks>>

\* What waits behind Busy's own thread gets its turn there.
Turn ==
    /\ where = Busy
    /\ where' = N
    /\ UNCHANGED <<marked, told, seen, unheard, coming, asked, ticks>>

Wake ==
    /\ where = N
    /\ where' \in marked \cup {Busy}
    /\ coming' = coming \cup ({where'} \ (Deaf \cup {Busy}))
    /\ asked' = {}
    /\ ticks' = 0
    /\ UNCHANGED <<marked, told, seen, unheard>>

Next == Tick \/ Turn \/ Wake \/ \E p \in Peers : Come(p)

Spec == Init /\ [][Next]_vars /\ WF_vars(Tick) /\ WF_vars(Turn)
             /\ \A p \in Peers : WF_vars(Come(p))

TypeOK ==
    /\ where \in 0 .. N
    /\ marked \subseteq Peers
    /\ told \in CPUs
    /\ seen \in Peers \cup {N}
    /\ unheard \in 0 .. N
    /\ coming \subseteq Peers \ Deaf
    /\ asked \subseteq Peers
    /\ ticks \in 0 .. N + 1

SoonTold == ticks <= (IF marked \ Deaf # {} THEN N - 1 ELSE N)

LastResort == [][(where \in Deaf /\ where' = Busy) => Others \subseteq asked]_vars

NotWokenAtOnce ==
    [][(where \in Peers \ Deaf /\ seen # where) => coming' \subseteq coming]_vars

Fetched == (where # N) ~> (where = N)

LeftAlone == <>[](where \notin Deaf)
===============================================================================

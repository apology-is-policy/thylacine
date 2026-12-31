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
(* queued behind it or on a peer. Each tick of Busy may tell                 *)
(* one peer that is marked idle, and a peer that hears comes, looks at every *)
(* queue and takes the thread.                                              *)
(*                                                                         *)
(*   Deaf               -- the peers that never come. Not all of them.       *)
(*   Held               -- those of them that run a thread: not marked idle.  *)
(*   BUGGY_SAME_FIRST   -- each search begins at the same peer: a deaf one    *)
(*                         there is told for ever, and nobody else.           *)
(*   BUGGY_OWN_ONLY     -- the tick looks at Busy's own queue alone: a thread *)
(*                         placed on a deaf peer waits for that peer.          *)
(*                                                                         *)
(*   Fetched            -- the thread runs in the end.                        *)
(*   SoonTold           -- a peer that hears is told by the N-th tick         *)
(*                         (N - 1 peers, and one tick to see that one is late).*)
(*   NotWokenAtOnce     -- a thread placed on a peer that hears wakes no      *)
(*                         other at the first tick.                           *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS N, Deaf, Held, BUGGY_SAME_FIRST, BUGGY_OWN_ONLY

CPUs  == 0 .. N - 1
Busy  == 0
Peers == CPUs \ {Busy}
Idle  == Peers \ Held
ASSUME Deaf \subseteq Peers /\ Deaf # Peers /\ Held \subseteq Deaf

VARIABLES
    where,     \* the CPU whose queue holds the thread, or N once it runs
    told,      \* the peer that Busy told last
    late,      \* the last tick saw the thread in a peer's queue
    coming,    \* the peers that hear and were told
    ticks      \* Busy's ticks up to the one that told a peer that hears, N + 1 for more than N

vars == <<where, told, late, coming, ticks>>

Init ==
    /\ where \in CPUs
    /\ told \in CPUs
    /\ late = FALSE
    /\ coming = {where} \ (Deaf \cup {Busy})      \* placing it told its CPU
    /\ ticks = 0

From   == IF BUGGY_SAME_FIRST THEN Busy ELSE told
Next1  == CHOOSE p \in Idle : \E k \in 1 .. N :
             /\ p = (From + k) % N
             /\ \A j \in 1 .. k - 1 : (From + j) % N \notin Idle
Tells  == \/ where = Busy
          \/ ~BUGGY_OWN_ONLY /\ late /\ where \in Peers

Tick ==
    /\ where # N
    /\ late' = (where \in Peers)
    /\ IF Tells
         THEN /\ told' = Next1
              /\ coming' = coming \cup ({Next1} \ Deaf)
         ELSE UNCHANGED <<told, coming>>
    /\ ticks' = IF coming = {} /\ ticks <= N THEN ticks + 1 ELSE ticks
    /\ UNCHANGED where

Come(p) ==
    /\ p \in coming
    /\ coming' = coming \ {p}
    /\ where' = N
    /\ UNCHANGED <<told, late, ticks>>

Next == Tick \/ \E p \in Peers : Come(p)

Spec == Init /\ [][Next]_vars /\ WF_vars(Tick) /\ \A p \in Peers : WF_vars(Come(p))

TypeOK ==
    /\ where \in 0 .. N
    /\ told \in CPUs
    /\ late \in BOOLEAN
    /\ coming \subseteq Peers \ Deaf
    /\ ticks \in 0 .. N + 1

SoonTold == ticks <= N

NotWokenAtOnce == [][(where \in Peers \ Deaf /\ ~late) => coming' \subseteq coming]_vars

Fetched == <>(where = N)
===============================================================================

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
(* behind it or on a peer, run, sleep, and are placed again. Each tick of    *)
(* Busy may tell one peer that is marked idle, and a peer that hears comes,  *)
(* looks at every queue, takes what waits, one after the other, and marks    *)
(* itself again. When each other idle one was told and a thread still waits  *)
(* on one that is marked idle, Busy takes that queue into its own, where     *)
(* each thread gets its turn.                                                *)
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
(*   BUGGY_COUNTS       -- Busy knows how many it told and not whom: one that *)
(*                         was told and is late itself then stands for        *)
(*                         another that was not.                              *)
(*   BUGGY_ANEW         -- behind each queue that it takes Busy tells all the *)
(*                         others again.                                      *)
(*   BUGGY_KEEPS        -- one that was told, came, and rests again counts as *)
(*                         told all the same.                                 *)
(*                                                                         *)
(*   Fetched            -- whenever a thread waits, it runs in the end.       *)
(*   SoonTold           -- a peer that hears is told by tick N - 1; with none *)
(*                         that hears the thread is taken by tick N, and one  *)
(*                         later for each other thread.                       *)
(*   LastResort         -- Busy takes from a deaf one only when each other    *)
(*                         idle peer was told, and has not come since.        *)
(*   LeftAlone          -- in the end no thread is placed on a deaf peer.     *)
(*   NotWokenAtOnce     -- threads placed on peers alone wake no other at the *)
(*                         first tick.                                        *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS N, Threads, Deaf, Held, BUGGY_SAME_FIRST, BUGGY_OWN_ONLY,
          BUGGY_NOBODY_TAKES, BUGGY_TAKES_FIRST, BUGGY_STAYS_MARKED,
          BUGGY_COUNTS, BUGGY_ANEW, BUGGY_KEEPS

CPUs  == 0 .. N - 1
Busy  == 0
Peers == CPUs \ {Busy}
K     == Cardinality(Threads)
ASSUME /\ Deaf \subseteq Peers /\ Held \subseteq Deaf
       /\ Held = {} \/ Deaf # Peers

VARIABLES
    where,     \* for each thread the CPU whose queue holds it, or N while it runs
    marked,    \* the peers that are marked idle
    told,      \* the peer that Busy told last
    seen,      \* the peers in whose queues the last tick saw a thread
    asked,     \* those that Busy knows it has told of a queue that stays
    number,    \* how many it told, for BUGGY_COUNTS
    coming,    \* the peers that hear and were told
    heard,     \* those that were told and have not been by since, in truth
    ticks      \* for each thread Busy's ticks since it was placed, while nobody
               \* that hears was told

vars == <<where, marked, told, seen, asked, number, coming, heard, ticks>>

Queue(p) == {t \in Threads : where[t] = p}

Init ==
    /\ where \in [Threads -> CPUs]
    /\ marked = Peers \ Held
    /\ told \in CPUs
    /\ seen = {}
    /\ asked = {}
    /\ number = 0
    /\ coming = {p \in Peers \ Deaf : Queue(p) # {}}      \* placing it told its CPU
    /\ heard = {}
    /\ ticks = [t \in Threads |-> 0]

From         == IF BUGGY_SAME_FIRST THEN Busy ELSE told
Following(S) == CHOOSE p \in S : \E k \in 1 .. N :
                   /\ p = (From + k) % N
                   /\ \A j \in 1 .. k - 1 : (From + j) % N \notin S
Emptied(p)   == IF BUGGY_STAYS_MARKED THEN marked ELSE marked \ {p}

Late   == IF BUGGY_OWN_ONLY \/ marked = {} THEN {}
          ELSE {p \in seen : Queue(p) # {}}
Stuck  == Late \cap marked
Others == marked \ Late
First  == CHOOSE p \in Stuck : \A q \in Stuck : p <= q
Known  == IF BUGGY_COUNTS THEN number >= Cardinality(Others) ELSE Others \subseteq asked
Takes  == Stuck # {} /\ ~BUGGY_NOBODY_TAKES /\ (Known \/ BUGGY_TAKES_FIRST)
Next2  == IF Stuck # {} /\ ~BUGGY_SAME_FIRST /\ ~BUGGY_COUNTS /\ Others \ asked # {}
            THEN Others \ asked ELSE Others
Whom   == IF Late # {} /\ Others # {} THEN Next2      \* of a late peer's queue
          ELSE IF Queue(Busy) # {} THEN marked        \* of its own
          ELSE {}

Tick ==
    /\ seen' = {p \in Peers : Queue(p) # {}}
    /\ IF Takes
         THEN /\ where' = [t \in Threads |-> IF where[t] = First THEN Busy ELSE where[t]]
              /\ marked' = Emptied(First)
              /\ LET none == Stuck = {First} \/ BUGGY_ANEW IN
                 /\ asked' = IF none THEN {} ELSE asked \cap marked'
                 /\ number' = IF none THEN 0 ELSE number
              /\ UNCHANGED <<told, coming, heard>>
         ELSE /\ UNCHANGED <<where, marked>>
              /\ LET S == IF Whom = {} THEN {} ELSE {Following(Whom)}
                     kept == IF BUGGY_KEEPS THEN asked ELSE asked \cap marked IN
                 /\ told' = IF S = {} THEN told ELSE CHOOSE p \in S : TRUE
                 /\ coming' = coming \cup (S \ Deaf)
                 /\ heard' = heard \cup S
                 /\ asked' = IF Stuck = {} THEN {} ELSE kept \cup (S \cap Others)
                 /\ number' = IF Stuck = {} THEN 0
                              ELSE IF number < N THEN number + 1 ELSE N
    /\ ticks' = [t \in Threads |->
                   IF /\ coming = {} /\ where[t] # N /\ ticks[t] < 2 * N
                      /\ where[t] \in Peers \/ marked \ Deaf # {}
                   THEN ticks[t] + 1 ELSE ticks[t]]

\* A peer that was told takes a thread wherever that waits, and looks again behind it.
Come(p, t) ==
    /\ p \in coming /\ where[t] # N
    /\ where' = [where EXCEPT ![t] = N]
    /\ marked' = (IF where[t] \in Peers /\ Queue(where[t]) = {t}
                    THEN Emptied(where[t]) ELSE marked) \ {p}
    /\ ticks' = [ticks EXCEPT ![t] = 0]
    /\ UNCHANGED <<told, seen, asked, number, coming, heard>>

\* With nothing left it marks itself idle and sleeps.
Rest(p) ==
    /\ p \in coming /\ \A t \in Threads : where[t] = N
    /\ coming' = coming \ {p}
    /\ marked' = marked \cup {p}
    /\ heard' = heard \ {p}
    /\ UNCHANGED <<where, told, seen, asked, number, ticks>>

\* What waits behind Busy's own thread gets its turn there.
Turn(t) ==
    /\ where[t] = Busy
    /\ where' = [where EXCEPT ![t] = N]
    /\ ticks' = [ticks EXCEPT ![t] = 0]
    /\ UNCHANGED <<marked, told, seen, asked, number, coming, heard>>

\* Any idle peer, also one that has a queue: a waker that is late gives it a second.
Wake(t) ==
    /\ where[t] = N
    /\ \E p \in marked \cup {Busy} :
         /\ where' = [where EXCEPT ![t] = p]
         /\ coming' = coming \cup ({p} \ (Deaf \cup {Busy}))
    /\ UNCHANGED <<marked, told, seen, asked, number, heard, ticks>>

Next == \/ Tick
        \/ \E t \in Threads : Turn(t) \/ Wake(t)
        \/ \E p \in Peers : Rest(p) \/ \E t \in Threads : Come(p, t)

Spec ==
    /\ Init /\ [][Next]_vars
    /\ WF_vars(Tick)
    /\ \A t \in Threads : WF_vars(Turn(t))
    /\ \A p \in Peers : WF_vars(Rest(p))
    /\ \A p \in Peers : \A t \in Threads : WF_vars(Come(p, t))

TypeOK ==
    /\ where \in [Threads -> 0 .. N]
    /\ marked \subseteq Peers
    /\ told \in CPUs
    /\ seen \subseteq Peers
    /\ asked \subseteq Peers
    /\ number \in 0 .. N
    /\ coming \subseteq Peers \ Deaf
    /\ heard \subseteq Peers
    /\ ticks \in [Threads -> 0 .. 2 * N]

SoonTold == \A t \in Threads : ticks[t] <= (IF Deaf # Peers THEN N - 1 ELSE N + K - 1)

LastResort ==
    [][(\E t \in Threads : where[t] \in Deaf /\ where'[t] = Busy) => Others \subseteq heard]_vars

NotWokenAtOnce ==
    [][(\A t \in Threads : where[t] = N \/ where[t] \in Peers \ seen) => heard' \subseteq heard]_vars

Fetched == \A t \in Threads : (where[t] # N) ~> (where[t] = N)

LeftAlone == <>[](\A t \in Threads : where[t] \notin Deaf)
===============================================================================

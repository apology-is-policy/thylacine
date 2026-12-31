------------------------------ MODULE sched_mark ------------------------------
(***************************************************************************)
(* Who may take away the mark that a CPU is idle (docs/TICKLESS-IDLE.md      *)
(* 9.12).                                                                   *)
(*                                                                         *)
(* A CPU marks itself idle before it sleeps, and work is placed only on, and *)
(* word sent only to, CPUs that are marked. A peer that empties the queue of *)
(* such a CPU takes the mark away, for that one was told and has not come.   *)
(* It must not do so to a CPU that sleeps and will not wake: nobody looks for *)
(* one without a mark. The re-poll is left out, which would find it again.   *)
(*                                                                         *)
(* One idle CPU, here called the sleeper. From its first look to the end of  *)
(* its sleep its interrupts are masked: one that arrives stays pending, and   *)
(* ends the sleep. Peers place threads on it, each telling it only behind its *)
(* queue's lock, and take them from it again. The sleeper also queues a       *)
(* thread of its own, whose slice ended, and nobody tells it of that one.     *)
(*                                                                         *)
(*   BUGGY_CLEARS_LATE -- the peer clears the mark behind the queue's lock:   *)
(*                        the sleeper has come, marked itself again and       *)
(*                        sleeps by then.                                     *)
(*   BUGGY_SILENT      -- it sends no interrupt itself: whoever placed the    *)
(*                        thread will, but may not have yet.                  *)
(*   BUGGY_MARKS_ONCE  -- the sleeper's one mark is the first, which takes no *)
(*                        lock and so can fall into the peer's hold.          *)
(*                                                                         *)
(*   Findable   -- a CPU that sleeps without the mark has an interrupt        *)
(*                 pending.                                                   *)
(*   NoLostWake -- one that sleeps over a queued thread has too, or is about   *)
(*                 to get one.                                                *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS Most, BUGGY_CLEARS_LATE, BUGGY_SILENT, BUGGY_MARKS_ONCE

VARIABLES
    pc,        \* the sleeper: "out" runs, "look" and "mark" before it sleeps, "asleep"
    queue,     \* the threads that wait on it
    marked,
    pending,   \* an interrupt for it
    owed,      \* the peers that placed a thread and have not told it yet
    peer       \* the one that empties its queue: "no", "holds" its lock, "owes" the clearing

vars == <<pc, queue, marked, pending, owed, peer>>

Init ==
    /\ pc = "out" /\ queue = 0 /\ marked = FALSE /\ pending = FALSE /\ owed = 0 /\ peer = "no"

Free == peer # "holds"

\* sched_idle_park's first line, no lock. A thread whose slice ended is queued by sched(),
\* which has picked the idle just before.
Enter ==
    /\ pc = "out"
    /\ pc' = "look"
    /\ marked' = TRUE
    /\ \/ queue' = queue
       \/ Free /\ queue < Most /\ queue' = queue + 1
    /\ UNCHANGED <<pending, owed, peer>>

Look ==
    /\ pc = "look" /\ Free
    /\ IF queue > 0
         THEN pc' = "out" /\ queue' = queue - 1 /\ marked' = FALSE
         ELSE pc' = "mark" /\ UNCHANGED <<queue, marked>>
    /\ UNCHANGED <<pending, owed, peer>>

Mark ==
    /\ pc = "mark" /\ (Free \/ BUGGY_MARKS_ONCE)
    /\ pc' = "asleep"
    /\ marked' = IF BUGGY_MARKS_ONCE THEN marked ELSE TRUE
    /\ UNCHANGED <<queue, pending, owed, peer>>

Wake ==
    /\ pc = "asleep" /\ pending
    /\ pc' = "out" /\ marked' = FALSE /\ pending' = FALSE
    /\ UNCHANGED <<queue, owed, peer>>

Interrupt ==
    /\ pc = "out" /\ pending
    /\ pending' = FALSE
    /\ UNCHANGED <<pc, queue, marked, owed, peer>>

Place ==
    /\ Free /\ queue < Most /\ owed < Most
    /\ queue' = queue + 1 /\ owed' = owed + 1
    /\ UNCHANGED <<pc, marked, pending, peer>>

Tell ==
    /\ owed > 0
    /\ owed' = owed - 1 /\ pending' = TRUE
    /\ UNCHANGED <<pc, queue, marked, peer>>

Take ==
    /\ peer = "no" /\ queue > 0
    /\ queue' = queue - 1
    /\ IF queue = 1 /\ marked
         THEN /\ pending' = (pending \/ ~BUGGY_SILENT)
              /\ peer' = IF BUGGY_CLEARS_LATE THEN "owes" ELSE "holds"
         ELSE UNCHANGED <<pending, peer>>
    /\ UNCHANGED <<pc, marked, owed>>

Clear ==
    /\ peer # "no"
    /\ peer' = "no" /\ marked' = FALSE
    /\ UNCHANGED <<pc, queue, pending, owed>>

Next == Enter \/ Look \/ Mark \/ Wake \/ Interrupt \/ Place \/ Tell \/ Take \/ Clear

Spec == Init /\ [][Next]_vars

TypeOK ==
    /\ pc \in {"out", "look", "mark", "asleep"}
    /\ queue \in 0 .. Most /\ owed \in 0 .. Most
    /\ marked \in BOOLEAN /\ pending \in BOOLEAN
    /\ peer \in {"no", "holds", "owes"}

Findable   == pc = "asleep" /\ ~marked => pending
NoLostWake == pc = "asleep" /\ queue > 0 => pending \/ owed > 0
===============================================================================

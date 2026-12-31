------------------------------ MODULE sched_call ------------------------------
(***************************************************************************)
(* Who may be passed over because it was called (docs/TICKLESS-IDLE.md       *)
(* 9.12).                                                                   *)
(*                                                                         *)
(* A CPU marks itself idle before it looks for work and sleeps. Whoever has   *)
(* work for it notes the call there and sends it an interrupt, and the next   *)
(* one that has work passes it over: the interrupt of the first call is on     *)
(* its way, and a CPU that comes looks at every queue. That is only true if    *)
(* the note never outlives the interrupt. If it did, the CPU would sleep on,   *)
(* and everybody would pass it over. The re-poll is left out, which would      *)
(* find it again.                                                           *)
(*                                                                         *)
(* One idle CPU, here called the sleeper. From its marking to the end of its  *)
(* sleep its interrupts are masked: one that arrives stays pending, and ends   *)
(* the sleep. Behind that, and while it runs a thread, one is taken at any     *)
(* time and leaves no trace. Peers place threads on it, and queue others on    *)
(* themselves and then look for an idle CPU to call; and they take both away   *)
(* again. The sleeper also queues a thread of its own, whose slice ended.      *)
(*                                                                         *)
(*   BUGGY_KEEPS    -- the marking does not clear the note.                   *)
(*   BUGGY_CLEARS_LATE -- it is cleared behind the looks: a peer that has     *)
(*                     queued a thread since then has passed the CPU over.    *)
(*   BUGGY_NOTES_LATE  -- the note is made behind the interrupt: the sleeper  *)
(*                     has come and sleeps again by then.                     *)
(*                                                                         *)
(*   OnItsWay   -- a CPU that sleeps and was called has an interrupt pending, *)
(*                 or somebody is about to send it.                          *)
(*   NoLostWake -- the same for one that sleeps while a thread waits on it, or *)
(*                 on a peer that has looked for an idle CPU.                 *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS Most, BUGGY_KEEPS, BUGGY_CLEARS_LATE, BUGGY_NOTES_LATE

VARIABLES
    pc,        \* the sleeper: "out" runs, "half" is between the marking's two writes, "own"
               \* and "others" look at the queues, "done" has looked, "asleep"
    queue,     \* the threads that wait on it
    others,    \* those that wait on a peer
    marked, called,
    pending,   \* an interrupt for it
    looking,   \* the peers that queued a thread and have not looked for an idle CPU yet
    sending    \* those that have noted a call and not sent the interrupt

vars == <<pc, queue, others, marked, called, pending, looking, sending>>

Init ==
    /\ pc = "out" /\ queue = 0 /\ others = 0 /\ marked = FALSE /\ called = FALSE
    /\ pending = FALSE /\ looking = 0 /\ sending = 0

\* The marking, before the looks: at the head of the park, or as the switch from a thread
\* to the idle. That thread is queued here if its slice ended.
Mark1 ==
    /\ pc = "out"
    /\ pc' = "half"
    /\ called' = (called /\ (BUGGY_KEEPS \/ BUGGY_CLEARS_LATE))
    /\ queue' \in {queue} \cup (IF queue < Most THEN {queue + 1} ELSE {})
    /\ UNCHANGED <<others, marked, pending, looking, sending>>

Mark2 ==
    /\ pc = "half"
    /\ pc' = "own" /\ marked' = TRUE
    /\ UNCHANGED <<queue, others, called, pending, looking, sending>>

LookOwn ==
    /\ pc = "own"
    /\ IF queue > 0 THEN pc' = "out" /\ queue' = queue - 1 /\ marked' = FALSE
       ELSE pc' = "others" /\ UNCHANGED <<queue, marked>>
    /\ UNCHANGED <<others, called, pending, looking, sending>>

LookOthers ==
    /\ pc = "others"
    /\ IF others > 0
         THEN pc' = "out" /\ others' = others - 1 /\ marked' = FALSE /\ UNCHANGED called
         ELSE pc' = "done" /\ UNCHANGED <<others, marked, called>>
    /\ UNCHANGED <<queue, pending, looking, sending>>

Sleep ==
    /\ pc = "done"
    /\ pc' = "asleep" /\ called' = (called /\ ~BUGGY_CLEARS_LATE)
    /\ UNCHANGED <<queue, others, marked, pending, looking, sending>>

Wake ==
    /\ pc = "asleep" /\ pending
    /\ pc' = "out" /\ marked' = FALSE
    /\ UNCHANGED <<queue, others, called, pending, looking, sending>>

Interrupt ==
    /\ pc = "out" /\ pending
    /\ pending' = FALSE
    /\ UNCHANGED <<pc, queue, others, marked, called, looking, sending>>

\* In one hold of the sleeper's queue: the thread, and the note, marked or not. The interrupt
\* is sent in any case.
Place ==
    /\ queue < Most /\ sending < Most
    /\ queue' = queue + 1 /\ sending' = sending + 1
    /\ called' = (called \/ ~BUGGY_NOTES_LATE)
    /\ UNCHANGED <<pc, others, marked, pending, looking>>

Queue ==
    /\ others < Most /\ looking < Most
    /\ others' = others + 1 /\ looking' = looking + 1
    /\ UNCHANGED <<pc, queue, marked, called, pending, sending>>

\* It calls the sleeper, or passes it over.
Call ==
    /\ looking > 0 /\ sending < Most
    /\ looking' = looking - 1
    /\ IF marked /\ ~called THEN sending' = sending + 1 /\ called' = ~BUGGY_NOTES_LATE
       ELSE UNCHANGED <<sending, called>>
    /\ UNCHANGED <<pc, queue, others, marked, pending>>

Send ==
    /\ sending > 0
    /\ sending' = sending - 1 /\ pending' = TRUE
    /\ UNCHANGED <<pc, queue, others, marked, called, looking>>

NoteLate ==
    /\ BUGGY_NOTES_LATE /\ marked /\ ~called
    /\ called' = TRUE
    /\ UNCHANGED <<pc, queue, others, marked, pending, looking, sending>>

Take ==
    /\ \/ queue > 0 /\ queue' = queue - 1 /\ UNCHANGED others
       \/ others > 0 /\ others' = others - 1 /\ UNCHANGED queue
    /\ UNCHANGED <<pc, marked, called, pending, looking, sending>>

Next == Mark1 \/ Mark2 \/ LookOwn \/ LookOthers \/ Sleep \/ Wake \/ Interrupt \/ Place \/ Queue
        \/ Call \/ Send \/ NoteLate \/ Take

Spec == Init /\ [][Next]_vars

TypeOK ==
    /\ pc \in {"out", "half", "own", "others", "done", "asleep"}
    /\ queue \in 0 .. Most /\ others \in 0 .. Most
    /\ marked \in BOOLEAN /\ called \in BOOLEAN /\ pending \in BOOLEAN
    /\ looking \in 0 .. Most /\ sending \in 0 .. Most

OnItsWay   == pc = "asleep" /\ called => pending \/ sending > 0
NoLostWake == pc = "asleep" /\ (queue > 0 \/ others > looking) => pending \/ sending > 0
===============================================================================

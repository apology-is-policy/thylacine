---- MODULE pty_stop_left ----
(***************************************************************************)
(* A default stop that is left in the queue because the thread that finds  *)
(* it lets a fatal note in too (I-20 stop leg, I-9's shape).               *)
(*                                                                         *)
(* A note whose default ends the program goes before a stop: stopped       *)
(* first, the program would die only when somebody continues it. So a      *)
(* thread that lets both in leaves the stop. The death is not decided by   *)
(* that. A poll whose file is ready answers it and puts the thread's own   *)
(* mask back over both notes; a handler may come first, with a mask of its *)
(* own; another thread may take the fatal note with a wait for notes. And  *)
(* a queued default stop arms no latch and wakes nobody. This module asks  *)
(* what keeps the stop from being slept over when the death does not come. *)
(*                                                                         *)
(* THE RULE. A stop is left to a thread only while that thread lets the    *)
(* fatal note in. Then one of these follows:                               *)
(*                                                                         *)
(* 1. The thread dies: its next sleep or its tail reads the fatal note.    *)
(*                                                                         *)
(* 2. The thread's mask changes, and its tail looks with the new one. The  *)
(* one change with no look after it is the entry of a handler. So the tail *)
(* asks before it: where the handler's mask holds the fatal note and lets  *)
(* the stop in, the stop is taken first. And that mask goes in with the    *)
(* look, in one hold of the queue's lock: a look for others that came in   *)
(* between would judge the mask that is about to go.                       *)
(*                                                                         *)
(* 3. Another thread takes the fatal note: that one looks for the stop.    *)
(*                                                                         *)
(* A look on behalf of others (proc_job_stop_queued) is asked thread by    *)
(* thread. One that lets in the stop alone is reason enough to apply it,   *)
(* whatever another one lets in. It is made by whoever takes a fatal note  *)
(* from the queue (a wait for notes, or a reader of a notes fd), by a wait *)
(* for notes that puts a stop back (its copy to the program faulted), and  *)
(* by a disposition set back to the default.                               *)
(*                                                                         *)
(* pty_stop_post.tla has the race of the poster with a mask that opens;    *)
(* here the poster is one step. tail_order.tla has the order of the tail's *)
(* legs.                                                                   *)
(*                                                                         *)
(* ABSTRACTED: the park, and a tty:cont: a stop is applied and over in one *)
(* step. The second stop note (pty_stop_pair.tla). A note aimed at one     *)
(* thread, which no other can take. A thread that has exited, whose mask   *)
(* nobody asks. The caught note that brings a handler: one may be there at *)
(* every tail.                                                             *)
(*                                                                         *)
(* THE BUGS                                                                *)
(*   BUGGY_COMMIT -- the start of a poll that leaves a stop commits the    *)
(*     death it is left for: a program whose file is ready dies            *)
(*     -> ReadyAnswers.                                                    *)
(*   BUGGY_TAKE_SILENT -- a wait for notes takes the fatal one and tells   *)
(*     nobody -> NoStopSleptOver.                                          *)
(*   BUGGY_PUT_SILENT -- a wait for notes puts a stop back and tells       *)
(*     nobody -> NoStopSleptOver.                                          *)
(*   BUGGY_ANY_THREAD -- the look for others leaves the stop when some     *)
(*     thread lets the fatal note in, not asking whether another lets in   *)
(*     the stop alone -> NoStopSleptOver.                                  *)
(*   BUGGY_ENTER_BLIND -- the tail leaves the stop for the fatal note and  *)
(*     does not ask what the handler's mask holds -> NoStopSleptOver.      *)
(*   BUGGY_MASK_LATE -- the handler's mask goes in a step after the look   *)
(*     that chose the handler -> NoStopSleptOver.                          *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS
    Threads,
    Keys,               \* how many suspend characters are typed
    Fatals,             \* how many fatal notes are posted
    Calls,              \* how many calls each thread makes
    BUGGY_COMMIT,
    BUGGY_TAKE_SILENT,
    BUGGY_PUT_SILENT,
    BUGGY_ANY_THREAD,
    BUGGY_ENTER_BLIND,
    BUGGY_MASK_LATE

ASSUME Keys \in Nat /\ Fatals \in Nat /\ Calls \in Nat
ASSUME {BUGGY_COMMIT, BUGGY_TAKE_SILENT, BUGGY_PUT_SILENT, BUGGY_ANY_THREAD,
        BUGGY_ENTER_BLIND, BUGGY_MASK_LATE} \subseteq BOOLEAN

Notes == {"stop", "fatal"}

VARIABLES
    own,     \* [Threads -> SUBSET Notes] -- what the thread's own mask lets in
    open,    \* [Threads -> SUBSET Notes] -- what the mask in force does
    pc,      \* [Threads -> PCs]
    calls,   \* [Threads -> Nat] -- calls begun
    hand,    \* [Threads -> Notes \cup {"none"}] -- taken by a wait for notes
    late,    \* [Threads -> SUBSET Notes] -- BUGGY_MASK_LATE: the mask still to go in
    queue,   \* SUBSET Notes
    dead,    \* {"no", "yes", "early"} -- early: before the poll looked at a file
    keys,    \* Nat -- characters typed so far
    fatals,  \* Nat -- fatal notes posted so far
    stops,   \* Nat -- stops applied so far
    given    \* Nat -- suspend notes that a wait for notes handed to the program

thread == <<own, open, pc, calls, hand>>
posted == <<keys, fatals>>
vars   == <<thread, late, queue, dead, posted, stops, given>>

\* out: at EL0. swapped: a poll's own mask is in, the look to come. polling: the
\* files to come. owes: a look for others to come. hand: the copy to the program to
\* come. entering: a handler is chosen, its mask to come (BUGGY_MASK_LATE alone).
\* handler, hasleep, htail: in a handler, asleep there, at a tail there.
PCs == {"out", "swapped", "polling", "asleep", "tail", "owes", "hand",
        "entering", "handler", "hasleep", "htail"}

TypeOK ==
    /\ own    \in [Threads -> SUBSET Notes]
    /\ open   \in [Threads -> SUBSET Notes]
    /\ pc     \in [Threads -> PCs]
    /\ calls  \in [Threads -> 0..Calls]
    /\ hand   \in [Threads -> Notes \cup {"none"}]
    /\ late   \in [Threads -> SUBSET Notes]
    /\ queue  \in SUBSET Notes
    /\ dead   \in {"no", "yes", "early"}
    /\ keys   \in 0..Keys
    /\ fatals \in 0..Fatals
    /\ stops  \in 0..Keys
    /\ given  \in 0..Keys

Init ==
    /\ own    \in [Threads -> SUBSET Notes]
    /\ open   = own
    /\ pc     = [t \in Threads |-> "out"]
    /\ calls  = [t \in Threads |-> 0]
    /\ hand   = [t \in Threads |-> "none"]
    /\ late   = [t \in Threads |-> {}]
    /\ queue  = {}
    /\ dead   = "no"
    /\ keys   = 0
    /\ fatals = 0
    /\ stops  = 0
    /\ given  = 0

Finds(t, n) == n \in open[t] /\ n \in queue

\* One of a kind at a time: queued, or in a hand.
Free(n) == n \notin queue /\ \A t \in Threads : hand[t] # n

TakeStop == queue' = queue \ {"stop"} /\ stops' = stops + 1

(* ---- the posters ---- *)

\* job_stop_cb, both answers in one step. It does not weigh a fatal note.
Key ==
    /\ keys < Keys
    /\ Free("stop")
    /\ keys' = keys + 1
    /\ IF \E t \in Threads : "stop" \in open[t]
          THEN stops' = stops + 1 /\ UNCHANGED queue
          ELSE queue' = queue \cup {"stop"} /\ UNCHANGED stops
    /\ UNCHANGED <<thread, dead, fatals, given>>

Fatal ==
    /\ fatals < Fatals
    /\ Free("fatal")
    /\ fatals' = fatals + 1
    /\ queue'  = queue \cup {"fatal"}
    /\ UNCHANGED <<thread, dead, keys, stops, given>>

(* ---- a thread's calls ---- *)

Begin(t) == pc[t] = "out" /\ calls[t] < Calls /\ calls' = [calls EXCEPT ![t] = @ + 1]

OwnMask(t) ==
    /\ Begin(t)
    /\ \E m \in SUBSET Notes :
          own' = [own EXCEPT ![t] = m] /\ open' = [open EXCEPT ![t] = m]
    /\ pc' = [pc EXCEPT ![t] = "tail"]
    /\ UNCHANGED <<hand, queue, dead, posted, stops, given>>

\* A wait under the own mask, which the last tail has looked with.
Block(t) ==
    /\ Begin(t)
    /\ pc' = [pc EXCEPT ![t] = "asleep"]
    /\ UNCHANGED <<own, open, hand, queue, dead, posted, stops, given>>

\* A poll with a mask of its own.
Swap(t) ==
    /\ Begin(t)
    /\ \E m \in SUBSET Notes : open' = [open EXCEPT ![t] = m]
    /\ pc' = [pc EXCEPT ![t] = "swapped"]
    /\ UNCHANGED <<own, hand, queue, dead, posted, stops, given>>

\* notes_wait_mask_begin's look.
Look(t) ==
    /\ pc[t] = "swapped"
    /\ pc' = [pc EXCEPT ![t] = "polling"]
    /\ IF Finds(t, "stop") /\ ~Finds(t, "fatal")
          THEN TakeStop
          ELSE UNCHANGED <<queue, stops>>
    /\ dead' = IF BUGGY_COMMIT /\ Finds(t, "stop") /\ Finds(t, "fatal")
                  THEN "early" ELSE dead
    /\ UNCHANGED <<own, open, calls, hand, posted, given>>

\* A file is ready: the own mask is back before the tail (notes_wait_mask_end).
Ready(t) ==
    /\ pc[t] \in {"polling", "asleep"}
    /\ pc'   = [pc EXCEPT ![t] = "tail"]
    /\ open' = [open EXCEPT ![t] = own[t]]
    /\ UNCHANGED <<own, calls, hand, queue, dead, posted, stops, given>>

Sleep(t) ==
    /\ pc[t] = "polling"
    /\ pc' = [pc EXCEPT ![t] = "asleep"]
    /\ UNCHANGED <<own, open, calls, hand, queue, dead, posted, stops, given>>

\* The wait ends for a caught note: the tail looks with the wait's mask.
Unwound(t) ==
    /\ pc[t] = "asleep"
    /\ pc' = [pc EXCEPT ![t] = "tail"]
    /\ UNCHANGED <<own, open, calls, hand, queue, dead, posted, stops, given>>

\* thread_die_pending, in a sleep.
Dies(t) ==
    /\ pc[t] \in {"asleep", "hasleep"}
    /\ Finds(t, "fatal")
    /\ dead' = "yes"
    /\ UNCHANGED <<thread, queue, posted, stops, given>>

(* ---- a wait for notes ---- *)

\* notes_wait_take: its mask says nothing. A reader of a notes fd that was handed to a
\* Proc whose notes keep their defaults (devnotes_read) is the same step under a mask of
\* its own. The fatal note gone, the stop that was left for it is looked for.
Take(t) ==
    /\ Begin(t)
    /\ \E n \in queue :
          /\ queue' = queue \ {n}
          /\ hand'  = [hand EXCEPT ![t] = n]
          /\ pc'    = [pc EXCEPT ![t] =
                          IF n = "fatal" /\ "stop" \in queue /\ ~BUGGY_TAKE_SILENT
                             THEN "owes" ELSE "hand"]
    /\ UNCHANGED <<own, open, dead, posted, stops, given>>

Give(t) ==
    /\ pc[t] = "hand"
    /\ given' = IF hand[t] = "stop" THEN given + 1 ELSE given
    /\ hand'  = [hand EXCEPT ![t] = "none"]
    /\ pc'    = [pc EXCEPT ![t] = "tail"]
    /\ UNCHANGED <<own, open, calls, queue, dead, posted, stops>>

\* notes_wait_untake: the copy faulted.
PutBack(t) ==
    /\ pc[t] = "hand"
    /\ queue' = queue \cup {hand[t]}
    /\ hand'  = [hand EXCEPT ![t] = "none"]
    /\ pc'    = [pc EXCEPT ![t] = IF hand[t] = "stop" /\ ~BUGGY_PUT_SILENT
                                     THEN "owes" ELSE "tail"]
    /\ UNCHANGED <<own, open, calls, dead, posted, stops, given>>

\* A note that was a handler's is a default stop now (notes_disposition_reread).
Row(t) ==
    /\ Begin(t)
    /\ keys < Keys
    /\ Free("stop")
    /\ keys'  = keys + 1
    /\ queue' = queue \cup {"stop"}
    /\ pc'    = [pc EXCEPT ![t] = "owes"]
    /\ UNCHANGED <<own, open, hand, dead, fatals, stops, given>>

\* proc_job_stop_queued: the look for others.
Alone(u) == Finds(u, "stop") /\ ~Finds(u, "fatal")
Applies ==
    /\ \E u \in Threads : Alone(u)
    /\ BUGGY_ANY_THREAD => ~\E u \in Threads : Finds(u, "fatal")

Owed(t) ==
    /\ pc[t] = "owes"
    /\ IF Applies THEN TakeStop ELSE UNCHANGED <<queue, stops>>
    /\ pc' = [pc EXCEPT ![t] = IF hand[t] # "none" THEN "hand" ELSE "tail"]
    /\ UNCHANGED <<own, open, calls, hand, dead, posted, given>>

(* ---- the tail ---- *)

\* No handler comes first.
Tail(t) ==
    /\ pc[t] = "tail"
    /\ IF Finds(t, "fatal")
          THEN /\ dead' = "yes"
               /\ UNCHANGED <<open, pc, queue, stops>>
          ELSE /\ UNCHANGED dead
               /\ IF Finds(t, "stop")
                     THEN TakeStop /\ UNCHANGED <<open, pc>>
                     ELSE /\ UNCHANGED <<queue, stops>>
                          /\ IF open[t] # own[t]
                                THEN open' = [open EXCEPT ![t] = own[t]] /\ UNCHANGED pc
                                ELSE pc' = [pc EXCEPT ![t] = "out"] /\ UNCHANGED open
    /\ UNCHANGED <<own, calls, hand, posted, given>>

\* A caught note stands before the others: its handler runs with a mask that holds
\* what the one in force holds, and more.
Waits(t, m) ==
    /\ Finds(t, "fatal")
    /\ BUGGY_ENTER_BLIND \/ "fatal" \in m \/ "stop" \notin m

TailHandler(t) ==
    /\ pc[t] = "tail"
    /\ \E m \in SUBSET open[t] :
          IF Finds(t, "stop") /\ ~Waits(t, m)
             THEN TakeStop /\ UNCHANGED <<open, pc, late>>
             ELSE /\ UNCHANGED <<queue, stops>>
                  /\ IF BUGGY_MASK_LATE
                        THEN /\ late' = [late EXCEPT ![t] = m]
                             /\ pc'   = [pc EXCEPT ![t] = "entering"]
                             /\ UNCHANGED open
                        ELSE /\ open' = [open EXCEPT ![t] = m]
                             /\ pc'   = [pc EXCEPT ![t] = "handler"]
                             /\ UNCHANGED late
    /\ UNCHANGED <<own, calls, hand, dead, posted, given>>

\* BUGGY_MASK_LATE alone.
Enter(t) ==
    /\ pc[t] = "entering"
    /\ open' = [open EXCEPT ![t] = late[t]]
    /\ late' = [late EXCEPT ![t] = {}]
    /\ pc'   = [pc EXCEPT ![t] = "handler"]
    /\ UNCHANGED <<own, calls, hand, queue, dead, posted, stops, given>>

HandlerBlocks(t) ==
    /\ pc[t] = "handler"
    /\ pc' = [pc EXCEPT ![t] = "hasleep"]
    /\ UNCHANGED <<own, open, calls, hand, queue, dead, posted, stops, given>>

HandlerWakes(t) ==
    /\ pc[t] = "hasleep"
    /\ pc' = [pc EXCEPT ![t] = "htail"]
    /\ UNCHANGED <<own, open, calls, hand, queue, dead, posted, stops, given>>

\* A tail in a handler takes a stop and a fatal note, and those alone.
HandlerTail(t) ==
    /\ pc[t] = "htail"
    /\ IF Finds(t, "fatal")
          THEN dead' = "yes" /\ UNCHANGED <<pc, queue, stops>>
          ELSE /\ UNCHANGED dead
               /\ IF Finds(t, "stop")
                     THEN TakeStop /\ UNCHANGED pc
                     ELSE pc' = [pc EXCEPT ![t] = "handler"] /\ UNCHANGED <<queue, stops>>
    /\ UNCHANGED <<own, open, calls, hand, posted, given>>

HandlerReturns(t) ==
    /\ pc[t] = "handler"
    /\ pc'   = [pc EXCEPT ![t] = "tail"]
    /\ open' = [open EXCEPT ![t] = own[t]]
    /\ UNCHANGED <<own, calls, hand, queue, dead, posted, stops, given>>

Step ==
    \/ Key \/ Fatal
    \/ \E t \in Threads :
          \/ OwnMask(t) \/ Block(t) \/ Swap(t) \/ Look(t) \/ Ready(t) \/ Sleep(t)
          \/ Unwound(t) \/ Dies(t) \/ Take(t) \/ Give(t) \/ PutBack(t) \/ Row(t)
          \/ Owed(t) \/ Tail(t) \/ HandlerBlocks(t) \/ HandlerWakes(t)
          \/ HandlerTail(t) \/ HandlerReturns(t)

Next ==
    /\ dead = "no"
    /\ \/ Step /\ UNCHANGED late
       \/ \E t \in Threads : TailHandler(t) \/ Enter(t)

Spec == Init /\ [][Next]_vars

(***************************************************************************)
(* What holds.                                                             *)
(***************************************************************************)

Asleep(t) == pc[t] \in {"asleep", "hasleep"}

\* With no look to come, a thread that sleeps with the stop let in, and the stop in the
\* queue, lets in the fatal note that lies there too: that one ends its sleep.
NoStopSleptOver ==
    (dead = "no" /\ \A t \in Threads : pc[t] # "owes") =>
        \A t \in Threads : Asleep(t) => ~Alone(t)

\* A poll that has not looked at its files yet has not ended the program.
ReadyAnswers == dead # "early"

InHand == Cardinality({t \in Threads : hand[t] = "stop"})

\* A key stops the job once, or its note is queued, or in a hand, or the program's.
OneStopForOneKey ==
    stops + given + InHand + (IF "stop" \in queue THEN 1 ELSE 0) = keys

Invariants ==
    /\ TypeOK
    /\ NoStopSleptOver
    /\ ReadyAnswers
    /\ OneStopForOneKey

\* Reachability, as a violated invariant: a thread sleeps with both let in and queued.
NeverLeft == ~\E t \in Threads : Asleep(t) /\ Finds(t, "stop") /\ Finds(t, "fatal")
\* A look for others finds one that lets in the stop alone beside one that lets in both.
NeverSplit ==
    ~\E s, t, u \in Threads :
        pc[s] = "owes" /\ Alone(t) /\ Finds(u, "stop") /\ Finds(u, "fatal")
====

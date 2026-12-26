---- MODULE pty_stop_post ----
(***************************************************************************)
(* Where a suspend character's default stop is DECIDED, against a wait     *)
(* that changes its thread's mask (I-20 stop leg, I-9's shape).            *)
(*                                                                         *)
(* The stop of a program that does not catch it is applied by the poster:  *)
(* job_stop_cb (kernel/proc.c) reads every thread's mask. If one lets the  *)
(* class in, the Proc stops. If all hold it, the note is queued, and the   *)
(* stop is applied where a thread takes it: at its next return to EL0 with *)
(* the class let in (notes_deliver_at_el0_return). A queued note of a      *)
(* default stop arms no latch and wakes nobody.                            *)
(*                                                                         *)
(* A wait with a mask of its own (ppoll: notes_wait_mask_begin) puts the   *)
(* mask in, looks at the queue once under the queue's lock, and sleeps.    *)
(* Between the poster's reading of the masks and its post, both can        *)
(* happen: the poster has seen the old mask, the look has seen no note.    *)
(*                                                                         *)
(* The poster therefore asks a second time AFTER the post. The look and    *)
(* the post are ordered by the queue's lock: a look that found nothing was *)
(* before the post, so the mask it was made with is seen by an answer that *)
(* is read after the post. When that answer is "stop", the poster takes    *)
(* the notes back, and applies the stop only if it still found one: a      *)
(* thread may have taken it first.                                         *)
(*                                                                         *)
(* pty_stop.tla models who HOLDS a stop. This module models that a stop    *)
(* which was asked for is applied once, or is held behind a mask.          *)
(*                                                                         *)
(* ABSTRACTED: a handler and a self-managing Proc (the default does not    *)
(* apply, the note is theirs); the orphan rule (the poster drops what it   *)
(* would have stopped); death. Posters are serialized by                   *)
(* g_proc_table_lock, so one runs at a time.                               *)
(*                                                                         *)
(* A look that finds the note sends the thread to its tail, or, where the  *)
(* call goes on to its wait all the same (behind a caught note, or in a    *)
(* Proc with no note table), takes every such note and applies one stop.   *)
(*                                                                         *)
(* THE BUGS                                                                *)
(*   BUGGY_ASK_ONCE  -- no second answer: a thread sleeps with the class   *)
(*     let in while the stop lies in the queue -> NoStopSleptOver.         *)
(*   BUGGY_ASK_EARLY -- the second answer is read BEFORE the post: the     *)
(*     same window, moved -> NoStopSleptOver.                              *)
(*   BUGGY_STOP_ANYWAY -- the poster stops without looking whether a note  *)
(*     was still there: one key, two stops -> OneStopForOneKey.            *)
(*   BUGGY_LOOK_BLIND -- a call that goes on to its wait leaves the note   *)
(*     where it is and tells nobody -> NoStopSleptOver, with no race.      *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS
    Threads,
    Keys,               \* how many suspend characters are typed
    Waits,              \* how many masked waits each thread makes
    BUGGY_ASK_ONCE,
    BUGGY_ASK_EARLY,
    BUGGY_STOP_ANYWAY,
    BUGGY_LOOK_BLIND

ASSUME Keys \in Nat /\ Waits \in Nat
ASSUME {BUGGY_ASK_ONCE, BUGGY_ASK_EARLY, BUGGY_STOP_ANYWAY, BUGGY_LOOK_BLIND} \subseteq BOOLEAN

VARIABLES
    open,    \* [Threads -> BOOLEAN] -- the thread's mask lets the class in
    pc,      \* [Threads -> {"out", "swapped", "asleep", "tail"}]
    waits,   \* [Threads -> Nat] -- masked waits begun
    queued,  \* Nat -- suspend notes in the queue
    poster,  \* {"idle", "asked", "early", "posted", "take"}
    early,   \* BOOLEAN -- BUGGY_ASK_EARLY's answer
    keys,    \* Nat -- characters typed so far
    stops,   \* Nat -- stops applied so far
    merged   \* Nat -- notes that one stop took beside its own

vars == <<open, pc, waits, queued, poster, early, keys, stops, merged>>

TypeOK ==
    /\ open   \in [Threads -> BOOLEAN]
    /\ pc     \in [Threads -> {"out", "swapped", "asleep", "tail"}]
    /\ waits  \in [Threads -> 0..Waits]
    /\ queued \in 0..Keys
    /\ poster \in {"idle", "asked", "early", "posted", "take"}
    /\ early  \in BOOLEAN
    /\ keys   \in 0..Keys
    /\ stops  \in 0..(2 * Keys)
    /\ merged \in 0..Keys

Init ==
    /\ open   = [t \in Threads |-> FALSE]
    /\ pc     = [t \in Threads |-> "out"]
    /\ waits  = [t \in Threads |-> 0]
    /\ queued = 0
    /\ poster = "idle"
    /\ early  = FALSE
    /\ keys   = 0
    /\ stops  = 0
    /\ merged = 0

WouldStop == \E t \in Threads : open[t]

(* ---- a thread that waits with a mask of its own ---- *)

\* t->note_mask = mask
Swap(t) ==
    /\ pc[t] = "out"
    /\ waits[t] < Waits
    /\ pc'    = [pc EXCEPT ![t] = "swapped"]
    /\ open'  = [open EXCEPT ![t] = TRUE]
    /\ waits' = [waits EXCEPT ![t] = @ + 1]
    /\ UNCHANGED <<queued, poster, early, keys, stops, merged>>

\* The look, one hold of q->lock: to the tail with a note, to sleep without.
Look(t) ==
    /\ pc[t] = "swapped"
    /\ pc' = [pc EXCEPT ![t] = IF queued > 0 THEN "tail" ELSE "asleep"]
    /\ UNCHANGED <<open, waits, queued, poster, early, keys, stops, merged>>

\* The look of a call that goes on to its wait: the notes go, one stop for all.
LookTakes(t) ==
    /\ pc[t] = "swapped"
    /\ queued > 0
    /\ pc'     = [pc EXCEPT ![t] = "asleep"]
    /\ IF BUGGY_LOOK_BLIND
          THEN UNCHANGED <<stops, merged, queued>>
          ELSE /\ stops'  = stops + 1
               /\ merged' = merged + (queued - 1)
               /\ queued' = 0
    /\ UNCHANGED <<open, waits, poster, early, keys>>

\* The tail, one hold of q->lock: it takes one note, if there still is one,
\* and applies its stop. The mask goes back with the wait.
Tail(t) ==
    /\ pc[t] = "tail"
    /\ IF queued > 0
          THEN queued' = queued - 1 /\ stops' = stops + 1
          ELSE UNCHANGED <<queued, stops>>
    /\ pc'   = [pc EXCEPT ![t] = "out"]
    /\ open' = [open EXCEPT ![t] = FALSE]
    /\ UNCHANGED <<waits, poster, early, keys, merged>>

\* The wait ends for a reason of its own: a ready file or its deadline.
Ready(t) ==
    /\ pc[t] = "asleep"
    /\ pc'   = [pc EXCEPT ![t] = "out"]
    /\ open' = [open EXCEPT ![t] = FALSE]
    /\ UNCHANGED <<waits, queued, poster, early, keys, stops, merged>>

(* ---- the poster ---- *)

\* The first answer. A thread lets the class in: the stop is applied here.
Ask ==
    /\ poster = "idle"
    /\ keys < Keys
    /\ keys' = keys + 1
    /\ IF WouldStop
          THEN stops' = stops + 1 /\ UNCHANGED poster
          ELSE poster' = "asked" /\ UNCHANGED stops
    /\ UNCHANGED <<open, pc, waits, queued, early, merged>>

AskEarly ==
    /\ BUGGY_ASK_EARLY
    /\ poster = "asked"
    /\ early'  = WouldStop
    /\ poster' = "early"
    /\ UNCHANGED <<open, pc, waits, queued, keys, stops, merged>>

\* notes_post, one hold of q->lock.
Post ==
    /\ poster = (IF BUGGY_ASK_EARLY THEN "early" ELSE "asked")
    /\ queued' = queued + 1
    /\ poster' = IF BUGGY_ASK_ONCE THEN "idle" ELSE "posted"
    /\ UNCHANGED <<open, pc, waits, early, keys, stops, merged>>

\* The second answer, after the post.
AskAgain ==
    /\ poster = "posted"
    /\ poster' = IF (IF BUGGY_ASK_EARLY THEN early ELSE WouldStop)
                    THEN "take" ELSE "idle"
    /\ early'  = FALSE
    /\ UNCHANGED <<open, pc, waits, queued, keys, stops, merged>>

\* notes_discard_name, one hold of q->lock: every note of the name goes, and
\* one stop stands for them all, as a second ^Z does nothing to a stopped job.
Take ==
    /\ poster = "take"
    /\ IF queued > 0 \/ BUGGY_STOP_ANYWAY
          THEN /\ stops'  = stops + 1
               /\ merged' = merged + (IF queued > 0 THEN queued - 1 ELSE 0)
          ELSE UNCHANGED <<stops, merged>>
    /\ queued' = 0
    /\ poster' = "idle"
    /\ UNCHANGED <<open, pc, waits, early, keys>>

Next ==
    \/ \E t \in Threads : Swap(t) \/ Look(t) \/ LookTakes(t) \/ Tail(t) \/ Ready(t)
    \/ Ask \/ AskEarly \/ Post \/ AskAgain \/ Take

Spec == Init /\ [][Next]_vars

(***************************************************************************)
(* What holds.                                                             *)
(***************************************************************************)

\* When the poster is done, nobody sleeps with the class let in over a stop
\* that lies in the queue.
NoStopSleptOver ==
    poster = "idle" =>
        ~(queued > 0 /\ \E t \in Threads : pc[t] = "asleep")

\* A key stops the job once, or its note is queued, or it went with another's.
OneStopForOneKey ==
    poster \in {"idle", "posted", "take"} => stops + queued + merged = keys

Invariants ==
    /\ TypeOK
    /\ NoStopSleptOver
    /\ OneStopForOneKey

\* Reachability, as a violated invariant: the poster took a note back.
NeverTaken == ~(poster = "take" /\ queued > 0)
\* And found it gone, because a thread had been first.
NeverBeaten == ~(poster = "take" /\ queued = 0)
====

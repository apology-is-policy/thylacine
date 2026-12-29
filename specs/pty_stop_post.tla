---- MODULE pty_stop_post ----
(***************************************************************************)
(* Where a suspend character's default stop is DECIDED, against threads    *)
(* that change their masks and a program that changes its disposition      *)
(* (I-20 stop leg, I-9's shape).                                           *)
(*                                                                         *)
(* The stop of a program that does not catch it is applied by the poster:  *)
(* job_stop_cb (kernel/proc.c) reads every thread's mask. If one lets the  *)
(* class in, the Proc stops. If all hold it, the note is queued, and the   *)
(* stop is applied where a thread takes it: at its next return to EL0 with *)
(* the class let in (notes_deliver_at_el0_return). A queued note of a      *)
(* default stop arms no latch and wakes nobody, so whoever makes a queued  *)
(* note deliverable has to look for it. Three things do here; a wait for   *)
(* notes that puts one back, and one that takes the fatal note which a     *)
(* stop was left for, are pty_stop_left.tla's.                             *)
(*                                                                         *)
(* 1. A wait with a mask of its own (ppoll: notes_wait_mask_begin) puts    *)
(* the mask in, looks at the queue once under the queue's lock, and        *)
(* sleeps. Between the poster's reading of the masks and its post, both    *)
(* can happen: the poster has seen the old mask, the look has seen no      *)
(* note. The poster therefore asks a second time AFTER the post. The look  *)
(* and the post are ordered by the queue's lock: a look that found nothing *)
(* was before the post, so the mask it was made with is seen by an answer  *)
(* that is read after the post. When that answer is "stop", the poster     *)
(* takes the notes back, and applies the stop only if it still found one:  *)
(* a thread may have taken it first.                                       *)
(*                                                                         *)
(* 2. The end of such a wait puts the thread's own mask back, and that one *)
(* may let in what the wait's held. The tail looks with the wait's mask,   *)
(* puts the own one back and looks again. A call that the tail re-issues   *)
(* goes back into the wait under the wait's mask, and is not looked at.    *)
(*                                                                         *)
(* 3. A disposition set back to the default turns a note that was a        *)
(* handler's into a default stop (notes_disposition_reread). The setter    *)
(* stores the row, scans the queue, and if a note lies there asks what the *)
(* poster asks, under the poster's lock.                                   *)
(*                                                                         *)
(* pty_stop.tla models who HOLDS a stop. This module models that a stop    *)
(* which was asked for is applied once, or is held behind a mask.          *)
(*                                                                         *)
(* A note is taken under the queue's lock and its stop applied under       *)
(* g_proc_table_lock, so the two are two steps (carry). Posters and the    *)
(* setter's last step are serialized by the same lock.                     *)
(*                                                                         *)
(* A look that finds the note sends the thread to its tail, or, where the  *)
(* call goes on to its wait all the same (behind a caught note, or in a    *)
(* Proc with no note table), takes every such note and applies one stop.   *)
(*                                                                         *)
(* ABSTRACTED: a tty:cont, which drops a stop that is taken and not yet    *)
(* applied, and the second stop note, whose mark is its own                *)
(* (pty_stop_pair.tla); the orphan rule, by which a stop is dropped        *)
(* where it would be applied; death, and a fatal note, which goes before a *)
(* stop (pty_stop_left.tla); the park (debug_stop.tla); a self-managing    *)
(* Proc, whose notes are its descriptor's. A handler runs in one step,     *)
(* with the class held, and returns through a tail. An own mask changes by *)
(* a call that returns through a tail. The setter is none of Threads, and  *)
(* no look of its own is counted on: the delivery of a one-shot handler    *)
(* is past its tail's look when it stores the row.                         *)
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
(*   BUGGY_ONE_LOOK -- the tail puts the own mask back after its last look *)
(*     -> NoStopSleptOver, at the thread's next wait.                      *)
(*   BUGGY_REREAD_BLIND -- a disposition set to the default leaves the     *)
(*     queued stop to whoever comes by -> NoStopSleptOver, with no race.   *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS
    Threads,
    Keys,               \* how many suspend characters are typed
    Calls,              \* how many waits and mask changes each thread makes
    Changes,            \* how often the disposition changes
    BUGGY_ASK_ONCE,
    BUGGY_ASK_EARLY,
    BUGGY_STOP_ANYWAY,
    BUGGY_LOOK_BLIND,
    BUGGY_ONE_LOOK,
    BUGGY_REREAD_BLIND

ASSUME Keys \in Nat /\ Calls \in Nat /\ Changes \in Nat
ASSUME {BUGGY_ASK_ONCE, BUGGY_ASK_EARLY, BUGGY_STOP_ANYWAY, BUGGY_LOOK_BLIND,
        BUGGY_ONE_LOOK, BUGGY_REREAD_BLIND} \subseteq BOOLEAN

VARIABLES
    base,    \* [Threads -> BOOLEAN] -- the thread's own mask lets the class in
    open,    \* [Threads -> BOOLEAN] -- the mask in force does (note_mask)
    held,    \* [Threads -> BOOLEAN] -- that is a wait's (NOTE_WF_MASK_HELD)
    want,    \* [Threads -> BOOLEAN] -- the wait's mask, for a re-issue
    pc,      \* [Threads -> PCs]
    calls,   \* [Threads -> Nat] -- waits and mask changes begun
    carry,   \* [Threads -> Nat] -- notes taken, their stop not yet applied
    queued,  \* Nat -- suspend notes in the queue
    caught,  \* BOOLEAN -- the disposition: a handler, or the default
    poster,  \* {"idle", "asked", "early", "posted", "take"}
    early,   \* BOOLEAN -- BUGGY_ASK_EARLY's answer
    setter,  \* {"idle", "scan", "retake"}
    changes, \* Nat -- disposition changes so far
    keys,    \* Nat -- characters typed so far
    stops,   \* Nat -- stops applied so far
    merged,  \* Nat -- notes that one stop took beside its own
    handled  \* Nat -- notes that went to a handler

thread == <<base, open, held, want, pc, calls, carry>>
post   == <<poster, early, keys>>
row    == <<caught, setter, changes>>
count  == <<stops, merged, handled>>
vars   == <<thread, queued, post, row, count>>

\* out: at EL0. swapped: the wait's mask is in, the look to come. begun: the look
\* took a stop, and the wait comes after it. again: at EL0, on the call re-issued.
PCs == {"out", "swapped", "begun", "asleep", "tail", "again"}

TypeOK ==
    /\ base    \in [Threads -> BOOLEAN]
    /\ open    \in [Threads -> BOOLEAN]
    /\ held    \in [Threads -> BOOLEAN]
    /\ want    \in [Threads -> BOOLEAN]
    /\ pc      \in [Threads -> PCs]
    /\ calls   \in [Threads -> 0..Calls]
    /\ carry   \in [Threads -> 0..Keys]
    /\ queued  \in 0..Keys
    /\ caught  \in BOOLEAN
    /\ poster  \in {"idle", "asked", "early", "posted", "take"}
    /\ early   \in BOOLEAN
    /\ setter  \in {"idle", "scan", "retake"}
    /\ changes \in 0..Changes
    /\ keys    \in 0..Keys
    /\ stops   \in 0..(2 * Keys)
    /\ merged  \in 0..Keys
    /\ handled \in 0..Keys

Init ==
    /\ base    \in [Threads -> BOOLEAN]
    /\ open    = base
    /\ held    = [t \in Threads |-> FALSE]
    /\ want    = base
    /\ pc      = [t \in Threads |-> "out"]
    /\ calls   = [t \in Threads |-> 0]
    /\ carry   = [t \in Threads |-> 0]
    /\ queued  = 0
    /\ caught  \in BOOLEAN
    /\ poster  = "idle"
    /\ early   = FALSE
    /\ setter  = "idle"
    /\ changes = 0
    /\ keys    = 0
    /\ stops   = 0
    /\ merged  = 0
    /\ handled = 0

\* proc_tty_would_stop_locked
WouldStop == ~caught /\ \E t \in Threads : open[t]

\* What a thread finds under the queue's lock.
Finds(t) == open[t] /\ queued > 0

(* ---- a thread: its waits ---- *)

Begin(t) == pc[t] = "out" /\ calls[t] < Calls /\ calls' = [calls EXCEPT ![t] = @ + 1]

\* A wait with a mask of its own: t->note_mask = mask.
Swap(t) ==
    /\ Begin(t)
    /\ \E m \in BOOLEAN :
          open' = [open EXCEPT ![t] = m] /\ want' = [want EXCEPT ![t] = m]
    /\ held' = [held EXCEPT ![t] = TRUE]
    /\ pc'   = [pc EXCEPT ![t] = "swapped"]
    /\ UNCHANGED <<base, carry, queued, post, row, count>>

\* The same call again, after the tail re-issued it.
Enter(t) ==
    /\ pc[t] = "again"
    /\ open' = [open EXCEPT ![t] = want[t]]
    /\ held' = [held EXCEPT ![t] = TRUE]
    /\ pc'   = [pc EXCEPT ![t] = "swapped"]
    /\ UNCHANGED <<base, want, calls, carry, queued, post, row, count>>

\* A wait under the thread's own mask, which the last tail has looked with.
Block(t) ==
    /\ Begin(t)
    /\ pc' = [pc EXCEPT ![t] = "asleep"]
    /\ UNCHANGED <<base, open, held, want, carry, queued, post, row, count>>

\* The own mask changes, and the call that did it returns through the tail.
OwnMask(t) ==
    /\ Begin(t)
    /\ base' = [base EXCEPT ![t] = ~@]
    /\ open' = [open EXCEPT ![t] = ~base[t]]
    /\ want' = [want EXCEPT ![t] = ~base[t]]
    /\ pc'   = [pc EXCEPT ![t] = "tail"]
    /\ UNCHANGED <<held, carry, queued, post, row, count>>

\* The look, one hold of q->lock: to the tail with a note, to sleep without. With a
\* handler's note a poll goes to sleep too: what it armed ends the sleep.
Look(t) ==
    /\ pc[t] = "swapped"
    /\ \/ Finds(t) /\ pc' = [pc EXCEPT ![t] = "tail"]
       \/ (Finds(t) => caught) /\ pc' = [pc EXCEPT ![t] = "asleep"]
    /\ UNCHANGED <<base, open, held, want, calls, carry, queued, post, row, count>>

\* The look of a call that goes on to its wait: the notes go, one stop for all.
LookTakes(t) ==
    /\ pc[t] = "swapped"
    /\ Finds(t)
    /\ ~caught
    /\ IF BUGGY_LOOK_BLIND
          THEN /\ pc' = [pc EXCEPT ![t] = "asleep"]
               /\ UNCHANGED <<carry, queued>>
          ELSE /\ pc'    = [pc EXCEPT ![t] = "begun"]
               /\ carry' = [carry EXCEPT ![t] = queued]
               /\ queued' = 0
    /\ UNCHANGED <<base, open, held, want, calls, post, row, count>>

\* The wait ends for a reason of its own, a ready file or its deadline: the own
\* mask is back before the tail (notes_wait_mask_end).
Ready(t) ==
    /\ pc[t] = "asleep"
    /\ pc'   = [pc EXCEPT ![t] = "tail"]
    /\ open' = [open EXCEPT ![t] = base[t]]
    /\ want' = [want EXCEPT ![t] = base[t]]
    /\ held' = [held EXCEPT ![t] = FALSE]
    /\ UNCHANGED <<base, calls, carry, queued, post, row, count>>

\* It ends for another caught note: the tail looks with the wait's mask.
Unwound(t) ==
    /\ pc[t] = "asleep"
    /\ held[t]
    /\ pc' = [pc EXCEPT ![t] = "tail"]
    /\ UNCHANGED <<base, open, held, want, calls, carry, queued, post, row, count>>

(* ---- a thread: the stop it took, and its tail ---- *)

\* proc_job_stop_self, under the poster's lock.
Apply(t) ==
    /\ carry[t] > 0
    /\ poster = "idle"
    /\ stops'  = stops + 1
    /\ merged' = merged + (carry[t] - 1)
    /\ carry'  = [carry EXCEPT ![t] = 0]
    /\ pc'     = IF pc[t] = "begun" THEN [pc EXCEPT ![t] = "asleep"] ELSE pc
    /\ UNCHANGED <<base, open, held, want, calls, queued, post, row, handled>>

InTail(t) == pc[t] = "tail" /\ carry[t] = 0

\* One note a pass, in one hold of q->lock. Its stop is applied next, and the tail
\* comes back.
TailTakes(t) ==
    /\ InTail(t)
    /\ Finds(t)
    /\ ~caught
    /\ queued' = queued - 1
    /\ carry'  = [carry EXCEPT ![t] = 1]
    /\ UNCHANGED <<base, open, held, want, pc, calls, post, row, count>>

\* A handler takes it, and what it interrupted: its return puts the own mask in.
TailHandler(t) ==
    /\ InTail(t)
    /\ Finds(t)
    /\ caught
    /\ queued'  = queued - 1
    /\ handled' = handled + 1
    /\ open'    = [open EXCEPT ![t] = base[t]]
    /\ want'    = [want EXCEPT ![t] = base[t]]
    /\ held'    = [held EXCEPT ![t] = FALSE]
    /\ UNCHANGED <<base, pc, calls, carry, post, row, stops, merged>>

\* Nothing more to take, and the wait's mask still in: the own one goes back, and the
\* tail looks again.
TailPut(t) ==
    /\ InTail(t)
    /\ ~Finds(t)
    /\ held[t]
    /\ open' = [open EXCEPT ![t] = base[t]]
    /\ want' = [want EXCEPT ![t] = base[t]]
    /\ held' = [held EXCEPT ![t] = FALSE]
    /\ pc'   = IF BUGGY_ONE_LOOK THEN [pc EXCEPT ![t] = "out"] ELSE pc
    /\ UNCHANGED <<base, calls, carry, queued, post, row, count>>

\* Or the call has nothing to report, and is made again (notes_call_settle).
TailReissues(t) ==
    /\ InTail(t)
    /\ ~Finds(t)
    /\ held[t]
    /\ open' = [open EXCEPT ![t] = base[t]]
    /\ held' = [held EXCEPT ![t] = FALSE]
    /\ pc'   = [pc EXCEPT ![t] = "again"]
    /\ UNCHANGED <<base, want, calls, carry, queued, post, row, count>>

TailEnds(t) ==
    /\ InTail(t)
    /\ ~Finds(t)
    /\ ~held[t]
    /\ pc' = [pc EXCEPT ![t] = "out"]
    /\ UNCHANGED <<base, open, held, want, calls, carry, queued, post, row, count>>

(* ---- the poster ---- *)

\* The first answer. A thread lets the class in: the stop is applied here.
Ask ==
    /\ poster = "idle"
    /\ keys < Keys
    /\ keys' = keys + 1
    /\ IF WouldStop
          THEN stops' = stops + 1 /\ UNCHANGED poster
          ELSE poster' = "asked" /\ UNCHANGED stops
    /\ UNCHANGED <<thread, queued, early, row, merged, handled>>

AskEarly ==
    /\ BUGGY_ASK_EARLY
    /\ poster = "asked"
    /\ early'  = WouldStop
    /\ poster' = "early"
    /\ UNCHANGED <<thread, queued, keys, row, count>>

\* notes_post, one hold of q->lock.
Post ==
    /\ poster = (IF BUGGY_ASK_EARLY THEN "early" ELSE "asked")
    /\ queued' = queued + 1
    /\ poster' = IF BUGGY_ASK_ONCE THEN "idle" ELSE "posted"
    /\ UNCHANGED <<thread, early, keys, row, count>>

\* The second answer, after the post.
AskAgain ==
    /\ poster = "posted"
    /\ poster' = IF (IF BUGGY_ASK_EARLY THEN early ELSE WouldStop)
                    THEN "take" ELSE "idle"
    /\ early'  = FALSE
    /\ UNCHANGED <<thread, queued, keys, row, count>>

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
    /\ UNCHANGED <<thread, early, keys, row, handled>>

(* ---- a change of the disposition ---- *)

SetRow ==
    /\ setter = "idle"
    /\ changes < Changes
    /\ caught'  = ~caught
    /\ changes' = changes + 1
    /\ setter'  = "scan"
    /\ UNCHANGED <<thread, queued, post, count>>

\* notes_disposition_reread, one hold of q->lock.
Scan ==
    /\ setter = "scan"
    /\ setter' = IF queued > 0 /\ ~caught /\ ~BUGGY_REREAD_BLIND
                    THEN "retake" ELSE "idle"
    /\ UNCHANGED <<thread, queued, post, caught, changes, count>>

\* proc_job_stop_queued, under the poster's lock: the poster's second answer.
Retake ==
    /\ setter = "retake"
    /\ poster = "idle"
    /\ IF WouldStop /\ queued > 0
          THEN /\ stops'  = stops + 1
               /\ merged' = merged + (queued - 1)
               /\ queued' = 0
          ELSE UNCHANGED <<stops, merged, queued>>
    /\ setter' = "idle"
    /\ UNCHANGED <<thread, post, caught, changes, handled>>

Next ==
    \/ \E t \in Threads :
          \/ Swap(t) \/ Enter(t) \/ Block(t) \/ OwnMask(t)
          \/ Look(t) \/ LookTakes(t) \/ Ready(t) \/ Unwound(t)
          \/ Apply(t) \/ TailTakes(t) \/ TailHandler(t)
          \/ TailPut(t) \/ TailReissues(t) \/ TailEnds(t)
    \/ Ask \/ AskEarly \/ Post \/ AskAgain \/ Take
    \/ SetRow \/ Scan \/ Retake

Spec == Init /\ [][Next]_vars

(***************************************************************************)
(* What holds.                                                             *)
(***************************************************************************)

\* When the poster and the setter are done, nobody sleeps with the class let in over
\* a default stop that lies in the queue.
NoStopSleptOver ==
    (poster = "idle" /\ setter = "idle" /\ ~caught) =>
        ~(queued > 0 /\ \E t \in Threads : pc[t] = "asleep" /\ open[t])

RECURSIVE Carried(_)
Carried(S) == IF S = {} THEN 0
              ELSE LET t == CHOOSE x \in S : TRUE IN carry[t] + Carried(S \ {t})

\* A key stops the job once, or its note is queued, or is a handler's, or is in the
\* hand of the thread that will apply it, or went with another's.
OneStopForOneKey ==
    poster \in {"idle", "posted", "take"} =>
        stops + queued + merged + handled + Carried(Threads) = keys

Invariants ==
    /\ TypeOK
    /\ NoStopSleptOver
    /\ OneStopForOneKey

\* Reachability, as a violated invariant: the poster took a note back.
NeverTaken == ~(poster = "take" /\ queued > 0)
\* And found it gone, because a thread had been first.
NeverBeaten == ~(poster = "take" /\ queued = 0)
\* The setter took one.
NeverRetaken == ~(setter = "retake" /\ poster = "idle" /\ WouldStop /\ queued > 0)
====

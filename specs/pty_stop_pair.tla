---- MODULE pty_stop_pair ----
(***************************************************************************)
(* Two stop notes and a continue (I-20 stop leg).                          *)
(*                                                                         *)
(* A terminal stops a job by two notes: tty:susp, for the suspend          *)
(* character, and tty:ttin, for a read from the background. One mask bit   *)
(* holds both, so a mask that opens may let both out at once. A stop that  *)
(* was decided at the post and is applied later may have been overtaken by *)
(* a continue, and then it must not be applied (susp_stop_armed). This     *)
(* module asks what that check has to know when there are two notes.       *)
(*                                                                         *)
(* THE RULE.                                                               *)
(*                                                                         *)
(* 1. Each stop note has its own mark. Its post sets it, a continue clears *)
(* all of them. One mark for both would let the post of the one note make  *)
(* an old one of the other name fresh again.                               *)
(*                                                                         *)
(* 2. Whoever lets stops out hands over all that were taken, and one stop  *)
(* is applied if any of them has its mark. To ask for one name alone may   *)
(* ask for the old one, and the fresh one is gone from the queue.          *)
(*                                                                         *)
(* 3. The stop carries the name of the first of them that has its mark, in *)
(* the order of the table of notes: the suspend before the read, as Linux  *)
(* takes SIGTSTP before SIGTTIN. The parent is told that name's signal.    *)
(*                                                                         *)
(* A thread takes the notes under the queue's lock and applies the stop    *)
(* under g_proc_table_lock: two steps, and a post or a continue may come   *)
(* between them.                                                           *)
(*                                                                         *)
(* ABSTRACTED: the poster asks once (pty_stop_post.tla has its race with a *)
(* mask that opens). A fatal note beside a stop (pty_stop_left.tla). The   *)
(* orphan rule. A row that ignores. A thread takes no step of its own      *)
(* while the job is stopped, but for a stop that it has taken already and  *)
(* a handler's last call.                                                  *)
(*                                                                         *)
(* THE BUGS                                                                *)
(*   BUGGY_ONE_MARK -- a post of either note marks both -> NoStaleStop.    *)
(*   BUGGY_FIRST -- of the notes taken, the first alone is asked for its   *)
(*     mark -> NoStopLost.                                                 *)
(*   BUGGY_LAST -- the last alone is asked -> SuspendFirst.                *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS
    Threads,
    Posts,              \* how many stop notes are posted
    Conts,              \* how many continues
    BUGGY_ONE_MARK,
    BUGGY_FIRST,
    BUGGY_LAST

ASSUME Posts \in Nat /\ Conts \in Nat
ASSUME {BUGGY_ONE_MARK, BUGGY_FIRST, BUGGY_LAST} \subseteq BOOLEAN

Names == {"susp", "ttin"}
Rows  == {"default", "caught"}

VARIABLES
    open,    \* [Threads -> BOOLEAN] -- the mask in force lets the class in
    pc,      \* [Threads -> PCs]
    hand,    \* [Threads -> SUBSET Names] -- taken for a stop, not applied yet
    runs,    \* [Threads -> Names \cup {"none"}] -- whose handler it runs
    row,     \* [Names -> Rows]
    queue,   \* SUBSET Names -- one of a name: a post of a queued one adds nothing
    marks,   \* SUBSET Names -- susp_stop_armed
    stopped, \* job_stop_req
    why,     \* the name that the stop carries
    from,    \* SUBSET Names -- what of the notes behind the stop was not overtaken
    since,   \* SUBSET Names -- posted since the last continue
    spent,   \* SUBSET Names -- of those, taken for their default
    held,    \* the job has been stopped since the last continue
    posts,   \* Nat -- notes posted so far
    conts    \* Nat -- continues so far

thread == <<open, pc, hand, runs>>
job    == <<stopped, why, from, held>>
vars   == <<thread, row, queue, marks, job, since, spent, posts, conts>>

\* tail: about to look, with the mask in force. apply: holds what it took.
PCs == {"out", "tail", "apply", "asleep"}

TypeOK ==
    /\ open    \in [Threads -> BOOLEAN]
    /\ pc      \in [Threads -> PCs]
    /\ hand    \in [Threads -> SUBSET Names]
    /\ runs    \in [Threads -> Names \cup {"none"}]
    /\ row     \in [Names -> Rows]
    /\ queue   \in SUBSET Names
    /\ marks   \in SUBSET Names
    /\ stopped \in BOOLEAN
    /\ why     \in Names \cup {"none"}
    /\ from    \in SUBSET Names
    /\ since   \in SUBSET Names
    /\ spent   \in SUBSET Names
    /\ held    \in BOOLEAN
    /\ posts   \in 0..Posts
    /\ conts   \in 0..Conts

Init ==
    /\ open    \in [Threads -> BOOLEAN]
    /\ pc      = [t \in Threads |-> "out"]
    /\ hand    = [t \in Threads |-> {}]
    /\ runs    = [t \in Threads |-> "none"]
    /\ row     \in [Names -> Rows]
    /\ queue   = {}
    /\ marks   = {}
    /\ stopped = FALSE
    /\ why     = "none"
    /\ from    = {}
    /\ since   = {}
    /\ spent   = {}
    /\ held    = FALSE
    /\ posts   = 0
    /\ conts   = 0

First(s) == IF "susp" \in s THEN {"susp"} ELSE s
Last(s)  == IF "ttin" \in s THEN {"ttin"} ELSE s
Name(s)  == CHOOSE n \in First(s) : TRUE

\* proc_job_stop_self: one stop for all that was taken.
Marked(s) == marks \cap (IF BUGGY_FIRST THEN First(s) ELSE IF BUGGY_LAST THEN Last(s) ELSE s)
Applies(s) ==
    IF Marked(s) # {} /\ ~stopped
       THEN /\ stopped' = TRUE
            /\ why'     = Name(Marked(s))
            /\ from'    = s \cap since
            /\ held'    = TRUE
       ELSE UNCHANGED job

(* ---- from outside ---- *)

\* job_stop_cb. The default of a note that some thread lets in is applied by the poster.
Post(n) ==
    /\ posts < Posts
    /\ posts' = posts + 1
    /\ since' = since \cup {n}
    /\ IF row[n] = "default" /\ \E t \in Threads : open[t]
          THEN /\ held' = TRUE
               /\ stopped' = TRUE
               /\ IF stopped THEN UNCHANGED <<why, from>> ELSE why' = n /\ from' = {n}
               /\ UNCHANGED <<queue, marks>>
          ELSE /\ queue' = queue \cup {n}
               /\ marks' = marks \cup (IF BUGGY_ONE_MARK THEN Names ELSE {n})
               /\ UNCHANGED job
    /\ UNCHANGED <<thread, row, spent, conts>>

\* proc_job_resume_one_locked. What is queued stays: it has lost its mark.
Cont ==
    /\ conts < Conts
    /\ conts'   = conts + 1
    /\ marks'   = {}
    /\ stopped' = FALSE
    /\ why'     = "none"
    /\ from'    = {}
    /\ since'   = {}
    /\ spent'   = {}
    /\ held'    = FALSE
    /\ UNCHANGED <<thread, row, queue, posts>>

(* ---- a thread ---- *)

SetMask(t) ==
    /\ pc[t] = "out" /\ ~stopped
    /\ \E b \in BOOLEAN : open' = [open EXCEPT ![t] = b]
    /\ pc' = [pc EXCEPT ![t] = "tail"]
    /\ UNCHANGED <<hand, runs, row, queue, marks, job, since, spent, posts, conts>>

\* A disposition set back to the default: notes_disposition_reread and
\* proc_job_stop_queued, which takes and applies in one hold of the table's lock.
ToDefault(t, n) ==
    /\ pc[t] = "out" /\ ~stopped
    /\ row[n] = "caught"
    /\ row' = [row EXCEPT ![n] = "default"]
    /\ LET s == {m \in queue : row'[m] = "default"} IN
          IF \E u \in Threads : open[u]
             THEN queue' = queue \ s /\ spent' = spent \cup (s \cap since) /\ Applies(s)
             ELSE UNCHANGED <<queue, spent, job>>
    /\ pc' = [pc EXCEPT ![t] = "tail"]
    /\ UNCHANGED <<open, hand, runs, marks, since, posts, conts>>

ToHandler(t, n) ==
    /\ pc[t] = "out" /\ ~stopped
    /\ row[n] = "default"
    /\ row' = [row EXCEPT ![n] = "caught"]
    /\ pc'  = [pc EXCEPT ![t] = "tail"]
    /\ UNCHANGED <<open, hand, runs, queue, marks, job, since, spent, posts, conts>>

\* The tail, and the start of a wait with a mask of its own: a default stop goes before a
\* handler, and all that the mask lets in are taken in one hold of the queue's lock.
Look(t) ==
    /\ pc[t] = "tail" /\ ~stopped
    /\ LET s == {n \in queue : open[t] /\ row[n] = "default"} IN
       IF s # {}
          THEN /\ hand'  = [hand EXCEPT ![t] = s]
               /\ queue' = queue \ s
               /\ spent' = spent \cup (s \cap since)
               /\ pc'    = [pc EXCEPT ![t] = "apply"]
               /\ UNCHANGED <<open, runs>>
          ELSE /\ UNCHANGED <<hand, spent>>
               /\ pc' = [pc EXCEPT ![t] = "out"]
               /\ IF open[t] /\ runs[t] = "none" /\ queue # {}
                     THEN \E n \in queue, b \in BOOLEAN :
                             /\ queue' = queue \ {n}
                             /\ runs'  = [runs EXCEPT ![t] = n]
                             /\ open'  = [open EXCEPT ![t] = b]
                     ELSE UNCHANGED <<open, runs, queue>>
    /\ UNCHANGED <<row, marks, job, since, posts, conts>>

Apply(t) ==
    /\ pc[t] = "apply"
    /\ Applies(hand[t])
    /\ hand' = [hand EXCEPT ![t] = {}]
    /\ pc'   = [pc EXCEPT ![t] = "tail"]
    /\ UNCHANGED <<open, runs, row, queue, marks, since, spent, posts, conts>>

\* SYS_NOTED: the mask from before the handler is back, and the tail looks with it.
\* NDFLT asks for what the note would have done with no handler.
Noted(t) ==
    /\ pc[t] = "out" /\ runs[t] # "none"
    /\ \/ UNCHANGED <<spent, job>>
       \/ spent' = spent \cup ({runs[t]} \cap since) /\ Applies({runs[t]})
    /\ \E b \in BOOLEAN : open' = [open EXCEPT ![t] = b]
    /\ runs' = [runs EXCEPT ![t] = "none"]
    /\ pc'   = [pc EXCEPT ![t] = "tail"]
    /\ UNCHANGED <<hand, row, queue, marks, since, posts, conts>>

Sleep(t) ==
    /\ pc[t] = "out" /\ ~stopped
    /\ pc' = [pc EXCEPT ![t] = "asleep"]
    /\ UNCHANGED <<open, hand, runs, row, queue, marks, job, since, spent, posts, conts>>

Wake(t) ==
    /\ pc[t] = "asleep" /\ ~stopped
    /\ pc' = [pc EXCEPT ![t] = "tail"]
    /\ UNCHANGED <<open, hand, runs, row, queue, marks, job, since, spent, posts, conts>>

Next ==
    \/ Cont
    \/ \E n \in Names : Post(n)
    \/ \E t \in Threads :
          \/ SetMask(t) \/ Look(t) \/ Apply(t) \/ Noted(t) \/ Sleep(t) \/ Wake(t)
          \/ \E n \in Names : ToDefault(t, n) \/ ToHandler(t, n)

Spec == Init /\ [][Next]_vars

(***************************************************************************)
(* What holds.                                                             *)
(***************************************************************************)

\* A stop carries the name of a note that no continue has overtaken.
NoStaleStop == stopped => why \in from

\* A note that was not overtaken and was taken for its default has stopped the job, or
\* its taker is about to.
NoStopLost ==
    \A n \in spent : held \/ \E t \in Threads : pc[t] = "apply" /\ n \in hand[t]

SuspendFirst == (stopped /\ "susp" \in from) => why = "susp"

NoStopSleptOver ==
    \A t \in Threads, n \in queue : (pc[t] = "asleep" /\ open[t]) => row[n] # "default"

Invariants ==
    /\ TypeOK
    /\ NoStaleStop
    /\ NoStopLost
    /\ SuspendFirst
    /\ NoStopSleptOver

\* Reachability, as a violated invariant: both taken at once, neither overtaken.
NeverBoth == ~\E t \in Threads : pc[t] = "apply" /\ hand[t] = Names /\ marks = Names
\* Both taken at once, and a continue has overtaken one of them.
NeverHalf == ~\E t \in Threads : pc[t] = "apply" /\ hand[t] = Names /\ Cardinality(marks) = 1
====

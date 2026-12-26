------------------------------ MODULE pty_read ------------------------------
(***************************************************************************)
(* A read from the background (PTY-DESIGN 4.2; operator votes 10 to 12,    *)
(* 2026-12-25). Whose line is it when a job that reads the terminal is     *)
(* stopped, continued, or put in the background?                           *)
(*                                                                         *)
(* A terminal server with one queue of lines, a shell, and a job with one  *)
(* reading thread. The user types lines, stops the job (^Z), and has the   *)
(* shell continue it in front (fg) or behind (bg). The kernel asks whether *)
(* the job is in front, reads without waiting, and with nothing to read    *)
(* waits for readiness, which takes nothing; then it asks again.           *)
(*                                                                         *)
(* WHAT THIS PINS                                                          *)
(*                                                                         *)
(*   NoTheft      a line typed to the shell goes to the shell, unless the  *)
(*                job's read had been let through and not yet answered when *)
(*                it was typed. That window is Linux's too; it closes with *)
(*                the server's next answer, and no wait stands in it.      *)
(*   BehindStops  a job that reads from the background stops, at once and  *)
(*                not at the next line (liveness).                         *)
(*   JobReads     a line typed to a job in front that goes on reading is   *)
(*                read (liveness): the rule loses no wake.                 *)
(*   FrontRuns    a read from the background never stops a job that is in  *)
(*                front with no continue on its way.                       *)
(*                                                                         *)
(* THE BUGS                                                                *)
(*                                                                         *)
(*   BUGGY_WAITS_AT_SERVER  the read waits at the server, as it did before *)
(*                          4.2: a stopped job's read takes the shell's    *)
(*                          line (NoTheft).                                *)
(*   BUGGY_ASKS_ONCE        no question after the wait: a job continued by *)
(*                          bg takes the shell's line (NoTheft).           *)
(*   BUGGY_NO_WAKE_ON_CONT  the wait does not end when the job is          *)
(*                          continued: bg leaves it waiting as if in front *)
(*                          (BehindStops).                                 *)
(*   BUGGY_SENDS_LATE       a read that was let through and waits for room *)
(*                          is sent after a stop it met there: a job       *)
(*                          continued by bg takes the shell's line         *)
(*                          (NoTheft).                                     *)
(*   BUGGY_OLD_VERDICT      the stop acts on the answer the reader had     *)
(*                          before it took the lock: fg has moved the      *)
(*                          terminal and continued a job that was not      *)
(*                          stopped yet, and now it is (FrontRuns).        *)
(*   BUGGY_LIFTS_FIRST      a resume lifts the stop before it leaves its   *)
(*                          mark: a read that waits for room looks in      *)
(*                          between, sees neither, and is sent (NoTheft).  *)
(*                                                                         *)
(* ASSUMPTIONS                                                             *)
(*                                                                         *)
(*   The job's group is one Proc that leaves tty:ttin at its default. The  *)
(*   shell's own read is one step: it reads only in front, and is never    *)
(*   stopped. A stop is asked for in one step and takes the thread where   *)
(*   it next waits. A read that was let through may wait for room ("send") *)
(*   and looks at the stop, and at the mark of one that is over, before it *)
(*   goes ("push"); its answer is applied while the thread is parked, as   *)
(*   client_wait has it. fg moves the terminal and then continues, in two  *)
(*   steps. A resume is two stores, the mark and the lift, and the look    *)
(*   before a request goes is two loads, the stop and then the mark.       *)
(*   "stopping" is the hold of the table lock in which the reader          *)
(*   stops its group: a continue waits for it, moving the terminal does    *)
(*   not.                                                                  *)
(*   The wake of the wait itself is poll.tla's.                            *)
(***************************************************************************)
EXTENDS Naturals, Sequences

CONSTANTS
    LINES,                   \* how many lines the user types
    STOPS,                   \* how often the user presses ^Z
    BUGGY_WAITS_AT_SERVER,
    BUGGY_ASKS_ONCE,
    BUGGY_NO_WAKE_ON_CONT,
    BUGGY_SENDS_LATE,
    BUGGY_OLD_VERDICT,
    BUGGY_LIFTS_FIRST

VARIABLES
    front,    \* "shell" or "job": the foreground group
    stopped,  \* the job's stop request (job_stop_req)
    pc,       \* the job's thread: "ask", "behind", "stopping", "send", "mark", "push", "sent", "held",
              \* "wait"
    again,    \* the job was continued since the thread last asked (job_continued)
    owed,     \* fg has moved the terminal and has not continued yet
    lifting,  \* a resume has made the first of its two stores
    wrong,    \* a read from the background stopped a job in front for good
    ring,     \* lines not yet read: [to, let]
    typed,    \* lines typed so far
    keys,     \* ^Z pressed so far
    theft     \* a line went to the wrong reader outside the window

vars == <<front, stopped, pc, again, owed, lifting, wrong, ring, typed, keys, theft>>

Line == [to : {"shell", "job"}, let : BOOLEAN]

TypeOk ==
    /\ front \in {"shell", "job"}
    /\ stopped \in BOOLEAN
    /\ pc \in {"ask", "behind", "stopping", "send", "mark", "push", "sent", "held", "wait"}
    /\ again \in BOOLEAN
    /\ owed \in BOOLEAN
    /\ lifting \in BOOLEAN
    /\ wrong \in BOOLEAN
    /\ ring \in Seq(Line)
    /\ typed \in 0..LINES
    /\ keys \in 0..STOPS
    /\ theft \in BOOLEAN

Init ==
    /\ front = "job"
    /\ stopped = FALSE
    /\ pc = "ask"
    /\ again = FALSE
    /\ owed = FALSE
    /\ lifting = FALSE
    /\ wrong = FALSE
    /\ ring = <<>>
    /\ typed = 0
    /\ keys = 0
    /\ theft = FALSE

(***************************************************************************)
(* The user and the shell.                                                 *)
(***************************************************************************)

\* A line is for the job while the job runs in front, or is about to because fg has
\* given it the terminal. Behind ^Z it is for the shell, also before the shell has
\* taken the terminal back.
Type ==
    /\ typed < LINES
    /\ typed' = typed + 1
    /\ ring' = Append(ring, [to  |-> IF front = "job" /\ (~stopped \/ owed) THEN "job" ELSE "shell",
                             let |-> pc \in {"mark", "push", "sent"}])
    /\ UNCHANGED <<front, stopped, pc, again, owed, wrong, keys, theft>>

\* Whoever stops, continues or decides holds the table lock, so none of them comes
\* between a resume's two stores.
StopKey ==
    /\ keys < STOPS
    /\ ~lifting
    /\ front = "job"
    /\ ~stopped
    /\ keys' = keys + 1
    /\ stopped' = TRUE
    /\ UNCHANGED <<front, pc, again, owed, wrong, ring, typed, theft>>

\* The shell hears of the stop and takes the terminal.
TakeBack ==
    /\ stopped
    /\ front = "job"
    /\ ~owed
    /\ front' = "shell"
    /\ UNCHANGED <<stopped, pc, again, owed, wrong, ring, typed, keys, theft>>

\* A continue: the mark of it for the job's thread, then the stop is lifted. One of a job
\* that is not stopped does nothing.
Marks == again' = (again \/ ~BUGGY_NO_WAKE_ON_CONT) /\ UNCHANGED stopped
Lifts == stopped' = FALSE /\ UNCHANGED again
Begin ==
    /\ pc # "stopping"
    /\ ~lifting
    /\ stopped
    /\ lifting' = TRUE
    /\ IF BUGGY_LIFTS_FIRST THEN Lifts ELSE Marks
End ==
    /\ lifting
    /\ lifting' = FALSE
    /\ IF BUGGY_LIFTS_FIRST THEN Marks ELSE Lifts
    /\ owed' = FALSE
    /\ UNCHANGED <<front, pc, wrong, ring, typed, keys, theft>>

\* fg, of a stopped job or of one that runs: the terminal, then the continue. What the
\* shell has not read when it hands the terminal over was typed ahead, and is for the
\* job it puts in front.
Fg ==
    /\ front = "shell"
    /\ ~lifting
    /\ front' = "job"
    /\ owed' = TRUE
    /\ ring' = [i \in 1..Len(ring) |-> [ring[i] EXCEPT !.to = "job"]]
    /\ UNCHANGED <<stopped, pc, again, wrong, typed, keys, theft>>
FgContinues ==
    /\ owed
    /\ \/ Begin /\ UNCHANGED owed
       \/ /\ ~stopped /\ ~lifting /\ pc # "stopping"
          /\ owed' = FALSE
          /\ UNCHANGED <<stopped, again, lifting>>
    /\ UNCHANGED <<front, pc, wrong, ring, typed, keys, theft>>
Bg ==
    /\ front = "shell"
    /\ Begin
    /\ UNCHANGED <<front, pc, owed, wrong, ring, typed, keys, theft>>

ShellReads ==
    /\ front = "shell"
    /\ ring # <<>>
    /\ ring' = Tail(ring)
    /\ UNCHANGED <<front, stopped, pc, again, owed, wrong, typed, keys, theft>>

(***************************************************************************)
(* The job's read (dev9p_read on the slave of its controlling terminal).   *)
(***************************************************************************)

\* A stopped thread parks where it asks and where it waits.
Ask ==
    /\ pc = "ask"
    /\ ~stopped
    /\ again' = FALSE
    /\ pc' = IF front = "job" THEN "send" ELSE "behind"
    /\ UNCHANGED <<front, stopped, owed, wrong, ring, typed, keys, theft>>

\* Under the table lock it asks once more, and then stops its group (tty:ttin, the
\* default).
Decide ==
    /\ pc = "behind"
    /\ ~lifting
    /\ pc' = IF front = "shell" \/ BUGGY_OLD_VERDICT THEN "stopping" ELSE "ask"
    /\ UNCHANGED <<front, stopped, again, owed, wrong, ring, typed, keys, theft>>
StopSelf ==
    /\ pc = "stopping"
    /\ pc' = "ask"
    /\ stopped' = TRUE
    /\ wrong' = (wrong \/ (front = "job" /\ ~owed))
    /\ UNCHANGED <<front, again, owed, ring, typed, keys, theft>>

\* Room. Is a stop on? Then: has one ended? In this order, since a resume marks before it
\* lifts.
Send ==
    /\ pc = "send"
    /\ pc' = IF BUGGY_SENDS_LATE THEN "push" ELSE IF stopped THEN "ask" ELSE "mark"
    /\ UNCHANGED <<front, stopped, again, owed, wrong, ring, typed, keys, theft>>
Mark ==
    /\ pc = "mark"
    /\ pc' = IF again THEN "ask" ELSE "push"
    /\ UNCHANGED <<front, stopped, again, owed, wrong, ring, typed, keys, theft>>
Push ==
    /\ pc = "push"
    /\ pc' = "sent"
    /\ UNCHANGED <<front, stopped, again, owed, wrong, ring, typed, keys, theft>>

Take ==
    /\ ring' = Tail(ring)
    /\ theft' = (theft \/ (Head(ring).to = "shell" /\ ~Head(ring).let))
    /\ pc' = "ask"

\* The server's answer to the read, whether or not the thread is parked.
Answer ==
    /\ pc = "sent"
    /\ IF ring # <<>>
       THEN Take
       ELSE /\ pc' = IF BUGGY_WAITS_AT_SERVER THEN "held" ELSE "wait"
            /\ UNCHANGED <<ring, theft>>
    /\ UNCHANGED <<front, stopped, again, owed, wrong, typed, keys>>

\* Only with the bug: a read that waits at the server is given the next line.
HeldAnswer ==
    /\ pc = "held"
    /\ ring # <<>>
    /\ Take
    /\ UNCHANGED <<front, stopped, again, owed, wrong, typed, keys>>

\* Readiness, or the continue, ends the wait. It took nothing.
WaitEnds ==
    /\ pc = "wait"
    /\ ~stopped
    /\ ring # <<>> \/ again
    /\ pc' = IF BUGGY_ASKS_ONCE THEN "send" ELSE "ask"
    /\ again' = FALSE
    /\ UNCHANGED <<front, stopped, owed, wrong, ring, typed, keys, theft>>

Job  == Ask \/ Decide \/ StopSelf \/ Send \/ Mark \/ Push \/ WaitEnds
Next == \/ (Type \/ StopKey \/ TakeBack \/ Fg \/ ShellReads \/ Job \/ Answer \/ HeldAnswer) /\ UNCHANGED lifting
        \/ FgContinues \/ Bg \/ End

\* A fairness condition is asked of an action by itself, so it has to say what `lifting` does.
Fair(A)   == WF_vars(A /\ UNCHANGED lifting)
Spec      == Init /\ [][Next]_vars
Spec_Live == Spec /\ Fair(Job) /\ Fair(Answer) /\ Fair(HeldAnswer) /\ WF_vars(FgContinues) /\ WF_vars(End)

NoTheft   == ~theft
FrontRuns == ~wrong

\* Behind, running and with nothing let through: it stops, or is brought to the front.
Behind      == front = "shell" /\ ~stopped
BehindStops == Behind ~> (stopped \/ front = "job")
JobReads    == (front = "job" /\ ~stopped /\ ring # <<>>) ~> (ring = <<>> \/ stopped \/ front = "shell")

\* Red on purpose: the window is real (pty_read_window.cfg).
Window      == ~(pc = "sent" /\ ring # <<>> /\ Head(ring).to = "shell")
=============================================================================

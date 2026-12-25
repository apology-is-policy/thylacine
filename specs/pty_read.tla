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
(*                                                                         *)
(* ASSUMPTIONS                                                             *)
(*                                                                         *)
(*   The job's group is one Proc that leaves tty:ttin at its default. The  *)
(*   shell's own read is one step: it reads only in front, and is never    *)
(*   stopped. A stop is asked for in one step and takes the thread where   *)
(*   it next waits, so a read that was let through is still sent; its      *)
(*   answer is applied while the thread is parked, as client_wait has it.  *)
(*   The wake of the wait itself is poll.tla's.                            *)
(***************************************************************************)
EXTENDS Naturals, Sequences

CONSTANTS
    LINES,                   \* how many lines the user types
    STOPS,                   \* how often the user presses ^Z
    BUGGY_WAITS_AT_SERVER,
    BUGGY_ASKS_ONCE,
    BUGGY_NO_WAKE_ON_CONT

VARIABLES
    front,    \* "shell" or "job": the foreground group
    stopped,  \* the job's stop request (job_stop_req)
    pc,       \* the job's thread: "ask", "send", "sent", "held", "wait"
    again,    \* the wait has to end: the job was continued
    ring,     \* lines not yet read: [to, let]
    typed,    \* lines typed so far
    keys,     \* ^Z pressed so far
    theft     \* a line went to the wrong reader outside the window

vars == <<front, stopped, pc, again, ring, typed, keys, theft>>

Line == [to : {"shell", "job"}, let : BOOLEAN]

TypeOk ==
    /\ front \in {"shell", "job"}
    /\ stopped \in BOOLEAN
    /\ pc \in {"ask", "send", "sent", "held", "wait"}
    /\ again \in BOOLEAN
    /\ ring \in Seq(Line)
    /\ typed \in 0..LINES
    /\ keys \in 0..STOPS
    /\ theft \in BOOLEAN

Init ==
    /\ front = "job"
    /\ stopped = FALSE
    /\ pc = "ask"
    /\ again = FALSE
    /\ ring = <<>>
    /\ typed = 0
    /\ keys = 0
    /\ theft = FALSE

(***************************************************************************)
(* The user and the shell.                                                 *)
(***************************************************************************)

\* A line is for the job while the job runs in front. Behind ^Z it is for the
\* shell, also before the shell has taken the terminal back.
Type ==
    /\ typed < LINES
    /\ typed' = typed + 1
    /\ ring' = Append(ring, [to  |-> IF front = "job" /\ ~stopped THEN "job" ELSE "shell",
                             let |-> pc \in {"send", "sent"}])
    /\ UNCHANGED <<front, stopped, pc, again, keys, theft>>

StopKey ==
    /\ keys < STOPS
    /\ front = "job"
    /\ ~stopped
    /\ keys' = keys + 1
    /\ stopped' = TRUE
    /\ UNCHANGED <<front, pc, again, ring, typed, theft>>

\* The shell hears of the stop and takes the terminal.
TakeBack ==
    /\ stopped
    /\ front = "job"
    /\ front' = "shell"
    /\ UNCHANGED <<stopped, pc, again, ring, typed, keys, theft>>

Continue(where) ==
    /\ stopped
    /\ front = "shell"
    /\ front' = where
    /\ stopped' = FALSE
    /\ again' = ~BUGGY_NO_WAKE_ON_CONT
    /\ UNCHANGED <<pc, typed, keys, theft>>

\* What the shell has not read when it hands the terminal over was typed ahead,
\* and is for the job it puts in front.
Fg == Continue("job") /\ ring' = [i \in 1..Len(ring) |-> [ring[i] EXCEPT !.to = "job"]]
Bg == Continue("shell") /\ UNCHANGED ring

ShellReads ==
    /\ front = "shell"
    /\ ring # <<>>
    /\ ring' = Tail(ring)
    /\ UNCHANGED <<front, stopped, pc, again, typed, keys, theft>>

(***************************************************************************)
(* The job's read (dev9p_read on the slave of its controlling terminal).   *)
(***************************************************************************)

\* A stopped thread parks where it asks and where it waits.
Ask ==
    /\ pc = "ask"
    /\ ~stopped
    /\ again' = FALSE
    /\ IF front = "job"
       THEN pc' = "send" /\ UNCHANGED stopped
       ELSE stopped' = TRUE /\ UNCHANGED pc          \* tty:ttin, the default
    /\ UNCHANGED <<front, ring, typed, keys, theft>>

Send ==
    /\ pc = "send"
    /\ pc' = "sent"
    /\ UNCHANGED <<front, stopped, again, ring, typed, keys, theft>>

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
    /\ UNCHANGED <<front, stopped, again, typed, keys>>

\* Only with the bug: a read that waits at the server is given the next line.
HeldAnswer ==
    /\ pc = "held"
    /\ ring # <<>>
    /\ Take
    /\ UNCHANGED <<front, stopped, again, typed, keys>>

\* Readiness, or the continue, ends the wait. It took nothing.
WaitEnds ==
    /\ pc = "wait"
    /\ ~stopped
    /\ ring # <<>> \/ again
    /\ pc' = IF BUGGY_ASKS_ONCE THEN "send" ELSE "ask"
    /\ again' = FALSE
    /\ UNCHANGED <<front, stopped, ring, typed, keys, theft>>

Job  == Ask \/ Send \/ WaitEnds
Next == Type \/ StopKey \/ TakeBack \/ Fg \/ Bg \/ ShellReads \/ Job \/ Answer \/ HeldAnswer

Spec      == Init /\ [][Next]_vars
Spec_Live == Spec /\ WF_vars(Job) /\ WF_vars(Answer) /\ WF_vars(HeldAnswer)

NoTheft == ~theft

\* Behind, running and with nothing let through: it stops, or is brought to the front.
Behind      == front = "shell" /\ ~stopped
BehindStops == Behind ~> (stopped \/ front = "job")
JobReads    == (front = "job" /\ ~stopped /\ ring # <<>>) ~> (ring = <<>> \/ stopped \/ front = "shell")

\* Red on purpose: the window is real (pty_read_window.cfg).
Window      == ~(pc = "sent" /\ ring # <<>> /\ Head(ring).to = "shell")
=============================================================================

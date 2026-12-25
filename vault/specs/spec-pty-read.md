---
id: spec-pty-read
type: spec
title: "pty_read.tla"
models: [sub-kernel-pts, sub-kernel-ninep-dev9p, sub-ptyfs]
pins: [inv-i20]
cfgs:
  - "pty_read.cfg -- clean: three lines, three ^Z; TypeOk + NoTheft + FrontRuns (changed 2026-12-25 after the audit, not run since)"
  - "pty_read_liveness.cfg -- BehindStops + JobReads (not run since the same change)"
  - "pty_read_window.cfg -- red on purpose: a read let through before the ^Z may take the line typed right behind it (Window fails)"
  - "pty_read_buggy_waits_at_server.cfg -- the read waits at the server, as before PTY-DESIGN 4.2 (NoTheft counterexample)"
  - "pty_read_buggy_asks_once.cfg -- no question after the wait (NoTheft counterexample)"
  - "pty_read_buggy_no_wake_on_cont.cfg -- the wait outlives a continue (BehindStops counterexample)"
  - "pty_read_buggy_sends_late.cfg -- a read that waited for room goes out after a stop it met there (NoTheft counterexample)"
  - "pty_read_buggy_old_verdict.cfg -- the stop acts on the answer from before the lock (FrontRuns counterexample)"
  - "pty_read_buggy_lifts_first.cfg -- a resume lifts the stop before it leaves its mark (NoTheft counterexample)"
gate: "any change to who may read a terminal, to where such a read waits, or to what ends that wait -- specs/check-pty-read.sh"
created: 2026-12-25
updated: 2026-12-25
---
## Abstraction

A terminal server with one queue of lines, a shell, and a job with one reading thread
([[dec-2026-12-25-background-read]]). The user types, presses `^Z`, and has the shell continue the job in front or
behind. The reader asks whether it is in front, reads without waiting, waits for readiness, and asks again.

## What it pins

- **NoTheft** -- a line typed to the shell goes to the shell, unless a read of the job had been let through and not yet
  answered when the line was typed.
- **BehindStops** -- a job that reads from the background stops, and not only at the next line.
- **JobReads** -- a line typed to a job that goes on reading in front is read.
- **FrontRuns** -- a read from the background never stops a job that is in front with no continue on its way.

What is queued when `fg` hands the terminal over belongs to the job, and so does what is typed before its continue. The
model called each the shell's once, and was red on a theft that is none.

## What it cannot see

A group of more than one Proc, an ignored or masked note, an orphaned group, a second reader, and the wake of the
wait itself ([[spec-poll]]). The kernel tests `tty_read.*` have the first three.

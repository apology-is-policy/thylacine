---
id: dec-2026-12-26-a-handler-can-say-do-not-wait
type: dec
title: "A note handler can answer that the interrupted code's next system call shall not wait"
date: 2026-12-26
status: standing
decided-by: user-vote
affects: [sub-kernel-notes, sub-kernel-syscall-abi, sub-pouch-signal]
created: 2026-12-26
---
## Fork

A thread that is to be cancelled looks whether it is, and then waits. The note that tells it can come between the two: the
handler takes it, the thread goes on into its wait, and nothing is left to end that wait. On Linux musl's handler sees where the thread
was interrupted and moves it past the call. A handler here gets no such view, and SYS_NOTED knew two answers: go on, or do what the note does by default.

## Options

1. **(A)** A third answer, NINTR: go on, and the next system call does not wait.
2. **(B)** Give a handler the interrupted program counter and let SYS_NOTED take another.
3. **(C)** Leave it: a cancelled thread is woken only if it already waits, and a rare one hangs.

## The call

The operator, 2026-12-26: (A), as recommended (vote 233).

## Rationale

(B) opens a way for a handler to send its thread anywhere, for one use. (C) is a hang that shows once in a great many runs. (A) is what
FreeBSD (`thr_wake(2)` on the caller's own thread) and NetBSD (`_lwp_wakeup`) have for the same gap. It gives a program no power
over anything but its own next call.

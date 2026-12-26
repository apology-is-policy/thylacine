---
id: dec-2026-12-25-pollable-waits
type: dec
title: "A driver polls its interrupts and the seat beside its connections"
date: 2026-12-25
status: standing
decided-by: user-vote
affects: [sub-kernel-irqfwd, sub-kernel-pci-irq, sub-kernel-poll, sub-kernel-devdev, sub-lictor]
created: 2026-12-25
---
## Fork

The seat service wakes 100 to 250 times a second on an idle machine. It has to: `poll` knows
nothing of an interrupt handle, and nothing tells a program that the seat has changed hands.

## Options

1. `poll` answers for interrupt handles and for the seat.
2. One thread for each blocking wait, as Plan 9 has it. Interrupts need nothing new for that; the
   seat would still need a new call that blocks.
3. Asking less often. The wakeups never end.

## The call

The operator, 2026-12-25: 1, as recommended.

Decided within it:

- The seat is a file, `/dev/seat`, which only the seat service can open. It follows the two files
  of the console's renderer, and it needs no new call and no new kind of handle.
- An interrupt handle takes one poll at a time. The wake runs in the interrupt handler, where a
  walk over any number of waiters cannot be allowed.
- Polling asks for `RIGHT_SIGNAL`, as waiting does.
- Readiness that comes from the clock is the poll's to wait for: an object names the time, and
  nothing in the kernel runs a timer for it.

## Prior art

Linux VFIO (an eventfd for each vector, the line masked until the user unmasks it) and UIO
(`select` on `/dev/uioX`); Fuchsia (an interrupt bound to a port, one method at a time, a new
packet only after an acknowledgement); seL4 (a notification bound to a thread that also waits for
messages). For the seat: logind's PauseDevice and ResumeDevice arrive on a descriptor the
compositor polls.

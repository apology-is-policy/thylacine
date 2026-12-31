---
id: spec-sched-call
type: spec
title: "sched_call.tla"
models: [sub-kernel-sched-smp]
pins: [inv-i8, inv-i9]
cfgs:
  - "sched_call.cfg -- clean: OnItsWay + NoLostWake"
  - "sched_call_buggy_keeps.cfg -- the marking does not clear the note of a call (OnItsWay)"
  - "sched_call_buggy_clears_late.cfg -- the note is cleared behind the looks at the queues (NoLostWake)"
  - "sched_call_buggy_notes_late.cfg -- the note is made behind the interrupt: the CPU has come and sleeps again by then (OnItsWay)"
gate: "any change to who writes CpuSched.called or idle_in_wfi, to where sched_idle_park or sched() marks the CPU, or to the order of note and interrupt in ready_on and sched_notify_idle_peer"
created: 2026-12-31
updated: 2026-12-31
---
## Abstraction

A CPU marks itself idle before it looks for work and sleeps. Whoever has work for it notes
the call with that CPU and sends it an interrupt. The next one that has work passes it over:
an interrupt is on its way there, and a CPU that comes looks at every queue
(docs/TICKLESS-IDLE.md 9.12). This module asks when that is true.

One CPU goes to sleep. Peers place threads on it, or queue others on themselves and look for
an idle CPU to call, and take both away again. The interrupts of the sleeper are masked from
its marking to the end of its sleep, so one that arrives stays pending and ends the sleep.
While it runs, one is taken at any time and leaves no trace. The re-poll is left out: it would
find the CPU again in 4 to 128 ms, and hide the defect.

## What it pins

- **`OnItsWay`** -- a CPU that sleeps and was called has an interrupt pending, or somebody has
  noted the call and is about to send it. Otherwise everybody would pass over a CPU that
  nothing wakes.
- **`NoLostWake`** -- the same for one that sleeps while a thread waits on it, or on a peer that
  has looked for an idle CPU. That is [[inv-i9]].

What is needed: the marking clears the note, that comes before the looks, and the note comes
before the interrupt. Each buggy cfg leaves one out.

The two stores of the marking are two steps here, and their order does not matter to the
properties, for the looks come behind both. In the kernel the note goes first, so that a peer
which sees the mark reads no call from before it and passes nobody over for that.

## Impl correspondence

`Mark1` and `Mark2` are `mark_idle`, `LookOwn` to `Wake` are `sched_idle_park`. `Place` is `ready_on` on
another CPU: the insert and `note_call` in one hold ([[lock-runq]]), the interrupt behind it.
`Queue`, `Call` and `Send` are `ready_on` on its own CPU, or a tick, and
`sched_notify_idle_peer`. `Take` is `steal_from`.

"About to send" lasts as long as the host stops that CPU there; the kernel's own switches
cannot come between, for IRQs are masked from the note to the interrupt, also where the caller
has them on. The model could not tell: it asks for no progress of the caller.

A look that misses is left out: another CPU holds that queue's lock, or a late CPU passes over one
that was called just now. The next tick of the CPU that has the queue mends that.

## Gate

All four cfgs. A change that lets another CPU clear the note, or read it as more than an age
where the mark is not set, needs its action here first.

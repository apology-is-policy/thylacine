---
id: spec-sched-mark
type: spec
title: "sched_mark.tla"
models: [sub-kernel-sched-smp]
pins: [inv-i8, inv-i9]
cfgs:
  - "sched_mark.cfg -- clean: Findable + NoLostWake"
  - "sched_mark_buggy_clears_late.cfg -- the mark goes behind the queue's lock: the sleeper has marked itself again by then"
  - "sched_mark_buggy_silent.cfg -- whoever takes the mark sends no interrupt, and leaves that to the one that placed the thread"
  - "sched_mark_buggy_marks_once.cfg -- the sleeper marks itself without the lock alone, and that falls into the taker's hold"
gate: "any change to who writes idle_in_wfi, to where sched_idle_park sets it, to the order of unlink, interrupt and clear in steal_from, or to ready_on's interrupt"
created: 2026-12-31
updated: 2026-12-31
---
## Abstraction

A CPU marks itself idle before it sleeps, and work is placed only on, and word sent
only to, CPUs that are marked. Until 2026-12-31 the CPU alone wrote its mark. Now a peer
that empties its queue takes the mark away, because that CPU was told and has not come
(docs/TICKLESS-IDLE.md 9.12). This module asks what the peer has to do so that the CPU is
found again.

One CPU goes to sleep, and peers place threads on it and take them away. The interrupts
of the sleeper are masked from its first look to the end of its sleep, so one that arrives
stays pending and ends the sleep. The re-poll is left out: it would find the CPU again in 4
to 128 ms, and hide the defect.

## What it pins

- **`Findable`** -- a CPU that sleeps without the mark has an interrupt pending. It wakes,
  and marks itself again before it sleeps.
- **`NoLostWake`** -- one that sleeps over a queued thread has an interrupt pending, or the
  peer that placed the thread still owes it one. That is [[inv-i9]].

Three things are needed, and each buggy cfg leaves one out. The taker clears the mark
under the queue's lock, the sleeper writes its own for the last time under that lock, and
the taker has sent an interrupt first. The lock alone is not enough: whoever placed the
thread sends its interrupt behind the lock, and its host may stop it before that.

## Impl correspondence

`Enter`, `Look`, `Mark` and `Wake` are `sched_idle_park`; `Place` and `Tell` are `ready_on`, the
interrupt behind the unlock; `Take` and `Clear` are `steal_from`, one hold of the peer's
lock ([[lock-runq]]), for `try_steal` and for the busy tick's `take_over`. In the kernel's test
phase nobody is told of placed work, and the mark stays.

## Gate

All four cfgs. A change that lets a third CPU write the mark, or writes it anywhere
without the lock, needs its action here first.

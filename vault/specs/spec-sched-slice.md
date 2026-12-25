---
id: spec-sched-slice
type: spec
title: "sched_slice.tla"
models: [sub-kernel-sched]
pins: [inv-i8]
cfgs:
  - "sched_slice.cfg -- clean (51,840 distinct): a waiter that sleeps and wakes, and three threads that do so, exit and are born at will; TypeOk + WaiterRuns"
  - "sched_slice_buggy_switch_refills.cfg -- each switch-in refills the slice, as until 2026-12-25 (WaiterRuns counterexample)"
  - "sched_slice_buggy_sleep_refills.cfg -- a used slice is refilled at a sleep and keeps its key (WaiterRuns counterexample)"
  - "sched_slice_buggy_new_goes_first.cfg -- a new thread's key is 0, as until 2026-12-25 (WaiterRuns counterexample)"
gate: "any change to what sets a thread's key or refills its slice -- specs/check-sched-slice.sh"
created: 2026-12-25
updated: 2026-12-25
---
## Abstraction

One CPU and one band. `order` lists the threads by the time of their last grant, which is all a key is for, and `left` is
what remains of a slice in units of running. The CPU goes on (weak fairness of `Cpu`); nothing else is assumed, a fair
choice among the runnable threads least of all.

## What it pins

- **WaiterRuns** -- a thread that waits gets the CPU, whatever the others do, and also when it woke behind one that is
  running on a later grant. This is the fairness that [[spec-scheduler]]
  assumes of its Resume, and why that model stayed green over S29-482.

## What it cannot see

Other bands (a higher one may starve a lower one, ARCH 8.3), other CPUs (a key is a time, so it sorts alike on all of
them), how long the wait is ([[inv-i17]]), and the clock: that every run costs something is taken from `charge`.

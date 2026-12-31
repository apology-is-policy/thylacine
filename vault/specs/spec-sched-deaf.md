---
id: spec-sched-deaf
type: spec
title: "sched_deaf.tla"
models: [sub-kernel-sched-smp]
pins: [inv-i8]
cfgs:
  - "sched_deaf.cfg -- clean: two of three peers never come, one of them runs a thread; Fetched + SoonTold + NotWokenAtOnce"
  - "sched_deaf_buggy_same_first.cfg -- each search begins at the same peer: the deaf one there is told for ever"
  - "sched_deaf_buggy_own_only.cfg -- the tick looks at its own CPU's queue alone: a thread placed on a deaf peer waits for it"
gate: "any change to whom the busy-side kick tells, or to what the tick looks at"
created: 2026-12-31
updated: 2026-12-31
---
## Abstraction

The word that there is work, among CPUs of which some do not come. A virtual
CPU that its host does not run takes no interrupt, stays marked idle if it
was, and has no tick. [[spec-sched-rebalance]] assumes that a CPU that was
told comes (weak fairness on `Dispatch`); this module takes that away for the
peers in `Deaf`.

One CPU runs a thread that never stops. One more thread waits, in its queue or
in a peer's. Each tick may tell one peer that is marked idle. The re-poll is left
out, as in the siblings: what holds here holds however long an idle CPU sleeps.

## What it pins

- **`Fetched`** -- the thread runs in the end, wherever it was queued, while
  one peer still hears. That is [[inv-i8]] without the help of the CPU that
  has the queue.
- **`SoonTold`** -- a peer that hears is told by the N-th tick: one tick to see
  that a peer's queue keeps its work, and at most N - 1 to go round the peers.
- **`NotWokenAtOnce`** -- a thread placed on a peer that hears wakes no other
  at the first tick. Without the second look every placement near a tick would
  cost a third CPU its sleep.

The two buggy cfgs are the kernel as it was until 2026-12-31: the search began at
the CPU's neighbour each time, and a tick asked about its own queue alone.

## Impl correspondence

`Tick` is `sched_tick`'s tail with `peer_is_late` and
`cpu_has_surplus_for_kick`; `told` is `CpuSched.told`, where
`sched_notify_idle_peer` begins; `late` is `CpuSched.late`. `Come` is the told
CPU's `sched()` with its `try_steal`, which asks every queue. `Held` are the deaf
CPUs whose current is a thread: they are not marked idle, so nobody tells them.

A thread that a deaf CPU runs, as its current, is in no queue and is not
modelled: no other CPU can take it.

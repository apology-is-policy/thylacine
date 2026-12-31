---
id: spec-sched-deaf
type: spec
title: "sched_deaf.tla"
models: [sub-kernel-sched-smp]
pins: [inv-i8]
cfgs:
  - "sched_deaf.cfg -- clean: two of three peers never come, both marked idle; Fetched + SoonTold + LastResort + LeftAlone + NotWokenAtOnce"
  - "sched_deaf_held.cfg -- clean: one of the two runs a thread, so its queue is told of and not taken from"
  - "sched_deaf_all.cfg -- clean: no peer comes, the busy CPU takes the thread itself"
  - "sched_deaf_buggy_same_first.cfg -- each search begins at the same peer: the deaf one there is told for ever (SoonTold)"
  - "sched_deaf_buggy_own_only.cfg -- the tick looks at its own CPU's queue alone: a thread placed on a deaf peer waits for it (Fetched)"
  - "sched_deaf_buggy_nobody_takes.cfg -- the tick only tells, and nobody hears (Fetched)"
  - "sched_deaf_buggy_takes_first.cfg -- the busy CPU takes before the idle ones were told (LastResort)"
  - "sched_deaf_buggy_stays_marked.cfg -- a peer whose queue another emptied stays marked idle and is given the next wake (LeftAlone)"
  - "sched_deaf_buggy_counts.cfg -- how many were told is known and not who: one that is late itself stands for another (LastResort)"
  - "sched_deaf_buggy_anew.cfg -- for each further queue the others are told all over again (SoonTold)"
  - "sched_deaf_buggy_keeps.cfg -- one that was told, came and rests again counts as told (LastResort)"
gate: "any change to whom the busy-side kick tells, to what the tick looks at or takes, or to who clears idle_in_wfi"
created: 2026-12-31
updated: 2026-12-31
---
## Abstraction

The word that there is work, among CPUs of which some do not come. A virtual
CPU that its host does not run takes no interrupt, stays marked idle if it
was, and has no tick. [[spec-sched-rebalance]] assumes that a CPU that was
told comes (weak fairness on `Dispatch`); this module takes that away for the
peers in `Deaf`.

One CPU runs a thread that never stops. Two more wait, in its queue or in a peer's,
run, sleep, and are placed again on it or on any peer that is marked idle, one that has a
queue included. Each tick may tell one peer that is marked idle, or take one queue. The
re-poll is left out, as in the siblings: what holds here holds however long an idle CPU
sleeps.

## What it pins

- **`Fetched`** -- whenever a thread waits, it runs in the end, wherever it was queued,
  also when no peer comes at all. That is [[inv-i8]] without the help of the CPU that
  has the queue. A deaf peer that runs a thread (`Held`) is the exception: with one of
  those some idle peer has to hear, and an `ASSUME` says so.
- **`SoonTold`** -- a peer that hears is told by tick N - 1, one to see that a peer's queue
  keeps its work and at most N - 2 to go round the others; with none that hears the
  thread is taken by tick N, and one later for each other thread: a queue that filled
  behind it may be taken before it.
- **`LastResort`** -- the busy CPU takes from a deaf one only when each other idle one was
  told and has not been by since. From a peer that hears it may take sooner: two ticks
  can meet two threads there, and then it takes what that peer was about to fetch.
- **`LeftAlone`** -- in the end no thread is placed on a deaf peer any more. Without it each
  wake goes there and waits its ticks again.
- **`NotWokenAtOnce`** -- threads placed on peers alone wake no other at the first tick. Without the second look every placement near a tick would
  cost a third CPU its sleep.

`same_first` and `own_only` are the kernel as it was until 2026-12-31. `counts` is what
one waiting thread could not show: the kernel knew how many it had told. One of those
then got the second thread and was late itself, so the number stood for a CPU that had
not been told. The kernel keeps names now, and the model two threads.

## Impl correspondence

`Tick` is `sched_tick`'s tail: `help_late_peers`, then `cpu_has_surplus_for_kick` for the
CPU's own queue. `Takes` is `take_over`; `told` is `CpuSched.told`, behind which
`sched_notify_idle_peer` begins; `seen` is `CpuSched.late` and `asked` `CpuSched.asked`, a bit
for each peer in the kernel. `marked` is `idle_in_wfi`, and `Emptied` what `steal_from` does to
it; that it may is [[spec-sched-mark]]'s. `Come` is the told CPU's `sched()` with its
`try_steal`, which asks every queue, and `Rest` its next park. `Wake` is `select_idle_target`
with any choice it could make. `Turn` is the busy CPU's own slice ([[spec-sched-slice]]).

A thread that a deaf CPU runs, as its current, is in no queue and is not
modelled: no other CPU can take it. Nor is the age of a look, or a held lock: here Busy's
ticks come and its trylocks succeed. That an idle CPU with work queued gets no other
thread, but from a late waker, is tested; the model allows it always.

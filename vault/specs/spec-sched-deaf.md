---
id: spec-sched-deaf
type: spec
title: "sched_deaf.tla"
models: [sub-kernel-sched-smp]
pins: [inv-i8]
cfgs:
  - "sched_deaf.cfg -- clean: two of three peers never come, both marked idle; Fetched + SoonTold + LastResort + LeftAlone"
  - "sched_deaf_held.cfg -- clean: one of the two runs a thread, so others are called for its queue and it is not taken from"
  - "sched_deaf_all.cfg -- clean: no peer comes, the busy CPU takes the threads itself"
  - "sched_deaf_buggy_calls_again.cfg -- one that was called is called again, for ever, and nobody else (SoonTold)"
  - "sched_deaf_buggy_own_only.cfg -- the tick looks at its own CPU's queue alone: a thread placed on a deaf peer waits for it (Fetched)"
  - "sched_deaf_buggy_nobody_takes.cfg -- the tick only calls, and nobody hears (Fetched)"
  - "sched_deaf_buggy_takes_first.cfg -- the busy CPU takes before the idle ones were called (LastResort)"
  - "sched_deaf_buggy_hasty.cfg -- it takes while one that was called just now may be on its way (LastResort)"
  - "sched_deaf_buggy_places.cfg -- a thread is placed on a peer that was called and has not come (LeftAlone)"
  - "sched_deaf_buggy_keeps.cfg -- one that came and rests again still counts as called (LastResort)"
  - "sched_deaf_buggy_own_deadlines.cfg -- nobody else serves the deadlines of a CPU that does not come (Fetched)"
gate: "any change to whom the busy-side kick calls, to what the tick looks at or takes, to where a woken thread is placed, to who serves a deadline that is long past, or to who writes CpuSched.called"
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
run, sleep, and are placed again on it or on a peer that is marked idle. Each may also have
fallen asleep on a peer, a deaf one or one that is late, with its deadline long past now. That a peer was
called is noted with the peer, by whoever called it: the one that placed a thread, the
tick, or any other CPU. The note goes when the peer marks itself again. The re-poll is
left out, as in the siblings: what holds here holds however long an idle CPU sleeps.

No step asks when the busy CPU's tick came before. A host that stops that CPU between any
two ticks is one of the behaviours already.

## What it pins

- **`Fetched`** -- whenever a thread waits, or sleeps past its deadline, it runs in the end, wherever it was,
  also when no peer comes at all. That is [[inv-i8]] without the help of the CPU that
  has the queue. A deaf peer that runs a thread (`Held`) is the exception: with one of
  those some idle peer has to hear, and an `ASSUME` says so.
- **`SoonTold`** -- a peer that hears is called by tick N - 1, one until the first call is a
  while old and at most N - 2 to go round the others; with none that hears the thread is
  taken by tick N, and one later for each other thread: a queue that filled behind it may be
  taken before it.
- **`LastResort`** -- the busy CPU takes from a peer only when each idle one was called a
  while ago and has not been by since.
- **`LeftAlone`** -- in the end no thread is placed on a deaf peer any more. Without it each
  wake goes there and waits its ticks again.

`calls_again` and `own_only` are the kernel as it was until 2026-12-31, and `own_deadlines` as it was from
2026-11-03 (C8b, a timer base for each CPU) until then. The form between that and this one kept who was told with the CPU that told, and had four buggy cfgs of its
own; what they said cannot be said of a note that is the peer's.

## Impl correspondence

`Tick` is `sched_tick`'s tail: `help_late_peers`, then `cpu_has_surplus_for_kick` for the
CPU's own queue. `called` is `CpuSched.called`, as an age in three steps. `Takes` is
`take_over`. `Come` is the called CPU's `sched()` with its `try_steal`, which asks every
queue, and `Rest` its next park with `mark_idle`. `Wake` is `select_idle_target` with any choice
it could make. `Serve` is `note_late_peers`, whose note goes over any call of later than that, and `serve_late_peers`. `Turn` is the busy CPU's own slice ([[spec-sched-slice]]). That a call never
outlives its interrupt is [[spec-sched-call]]'s.

A thread that a deaf CPU runs, as its current, is in no queue and is not modelled: no
other CPU can take it. Nor is a held lock: a look that meets one finds nothing there, and
nothing is remembered of it.

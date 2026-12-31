---
id: spec-sched-rebalance
type: spec
title: "sched_rebalance.tla"
models: [sub-kernel-sched-smp]
pins: [inv-i8, inv-i9]
cfgs:
  - "sched_rebalance.cfg -- clean: PendingImpliesNotRunning + RunningImpliesNotParked + NoFutileKick + the fairness-conditioned liveness"
  - "sched_rebalance_buggy_nokick.cfg -- the busy CPU never kicks: work strands"
  - "sched_rebalance_buggy_nolift.cfg -- the kick does not lift a registered park: the wake is lost"
  - "sched_rebalance_buggy_pinned.cfg -- the kick fires on pinned work alone: a peer woken for nothing"
  - "sched_rebalance_buggy_latemark.cfg -- whoever empties an idle CPU's queue clears its mark in a later step: it sleeps unmarked"
gate: "any change to the busy-side overload kick, the surplus predicate it fires on (or the head pre-check under it), the idle park's newidle pull, or to who writes idle_in_wfi"
created: 2026-08-01
updated: 2026-12-31
---
## Abstraction

The **push-on-overload** mechanism: a busy CPU that holds surplus queued
work and sees a parked peer kicks that peer to come steal.

Written model-first for TI-4, and it exists because of a regression whose
cause nobody had named. NO_HZ_IDLE stopped the 1 kHz tick — and that tick
had silently *been* the work-stealing re-poll. An idle CPU re-ran
`try_steal` every tick, so any work-arrival the best-effort single kick
missed was pulled within a millisecond anyway. Remove the tick and queued
work strands on a busy CPU until the backstop: a 2.4x boot slowdown.

The fix is the Linux NO_HZ_IDLE shape (confirmed against FreeBSD ULE and
Zircon as well): tickless stops only the *idle* tick, so a **busy** CPU is
still ticking and can drive rebalancing. This module models exactly that
one new mechanism.

## What it pins

- **`Overload`** — the kick action itself, and the composed claim that a
  busy producer with surplus plus a parked peer eventually parallelizes.
  That is [[inv-i8]]'s work-conservation clause.
- **The register-then-observe leg** — the kick must *lift* a parked
  peer's park, which holds only because the peer set `idle_in_wfi` before
  parking ([[spec-sched-tickless]]). This is [[inv-i9]] restated on the
  push path.
- **`Pull`** — the idle side's own look (the newidle pull, 2026-11-20): a
  registered, unparked idle CPU with nothing pushed onto it steals a busy
  peer's surplus before it parks. It is optional and unfair, because a pull
  can meet a contended lock or pinned work and work can arrive after the
  look; so the kick stays the guaranteed rebalance and `nokick` still
  strands. It writes neither `parked` nor `pending`, which is the whole
  safety argument: `NoLostWake` cannot change. `RunningImpliesNotParked`
  pins its unparked guard.
- **`Fetch`** (2026-12-31) — what was pushed onto an idle CPU is taken by another idle one
  before the first has come, and the first loses its mark with it. It was told, so its
  park is lifted, and it registers again before it parks. `ParkedImpliesRegistered` is
  what says that nobody clears the mark of a CPU that sleeps. That a *busy* CPU takes
  such work is [[spec-sched-deaf]]'s.
- **`pinned` and `NoFutileKick`** (2026-12-14, operator vote M82) — the
  kick fires on work a peer can take, never on pinned work alone.
  `surplus` is the stealable work; `pinned` is work only its CPU may run,
  which neither `Overload` nor `Pull` counts and `Block` waits out
  (`PinnedImpliesRunning`). The history variable `futile` records a kick
  that found nothing to take.

The two buggy cfgs separate the two ways to lose the work, which is the
useful part: `nokick` is "the mechanism is absent", `nolift` is "the
mechanism fires and the wake is still lost". Only the second is a
concurrency bug; the first is a design gap. Distinguishing them is what
the model is for. `buggy_pinned` is the third cfg and loses nothing: it
restores the band-head predicate, which counted a pinned head, and the
kick fires for nothing -- an IPI and a wake-and-repark every busy tick.
`buggy_latemark` splits `Fetch` in two steps, the work first and the mark behind it. The
CPU has marked itself again and parked in between, and no peer looks for it there.

## Impl correspondence

`sched_tick`'s tail: on a CPU whose current is not its own idle, with
`cpu_has_surplus_for_kick(cs, NULL)` true, call `sched_notify_idle_peer()`.
Gated on the production flag so the test phase stays quiescent. The
predicate is `try_steal`'s: a thread in INTERACTIVE or NORMAL that is not
`cpu_pinned`, found under `spin_trylock` of the run-queue lock
([[lock-runq]]); a held lock means no kick this tick.

The model's "one-shot kick == migrate" is operationally realized by the
*repeated* per-tick kick plus `try_steal` on the woken peer — which sits
inside [[spec-sched-alpha]]'s proven arbitrary-placement envelope, so no
additional safety argument is needed for where the work lands.

`Pull` is `sched_idle_park`'s loop after the #363 re-check: with the
production flag on and a peer's work queued, one more `sched()` with the
idle current steals through `balance_pull`, and an unchanged `nctxt` sends
the CPU on to park ([[sub-kernel-sched-smp]]).

## Gate

All five cfgs on any change to the kick, to the surplus predicate, to
the park's newidle pull, or to a writer of `idle_in_wfi`. Since 2026-12-14 the predicate dereferences
queued Threads, under `spin_trylock` of the run-queue lock taken from the
tick; its pre-check, `cpu_has_queued_work`, is the lock-free head read and
stays deref-free. A change that walks without the lock, or waits for the
lock on the tick, is a change to its safety argument, not just its logic.

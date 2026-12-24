---
id: chg-2026-12-14-kick-looks-past-pinned
type: chg
title: "The busy-tick kick looks past pinned threads: its surplus is try_steal's own predicate"
date: 2026-12-14
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-kernel-sched-smp
  - sub-kernel-sched
  - lock-runq
  - spec-sched-rebalance
established: []
closed: []
opened: []
mirrors-checked:
  - "no ABI: a scheduler-internal predicate, its test accessors and the kernel tests; no syscall, wire or on-disk change"
depth: skeletal
created: 2026-12-14
---
The busy-tick overload kick counted any queued INTERACTIVE or NORMAL band head as surplus. A CPU whose queued work was all pinned (a per-CPU kthread, a pinned test thread) therefore sent a parked peer an IPI on every busy tick, and the peer's `try_steal`, which walks past every pinned thread, took nothing and parked again. The operator chose the steal's own predicate, with no back-off state (vote M82, 2026-12-14; Linux's LBF_ALL_PINNED interval doubling was the alternative).

**The kick.** `cpu_has_surplus_for_kick` keeps the lock-free head read as its pre-check, then walks INTERACTIVE and NORMAL under `spin_trylock` of the run-tree lock for the first thread that is not `cpu_pinned`. Every holder of that lock on its own CPU masks IRQs, so on the tick only a peer can hold it, and a held lock means no kick this tick. The head read, renamed `cpu_has_queued_work`, stays the question the #363 park guard and `sched_yield_hint` ask, where a pinned thread must count: only its CPU can run it.

**The model.** `sched_rebalance.tla` gains `pinned` (queued work only its CPU may run, drained by an unfair `DrainPinned`) and the history variable `futile`; `surplus` now means stealable work, `Overload` fires on it, and `NoFutileKick` says no kick finds nothing to take. `BUGGY_KICK_PINNED` restores the band-head predicate in `sched_rebalance_buggy_pinned.cfg`. TLC: clean 153 distinct states; `buggy_nokick`, `buggy_nolift` and `buggy_pinned` violated; `Block` without its `~pinned` guard violates `PinnedImpliesRunning`.

**Witness.** `scheduler.cpu_surplus_for_kick` now asks both predicates: a pinned NORMAL thread alone is queued work and not surplus, and an unpinned thread readied behind it is surplus. Each look runs with IRQs masked; a try a peer disturbed (it took the unpinned thread, or held the lock) is repeated, and each leg needs one clean try. LEASE-PENDING: the head-only predicate reddens the pinned leg, and a head check that skips a pinned head reddens the behind leg.

**Measured before the lease.** Both changed objects compile with the default flags without a diagnostic or an undefined symbol; under the UBSan flags text grows 1728 B and bss 4 B; the source checkers and check-decls pass.

**Not run:** the full SMP matrix (held since 2026-11-02), the interactive fleet.

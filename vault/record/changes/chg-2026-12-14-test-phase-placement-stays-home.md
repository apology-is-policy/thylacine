---
id: chg-2026-12-14-test-phase-placement-stays-home
type: chg
title: "The in-kernel test phase keeps a woken thread on the waking CPU on any topology"
date: 2026-12-14
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-kernel-sched-smp
  - sub-kernel-sched
  - sub-substrate-kernel-suite
  - sub-kernel-boot-sequence
established: []
closed: []
opened: []
mirrors-checked:
  - "no ABI: a test-phase placement branch, two KERNEL_TESTS accessors and a kernel test; no syscall, wire or on-disk change"
depth: skeletal
created: 2026-12-14
---
With the notify gate off (the in-kernel test phase), `select_target_cpu` skipped only its idle-peer preference. On a heterogeneous topology the capacity placement below it still moved a heavy waking thread to a big CPU, where it got no IPI and, with no tick armed on a test-phase secondary, ran only when some CPU's `sched()` stole it. The operator chose "UP-like placement" (vote M85, 2026-12-14T19:10:26Z): the gate-off branch returns `prev_cpu` before the capacity placement too. Production is unchanged, and no v1.0 target is heterogeneous.

**Witness.** `scheduler.test_phase_placement_stays_home` fakes a big.LITTLE topology through the KERNEL_TESTS-only `sched_capacity_override_for_test`, places a heavy unpinned thread woken on the LITTLE cpu0, and restores the DTB's topology with `sched_capacity_init` before any assertion can return. Its control asks `sched_place_by_capacity` whether the faked topology would move the thread.

**Measured before the lease.** The changed objects compile without a diagnostic; under the UBSan flags M82 and M85 together add text 2984 B, data 32 B, bss 4 B over 4c5d99beb (M82's share 1728 B text); the source checkers pass.

**Not run:** the suite and the mutant (owed to the batch lease), the full SMP matrix (held since 2026-11-02), the interactive fleet.

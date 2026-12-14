---
id: chg-2026-12-14-only-a-dead-thread-is-freed
type: chg
title: "thread_free refuses a readied thread that has not exited; tests claim a queued thread off its tree first"
date: 2026-12-14
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-kernel-thread
  - sub-kernel-sched
  - sub-kernel-sched-smp
  - lock-runq
  - seam-runq-rbtree
  - inv-i48
  - sub-substrate-kernel-suite
established: []
closed: []
opened: []
mirrors-checked:
  - "no ABI: a Thread field in pad, a test-only claim, the free's gate and the kernel tests; no syscall, wire or on-disk change"
depth: skeletal
created: 2026-12-14
---
`thread_free` of a readied thread that had not exited walked every run tree for it, re-checked RUNNING and spun on `on_cpu`. A steal that took the thread before the walk set it RUNNING after the re-check, and it could then sleep on a wait list before the spin let the free go on. Only tests freed such threads. The operator chose the heritage contract (vote M87, 2026-12-14T19:10:26Z): only a dead thread is freed.

**The mark.** Each Thread carries `queue_mark`: QUEUED at every insert into a run tree, CLAIMED by the KERNEL_TESTS `sched_claim_for_test` (the tree named by `run_tree_owner`, confirmed under its lock) and `sched_remove_from_cpu_for_test`. `thread_free` refuses a QUEUED thread that has not exited, and one a tree still holds; the walk is gone. The byte sits in pad after `cpu_pinned`; no other field moved.

**The tests.** A census of 119 test frees found ten freed while queued and fourteen freed after a removal; they now free through the claim (`test_kthread_claim_free` frees only a thread it can prove dead). Two waits that read "not RUNNING" as an exit wait for `THREAD_EXITING`. `scheduler.claim_frees_only_a_dead_thread` asks the free's own verdict across the marks.

**Measured before the lease.** Six objects compile without a diagnostic; UBSan text +891 B, data +32 B; the source checkers pass.

**Not run:** the suite and two mutants (owed to the batch lease), the thread_reap.tla re-run (owed to the batch's TLC), the full SMP matrix (held since 2026-11-02).

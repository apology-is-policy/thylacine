---
id: chg-2026-12-29-a-lost-wake-is-seen
type: chg
title: "A wake that is lost turns a test red"
date: 2026-12-29
arc: arc-mac-runner
commits: ["2b7462ce5"]
touched:
  - sub-kernel-accounts
  - sub-kernel-cons
  - sub-kernel-irqfwd
  - sub-kernel-jobctl
  - sub-kernel-loom
  - sub-kernel-ninep-attach
  - sub-kernel-ninep-client
  - sub-kernel-ninep-dev9p-poll
  - sub-kernel-notes
  - sub-kernel-pci-irq
  - sub-kernel-pipe
  - sub-kernel-proc
  - sub-kernel-pts
  - sub-kernel-rendez
  - sub-kernel-sched
  - sub-kernel-sched-smp
  - sub-kernel-srvconn
  - sub-kernel-uart
  - sub-kernel-weft
  - sub-substrate-kernel-suite
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-29
---
It began with one test that stayed green when its wake was taken out: `tsleep` looks once more at its deadline, finds what the wake would have told, and says AWOKEN. So every call that wakes somebody was taken out by a program, one to a kernel, and 86 of 245 were missed by nothing. The review of the tests for those asked for the calls that wake through a helper, ask another CPU or raise a flag: 52 of 114 more. 110 of the 138 have a test now, 25 a reason, and three were taken out, since nobody could be waiting.

A diagnosis kernel, not kept, counted in a running system how often a sleep ended at its deadline with its condition met, and whether it was met before the deadline's scan came. Over ten boots with a session's work in them no such sleep was met before the scan, but for two conditions of the suite's own; one to four sleeps a boot ended with the waker a moment behind the scan. It cannot see a list that is not walked, because the walk sets the flag that the sleep looks at.

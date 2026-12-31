---
id: chg-2026-12-31-a-clean-page-is-not-cleared-again
type: chg
title: "A page that is known to be clean is not cleared again"
date: 2026-12-31
arc: arc-mac-runner
commits: ["4a8bc61b2"]
touched:
  - sub-kernel-boot-sequence
  - sub-kernel-burrow
  - sub-kernel-content
  - sub-kernel-hwcap
  - sub-kernel-mm-phys
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-31
---
The third point of the operator's vote on wiping what comes back (2026-12-29) was to be built only if the cost is felt on the Pi. Corona measured it on 2026-12-30: with the wipe 18 to 20 % fewer pictures a second there, and in 30 seconds 6.4 GB cleared for the second time.

The same scenario behind this change, on the same machine on 2026-12-31: 7.1 to 9.3 % more pictures a second than main in each of its three long windows, two runs of either kernel, in turn. The slower run with the change is above the faster one without it in every window. It gives back a part of what the wipe costs: the wipe itself, 13.3 GB in 30 seconds, stays.

Review WWWW found no path on which the kernel sets the mark or keeps it wrongly, and seven things around it. The two that count: a buffer whose address a device was told said that it was clean, so a write that comes late from a device would no longer have been cleared away by the next allocation; and the check that reads a clean page before it is believed ended with the kernel's suite, before the first driver and the first program run. Such buffers do not say it now, and the check can stay on for a whole run. The other five: two tests that another thread could have turned red on a right kernel, a queue that was freed before its device was reset, a barrier without its reason beside it, and a host model with its own copy of what it was to test.

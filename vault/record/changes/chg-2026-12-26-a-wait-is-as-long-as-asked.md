---
id: chg-2026-12-26-a-wait-is-as-long-as-asked
type: chg
title: "A futex wait past an hour, and a poll or select past 24.8 days, end when they were told to"
date: 2026-12-26
arc: arc-mac-runner
commits: ["49c9b5923", "d2d2515fc", "48ad21366"]
touched:
  - sub-kernel-poll
  - sub-kernel-vivarium
  - sub-pouch-net
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
A limit inside was answered as if it were the caller's own time. `torpor` waits an hour at most, and a Linux program's longer `FUTEX_WAIT` read its `ETIMEDOUT` as the end of its deadline ([[sub-kernel-vivarium]]). The poll core held milliseconds in an `int`, and a `ppoll`, `pselect6` or `SYS_NOTE_WAIT` of more than 24.8 days read the 0 of the cut wait in the same way ([[sub-kernel-poll]]). Pouch cut its own `select` and `ppoll` once more on its side ([[sub-pouch-net]], patch 0087). They came up beside the clock that is stepped back ([[chg-2026-12-26-the-clock-follows-the-chip]]).

**Two cures, for two reasons.** A futex wait that was cut answers 0, the wake without a cause that every caller has to expect, and the caller waits again. A poll has no such answer, and a second round would take the signal mask out and put it back in between, so its core takes 64 bits.

**What a review saw that the tests did not.** They asked whether a long call sleeps, and a call that sleeps for 24.8 days does. They read the sleeper's deadline back now, and how long a cut futex wait was asleep.

Not covered: no wait of a whole hour was run, nor one of 25 days. `SYS_POLL`'s own argument is an `int` still. The patch for Pouch has no effect of its own on a kernel from before.

Reviews KK (0 P0, 0 P1, 2 P2, 10 P3) and LL (0 P0, 0 P1, 1 P2, 16 P3), both by the author's own model family and each over more than this change: no finding above P3 here. Measured: 3,062 kernel tests pass, 30 planted faults turn one red in the kernel and 23 in the host test of Pouch, and the 17 host tests of Pouch pass.

---
id: chg-2026-12-26-the-clock-follows-the-chip
type: chg
title: "The wall clock follows the clock chip after the machine stood still, and Pouch's sleeps are intervals"
date: 2026-12-26
arc: arc-mac-runner
commits: ["0f28dad20"]
touched:
  - sub-kernel-boot-sequence
  - sub-kernel-dtb
  - sub-kernel-irqfwd
  - sub-kernel-timer
  - sub-pouch-net
  - sub-pouch-thread
  - sub-substrate-interactive
established:
  - dec-2026-12-25-the-clock-chip-once-a-minute
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
A virtual machine that is saved and loaded again had its wall clock behind by the time away. A kernel thread compares it with the clock chip once a minute and steps it ([[dec-2026-12-25-the-clock-chip-once-a-minute]], [[sub-kernel-timer]]). The mark that it measures from moves only when the clock is set or stepped, so short stops add up and a clock that somebody has set keeps its difference to the chip.

**What the step uncovered.** Pouch kept the deadline of `nanosleep` and `usleep` on the wall clock, so a clock set back by N seconds made each sleep under way N seconds longer. That was so on every correction by a time server before. Its sleeps are intervals on the monotonic clock now, a sleep for ever no longer returns at once, and a timed wait of more than an hour no longer ends after one ([[sub-pouch-thread]]).

**What the reviews changed.** The thread wrote to the fixed address that the boot reads when the device tree names no chip, which on another machine is somebody else's device. It starts only for a chip that is named. And the wait in joey's boot test had no bound.

Not covered: a time that was measured before a stop and is set after it leaves the clock behind, and a Pouch program that sleeps until a time of day looks at it again after at most 50 minutes. The sleep of a real Mac was not tried.

Reviews HH and JJ, both by the author's own model family: HH (1 P1, 4 P2, 6 P3) and JJ (1 P1 and 11 P3), each over more than this change. Measured: 3,062 kernel tests pass, and without a named chip 3,055 and the seven of the clock are skipped, with no write to a chip. `ls-clock-still` is red on the kernel from before and green on this one. 29 planted faults are refused.

---
id: chg-2026-12-28-a-raspberry-pi-under-the-kernel
type: chg
title: "What a Raspberry Pi 4 needs and QEMU's virt has not: random numbers, CPUs, a second kind of console, an end"
date: 2026-12-28
arc: arc-bare-metal
commits: []
touched:
  - sub-kernel-content
  - sub-kernel-sched-smp
  - sub-kernel-uart
  - sub-kernel-power
  - sub-kernel-hwcap
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-28
---
With the uConsole's own tree on QEMU's `raspi4b` the boot stopped where the board's would: no strong random bytes. The BCM2711's generator has a driver now, CPUs 1 to 3 start out of armstub's spin table, the AUX UART is a console beside the PL011, and the power block ends the machine where there is no PSCI.

Each driver has a host test against a device that is made up, because the models of QEMU are kinder than the parts: always ready, always on, never failing.

What the kernel prints is kept in memory always. Reviewing the check of the first card showed why: a UART whose pins lead nowhere takes every character, and both the wire and the record would have been empty.

Astra read each step before it was trusted. Their finding about the generator changed its design: a pull that failed restarted a device that was only warming up, and hurried callers would have kept it from ever giving a word.

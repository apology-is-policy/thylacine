---
id: dec-2026-12-28-the-first-board
type: dec
title: "The uConsole with a Compute Module 4 is the first real machine, and the device tree is all the kernel knows of one"
date: 2026-12-28
status: standing
decided-by: user-vote
affects:
  - sub-kernel-dtb
  - sub-kernel-devmem
  - sub-kernel-mm-phys
  - sub-kernel-gic
  - sub-kernel-uart
  - sub-kernel-boot-sequence
created: 2026-12-28
---
## Fork

VISION 4.3, ARCHITECTURE 4.4 and 22.4, ROADMAP 12.1 and PORTABILITY 7 named a Raspberry Pi 5 or a Pi 400 as the
first board. The kernel had two addresses to fall back on when the tree was silent (I-15's two exceptions), and
took any memory for a device's.

## Options

For the addresses: keep them as a help on QEMU, or have none. For a device that the kernel cannot stop: give its
buffers back to everybody when the driver ends, hold them for ever, or keep a piece of memory for devices and
give out each page of it once.

## The call

The operator, 2026-12-28 (votes 39 and 40), as recommended. The board is ClockworkPi's uConsole with a Compute
Module 4. No address of a board is written in the kernel, and what the tree does not name is not there. Where a
bus reaches only a part of the memory, 64 MiB are kept for devices, and a page whose address a driver was told is
given out once between two starts; elsewhere at most 64 MiB are lost that way. An interrupt line is what the tree
says. The stop for want of entropy reads "CSPRNG unseeded: no source gave the boot reseed entropy; refusing to
start userspace".

## Rationale

On the BCM2711 both old addresses are RAM, so falling back on them writes into somebody's memory. A device that
nobody can stop may write into a page long after its driver is gone; giving the page to a program would put that
write into the program.

## Consequences

A driver that restarts over and over uses up the memory for devices and then gets `-T_E_NOMEM` until the machine
starts anew. The Raspberry Pi 5 stays a later target on the same ARMv8.0 base. docs/BOARD-MEMORY-DESIGN.md has the
design, sections 9 and 20 what was decided.

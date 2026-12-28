---
id: chg-2026-12-28-the-boot-stands-on-the-boards-own-tree
type: chg
title: "The first map, the entry and every device by the board's own tree"
date: 2026-12-28
arc: arc-bare-metal
commits: []
touched:
  - sub-kernel-boot-entry
  - sub-kernel-boot-sequence
  - sub-kernel-mmu
  - sub-kernel-gic
  - sub-kernel-timer
  - sub-kernel-irqfwd
  - sub-kernel-uart
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-28
---
The entry took QEMU's machine for granted: one GiB block as the first map, a console at a fixed address, interrupts 27 and 33, a clock with an address to fall back on.

Now the tree is read with the MMU still off, on a stack of its own, and the first map has the image, the tree and the console's page and nothing else. What was written before the caches came on is cleaned to memory. A board whose console is off, unknown, over memory or absent boots without one and keeps what it prints. The interrupt controller, the clock, the console and the timer have their registers and their lines from one node each, and a frame that has no place in the tree stops the boot.

`tools/board-boots.py` boots boards that QEMU does not have: the tree is changed and the first CPU is set through the debugger's port, as a loader would. 42 of them today.

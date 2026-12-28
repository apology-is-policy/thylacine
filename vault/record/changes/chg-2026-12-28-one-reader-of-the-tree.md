---
id: chg-2026-12-28-one-reader-of-the-tree
type: chg
title: "One reader of the device tree, and a tree that is checked whole"
date: 2026-12-28
arc: arc-bare-metal
commits: []
touched:
  - sub-kernel-dtb
established: []
closed:
  - seam-dtb-blob-internally-trusted
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-28
---
The first board of the bare metal arc, a uConsole with a Compute Module 4, has two banks of memory in tuples of two and one cells, its devices behind buses with `ranges`, and twins of its console that are disabled. The boot's lookups took every tuple for two and two cells, translated nothing and looked at no status: one bank of 0x3b40000000000000 bytes, no console, and an interrupt controller that is not there. The MSI code had the right arithmetic, for itself alone.

Now `dtb_init` checks the whole tree once and refuses one that is not whole, and one function turns a `reg` into an address for everybody. It says of a register that it is there, that it is not, or that the tree contradicts itself.

Astra read the first version and found three holes in it: a second window that held only a part of a tuple went unseen, a root behind NOPs was accepted though no caller could find it, and the table of reserved memory could take its end from another block's zeros. A second `/reserved-memory` was passed over; that one the author found.

The wipe of the firmware's seeds had a strict walk of its own on main, for want of this check. It has none here.

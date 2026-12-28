---
id: arc-bare-metal
type: arc
title: "The first bare metal: a ClockworkPi uConsole with a Compute Module 4"
status: active
design: ["docs/BOARD-MEMORY-DESIGN.md"]
chunks:
  - chg-2026-12-28-one-reader-of-the-tree
  - chg-2026-12-28-the-direct-map-is-the-map-of-memory
  - chg-2026-12-28-the-boot-stands-on-the-boards-own-tree
  - chg-2026-12-28-a-raspberry-pi-under-the-kernel
follow-ons: []
exit-criteria:
  - "[ ] the operator's uConsole boots Thylacine from a card of its own to a prompt on its console"
created: 2026-12-28
---
## Goal

Thylacine on a machine that is not a guest. The operator chose the board on 2026-12-28
(BCM2711: four Cortex-A72, GIC-400, two banks of memory, a spin-table start, and a
console that is not a PL011 unless the card says so). Leda has the kernel's side, `docs/BOARD-MEMORY-DESIGN.md`; Astra
has the survey of the unit, the boot package, and the devices.

## Order

The reader of the device tree; one map of memory that the allocator, both page maps and
the hardware claims all ask; the board's console, its interrupt controller and its CPUs;
then the card, the panel and the rest.

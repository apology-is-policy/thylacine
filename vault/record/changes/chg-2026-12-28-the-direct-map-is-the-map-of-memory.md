---
id: chg-2026-12-28-the-direct-map-is-the-map-of-memory
type: chg
title: "One map of a board's memory, and a direct map that is made from it"
date: 2026-12-28
arc: arc-bare-metal
commits: []
touched:
  - sub-kernel-mmu
  - sub-kernel-mm-phys
  - sub-kernel-dtb
established: []
closed:
  - seam-mm-directmap-cap-absolute
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-28
---
The allocator took one bank of memory and five reservations of its own making. The direct map took GiB 1 to 8, whole, and left out the first. The uConsole has its first bank at address 0, a hole that belongs to its firmware, and its devices from 0xfc000000 on: the kernel would have reached no byte of the first bank and had the devices mapped as ordinary memory.

`mm/rammap.c` holds what there is, what is somebody's and what nobody may map; `mm/ramtree.c` fills it from the tree and ends the boot when one thing lies over another. The allocator, the refusal of hardware claims and now the direct map ask it. The direct map's tables lie in free memory and no longer in the image.

Astra's reading of the map found four ways round it: a bank that ends inside a page, a start word of a CPU inside the tree, half a pair of addresses for the initial file system, and a reservation whose `status` is there twice. RAM of the secure world, which a tree shows as disabled, was a fifth. All are refused or held now.

---
id: chg-2026-12-26-the-linker-compares-the-link-address
type: chg
title: "The linker compares the kernel's link address and window with C's"
date: 2026-12-26
arc: arc-mac-runner
commits: ["ca6ad7353"]
touched:
  - sub-kernel-boot-entry
  - sub-kernel-kaslr
established: []
closed: [seam-kaslr-link-va-unchecked]
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
The kernel's link address is written down in the linker script and in C, and since August this vault has known that nothing compared the two, although each file said that the other did ([[seam-kaslr-link-va-unchecked]]). The landing before this one gave the size of the kernel's window to both from one place, and the review of it asked what would notice if the two were ever given different numbers.

The seam proposed to pin C's constant to its literal, as two other constants of the start are pinned. That says only that somebody changed the C side. A symbol that file-scope assembly in `kaslr.c` sets to C's value can be read by the linker script, so the two are compared themselves, and the window's bits with them. No instruction of the kernel changes.

The seam expected a jump into unmapped memory if the two ever differed. The review found what comes before that: the walk that relocates the image's pointers computes where to write from C's address, with the MMU still off, so some 8000 pointers would land in other memory.

Both refusals were seen: a kernel with another address in `kaslr.h` and one with another window in C fail to link, each with the message that names both files.

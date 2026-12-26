---
id: chg-2026-12-26-the-sanitizers-kernel-has-a-window-of-its-own
type: chg
title: "The sanitizer's kernel gets a window of 16 MiB; the kernel people run keeps 8"
date: 2026-12-26
arc: arc-mac-runner
commits: ["91293d684"]
touched:
  - sub-kernel-boot-entry
  - sub-kernel-kaslr
  - sub-kernel-mmu
  - sub-substrate-build
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
The image of a kernel has to end inside the region that the MMU maps page by page ([[sub-kernel-mmu]]), and the size of that region is the step of the KASLR slide ([[sub-kernel-kaslr]]). It was 8 MiB for every kernel. The UBSan one had 52 KiB left of it, after two landings of the same day had taken 96.

Two answers were on the table. A window of 16 MiB for all costs the kernel people run one of the eleven random bits of its base, which is a question for the operator. Main proposed the other: only a sanitizer's kernel gets it, since nobody runs that one but the tests. `kaslr.c` refuses at compile time to be built any other way.

The review found two ways round "nobody runs that one". An image for people could be configured with the sanitizer and was then marked as one for people; `tools/build-config.sh` refuses it now. And the compile-time check stepped aside for any single check of the sanitizer's group, one of which may some day harden the kernel that is given away; it asks for the test suite in the kernel as well. The review also found that no test touched the second half of the new window. `directmap.window_is_whole_in_both` asks every page of it through both of its mappings.

The size had been written down in three files that a comment asked people to change together. `KERNEL_WINDOW_BITS` in `kernel/CMakeLists.txt` is the only place now, and the compiler and the linker are both given it.

The kernel people run has the same instructions as before, compared object by object. With the four other changes of this landing the sanitizer's image ends at 7.76 of 16 MiB, and the ordinary one with the suite at 7.52 of 8. Nine wrong page tables each turn the new test red.

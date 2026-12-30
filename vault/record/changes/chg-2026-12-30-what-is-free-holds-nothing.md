---
id: chg-2026-12-30-what-is-free-holds-nothing
type: chg
title: "What is free holds nothing"
date: 2026-12-30
arc: arc-mac-runner
commits: ["5a989ae93"]
touched:
  - sub-kernel-boot-sequence
  - sub-kernel-burrow
  - sub-kernel-hwcap
  - sub-kernel-image
  - sub-kernel-larder
  - sub-kernel-mm-phys
  - sub-kernel-mm-slub
  - sub-kernel-mmu
  - sub-kernel-syscall-dispatch
  - sub-kernel-thread
  - sub-kernel-weft
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-30
---
The guest's memory was searched from outside (QMP pmemsave) for a line that fills a file of 64 MB in the home. With the file read and the session there, it stood 8,562,715 times in the 2 GiB. At the logout, 4 s and 24 s behind it, and behind a second login that wrote another such file, not once. Before, 64.7 MB of it stood in free pages 24 s behind the logout.

Reviews CCCC, DDDD and EEEE: 256 MB were wiped under a space's lock when an attach was refused; a second asker was refused while pages were on their way back; the check of a block's order stood behind the wipe. Reviews OOOO, PPPP, QQQQ and RRRR, on corona's spare pages: what a session or an image gives back as it ends was waited for by nobody; a file read on another CPU could take each page that a refused program was waiting for; and the first cure of that let a program that asks for more than there can be keep every user's cache from growing while its thread waited for the CPU; a session began its tables where the machine had no block for the largest, and gave the others back, at every read. With the kernel's own files run on a host whose threads are the CPUs, 866 of 5.6 million questions were refused with room spare, and none of 83 million behind the cures.

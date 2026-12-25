---
id: chg-2026-12-25-first-start
type: chg
title: "A copied system gets its owner at its first start"
date: 2026-12-25
arc: arc-mac-runner
commits: ["23e153cf7", "8b48ad278"]
touched:
  - sub-corvus
  - sub-founding
  - sub-halcyond
  - sub-mac-app-machine
  - sub-nora-host
  - sub-nora-view
  - sub-stratum-boot
  - sub-stratum-session
  - sub-substrate-build
  - sub-substrate-interactive
established:
  - sub-founding
closed: []
opened: []
mirrors-checked:
  - "docs/FIRST-START.md: the mark, the order of the commit, what a cut leaves"
  - "docs/CORVUS-DESIGN.md: verb 21, status 9, the length of a name"
depth: skeletal
created: 2026-12-25
---
An image that people copy has no account, no system identity and no phrase. A mark in corvus's directory says so ([[sub-founding]], [[dec-2026-12-24-first-start]]). While it is there, joey starts /bin/founding in login's place and corvus serves FOUND and nothing else ([[sub-corvus]]).

**The last write is a rename.** The mark gets the name `founded`. A cut before that asks again, and a sync that the disk refuses gives the mark its name back. Deleting it left a server on which it was gone and a disk on which it was not.

**`founded` without a table of users is a broken disk**, not a first start: corvus does not start, and nobody is asked to be the owner.

**A name has at most 24 bytes.** `/srv/home-<name>` is a service, and the kernel takes 32 bytes for the name of one.

**The build says for whom a file is.** `FIRST_START=y` refuses what is not for people, after it has heard the environment too, and writes that beside the kernel and the boot archive with their digests ([[sub-substrate-build]], [[sub-mac-app-machine]]).

**No string that a tool matches has changed.** `ls-first-start.exp` is one more reader of `EXTINCTION:` and is named as such in [[abi-boot-banner]].

**Two review rounds** (Opus 5.6): N 1 P1, 1 P2, 11 P3; N2 2 P2, 9 P3, a clean close. The answers to N2 are read in the next round.

**Ran** on an Apple M2: the kernel suite (2905 of 2905) and nine scenarios; `ls-first-start` with the power cut at six moments; ten faults on guests, 46 on the host and 7 in joey's question, each red for its own reason; and the whole path by hand in the Mac app's mode.

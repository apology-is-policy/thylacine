---
id: chg-2026-12-25-no-memory-is-said
type: chg
title: "Four answers that said something else than what had happened"
date: 2026-12-25
arc: arc-mac-runner
commits: ["a27a2c1ef", "d7af65e0f", "59661f7be", "664599184"]
touched:
  - sub-coreutils-filters
  - sub-coreutils-lib
  - sub-kernel-dev
  - sub-kernel-mm-slub
  - sub-kernel-spoor
  - sub-kernel-stalk
  - sub-libhalcyon
established: []
closed: []
opened: []
mirrors-checked:
  - "docs/ERRORS.md: a walk that finds no memory is ENOMEM; the text had it, the code had not"
  - "abi-t-stat: devno, which a static Dev reported as 0"
depth: skeletal
created: 2026-12-25
---
**Two files passed for one.** A stat reports the device number and the qid path. Every static Dev reported 0, and /dev/consctl and /ctl/cons have both the path 7. A Dev gets a number when it is registered ([[sub-kernel-dev]], [[sub-kernel-spoor]]).

**Want of memory read as "no such name"** where a Dev walks, and as an I/O error where the resolver makes its own Spoor ([[sub-kernel-stalk]]). It is said where the memory is asked for now, so no Dev has to think of it. A Dev's cached open is the exception: it may decline for want of memory, and the walk goes on. A union's member that finds no memory is still passed over for the next one; that is answered elsewhere and is not in here.

**`mv -n` and `cp -n` took any error for a free name**, and `mv -n` replaced a link that leads nowhere and passed over a source that is not there ([[sub-coreutils-filters]], [[sub-coreutils-lib]]).

**`halcyon layout save` wrote an empty tile for one that it could not read**, over a layout that had its command. A tag longer than a layout holds was left out without a word ([[sub-libhalcyon]]).

Read by three review rounds (Opus 5.6 with a fresh context, the author's own family): O over the four small changes, P over the answers to it with `login` and `corvus`, Q over the answers to that. None found more than a P2. O's were that a Dev's cached open must be able to decline, which the first form of this took away, and that a union's member is passed over, which is not in here. Q found that the test on leaks did not see a hold on a Spoor that was there before; it counts those now.

Ran on HVF guests, all commits of this landing together: the kernel suite 2908/2908, `ls-3b` and `ls-gfx-restore`. Red with a planted fault each: a reason recorded in `spoor_clone`, the resolver's buffers not freed, a union's sources held, `mv -n` following a link, `mv -n` without a word on a missing source, a tag that is too long left out in silence. No full gate was run. The failed read of a tag is not driven: the compositor refuses none.

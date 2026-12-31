---
id: chg-2026-12-31-a-search-for-a-block-rests
type: chg
title: "Behind a search for a large block in vain the kernel rests"
date: 2026-12-31
arc: arc-mac-runner
commits: ["933106246"]
touched:
  - sub-kernel-hwcap
  - sub-kernel-mm-phys
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-31
---
A search for a block of up to 2 MiB takes idle memory from everybody until there is one. It was bounded in each call and not in how often a call may come, and where the machine has no such block each call was in vain. Review RRRR measured it on a host: one call every 10 ms kept a reader's file out of the cache for good.

The operator voted the rest on 2026-12-31: 100 ms behind the first search in vain, twice as long behind each further one, a minute at most, for each size by itself, and a search that finds a block ends it.

Review EEEEE found that a GPU buffer still made its room in the pool first, up to 64 MiB of others' cache for a buffer that was then refused. It asks for all of its blocks together now, since one free block of eight does not make a buffer. The review found too that a search in vain could count beside one that had just found a block, where none had been in vain before; one that finds writes the time now and not a zero.

The review's other cure was tried and not taken. A program with two threads, one of which gives back a block of its own while the other searches, never rests. To keep the count over a find does not stop it, since then no search is in vain: with real threads the reader read 1.88 million pages again in four seconds with that cure and 1.73 million without. A program that takes and gives back ordinary memory within its limit makes it read 3.03 million, so the trick is no new power. The dossier says so.

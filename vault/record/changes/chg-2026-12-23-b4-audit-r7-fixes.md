---
id: chg-2026-12-23-b4-audit-r7-fixes
type: chg
title: "B-4 audit round 7: an ENTER on a polled ring tells the poll thread of room before it sleeps"
date: 2026-12-23
arc: arc-boosty
commits: ["*(pending)*"]
touched:
  - sub-kernel-loom
established: []
closed: []
opened: []
mirrors-checked:
  - "docs/LOOM.md 8.2 (ENTER) and 8.6 (ENTER on an SQPOLL ring)"
  - "kernel/include/thylacine/syscall.h, usr/lib/libthyla-rs/src/loom.rs, usr/lib/libt/include/thyla/loom.h"
depth: skeletal
created: 2026-12-23
---
Round 7 read the fixes of round 6 ([[chg-2026-12-23-b4-audit-r6-fixes]]) alone: 0 P0, 0 P1, 1 P2, 4 P3. The fixes themselves held; the P2 is older than all of B-4.

**R7-1 [P2].** On a polled ring the poll thread parks over held work (a stream's next shot, a held LINK or DRAIN op) while the CQ is full. An ENTER kicked it once, before it looked. If another thread of the program reaped between the kick and the look, the ENTER slept on completions that only the parked thread could make, with the CQ empty. It kicks again now, with its hook filed, when there is work the thread may have been refused room for. The same end came with one thread alone when `min_complete` was above the CQ's entries: the wait is cut to what the CQ can hold, as io_uring does. Each half alone still stalls in the model. The poll thread's extra pass over the chain before its park, from round 6, is gone again: with the second kick no run could tell whether it was there.

**Why the model of round 6 had not seen it.** Every thread of its program went on calling ENTER, and each call was a kick. In half of its polled rings the others only reap now, and an ENTER may ask for more than there is room for.

**R7-2 [P3].** Three planted faults (the round named two) did not compile, so a lane would have called them red for the wrong reason. All of them are compiled before a lane runs now. The wake in `loom_reclaim_chain` has the threaded model as its witness on every build. The settled rollback of a refused registration has none: it differs from a plain drop only when a sibling gives the buffer up between the pin and the rollback, and nothing can hold a test there; it calls the function `9p_client.loom_op_pin_settles` proves.

**R7-3 [P3].** A private ring's ENTER cleared NEED_WAKEUP too. The executor clears it.

**R7-4 [P3], not changed.** A wait that has what it waits for still starts a held op whose turn has come. It was accepted, and on a ring without a poll thread nobody else would start it before the next ENTER. LOOM.md 8.2 says so.

**R7-5 [P3].** Texts that named the old order.

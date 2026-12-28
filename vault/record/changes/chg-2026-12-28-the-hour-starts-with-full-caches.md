---
id: chg-2026-12-28-the-hour-starts-with-full-caches
type: chg
title: "The hour with the Mac app starts with full caches"
date: 2026-12-28
arc: arc-mac-runner
commits: ["ba6ecf3a9"]
touched:
  - gate-mac-app-hour
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-28
---
An hour with the app was red for growth of the file server: 177 MB in its middle third, 211 in its last. The figures round by round showed the same step each time, the size of the program that the round builds, up to round 45 and none after it. Stratum keeps up to 128 MB of what it has read. The test compared a cache that was filling with one that was full.

A longer hour would have hidden this. The caches are filled before the first round instead, which has a second use: an answer that once took 4.3 seconds came when they had just become full, and every round now runs in that state. The cause of that answer is not known.

A full cache then showed a second fault, in the rule: it goes up and down, and the figure in the middle of two thirds can differ by more than what is allowed though nothing grows. The lowest figure is compared as well. 34 rounds with the caches full had the file server at 234.5 MB and 234.6; the screen was locked, so no hour is green yet.

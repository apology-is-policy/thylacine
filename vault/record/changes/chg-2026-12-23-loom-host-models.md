---
id: chg-2026-12-23-loom-host-models
type: chg
title: "Loom's ring code runs under real threads on the host, on every build"
date: 2026-12-23
arc: arc-boosty
commits: ["*(pending)*"]
touched:
  - sub-kernel-loom
established: []
closed: []
opened: []
mirrors-checked:
  - "docs/agent/GATES.md: the host boundary checkers"
depth: skeletal
created: 2026-12-23
---
The two models that audit round 6 ([[chg-2026-12-23-b4-audit-r6-fixes]]) was checked with are drivers in the tree now: `tools/test-loom-threads.py` (the ring under real threads, ASan and ThreadSanitizer) and `tools/test-loom-ops.py` (one driver against the order rules). Both cut the functions out of `kernel/loom.c` and `kernel/poll.c`, so they follow the code; build.sh runs them clean on every build.

Three of audit rounds 4 to 6's serious findings were wakes or re-checks that no single-threaded test could miss visibly, and two bugs as old as the poll thread were found by the threaded model alone. That is why it is a gate and not a script beside the tree.

**What a run must show.** The threaded driver fails when its clean run never met a situation it exists for (a stream's next shot, a reader of another Proc, a submit the client refused, a reply held back). It runs three seconds per sanitizer and at least sixty rings. Its watchdog counts its own idle turns and not time: on a machine loaded until three seconds gave 82 rings instead of 3,600, the run stayed green.

**Its faults.** Ten each. A threaded fault runs seed after seed until refused. Two of them (reaps not reported, reaps reported without a wake) escaped 24 seeds each until the program got a shape in which every operation first asks a server; with it the first seed refuses them. One fault of the reap, an answer that says "nothing ended" for "nothing is free", cannot stall the threads any more, since the wait looks again; the one-driver model refuses it.

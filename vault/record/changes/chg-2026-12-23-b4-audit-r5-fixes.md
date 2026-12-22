---
id: chg-2026-12-23-b4-audit-r5-fixes
type: chg
title: "B-4 audit round 5: a ring's driver sees what a sibling gave back, and an ENTER does not sleep over its own entries"
date: 2026-12-23
arc: arc-boosty
commits: ["*(pending)*"]
touched:
  - sub-kernel-loom
established: []
closed: []
opened: []
mirrors-checked:
  - "docs/LOOM.md 8.2 (ENTER) and 8.6 (drive_gen)"
  - "docs/AUDIT-TRIGGERS.md: the Loom row"
depth: skeletal
created: 2026-12-23
---
Round 5 read the fixes of round 4 ([[chg-2026-12-23-b4-audit-r4-fixes]], [[chg-2026-12-23-loom-ring-ops]]).

**R5-4, new with the pool.** A driver that found no operation free let the lock go and reaped. When a sibling reaped in between, it found nothing finished and left the entry in the ring, though an operation was free. `loom_reap_terminal` now answers whether one is free. The test puts the sibling's reap into that gap, for a new entry and for a held one.

**R5-5, older.** A completion posted its entry and gave its slot back in two holds. A program that polls the completion queue could enter again in between, be refused, and sleep over its own entry. They are one hold now, with the wake of the waiters inside it: after it nothing keeps the ring alive (found by reading the fix again; the first version had it outside). An ENTER also takes what it still owes while it waits, and counts it in its answer. Everything that comes back to a ring moves `drive_gen`.

**R5-6, older.** An operation's buffer pin that was the last drop of a region did not give the owner's charge back. It settles now, as the ring's own pins do.

**Two tests could not pass, and the image could not be built.** Two legs confined a process without a territory. The new pool test registered a file its first ring had already closed. And `check-arg-width.py`, which the build runs, wants the reason for a narrowing cast in the function that has it.

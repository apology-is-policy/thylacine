---
id: adt-loom-ring-once-r1
type: adt
title: "A private ring is handed to its retirer once, round 1"
date: 2026-12-31
scope: [sub-kernel-loom]
reviewer: opus
model-start: "claude-opus-5-6"
model-end: "claude-opus-5-6"
verdict: clean
counts: {p0: 0, p1: 0, p2: 0, p3: 3}
findings: []
created: 2026-12-31
---
holotype-reviewer on Opus 5.6, the implementer's own family, over the cure of a kernel death that the suite had seen once. It
read the code, the dumps and a disassembly. The cure closes the defect: the dump needs two hand-overs in one life of a ring,
only a fall of the count to zero makes one, and no count rises from zero any more.

- F1: the account had the right root and the wrong order. The registers of the dump are those of a thread that had just been
  switched in, so the retirer had freed the ring and slept before the second hand-over came. The executor's was the first, and the
  last holder's, preempted inside `loom_unref`, the second. The ring was one of `loom.private_native_reconnects`. The texts say
  that now, and the comment at the visit says why the count is asked and not the closing.
- F2: the test made the other order alone, and it said that the executor had been held, not that it had seen the count at zero. It
  makes both orders and asserts what the executor saw.
- F3: four sentences of [[sub-kernel-loom]] and the contract of `loom_engine_wait_arm` were not true of the code, among them the
  list of who holds references to a private ring. It lacked the close queue's root.

The code of the cure did not change after the round.

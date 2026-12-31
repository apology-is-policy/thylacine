---
id: adt-union-whole-r1
type: adt
title: "A union mounted whole and a confined child with a root, round 1"
date: 2026-12-31
scope: [sub-kernel-territory, sub-kernel-stalk, sub-kernel-proc, sub-kernel-syscall-dispatch, sub-kernel-devsrv, sub-viv]
reviewer: opus
model-start: "claude-opus-5-6"
model-end: "claude-opus-5-6"
verdict: dirty
counts: {p0: 1, p1: 0, p2: 2, p3: 3}
findings: [fnd-union-whole-r1-f1, fnd-union-whole-r1-f2, fnd-union-whole-r1-f3]
created: 2026-12-31
---
holotype-reviewer on Opus 5.6, the implementer's own family, before the change had run on the Mac. It built a host
harness of the mount table and the resolver and compared both with an oracle written from ARCH 9.5. The mount itself held:
order, marks, room, the cycle over all members and the undo of a refusal agreed on every seed. What did not hold was what
the rest of the kernel makes of a union that stands in more places than before.

The three P3: `viv` took whatever directory lay at a person's `/env` into the container, which the implementer had found
and cured before the report came; statements in comments and in the decision record that were not true; and what no test
covered. The decision record says "No program in the tree does that" of a program that mounts a union and counts on one
member. That is wrong: joey's leg V-1b-loc mounts `/bin`, which is a union, and took one mount away again. It gets all
members now, and takes mounts away until none is left.

A P0 makes the close dirty, so a second round read the cures.

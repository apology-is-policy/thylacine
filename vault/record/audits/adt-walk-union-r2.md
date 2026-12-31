---
id: adt-walk-union-r2
type: adt
title: "The calls by descriptor resolve as a path does, round 2"
date: 2026-12-31
scope: [sub-kernel-stalk, sub-kernel-syscall-dispatch, sub-kernel-territory]
reviewer: opus
model-start: "claude-opus-5-6"
model-end: "claude-opus-5-6"
verdict: clean
counts: {p0: 0, p1: 0, p2: 0, p3: 7}
findings: []
created: 2026-12-31
---
holotype-reviewer on Opus 5.6, the implementer's own family, over the cures of round 1 ([[adt-walk-union-r1]]). It ran the
real calls over the real resolver on the host with one change by a second thread at each moment, and then with a second
thread that never rests. The cures did what they say; what it found lies at their edges. All seven are cured.

- G1: a rename asked what an ending `/` says of the source after it had compared the count of edits, so a mount at that
  moment let a file move that is no directory. It asks before the comparison now.
- G2: a new root was no edit unless it shed a mount, and a new working directory never was, so a rename could take one
  directory from before it and one from after it. Both are counted, in the hold that swaps them.
- G3: the count is of the whole table, so a peer that binds elsewhere without a rest held a rename for good: over 200,000
  turns on the host. A turn that comes to what the turn before it came to is taken now, which is two turns there, and 40
  are the most.
- G4: a walk that started over because of a link under a mount counted nothing when it had followed no link yet. All repeats of
  a walk are counted together now and end in `ELOOP`.
- G5: a `STALK_REMOVE` can answer with its caller's own Spoor since round 1's cure of F2, and the header still said that
  it never does.
- G6: two planted faults were judged by a test that was red without them. One is seen by that test since it is
  green; the other is judged by `stalk.union_changes_on_the_way`.
- G7: statements that were no longer true, among them one of round 1's own note: it says that no walk, open or stat gave an answer
  that neither state of the table gives, and its F4 is one that did.

G1 to G3 are older than the change, by path as by descriptor. Tests: four more legs in `stalk.union_changes_under_a_change` and the
new `stalk.a_call_ends_beside_a_busy_peer`. The cures change when these calls ask again and nothing of what they do once they have
chosen, so no third round is owed.

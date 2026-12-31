---
id: adt-walk-union-r1
type: adt
title: "The calls by descriptor resolve as a path does, round 1"
date: 2026-12-31
scope: [sub-kernel-stalk, sub-kernel-syscall-dispatch, sub-kernel-territory, sub-kernel-loom]
reviewer: opus
model-start: "claude-opus-5-6"
model-end: "claude-opus-5-6"
verdict: clean
counts: {p0: 0, p1: 0, p2: 1, p3: 6}
findings: [fnd-walk-union-r1-f1]
created: 2026-12-31
---
holotype-reviewer on Opus 5.6, the implementer's own family. It ran the real resolver and the real calls on the host against
an oracle, with a second thread that changes the table at each moment where no lock is held: no walk, open, stat, create
or removal gave an answer that neither state of the table gives. A rename did (F1).

The six P3, and what became of them:

- F2: a create or a removal by a handle on a union cloned the directory under it, and failed when that directory's
  server had gone. It takes a reference now.
- F3: the search for the member that holds a name cloned each member where a walk borrows it. A server that answers a walk
  from its root and refuses a clone of it was passed by, and the removal took the next member's file. It borrows now.
  F2 and F3: `stalk.a_change_takes_what_the_walk_finds`.
- F4: with a file mounted on a symbolic link and a peer's unmount in the middle, a path that follows links came to the link
  itself. It is walked once more now: `stalk.a_link_under_a_mount`.
- F5: the ring's six directory operations act under a mount. Older than the change, written down in LOOM.md 8.5.1,
  tracked and not cured here.
- F6: the loops that resolve once more were tested as copies. The calls and the tests share them now.
- F7: statements that were no longer true, in comments, in libt and in the documents.

F2, F3 and F4 are older than the change as well, F2 in part. The cures touch the resolver's restart and the end of three
calls, so a second round reads them.

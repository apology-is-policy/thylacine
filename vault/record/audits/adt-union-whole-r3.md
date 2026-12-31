---
id: adt-union-whole-r3
type: adt
title: "A union mounted whole and a confined child with a root, round 3"
date: 2026-12-31
scope: [sub-kernel-territory, sub-kernel-stalk, sub-kernel-devsrv, sub-viv]
reviewer: opus
model-start: "claude-opus-5-6"
model-end: "claude-opus-5-6"
verdict: clean
counts: {p0: 0, p1: 0, p2: 0, p3: 5}
findings: []
created: 2026-12-31
---
holotype-reviewer on Opus 5.6 over the cures of round 2 alone, commit 3e336bfb6. It taught the host oracle servers that
let nobody walk from an opened file, directories that refuse a clone, the cached open, and a root that is a union's
handle, and compared each answer of a wide path with every order in which its looks can meet the old and the new table:
2.8 million resolutions, 420,000 race moments. The new base rule held: no walk came out under a mount.

The five P3. A `chdir` through a served link that ends at the top of a union's first member was taken, and the working
directory was the union: cured here (`stalk_same_place`). A served link's member is looked for a second time by its name,
so a peer's unmount in between can resolve one member's link in another's tree; older than this work, goes with branch
walk-union. The two looks of a step can also put a create into a member that takes none, when a peer mounts in between;
the same. The mark of a union's own directory stays with a handle that was taken while the union stood: said in
ARCH 9.5 now. Lines that no test covered: the floor after a cross in mid-path, the pages of a member list that is thrown
away, the mark's own condition, a confined Proc at a private ring; each has a leg and a planted fault now.

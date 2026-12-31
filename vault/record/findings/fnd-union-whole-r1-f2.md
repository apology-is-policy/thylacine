---
id: fnd-union-whole-r1-f2
type: fnd
round: adt-union-whole-r1
severity: P2
status: fixed
title: "A resolution that begins at a directory with a union on it sees the first member alone"
surface: [sub-kernel-stalk]
threatens: [inv-i28]
regression: "stalk.union_on_the_base"
created: 2026-12-31
---
## Prosecution

The resolver crossed its base to the first member and began there. A root that is such a directory, which is what a
confined child is given, had the first member's names and no others, against BROWSER-IPC-DESIGN 10.3 and two of the
change's own tests, which had not run yet because GitHub's suite had no files for them.

## Disposition

The base stands on the trail uncrossed, as a union met on the way does, and each step from it asks the members, after a
`..` too. A served link's anchor is a tree that a crossing led to already and is not crossed again
(`stalk.served_covered_member`).

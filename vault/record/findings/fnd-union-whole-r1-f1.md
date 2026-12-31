---
id: fnd-union-whole-r1-f1
type: fnd
round: adt-union-whole-r1
severity: P0
status: fixed
title: "A union does not ask for a member's own Linux mark"
surface: [sub-kernel-stalk]
threatens: [inv-i43]
regression: "stalk.union_marks"
created: 2026-12-31
---
## Prosecution

`MPHENO_LINUX` on a mount says that a program found behind it is a Linux one. A lookup in a union crossed each member
from its entry's source and asked the chain behind it for the mark, never the entry itself. A `bind -a` at a marked
mount already lost it that way. While a mount of a union took its first member alone, nothing in the system did so. Once
it takes them all, a union copied by a mount with the mark runs its programs as native ones, and joey's leg V-1b-loc
mounts one with it, so an image with probes would not have started.

## Disposition

The winning member's own mark counts, and no other member's. The test puts the mark on the first member, the second and
neither, and on a copy whose mount gave it.

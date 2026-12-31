---
id: fnd-union-whole-r2-f1
type: fnd
round: adt-union-whole-r2
severity: P2
status: fixed
title: "A served link that ends at the top of its tree led to the union on it"
surface: [sub-kernel-stalk]
threatens: [inv-i28]
regression: "stalk.served_covered_member"
created: 2026-12-31
---
## Prosecution

Round 1's cure did not cross a served link's anchor when the restart begins there, so names behind the link came from
the link's own tree. A path that ENDS at the anchor was still asked whether something is mounted on it. With a directory
of the user's joined in front of an export's `talks`, and a link `talks/here` to `.`, `talks/here/notes` read the export's
file, while `rm`, a rename and a create, which resolve only the directory before the last name, acted in the user's own
directory: `rm talks/here/notes` deleted the user's `notes`.

## Disposition

The anchor now carries the mark that a copied covered
directory carries, so an open, a create's parent and a remove's all end on that directory, and a handle on it stays there.

Test: `stalk.served_covered_member`, links to `.`, `..` and `/` that end at the top, for a walk, an open, a create and a
remove, from the root and from the directory held before the mount.

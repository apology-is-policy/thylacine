---
id: fnd-walk-union-r1-f1
type: fnd
round: adt-walk-union-r1
severity: P2
status: fixed
title: "A rename takes its two directories from two mount tables"
surface: [sub-kernel-syscall-dispatch, sub-kernel-stalk]
threatens: [inv-i28]
regression: "stalk.union_changes_under_a_change"
created: 2026-12-31
---
## Prosecution

A rename resolves its two directories one after the other. With a peer thread's mount or unmount in between, the first is
the old table's and the second the new one's. `rename("/p/x", "/p/y")` with one directory at `/p`, and a second one that takes
creates bound before it in that moment: the file goes from the first directory to `y` in the second, and replaces what is
there. Before the change and after it the file would have stayed in its own. Both directories are one server's, so the
question for one device passes. On the host, of 138,911 moments 12,415 answers were of neither state and 2,773 of them were a success in a
wrong directory. The kernel's test knew the case and let it pass. Older than this change, and only for threads of one
Proc, which share the table.

## Disposition

The table counts its edits. A rename reads the count before the first name and once both directories are chosen, and
resolves both names again when it differs, also when the second name was refused. 0 wrong of 90,000 moments on the host. The
test's allowance is gone, and two more legs have a peer that joins a directory and one that changes the other name's mount.

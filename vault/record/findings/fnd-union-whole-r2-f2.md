---
id: fnd-union-whole-r2-f2
type: fnd
round: adt-union-whole-r2
severity: P2
status: fixed
title: "A mount's Linux mark stayed with a path that had left it"
surface: [sub-kernel-stalk]
threatens: [inv-i43]
regression: "stalk.union_marks"
created: 2026-12-31
---
## Prosecution

The resolver set the phenotype when it crossed a marked mount, and round 1 made a union's marked member set it too.
Nothing took it back but a restart. With `[nat, lin]` at one point, `lin` marked and holding a link `sh` to `busybox`, a
name that both have, exec of `sh` ran `nat`'s `busybox`, a native program, as a Linux one: its calls would have been
decoded by the other table. `dir/../busybox` with `dir` in `lin` did the same, and `/viv/bin/libexec/../../../bin/ls` had
always done it without any union.

## Disposition

The trail knows at each crossing what had been gathered there, so after a `..` and
after a link the phenotype is that of the innermost crossing that is left, or what the walk began with. It never gave an
authority (I-43).

Tests: `stalk.pheno_after_dotdot`; `stalk.union_marks`, with a link in the marked member whose target an earlier member has.

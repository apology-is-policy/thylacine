---
id: spec-territory
type: spec
title: "territory.tla"
models: [sub-kernel-territory]
pins: [inv-i1, inv-i3]
cfgs:
  - "territory.cfg -- clean, SYMMETRY Symm: every invariant below, at 2 Procs x 2 Paths x 2 Spoors x 2 covered dirs x 1 Name"
  - "territory_file_point.cfg -- clean, FilePaths = {b}: every mount at the file point b is refused (SYS_MOUNT's Emount)"
  - "territory_file_point_kernel.cfg -- clean, FilePaths = {b}, KERNEL_MOUNTS: mount()'s kernel callers reach b, and an ordered mount there stays plain"
  - "territory_cov_alias.cfg -- clean, COV_MOUNTABLE: a covered directory also mounted at another point"
  - "territory_own.cfg -- clean, OWN_MOUNTS, one Proc, two Spoors: a directory mounted on itself takes the creates"
  - "territory_own_fork.cfg -- clean, OWN_MOUNTS, two Procs, one Spoor"
  - "territory_union.cfg -- clean, UNION_MOUNTS, COV_MOUNTABLE, OWN_MOUNTS: a union as the source, one Proc, one Spoor"
  - "territory_union_two.cfg -- clean, UNION_MOUNTS, one Proc, two Spoors: order among several mounted members"
  - "territory_union_fork.cfg -- clean, UNION_MOUNTS, two Procs"
  - "territory_union_again.cfg -- clean, UNION_MOUNTS, three points: a copy of a copy"
  - "territory_buggy.cfg -- BUGGY_CYCLE: bind without the cycle check; two binds compose into a loop (NoCycle)"
  - "territory_buggy_mount_no_refbump.cfg -- mount adds the entry, skips the ref bump (MountRefcountConsistency)"
  - "territory_buggy_unmount_no_refdrop.cfg -- unmount removes the entry, skips the ref drop (leak)"
  - "territory_buggy_destroy_leak.cfg -- final release clears the mount table without dropping refs"
  - "territory_buggy_chroot_no_refbump.cfg -- chroot stamps root_spoor without the bump or the drop-of-old"
  - "territory_buggy_mount_order.cfg -- an MBEFORE member appended (OrderCorrect)"
  - "territory_buggy_walk_last_hit.cfg -- the union walk returns the last holder (WalkFirstHit)"
  - "territory_buggy_readdir_last_wins.cfg -- the union listing dedups to the last holder (ReaddirDedupFirstWins)"
  - "territory_buggy_create_any_member.cfg -- create ignores MCREATE (CreateTargetCorrect)"
  - "territory_buggy_remove_mcreate.cfg -- remove routed through the create member (RemoveTargetCorrect)"
  - "territory_buggy_union_no_covered.cfg -- the pre-vote union, no covered member (UnionHasCovered)"
  - "territory_buggy_fresh_after_remove.cfg -- a reposition judges freshness after removing the member (CoveredOnlyInUnion)"
  - "territory_buggy_covered_takes_flags.cfg -- the covered member carries the mount's MBEFORE / MCREATE (CoveredIsItsPoint)"
  - "territory_buggy_covered_last.cfg -- a fresh MAFTER puts the new tree ahead of the covered one (CoveredPlacement)"
  - "territory_buggy_unmount_orphans_covered.cfg -- unmount leaves the covered member alone (NoOrphanCovered)"
  - "territory_buggy_self_mount.cfg -- a point's own directory mounted at it as an ordinary member (NoSelfMount)"
  - "territory_buggy_cover_file.cfg -- KERNEL_MOUNTS: an ordered kernel mount at a file point grows a covered member (NoCoveredFile)"
  - "territory_buggy_emount.cfg -- SYS_MOUNT's type check is missing, so a mount reaches the file point (NoMemberAtFile)"
  - "territory_buggy_drop_keeps_mounts.cfg -- the root goes and the mounts stay (DropShedsAll, a property of the step)"
  - "territory_buggy_own_lost.cfg -- an own entry goes with the last other member (OwnStays, a property of the step)"
  - "territory_buggy_own_adds.cfg -- the own entry joins the group it is to replace (CoveredIsItsPoint)"
  - "territory_buggy_own_plain.cfg -- the own entry is installed without MCREATE (CoveredIsItsPoint)"
  - "territory_buggy_own_file.cfg -- an own entry at a file point (NoCoveredFile)"
  - "territory_buggy_mount_cycle.cfg -- a mount asks only whether the source is the point itself (NoMountCycle)"
  - "territory_buggy_union_first_only.cfg -- of a union the first member goes alone, as before vote 247 (UnionGoesWhole, a property of the step)"
  - "territory_buggy_union_reversed.cfg -- MBEFORE puts the members in one by one, so their order turns round (UnionGoesWhole)"
  - "territory_buggy_union_covered_along.cfg -- the covered mark comes along (CoveredIsItsPoint)"
  - "territory_buggy_union_covered_crossed.cfg -- the copy of a covered member is a plain one, and a walk goes on from it (UnionGoesWhole)"
  - "territory_buggy_union_mark_lost.cfg -- the same for the copy of a copy (UnionGoesWhole)"
  - "territory_buggy_union_keeps_mcreate.cfg -- a member's MCREATE comes along (UnionCreateIsTheCalls, a property of the step)"
  - "territory_buggy_union_cycle_first.cfg -- the way back to the point is looked for from the first member alone (NoMountCycle)"
gate: "specs/check-territory.sh -- runs all forty-one, pins the ten clean distinct-state counts, and asserts WHICH invariant each buggy cfg violates (one worker, so the attribution is deterministic). Re-run it for ANY change to a mount-table / root_spoor mutation site (mount, unmount, the reposition arm, chroot, pivot_root, clone, final release) or to the union walk, listing, create or remove selection."
created: 2026-08-01
updated: 2026-12-31
---
## Abstraction

Namespaces are per-Proc function values over abstract paths; Spoors are
opaque names with a modeled refcount. Deliberately beneath the model: what a
mount POINT is (the model keys on an abstract `path`; the impl keys on the
Plan 9 `(dc, devno, qid.path)` triple since stalk-2), the `mp_path` names,
the cwd, and both locks.

Four layers:

- **Bookkeeping.** `refcount` is a SEPARATE variable from the mount table,
  and that separation is the point: keeping the counter independent of the
  cardinality it should equal makes "forgot to bump" and "forgot to drop"
  catchable as a desync rather than true by construction.
- **Unions (UM, 2026-09-02).** `morder[p][pt]` is the ORDERED member sequence
  at a point (`mb` MBEFORE, `mc` MCREATE), and `holds[s]` the names a member
  contains, fixed at Init and explored over every assignment. Walk, readdir,
  create and remove pick members by rule; the selectors are rule pins
  (definitional invariants with a buggy cfg each), not mechanism models.
- **The covered directory (B-1d-u, 2026-09-25).** An MBEFORE / MAFTER mount at
  a directory point hosting no member adds the point's own directory, a `cv`
  member drawn from `CovDirs` (disjoint from `Spoors`), in Plan 9's order.
  `FilePaths` are points that are not directories. Every source in the model
  is a directory, so since the 2026-09-25 Emount votes no EL0 mount reaches a
  file point (`EmountOK` guards `MountBefore` / `MountAfter` / `MountRepl`;
  `NoMemberAtFile`). A file mounted over a file, which `SYS_MOUNT` accepts
  with `MREPL` alone, sits beneath the model. `KERNEL_MOUNTS` models
  `mount()`'s kernel callers instead, which that check does not cover: their
  ordered mounts reach a file point and stay plain, because `starts_union`
  requires `QTDIR` on the point (`CovGuard`; `NoCoveredFile`).
  `unioned` is a history variable: it separates a union that lost its covered
  member from an MREPL group that never had one, which look alike in `morder`
  alone. `COV_MOUNTABLE` lets a covered directory also be mounted elsewhere.
- **A union as the source (vote 247, 2026-12-31).** `MountUnion` takes every member of one point to another; `sf` marks the copy of a
  covered member (MSELF). `Stand` is the directory a member leads to: through the mounts on it, or, for a covered member and an
  `sf` copy, itself. So a selection answers with a directory and not with a member, and what a copy without the mark would do shows.
  Room is not modeled: a mount that finds none changes nothing.

`SYMMETRY Symm` (Procs, Spoors) reduces the three large clean cfgs
(`territory`, `territory_file_point`, `territory_file_point_kernel`); the comment
at `Symm` argues its soundness (the one CHOOSE over model values ranges over
`[Paths -> CovDirs]`, which neither permutation touches). The buggy cfgs stay
unreduced, so their traces read directly.

## Action-site map

| Spec action | Impl |
|---|---|
| `Init` | `territory_init` / `territory_alloc` (via `territory_init_fields`) |
| `Bind` / `Unbind` | `bind` / `unbind` — the DEAD table (see below) |
| `MountBefore` / `MountAfter` | `mount`'s MBEFORE link-at-the-point's-front / append arms (`mount_link`); `starts_union` plus the two `mount_link` calls place the covered entry, MCOVERED alone; their `EmountOK` guard (and `MountRepl`'s) is `sys_mount_for_proc`'s type check (`-T_E_NOTDIR`), and `CovGuard` is `starts_union`'s `QTDIR` conjunct |
| `MountRepl` | `mount`'s MREPL arm (replace the whole group, covered entry included) |
| `MountUnion` | `mount` with a handle on a union (`group`): `mount_copy_flags` gives each copy its marks, `mount_put` places it, the last member first for MBEFORE |
| `MountOwn` | `mount`'s own entry (`own`): a directory on itself with `MREPL\|MCREATE` |
| `MountOK` | `would_create_mount_cycle`, once for all members of a union |
| `Reposition` | `mount`'s #219 / F6 reposition arm: an existing member moves, and no covered entry is added |
| `Unmount` | `unmount`'s unlink + the deferred release (`mount_dead_release`: `path_unref`, `spoor_clunk`, the frees); the covered entry is never removed by name and leaves with the last mounted member |
| `Chroot` | `territory_chroot` AND `territory_pivot_root` — the same state transition under two preconditions |
| `DropRoot` | `territory_drop_root`, from `proc_confine` on a child nobody can reach yet: the root and every mount go, with their references |
| `ForkClone` | `territory_clone` (mount refs + root ref; the `mp_path` and `dot_path` copies are beneath the model) |
| `WalkSel` / `ReaddirSel` / `CreateSel` / `RemoveSel` | `kernel/stalk.c`'s union walk, the union readdir merge, `stalk_union_create_member` and `stalk_union_member_holding` |
| `BuggyDestroyLeak` | the counterexample to `territory_unref`'s final-release loop |

The covered member itself is crossed by `stalk_cross_src`, which clones it
without crossing into its own mount. `Stand` says so for the selections; that the mark stays with whoever stands there
(`CITSELF`: a handle, a root, a `..`) is beneath the model, and the `stalk.union_covered_*` and `stalk.union_elsewhere*` tests carry it.

## Known gaps

**`NoCycle` models the dead table.** It ranges
over `bindings`, and at v1.0 nothing populates `binds[]` — no `SYS_BIND`
exists and `bind()` has no production caller (see [[sub-kernel-territory]]
Caveats). The live graph's property is `NoMountCycle`, since 2026-12-31 ([[seam-mount-graph-unmodeled]], closed), with
`NoSelfMount` as its shortest case. A mount point below a member's root, and a member that is a directory below another
point's, are beneath the model: its directories are roots.

**Isolation is structural, not a state invariant.** [[inv-i1]] is encoded by
the data model — every action touches one Proc's slot — so a buggy variant
that updated two Procs in one step would need a temporal property to catch.
When RFNAMEG lands ([[seam-rfnameg-shared-territory]]) the sharing becomes
real and Isolation must become a checked invariant.

**What a Proc without a root may do is not modeled.** `DropRoot` says that nothing of the parent's
namespace stays. That the Proc runs no file as code, makes no child and ends with its parent is the
Proc's (`PROC_FLAG_CONFINED`, [[sub-kernel-proc]]), and its tests are `spawn_root.*`.

**Neither lock is modeled.** `ns_lock` and `dot_lock` serialize what the model
treats as atomic actions. The RW-4 SA-F1 race ([[fnd-rw4-sa-f1]]) — a peer
thread freeing a Spoor mid-read — is invisible here precisely because the
model's steps are atomic by construction. Prose plus [[gate-smp]] carry that
half.

**Two of `CoveredIsItsPoint`'s three clauses hold by construction.** At most
one covered member, and it is the point's own directory: `CovMember` is the
only builder, it names `Covered[pt]`, and the clean model calls it only at a
fresh point. `BUGGY_COVERED_TAKES_FLAGS` fails the third clause (never MBEFORE
or MCREATE); the kernel test `territory_mount.union_keeps_covered` pins all
three at runtime. (The buggy cfg was added at holotype round 3's close of B-1d,
when pairing each buggy cfg with its invariant showed this one had none.)

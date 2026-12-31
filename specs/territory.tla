---- MODULE territory ----
(***************************************************************************)
(* Thylacine territory — P2-E + P5-attach-mount + UM (union mounts) spec. *)
(*                                                                         *)
(* Models the Plan 9 territory primitives — `bind` + `mount` + the         *)
(* corresponding cycle-freedom + isolation + mount-refcount invariants per *)
(* ARCHITECTURE.md §9.1 + §9.6 + §28 I-1 (territory operations don't       *)
(* affect other procs' territories) + I-3 (mount points form a DAG, never  *)
(* a cycle) + the mount-lifecycle invariants from §9.6.6 — AND, since the  *)
(* union-mounts arc (UM, 2026-09-02), the union WALK / READDIR / CREATE /   *)
(* ORDERING semantics that ARCH §9.6 (line 1785) declares but the v1.0     *)
(* walk never grew.                                                        *)
(*                                                                         *)
(* State layers:                                                           *)
(*                                                                         *)
(*   bindings: the bind graph. `bindings[p][dst]` is the SET of source     *)
(*   paths bound at `dst` in proc p's territory. Plan 9 `bind(old, new)`   *)
(*   makes `old`'s contents visible at `new`; we model `new`'s binding     *)
(*   LIST since unions stack multiple bindings at one mount point. Walking *)
(*   `dst` yields each `src \in bindings[p][dst]`. NoCycle guards it.      *)
(*                                                                         *)
(*   morder: the ORDERED mount table (UM). `morder[p][pt]` is a SEQUENCE   *)
(*   of member records `[s |-> Spoor, mb |-> BOOLEAN, mc |-> BOOLEAN]`     *)
(*   grafted at mount point `pt` in proc p's territory, IN DECLARED SEARCH *)
(*   ORDER (index 1 searched first). This REPLACES the prior unordered     *)
(*   `mounts` set: the union walk needs order, and one representation      *)
(*   avoids a set/seq consistency gap. Per ARCH §9.6, every filesystem     *)
(*   entity is a Spoor; mount grafts one at a point. `mb` records that the *)
(*   member was mounted MBEFORE (else MAFTER); `mc` records MCREATE.       *)
(*   MBEFORE prepends (searched earlier), MAFTER appends, MREPL replaces   *)
(*   the whole sequence with a single member.                              *)
(*                                                                         *)
(*   THE COVERED DIRECTORY (Plan 9 cmount's `old`; operator vote           *)
(*   2026-09-24). An MBEFORE / MAFTER mount at a point that hosts NO       *)
(*   member makes a union of the new tree AND the directory it covers:     *)
(*   `cv` members. MBEFORE gives <<new, covered>>, MAFTER <<covered,       *)
(*   new>>; later MBEFOREs go in front, later MAFTERs behind. MREPL        *)
(*   replaces the covered member with the rest; a flagless mount, which    *)
(*   appends like MAFTER, never adds one (Plan 9 has no such mount: its    *)
(*   flag 0 is MREPL). The covered member is never unmounted by name, and  *)
(*   leaves with the last member mounted there. `Covered[pt]` is pt's own  *)
(*   directory, drawn from CovDirs (disjoint from Spoors, so every Spoor   *)
(*   pairing of the pre-vote model is still explored); COV_MOUNTABLE lets  *)
(*   a covered directory ALSO be mounted elsewhere (aliasing), while       *)
(*   mounting it at its OWN point stays refused -- the self-mount I-3      *)
(*   forbids (kernel/territory.c would_create_mount_cycle).                *)
(*                                                                         *)
(*   A PERSON'S OWN ENTRY (operator votes 2026-12-26, 2026-12-29). MREPL   *)
(*   with MCREATE of a point's own directory at the point (MountOwn) is    *)
(*   the one mount of a directory on itself that is taken: it replaces the *)
(*   group with the point's own directory, as a member that takes creates  *)
(*   (`cv` and `mc`). A later MAFTER then gives <<own, new>>, so what a    *)
(*   person makes there comes before the system's. It is no edge of the    *)
(*   mount graph: like the covered member it is never crossed. Somebody    *)
(*   mounted it, so it does not leave with the last other member, only by  *)
(*   an unmount of its own once it stands alone (OwnStays). OWN_MOUNTS     *)
(*   lets the clean runs of before keep their state counts.                *)
(*                                                                         *)
(*   A UNION AS THE SOURCE (operator vote 2026-12-31, vote 247; Plan 9     *)
(*   cmount, "copy a union when binding it onto a directory"). A mount whose*)
(*   source is a handle on the union at `q` takes every member of `q` along,*)
(*   in its order (MountUnion). MCREATE is the call's and goes to the first.*)
(*   The copy of a covered member is no covered member: it stands at another*)
(*   point. It carries `sf` instead (MSELF): the directory itself, never what*)
(*   is mounted on it. A plain copy would lead a walk back to `q` and from *)
(*   there to q's first member, so q's own files would be missing at the copy*)
(*   (BUGGY_UNION_COVERED_CROSSED). UNION_MOUNTS lets the clean runs of    *)
(*   before keep their state counts, and BIND_MOVES takes the dead bind table*)
(*   out of the runs that are about unions.                                *)
(*                                                                         *)
(*   THE MOUNT GRAPH. A member that is not covered is an edge from its     *)
(*   point's own directory to the member (MStep). A mount whose source, or *)
(*   any member of the union that is its source, leads back to the point is*)
(*   refused (MountOK; would_create_mount_cycle), so the graph stays without*)
(*   a cycle (NoMountCycle) and a walk that crosses mounts ends (Stand). A *)
(*   member with `sf` counts as an edge though no walk goes on from it.    *)
(*                                                                         *)
(*   FilePaths: the points that are NOT directories. Every source here is  *)
(*   a directory, so SYS_MOUNT's type check (Plan 9's Emount, the          *)
(*   2026-09-25 vote) refuses every mount at a file point (EmountOK;       *)
(*   NoMemberAtFile). A file mounted over a file (MREPL only) sits beneath *)
(*   the model. KERNEL_MOUNTS models mount()'s kernel callers instead,     *)
(*   which that check does not cover: their ordered mounts reach a file    *)
(*   point and stay plain, because territory.c's starts_union requires     *)
(*   QTDIR on the point (CovGuard; NoCoveredFile).                         *)
(*                                                                         *)
(*   unioned: a HISTORY variable. unioned[p][pt] is "union" iff pt's group *)
(*   was started by an MBEFORE / MAFTER mount at a fresh point and has not *)
(*   since been replaced (MREPL) or emptied, "own" iff it was started by   *)
(*   MountOwn, else "no". It lets the invariants tell a union that lost    *)
(*   its covered member from an MREPL group that never had one -- the two  *)
(*   look alike in morder alone.                                           *)
(*                                                                         *)
(*   holds: member CONTENTS. `holds[s]` is the set of component Names the  *)
(*   directory-Spoor s contains. Fixed at Init (a member's contents don't  *)
(*   change in this model) and explored over all assignments for coverage. *)
(*   Drives the union walk (first member holding the name) and readdir     *)
(*   (merge + dedup).                                                      *)
(*                                                                         *)
(*   root_spoor: name-resolution root per proc (SYS_WALK_OPEN spoor_fd==-1 *)
(*   sentinel). NONE before the first Chroot. Contributes one refcount.    *)
(*                                                                         *)
(*   refcount: per-Spoor kernel refcount = member occurrences across all   *)
(*   morder sequences + root_spoor contributions. MountRefcountConsistency *)
(*   relates it to the true count.                                         *)
(*                                                                         *)
(* Isolation (I-1) is structural: morder[p] / bindings[p] for p # q are   *)
(* independent function values; no action updates two procs' slots at once.*)
(* RFNAMEG-shared territories are NOT modeled (v1.0 impl: rfork extincts   *)
(* on non-RFPROC flags).                                                   *)
(*                                                                         *)
(* Union semantics (UM — the new load-bearing content of this arc):        *)
(*   - WalkSel(p, pt, nm)   — the member walk `pt/nm` resolves to: the     *)
(*                            FIRST member (declared order) whose holds     *)
(*                            contains nm, else NONE. WalkFirstHit proves   *)
(*                            it is the earliest holder. BUGGY_WALK_LAST_   *)
(*                            HIT selects the last holder -> counterexample.*)
(*   - ReaddirSel(p, pt)    — the union directory listing: one <<nm, mbr>> *)
(*                            per name held by ANY member, mbr = the FIRST  *)
(*                            holder (Plan 9 dedup, first-member-wins).     *)
(*                            ReaddirDedupFirstWins proves it. BUGGY_       *)
(*                            READDIR_LAST_WINS keeps the last holder.      *)
(*   - CreateSel(p, pt)     — where a create at the union lands: the FIRST  *)
(*                            member with mc=TRUE (MCREATE), else NONE      *)
(*                            (no writable member -> create fails, never    *)
(*                            silently in a read-only member). BUGGY_       *)
(*                            CREATE_ANY_MEMBER picks the first member      *)
(*                            regardless of mc.                             *)
(*   - OrderCorrect         — every MBEFORE member precedes every MAFTER    *)
(*                            member in the sequence. BuggyMountOrder       *)
(*                            appends an MBEFORE member -> violated.        *)
(*                                                                         *)
(* Mount lifecycle (§9.6.6):                                               *)
(*   - MountBefore/After/Repl(p, s, pt, mc) — graft s at pt; bump          *)
(*     refcount[s] (Repl first drops the replaced members' refs).          *)
(*   - Unmount(p, s, pt)     — remove member s at pt; drop refcount[s]; a  *)
(*     covered member left alone goes with it.                              *)
(*   - Reposition(p, s, pt, before, mc) — UM-8 F6: re-mounting an EXISTING  *)
(*     member with MBEFORE / MAFTER MOVES it. The point was not fresh, so   *)
(*     no covered member is added -- freshness is judged BEFORE the move    *)
(*     removes s (BUGGY_FRESH_AFTER_REMOVE judges it after).                *)
(*   - ForkClone(parent,child)— deep-copy morder[parent]; bump refcount    *)
(*                              per cloned member + cloned root.            *)
(*   - DropRoot(p)            — the spawn with no root: every mount and the *)
(*                              root go, with their references.            *)
(*   - BuggyDestroyLeak(p)    — clears morder[p] WITHOUT dropping refs.     *)
(*                                                                         *)
(* Buggy-config matrix (executable documentation per CLAUDE.md spec-first  *)
(* policy):                                                                *)
(*   territory.cfg                       all flags FALSE — invariants hold. *)
(*                                       SYMMETRY Symm (Procs, Spoors).    *)
(*   territory_buggy.cfg                 BUGGY_CYCLE — cyclic bind graph.    *)
(*   territory_buggy_mount_no_refbump.cfg BUGGY_MOUNT_NO_REFBUMP.           *)
(*   territory_buggy_unmount_no_refdrop.cfg BUGGY_UNMOUNT_NO_REFDROP.       *)
(*   territory_buggy_destroy_leak.cfg    BUGGY_DESTROY_LEAK.                *)
(*   territory_buggy_chroot_no_refbump.cfg BUGGY_CHROOT_NO_REFBUMP.         *)
(*   territory_buggy_mount_order.cfg     BUGGY_MOUNT_ORDER — MBEFORE after  *)
(*                                       MAFTER; OrderCorrect fails.        *)
(*   territory_buggy_walk_last_hit.cfg   BUGGY_WALK_LAST_HIT — walk returns *)
(*                                       the last holder; WalkFirstHit fails.*)
(*   territory_buggy_readdir_last_wins.cfg BUGGY_READDIR_LAST_WINS — dedup  *)
(*                                       keeps the last holder; fails.      *)
(*   territory_buggy_create_any_member.cfg BUGGY_CREATE_ANY_MEMBER — create *)
(*                                       ignores MCREATE; CreateTargetCorrect*)
(*                                       fails.                             *)
(*   territory_buggy_remove_mcreate.cfg  BUGGY_REMOVE_MCREATE_MEMBER —      *)
(*                                       RemoveTargetCorrect fails.         *)
(*   territory_buggy_union_no_covered.cfg BUGGY_UNION_NO_COVERED — the      *)
(*                                       pre-vote union (no covered member);*)
(*                                       UnionHasCovered fails.             *)
(*   territory_buggy_covered_last.cfg    BUGGY_COVERED_LAST — a fresh MAFTER*)
(*                                       puts the new tree AHEAD of the     *)
(*                                       covered one; CoveredPlacement fails.*)
(*   territory_buggy_unmount_orphans_covered.cfg BUGGY_UNMOUNT_ORPHANS_     *)
(*                                       COVERED — NoOrphanCovered fails.   *)
(*   territory_buggy_self_mount.cfg      BUGGY_SELF_MOUNT — a point's own   *)
(*                                       directory mounted at it as an      *)
(*                                       ordinary member; NoSelfMount fails.*)
(*   territory_buggy_fresh_after_remove.cfg BUGGY_FRESH_AFTER_REMOVE — an   *)
(*                                       MREPL group grows a covered member *)
(*                                       on reposition; CoveredOnlyInUnion  *)
(*                                       fails.                             *)
(*   territory_cov_alias.cfg             clean, COV_MOUNTABLE: a covered    *)
(*                                       directory mounted at another point,*)
(*                                       and <<MBEFORE, covered, MAFTER>>.  *)
(*   territory_buggy_cover_file.cfg      BUGGY_COVER_FILE, KERNEL_MOUNTS --*)
(*                                       an ordered kernel mount at a file *)
(*                                       point grows a covered member;     *)
(*                                       NoCoveredFile fails.              *)
(*   territory_buggy_emount.cfg          BUGGY_EMOUNT -- SYS_MOUNT lets a  *)
(*                                       mount reach a file point;         *)
(*                                       NoMemberAtFile fails.             *)
(*   territory_file_point.cfg            clean, FilePaths = {b}: every     *)
(*                                       mount at b is refused.            *)
(*   territory_file_point_kernel.cfg     clean, FilePaths = {b},           *)
(*                                       KERNEL_MOUNTS: ordered mounts at b*)
(*                                       stay plain.                       *)
(*   territory_buggy_covered_takes_flags.cfg BUGGY_COVERED_TAKES_FLAGS --  *)
(*                                       the covered member carries the    *)
(*                                       mount's MBEFORE / MCREATE;        *)
(*                                       CoveredIsItsPoint fails.          *)
(*   territory_buggy_drop_keeps_mounts.cfg BUGGY_DROP_KEEPS_MOUNTS -- the  *)
(*                                       root goes and the mounts stay;    *)
(*                                       DropShedsAll fails.               *)
(*   territory_own.cfg                   clean, OWN_MOUNTS, one Proc, two  *)
(*                                       Spoors.                           *)
(*   territory_own_fork.cfg              clean, OWN_MOUNTS, two Procs, one *)
(*                                       Spoor.                            *)
(*   territory_buggy_own_lost.cfg        BUGGY_OWN_LOST -- an own entry    *)
(*                                       goes with the last other member,  *)
(*                                       as a covered one does; OwnStays   *)
(*                                       fails.                            *)
(*   territory_buggy_own_adds.cfg        BUGGY_OWN_ADDS -- the own entry   *)
(*                                       joins the group it is to replace; *)
(*                                       CoveredIsItsPoint fails.          *)
(*   territory_buggy_own_plain.cfg       BUGGY_OWN_PLAIN -- the own entry  *)
(*                                       is installed without MCREATE;     *)
(*                                       CoveredIsItsPoint fails.          *)
(*   territory_buggy_own_file.cfg        BUGGY_OWN_FILE -- an own entry at *)
(*                                       a file point; NoCoveredFile fails.*)
(*   territory_buggy_mount_cycle.cfg     BUGGY_MOUNT_CYCLE -- a mount asks *)
(*                                       only whether the source is the point*)
(*                                       itself; NoMountCycle fails.       *)
(*   territory_union.cfg                 clean, UNION_MOUNTS, COV_MOUNTABLE,*)
(*                                       OWN_MOUNTS: one Proc, one Spoor.  *)
(*   territory_union_two.cfg             clean, UNION_MOUNTS: one Proc, two*)
(*                                       Spoors.                           *)
(*   territory_union_fork.cfg            clean, UNION_MOUNTS: two Procs.   *)
(*   territory_union_again.cfg           clean, UNION_MOUNTS, three points:*)
(*                                       a copy of a copy.                 *)
(*   territory_buggy_union_first_only.cfg BUGGY_UNION_FIRST_ONLY -- the    *)
(*                                       first member goes alone, as before*)
(*                                       the vote; UnionGoesWhole fails.   *)
(*   territory_buggy_union_reversed.cfg  BUGGY_UNION_REVERSED -- MBEFORE   *)
(*                                       puts the members in one by one, so*)
(*                                       their order turns round;          *)
(*                                       UnionGoesWhole fails.             *)
(*   territory_buggy_union_covered_along.cfg BUGGY_UNION_COVERED_ALONG --  *)
(*                                       the covered mark comes along;     *)
(*                                       CoveredIsItsPoint fails.          *)
(*   territory_buggy_union_covered_crossed.cfg BUGGY_UNION_COVERED_CROSSED *)
(*                                       -- the copy of a covered member is*)
(*                                       a plain one; UnionGoesWhole fails.*)
(*   territory_buggy_union_mark_lost.cfg BUGGY_UNION_MARK_LOST -- the same *)
(*                                       for the copy of a copy.           *)
(*   territory_buggy_union_keeps_mcreate.cfg BUGGY_UNION_KEEPS_MCREATE --  *)
(*                                       a member's MCREATE comes along;   *)
(*                                       UnionCreateIsTheCalls fails.      *)
(*   territory_buggy_union_cycle_first.cfg BUGGY_UNION_CYCLE_FIRST -- the  *)
(*                                       way back to the point is looked   *)
(*                                       for from the first member alone;  *)
(*                                       NoMountCycle fails.               *)
(*                                                                         *)
(* See ARCHITECTURE.md §9 (territory) + §9.6 (mount + union) + §28 I-1,I-3.*)
(***************************************************************************)
EXTENDS Naturals, FiniteSets, Sequences, TLC

CONSTANTS
    Procs,                     \* set of process identifiers
    Paths,                     \* set of path identifiers (bind nodes + mount points)
    Spoors,                    \* set of Spoor (member / source) identifiers
    CovDirs,                   \* each Path's own directory (the covered member)
    FilePaths,                 \* the points that are not directories
    Names,                     \* set of component names (for union walk / readdir)
    COV_MOUNTABLE,             \* a covered directory may be mounted elsewhere
    KERNEL_MOUNTS,             \* the mounts are mount()'s kernel callers
    OWN_MOUNTS,                \* a directory may be mounted on itself to take creates
    UNION_MOUNTS,              \* a mount may have a union as its source
    BIND_MOVES,                \* the bind table moves too
    BUGGY_CYCLE,               \* BuggyBind skips cycle check
    BUGGY_MOUNT_NO_REFBUMP,    \* BuggyMount skips refcount bump
    BUGGY_UNMOUNT_NO_REFDROP,  \* BuggyUnmount skips refcount drop
    BUGGY_DESTROY_LEAK,        \* BuggyDestroy clears morder[p] w/o ref drop
    BUGGY_CHROOT_NO_REFBUMP,   \* BuggyChroot stamps root w/o ref adjust
    BUGGY_MOUNT_ORDER,         \* BuggyMountOrder appends an MBEFORE member
    BUGGY_WALK_LAST_HIT,       \* WalkSel returns the LAST holder
    BUGGY_READDIR_LAST_WINS,   \* ReaddirSel dedups to the LAST holder
    BUGGY_CREATE_ANY_MEMBER,   \* CreateSel ignores MCREATE (first member)
    BUGGY_REMOVE_MCREATE_MEMBER,\* RemoveSel picks the MCREATE member, not the holder
    BUGGY_UNION_NO_COVERED,    \* a fresh MBEFORE/MAFTER omits the covered member
    BUGGY_COVERED_LAST,        \* a fresh MAFTER puts the new tree ahead of it
    BUGGY_UNMOUNT_ORPHANS_COVERED, \* unmount leaves the covered member alone
    BUGGY_SELF_MOUNT,          \* a point's own directory mounted at it
    BUGGY_FRESH_AFTER_REMOVE,  \* reposition judges freshness after removing s
    BUGGY_COVER_FILE,          \* a file point grows a covered member
    BUGGY_EMOUNT,              \* SYS_MOUNT's type check is missing
    BUGGY_COVERED_TAKES_FLAGS, \* the covered member takes the mount's flags
    BUGGY_DROP_KEEPS_MOUNTS,   \* a dropped root leaves the mounts in place
    BUGGY_OWN_LOST,            \* an own entry leaves with the last other member
    BUGGY_OWN_ADDS,            \* an own entry joins the group instead of replacing it
    BUGGY_OWN_PLAIN,           \* an own entry takes no creates
    BUGGY_OWN_FILE,            \* an own entry at a file point
    BUGGY_MOUNT_CYCLE,         \* a mount refuses only the point itself as source
    BUGGY_UNION_FIRST_ONLY,    \* a union's first member goes alone
    BUGGY_UNION_REVERSED,      \* MBEFORE turns a union's order round
    BUGGY_UNION_COVERED_ALONG, \* the covered mark comes along
    BUGGY_UNION_COVERED_CROSSED, \* the copy of a covered member is crossed
    BUGGY_UNION_MARK_LOST,     \* the copy of such a copy is crossed
    BUGGY_UNION_KEEPS_MCREATE, \* a member's MCREATE comes along
    BUGGY_UNION_CYCLE_FIRST    \* the way back is looked for from the first alone

ASSUME Cardinality(Procs) >= 1
ASSUME Cardinality(Paths) >= 2
ASSUME Cardinality(Spoors) >= 1
ASSUME Cardinality(Names) >= 1
ASSUME BUGGY_CYCLE \in BOOLEAN
ASSUME BUGGY_MOUNT_NO_REFBUMP \in BOOLEAN
ASSUME BUGGY_UNMOUNT_NO_REFDROP \in BOOLEAN
ASSUME BUGGY_DESTROY_LEAK \in BOOLEAN
ASSUME BUGGY_CHROOT_NO_REFBUMP \in BOOLEAN
ASSUME BUGGY_MOUNT_ORDER \in BOOLEAN
ASSUME BUGGY_WALK_LAST_HIT \in BOOLEAN
ASSUME BUGGY_READDIR_LAST_WINS \in BOOLEAN
ASSUME BUGGY_CREATE_ANY_MEMBER \in BOOLEAN
ASSUME BUGGY_REMOVE_MCREATE_MEMBER \in BOOLEAN
ASSUME BUGGY_UNION_NO_COVERED \in BOOLEAN
ASSUME BUGGY_COVERED_LAST \in BOOLEAN
ASSUME BUGGY_UNMOUNT_ORPHANS_COVERED \in BOOLEAN
ASSUME BUGGY_SELF_MOUNT \in BOOLEAN
ASSUME BUGGY_FRESH_AFTER_REMOVE \in BOOLEAN
ASSUME BUGGY_COVER_FILE \in BOOLEAN
ASSUME BUGGY_EMOUNT \in BOOLEAN
ASSUME BUGGY_COVERED_TAKES_FLAGS \in BOOLEAN
ASSUME BUGGY_DROP_KEEPS_MOUNTS \in BOOLEAN
ASSUME COV_MOUNTABLE \in BOOLEAN
ASSUME KERNEL_MOUNTS \in BOOLEAN
ASSUME OWN_MOUNTS \in BOOLEAN
ASSUME BUGGY_OWN_LOST \in BOOLEAN
ASSUME BUGGY_OWN_ADDS \in BOOLEAN
ASSUME BUGGY_OWN_PLAIN \in BOOLEAN
ASSUME BUGGY_OWN_FILE \in BOOLEAN
ASSUME UNION_MOUNTS \in BOOLEAN
ASSUME BIND_MOVES \in BOOLEAN
ASSUME BUGGY_MOUNT_CYCLE \in BOOLEAN
ASSUME BUGGY_UNION_FIRST_ONLY \in BOOLEAN
ASSUME BUGGY_UNION_REVERSED \in BOOLEAN
ASSUME BUGGY_UNION_COVERED_ALONG \in BOOLEAN
ASSUME BUGGY_UNION_COVERED_CROSSED \in BOOLEAN
ASSUME BUGGY_UNION_MARK_LOST \in BOOLEAN
ASSUME BUGGY_UNION_KEEPS_MCREATE \in BOOLEAN
ASSUME BUGGY_UNION_CYCLE_FIRST \in BOOLEAN
\* Every source is a directory, so a file point's own object may not be one.
ASSUME ~COV_MOUNTABLE \/ FilePaths = {}
ASSUME Cardinality(CovDirs) >= Cardinality(Paths)
ASSUME CovDirs \cap Spoors = {}
ASSUME FilePaths \subseteq Paths

(***************************************************************************)
(* NONE — sentinel for "no value" (a Proc's un-pivoted root_spoor, or a    *)
(* walk/readdir/create with no matching member). A string, guaranteed      *)
(* distinct from the symbolic Spoor model values (s1, s2, ...).            *)
(***************************************************************************)
NONE == "NONE"

(***************************************************************************)
(* Dirs: everything a member can be. Covered[pt]: pt's own directory, one  *)
(* per point (a fixed injection; CHOOSE is deterministic under TLC). Srcs: *)
(* what a mount may graft.                                                 *)
(***************************************************************************)
Dirs == Spoors \cup CovDirs
Covered == CHOOSE f \in [Paths -> CovDirs] :
               \A x, y \in Paths : x # y => f[x] # f[y]
Srcs == IF COV_MOUNTABLE THEN Dirs ELSE Spoors
(* The point whose own directory d is, else NONE.                          *)
PointOf == [d \in Dirs |-> IF \E x \in Paths : Covered[x] = d
                           THEN CHOOSE x \in Paths : Covered[x] = d ELSE NONE]

(***************************************************************************)
(* A mount-table member: the grafted directory `s`, `mb` = mounted MBEFORE *)
(* (else MAFTER), `mc` = MCREATE (creates may land here), `cv` = the       *)
(* point's own directory (never mb; mc only in an own entry, MountOwn),    *)
(* `sf` = the copy of another point's covered member (MSELF; MountUnion).  *)
(***************************************************************************)
Member == [s : Dirs, mb : BOOLEAN, mc : BOOLEAN, cv : BOOLEAN, sf : BOOLEAN]
Kinds == {"no", "union", "own"}
Hows == {"repl", "before", "after"}

VARIABLES
    bindings,      \* [Procs -> [Paths -> SUBSET Paths]]
    morder,        \* [Procs -> [Paths -> Seq(Member)]]  — ordered mount table
    root_spoor,    \* [Procs -> Spoors \cup {NONE}]
    refcount,      \* [Dirs -> Nat]
    holds,         \* [Dirs -> SUBSET Names]  — member contents (fixed at Init)
    unioned        \* [Procs -> [Paths -> Kinds]]  — history (see header)

vars == <<bindings, morder, root_spoor, refcount, holds, unioned>>

TypeOk ==
    /\ bindings \in [Procs -> [Paths -> SUBSET Paths]]
    /\ morder \in [Procs -> [Paths -> Seq(Member)]]
    /\ root_spoor \in [Procs -> Spoors \cup {NONE}]
    /\ refcount \in [Dirs -> Nat]
    /\ holds \in [Dirs -> SUBSET Names]
    /\ unioned \in [Procs -> [Paths -> Kinds]]

(***************************************************************************)
(* Set min / max over naturals (TLA+ has no built-ins).                    *)
(***************************************************************************)
SetMin(S) == CHOOSE x \in S : \A y \in S : x <= y
SetMax(S) == CHOOSE x \in S : \A y \in S : x >= y

(***************************************************************************)
(* Member helpers over morder[p][pt].                                      *)
(***************************************************************************)
MemberSpoors(p, pt) == { morder[p][pt][i].s : i \in DOMAIN morder[p][pt] }
HasMember(p, pt, s) == \E i \in DOMAIN morder[p][pt] : morder[p][pt][i].s = s

(***************************************************************************)
(* Reachable(p, S) — transitive closure of S through proc p's bind graph.  *)
(***************************************************************************)
RECURSIVE ReachableImpl(_, _)
ReachableImpl(p, S) ==
    LET S2 == S \cup UNION { bindings[p][y] : y \in S }
    IN  IF S2 = S THEN S ELSE ReachableImpl(p, S2)

Reachable(p, S) == ReachableImpl(p, S)

WouldCreateCycle(p, src, dst) ==
    \/ src = dst
    \/ dst \in Reachable(p, {src})

(***************************************************************************)
(* MountEntriesForSpoor(s) — (p, pt) pairs where s is a member. Cardinality*)
(* gives the true mount-contribution count for refcount[s].                *)
(***************************************************************************)
MountEntriesForSpoor(s) ==
    { pair \in Procs \X Paths : HasMember(pair[1], pair[2], s) }

(***************************************************************************)
(* The mount graph of p. MStep(p, d): where a walk that stands on the      *)
(* directory d can be led by a mount. MReach: the closure. MountOK: none of*)
(* the sources leads back to pt's own directory (nor is it).               *)
(***************************************************************************)
MStep(p, d) ==
    IF PointOf[d] = NONE THEN {}
    ELSE { morder[p][PointOf[d]][i].s :
             i \in { j \in DOMAIN morder[p][PointOf[d]] : ~morder[p][PointOf[d]][j].cv } }

RECURSIVE MReach(_, _)
MReach(p, S) ==
    LET S2 == S \cup UNION { MStep(p, d) : d \in S }
    IN  IF S2 = S THEN S ELSE MReach(p, S2)

MountOK(p, S, pt) ==
    Covered[pt] \notin (IF BUGGY_MOUNT_CYCLE THEN S ELSE MReach(p, S))

(***************************************************************************)
(* Fresh(p, pt): nothing is mounted at pt (Plan 9 cmount's `m == nil`).    *)
(* DirPoint(pt): pt is a directory. EmountOK(pt): a mount at pt passes     *)
(* SYS_MOUNT's type check -- only at a directory, since every source is    *)
(* one, unless the mounts are the kernel's own (KERNEL_MOUNTS) or the      *)
(* check is missing (BUGGY_EMOUNT). CovGuard(pt): a union can start at     *)
(* pt (starts_union's QTDIR conjunct; BUGGY_COVER_FILE drops it).          *)
(* CovMember(pt, before, mc): pt's covered member, added by an MBEFORE     *)
(* (before) or MAFTER mount with MCREATE mc. It carries neither flag:      *)
(* the kernel installs it MCOVERED alone (BUGGY_COVERED_TAKES_FLAGS        *)
(* copies both). CovAdded: whether an MBEFORE / MAFTER mount at pt adds    *)
(* it now.                                                                 *)
(***************************************************************************)
Fresh(p, pt) == morder[p][pt] = << >>
DirPoint(pt) == pt \notin FilePaths
EmountOK(pt) == DirPoint(pt) \/ KERNEL_MOUNTS \/ BUGGY_EMOUNT
CovGuard(pt) == DirPoint(pt) \/ BUGGY_COVER_FILE
CovMember(pt, before, mc) ==
    [s |-> Covered[pt], mb |-> before /\ BUGGY_COVERED_TAKES_FLAGS,
     mc |-> mc /\ BUGGY_COVERED_TAKES_FLAGS, cv |-> TRUE, sf |-> FALSE]
NewMember(s, before, mc) == [s |-> s, mb |-> before, mc |-> mc, cv |-> FALSE, sf |-> FALSE]
CovAdded(p, pt) == Fresh(p, pt) /\ CovGuard(pt) /\ ~BUGGY_UNION_NO_COVERED

(***************************************************************************)
(* Placed(p, s, pt, before, mc): the sequence an MBEFORE (before) or MAFTER*)
(* mount of s leaves at pt.                                                *)
(***************************************************************************)
Placed(p, s, pt, before, mc) ==
    LET nm == NewMember(s, before, mc)
    IN  IF CovAdded(p, pt)
        THEN IF before \/ BUGGY_COVERED_LAST THEN <<nm, CovMember(pt, before, mc)>>
             ELSE <<CovMember(pt, before, mc), nm>>
        ELSE IF before THEN <<nm>> \o morder[p][pt]
             ELSE Append(morder[p][pt], nm)

(***************************************************************************)
(* The refcount after grafting s at pt: s's ref, plus the covered member's *)
(* when this mount adds it. `bump_s` FALSE is BuggyMountNoRefbump.         *)
(***************************************************************************)
Grafted(p, s, pt, bump_s) ==
    [d \in Dirs |-> refcount[d] + (IF d = s /\ bump_s THEN 1 ELSE 0)
                   + (IF d = Covered[pt] /\ CovAdded(p, pt) THEN 1 ELSE 0)]

StartsUnion(p, pt) ==
    IF Fresh(p, pt) /\ CovGuard(pt) THEN [unioned EXCEPT ![p][pt] = "union"]
    ELSE unioned

(***************************************************************************)
(* Init: empty territories; refcount 0; holds any fixed assignment.        *)
(***************************************************************************)
Init ==
    /\ bindings = [p \in Procs |-> [path \in Paths |-> {}]]
    /\ morder = [p \in Procs |-> [pt \in Paths |-> << >>]]
    /\ root_spoor = [p \in Procs |-> NONE]
    /\ refcount = [d \in Dirs |-> 0]
    /\ holds \in [Dirs -> SUBSET Names]
    /\ unioned = [p \in Procs |-> [pt \in Paths |-> "no"]]

(***************************************************************************)
(* ================================= BIND ================================== *)
(***************************************************************************)

Bind(p, src, dst) ==
    /\ BIND_MOVES
    /\ ~WouldCreateCycle(p, src, dst)
    /\ src \notin bindings[p][dst]
    /\ bindings' = [bindings EXCEPT ![p][dst] = @ \cup {src}]
    /\ UNCHANGED <<morder, root_spoor, refcount, holds, unioned>>

BuggyBind(p, src, dst) ==
    /\ BUGGY_CYCLE
    /\ src # dst
    /\ src \notin bindings[p][dst]
    /\ bindings' = [bindings EXCEPT ![p][dst] = @ \cup {src}]
    /\ UNCHANGED <<morder, root_spoor, refcount, holds, unioned>>

Unbind(p, src, dst) ==
    /\ src \in bindings[p][dst]
    /\ bindings' = [bindings EXCEPT ![p][dst] = @ \ {src}]
    /\ UNCHANGED <<morder, root_spoor, refcount, holds, unioned>>

(***************************************************************************)
(* ================================ MOUNT ================================== *)
(***************************************************************************)

(***************************************************************************)
(* MountBefore(p, s, pt, mc) — graft s at pt, MBEFORE: PREPEND (searched   *)
(* earliest); at a fresh point, <<s, covered>>. A mount of what leads back *)
(* to pt is refused (MountOK), pt's own directory first of all (I-3's      *)
(* self-mount). Re-mounting an existing                                    *)
(* member is Reposition, below. Bumps refcount[s] (and the covered         *)
(* member's when this mount adds it). Maps to `kernel/territory.c::mount`  *)
(* with MBEFORE, behind SYS_MOUNT's type check: EmountOK refuses a file    *)
(* point (sys_mount_for_proc's Emount), here and in MountAfter/MountRepl.  *)
(***************************************************************************)
MountBefore(p, s, pt, mc) ==
    /\ s \in Srcs
    /\ EmountOK(pt)
    /\ MountOK(p, {s}, pt)
    /\ ~HasMember(p, pt, s)
    /\ morder' = [morder EXCEPT ![p][pt] = Placed(p, s, pt, TRUE, mc)]
    /\ refcount' = Grafted(p, s, pt, TRUE)
    /\ unioned' = StartsUnion(p, pt)
    /\ UNCHANGED <<bindings, root_spoor, holds>>

(***************************************************************************)
(* MountAfter(p, s, pt, mc) — graft s at pt, MAFTER: APPEND (searched      *)
(* last); at a fresh point, <<covered, s>>.                                *)
(***************************************************************************)
MountAfter(p, s, pt, mc) ==
    /\ s \in Srcs
    /\ EmountOK(pt)
    /\ MountOK(p, {s}, pt)
    /\ ~HasMember(p, pt, s)
    /\ morder' = [morder EXCEPT ![p][pt] = Placed(p, s, pt, FALSE, mc)]
    /\ refcount' = Grafted(p, s, pt, TRUE)
    /\ unioned' = StartsUnion(p, pt)
    /\ UNCHANGED <<bindings, root_spoor, holds>>

(***************************************************************************)
(* Reposition(p, s, pt, before, mc) — UM-8 F6: MBEFORE / MAFTER of an      *)
(* EXISTING member moves it (and converges its MCREATE). No ref changes.   *)
(* The point hosted s, so it was not fresh: no covered member is added.    *)
(* BUGGY_FRESH_AFTER_REMOVE judges freshness after removing s, so the     *)
(* sole member of an MREPL group comes back with a covered member.         *)
(***************************************************************************)
Reposition(p, s, pt, before, mc) ==
    /\ s # Covered[pt]
    /\ HasMember(p, pt, s)
    /\ LET rest     == SelectSeq(morder[p][pt], LAMBDA m : m.s # s)
           nm       == NewMember(s, before, mc)
           spurious == BUGGY_FRESH_AFTER_REMOVE /\ rest = << >>
       IN  /\ morder' = [morder EXCEPT ![p][pt] =
                           IF spurious
                           THEN IF before THEN <<nm, CovMember(pt, before, mc)>>
                                ELSE <<CovMember(pt, before, mc), nm>>
                           ELSE IF before THEN <<nm>> \o rest
                                ELSE Append(rest, nm)]
           /\ refcount' = IF spurious
                          THEN [refcount EXCEPT ![Covered[pt]] = @ + 1]
                          ELSE refcount
    /\ UNCHANGED <<bindings, root_spoor, holds, unioned>>

(***************************************************************************)
(* MountRepl(p, s, pt) — MREPL: replace the whole sequence at pt (covered  *)
(* member included) with the single member s. Drops one ref for each       *)
(* replaced member, then bumps s. The functional refcount update handles s *)
(* possibly being a replaced member (net delta then +1). Precondition: not *)
(* already the sole member (the impl's no-op re-mount), else the step is a *)
(* non-event.                                                              *)
(***************************************************************************)
MountRepl(p, s, pt) ==
    /\ s \in Srcs
    /\ EmountOK(pt)
    /\ MountOK(p, {s}, pt)
    /\ morder[p][pt] # <<NewMember(s, FALSE, FALSE)>>
    /\ morder' = [morder EXCEPT ![p][pt] = <<NewMember(s, FALSE, FALSE)>>]
    /\ refcount' = [x \in Dirs |->
                       refcount[x]
                       - (IF \E i \in DOMAIN morder[p][pt] :
                                morder[p][pt][i].s = x THEN 1 ELSE 0)
                       + (IF x = s THEN 1 ELSE 0)]
    /\ unioned' = [unioned EXCEPT ![p][pt] = "no"]
    /\ UNCHANGED <<bindings, root_spoor, holds>>

(***************************************************************************)
(* MountOwn(p, pt) -- MREPL with MCREATE of pt's own directory at pt: the  *)
(* group becomes that directory alone, and it takes creates. Of a plain    *)
(* union it drops the members mounted there; the covered one's reference   *)
(* passes to the entry. The same mount once more is the impl's no-op. Only *)
(* mount() itself can refuse a file point here: SYS_MOUNT's type check     *)
(* compares source and point, and these two are one object.                *)
(***************************************************************************)
OwnMember(pt) == [s |-> Covered[pt], mb |-> FALSE, mc |-> ~BUGGY_OWN_PLAIN, cv |-> TRUE, sf |-> FALSE]

MountOwn(p, pt) ==
    /\ OWN_MOUNTS
    /\ DirPoint(pt) \/ BUGGY_OWN_FILE
    /\ morder[p][pt] # <<OwnMember(pt)>>
    /\ BUGGY_OWN_ADDS => unioned[p][pt] # "own"
    /\ LET kept == IF BUGGY_OWN_ADDS THEN morder[p][pt] ELSE << >>
       IN  /\ morder' = [morder EXCEPT ![p][pt] = Append(kept, OwnMember(pt))]
           /\ refcount' = [x \in Dirs |->
                              refcount[x]
                              - (IF HasMember(p, pt, x) /\ kept = << >> THEN 1 ELSE 0)
                              + (IF x = Covered[pt] /\ (kept = << >> \/ ~HasMember(p, pt, x))
                                 THEN 1 ELSE 0)]
    /\ unioned' = [unioned EXCEPT ![p][pt] = "own"]
    /\ UNCHANGED <<bindings, root_spoor, holds>>

(***************************************************************************)
(* MountUnion(p, q, pt, how, mc) -- the source is a handle on what q hosts:*)
(* every member of q goes to pt, in its order. `how` is "repl" (MREPL),    *)
(* "before" or "after". A member that pt has already moves; at a fresh     *)
(* point an ordered mount adds the covered member as ever. The question of *)
(* the cycle is one for all of them, asked of the table before the mount:  *)
(* what MREPL takes away starts at pt, and no way TO pt leads over that.   *)
(* q = pt is refused (but for MountOwn). What the table has no room for is *)
(* refused before anything changes; room is not modeled.                   *)
(***************************************************************************)
GroupDirs(p, q) == MemberSpoors(p, q)

UnionCopy(p, q, before, mc) ==
    LET g    == IF BUGGY_UNION_FIRST_ONLY THEN <<morder[p][q][1]>> ELSE morder[p][q]
        copy == [i \in DOMAIN g |->
                   [s  |-> g[i].s,
                    mb |-> before,
                    mc |-> \/ mc /\ i = 1
                           \/ g[i].mc /\ BUGGY_UNION_KEEPS_MCREATE,
                    cv |-> g[i].cv /\ BUGGY_UNION_COVERED_ALONG,
                    sf |-> \/ g[i].cv /\ ~BUGGY_UNION_COVERED_ALONG
                                      /\ ~BUGGY_UNION_COVERED_CROSSED
                           \/ g[i].sf /\ ~BUGGY_UNION_MARK_LOST]]
    IN  IF before /\ BUGGY_UNION_REVERSED
        THEN [i \in DOMAIN copy |-> copy[Len(copy) + 1 - i]] ELSE copy

(* What stays at pt beside the union: the others, or at a fresh point the  *)
(* covered member.                                                         *)
Beside(p, q, pt, how) ==
    IF how = "repl" THEN << >>
    ELSE IF CovAdded(p, pt) THEN <<CovMember(pt, how = "before", FALSE)>>
    ELSE SelectSeq(morder[p][pt], LAMBDA m : m.s \notin GroupDirs(p, q))

MountUnion(p, q, pt, how, mc) ==
    /\ UNION_MOUNTS
    /\ q # pt
    /\ morder[p][q] # << >>
    /\ EmountOK(pt)
    /\ IF BUGGY_UNION_CYCLE_FIRST
       THEN MountOK(p, {morder[p][q][1].s}, pt) /\ Covered[pt] \notin GroupDirs(p, q)
       ELSE MountOK(p, GroupDirs(p, q), pt)
    /\ LET copy   == UnionCopy(p, q, how = "before", mc)
           beside == Beside(p, q, pt, how)
           final  == IF how = "before" THEN copy \o beside ELSE beside \o copy
           Has(sq, d) == \E i \in DOMAIN sq : sq[i].s = d
       IN  /\ morder' = [morder EXCEPT ![p][pt] = final]
           /\ refcount' = [d \in Dirs |->
                              refcount[d]
                              - (IF Has(morder[p][pt], d) THEN 1 ELSE 0)
                              + (IF Has(final, d) THEN 1 ELSE 0)]
    /\ unioned' = IF how = "repl" THEN [unioned EXCEPT ![p][pt] = "no"]
                  ELSE StartsUnion(p, pt)
    /\ UNCHANGED <<bindings, root_spoor, holds>>

(***************************************************************************)
(* BuggyMountNoRefbump(p, s, pt) — MAFTER without the refcount bump on s.  *)
(***************************************************************************)
BuggyMountNoRefbump(p, s, pt) ==
    /\ BUGGY_MOUNT_NO_REFBUMP
    /\ s \in Srcs
    /\ s # Covered[pt]
    /\ ~HasMember(p, pt, s)
    /\ morder' = [morder EXCEPT ![p][pt] = Placed(p, s, pt, FALSE, FALSE)]
    /\ refcount' = Grafted(p, s, pt, FALSE)
    /\ unioned' = StartsUnion(p, pt)
    /\ UNCHANGED <<bindings, root_spoor, holds>>

(***************************************************************************)
(* BuggyMountOrder(p, s, pt) — bug class: an MBEFORE member is APPENDED    *)
(* instead of prepended. At a fresh point that is <<covered, s>>; anywhere *)
(* an MAFTER member (or the covered one) already sits, the sequence then   *)
(* has an mb=TRUE member AFTER an mb=FALSE one -> OrderCorrect violated.   *)
(* Refcount is still bumped (only the ORDER is wrong).                     *)
(***************************************************************************)
BuggyMountOrder(p, s, pt) ==
    /\ BUGGY_MOUNT_ORDER
    /\ s \in Srcs
    /\ s # Covered[pt]
    /\ ~HasMember(p, pt, s)
    /\ morder' = [morder EXCEPT ![p][pt] =
                    IF CovAdded(p, pt)
                    THEN <<CovMember(pt, TRUE, FALSE), NewMember(s, TRUE, FALSE)>>
                    ELSE Append(@, NewMember(s, TRUE, FALSE))]
    /\ refcount' = Grafted(p, s, pt, TRUE)
    /\ unioned' = StartsUnion(p, pt)
    /\ UNCHANGED <<bindings, root_spoor, holds>>

(***************************************************************************)
(* BuggySelfMount(p, pt) — pt's own directory grafted at pt as an ordinary *)
(* member: the self-mount the impl refuses (would_create_mount_cycle).     *)
(***************************************************************************)
BuggySelfMount(p, pt) ==
    /\ BUGGY_SELF_MOUNT
    /\ ~\E i \in DOMAIN morder[p][pt] :
           ~morder[p][pt][i].cv /\ morder[p][pt][i].s = Covered[pt]
    /\ morder' = [morder EXCEPT ![p][pt] =
                    Append(@, NewMember(Covered[pt], FALSE, FALSE))]
    /\ refcount' = [refcount EXCEPT ![Covered[pt]] = @ + 1]
    /\ UNCHANGED <<bindings, root_spoor, holds, unioned>>

(***************************************************************************)
(* Unmount(p, s, pt) — remove member s at pt; drop refcount[s]. The        *)
(* covered member is never unmounted by name; when s was the last member   *)
(* mounted there it leaves too (its ref dropped), and the point is plain   *)
(* again. BUGGY_UNMOUNT_ORPHANS_COVERED leaves it alone. SelectSeq filters *)
(* the one matching member (exactly 1 by the mount preconditions).         *)
(* `drop_s` FALSE is BuggyUnmountNoRefdrop. An own entry (MountOwn) stays  *)
(* when the last other member goes; UnmountOwn takes it once it is alone.  *)
(* BUGGY_OWN_LOST treats it as a covered one.                              *)
(***************************************************************************)
Unmounted(p, s, pt, drop_s) ==
    LET rest   == SelectSeq(morder[p][pt], LAMBDA m : m.s # s)
        orphan == /\ rest # << >>
                  /\ \A i \in DOMAIN rest : rest[i].cv
                  /\ unioned[p][pt] # "own" \/ BUGGY_OWN_LOST
                  /\ ~BUGGY_UNMOUNT_ORPHANS_COVERED
        final  == IF orphan THEN << >> ELSE rest
    IN  /\ morder' = [morder EXCEPT ![p][pt] = final]
        /\ refcount' = [d \in Dirs |->
                           refcount[d]
                           - (IF d = s /\ drop_s THEN 1 ELSE 0)
                           - (IF d = Covered[pt] /\ orphan THEN 1 ELSE 0)]
        /\ unioned' = IF final = << >> THEN [unioned EXCEPT ![p][pt] = "no"]
                      ELSE unioned

Unmount(p, s, pt) ==
    /\ s # Covered[pt]
    /\ HasMember(p, pt, s)
    /\ Unmounted(p, s, pt, TRUE)
    /\ UNCHANGED <<bindings, root_spoor, holds>>

UnmountOwn(p, pt) ==
    /\ unioned[p][pt] = "own"
    /\ Len(morder[p][pt]) = 1
    /\ morder' = [morder EXCEPT ![p][pt] = << >>]
    /\ refcount' = [refcount EXCEPT ![Covered[pt]] = @ - 1]
    /\ unioned' = [unioned EXCEPT ![p][pt] = "no"]
    /\ UNCHANGED <<bindings, root_spoor, holds>>

BuggyUnmountNoRefdrop(p, s, pt) ==
    /\ BUGGY_UNMOUNT_NO_REFDROP
    /\ s # Covered[pt]
    /\ HasMember(p, pt, s)
    /\ Unmounted(p, s, pt, FALSE)
    /\ UNCHANGED <<bindings, root_spoor, holds>>

(***************************************************************************)
(* ================================ CHROOT ================================= *)
(***************************************************************************)

Chroot(p, s) ==
    /\ root_spoor[p] # s
    /\ root_spoor' = [root_spoor EXCEPT ![p] = s]
    /\ refcount' = IF root_spoor[p] = NONE
                   THEN [refcount EXCEPT ![s] = @ + 1]
                   ELSE [refcount EXCEPT ![s] = @ + 1,
                                        ![root_spoor[p]] = @ - 1]
    /\ UNCHANGED <<bindings, morder, holds, unioned>>

BuggyChrootNoRefbump(p, s) ==
    /\ BUGGY_CHROOT_NO_REFBUMP
    /\ root_spoor[p] # s
    /\ root_spoor' = [root_spoor EXCEPT ![p] = s]
    /\ UNCHANGED <<bindings, morder, refcount, holds, unioned>>

(***************************************************************************)
(* ForkClone(parent, child) — deep-copy parent's territory into child's.   *)
(* Each cloned member (covered ones included) contributes a new ref; the   *)
(* cloned root_spoor (if non-NONE) contributes one. Precondition: child in *)
(* Init state.                                                             *)
(***************************************************************************)
ChildMemberCount(parent, s) ==
    Cardinality({ pt \in Paths : HasMember(parent, pt, s) })

ForkClone(parent, child) ==
    /\ parent # child
    /\ bindings[child] = [path \in Paths |-> {}]
    /\ morder[child] = [pt \in Paths |-> << >>]
    /\ root_spoor[child] = NONE
    /\ bindings' = [bindings EXCEPT ![child] = bindings[parent]]
    /\ morder' = [morder EXCEPT ![child] = morder[parent]]
    /\ root_spoor' = [root_spoor EXCEPT ![child] = root_spoor[parent]]
    /\ unioned' = [unioned EXCEPT ![child] = unioned[parent]]
    /\ refcount' = [d \in Dirs |->
                       refcount[d]
                       + ChildMemberCount(parent, d)
                       + (IF root_spoor[parent] = d THEN 1 ELSE 0)]
    /\ UNCHANGED holds

(***************************************************************************)
(* DropRoot(p) — a child started with no root. Nothing is reachable from   *)
(* "no root", so the shed rule of a chroot (territory_shed.tla) keeps      *)
(* nothing: every member goes, covered ones included, and each gives back  *)
(* its reference, as the root does. The same transition without the        *)
(* references is BuggyDestroyLeak. The other mistake is a root that goes   *)
(* while the mounts stay: a later chroot would find them again.            *)
(***************************************************************************)
DropRoot(p) ==
    /\ ~BUGGY_DROP_KEEPS_MOUNTS
    /\ (\E pt \in Paths : morder[p][pt] # << >>) \/ root_spoor[p] # NONE
    /\ morder' = [morder EXCEPT ![p] = [pt \in Paths |-> << >>]]
    /\ root_spoor' = [root_spoor EXCEPT ![p] = NONE]
    /\ unioned' = [unioned EXCEPT ![p] = [pt \in Paths |-> "no"]]
    /\ refcount' = [d \in Dirs |->
                       refcount[d]
                       - ChildMemberCount(p, d)
                       - (IF root_spoor[p] = d THEN 1 ELSE 0)]
    /\ UNCHANGED <<bindings, holds>>

BuggyDropKeepsMounts(p) ==
    /\ BUGGY_DROP_KEEPS_MOUNTS
    /\ root_spoor[p] # NONE
    /\ root_spoor' = [root_spoor EXCEPT ![p] = NONE]
    /\ refcount' = [refcount EXCEPT ![root_spoor[p]] = @ - 1]
    /\ UNCHANGED <<bindings, morder, holds, unioned>>

(***************************************************************************)
(* BuggyDestroyLeak(p) — clears morder[p] + root_spoor[p] WITHOUT dropping *)
(* refcounts. Catches the territory_unref final-release leak.              *)
(***************************************************************************)
BuggyDestroyLeak(p) ==
    /\ BUGGY_DESTROY_LEAK
    /\ (\E pt \in Paths : morder[p][pt] # << >>) \/ root_spoor[p] # NONE
    /\ morder' = [morder EXCEPT ![p] = [pt \in Paths |-> << >>]]
    /\ root_spoor' = [root_spoor EXCEPT ![p] = NONE]
    /\ unioned' = [unioned EXCEPT ![p] = [pt \in Paths |-> "no"]]
    /\ UNCHANGED <<bindings, refcount, holds>>

(***************************************************************************)
(* ========================= UNION SEMANTICS (UM) ========================= *)
(***************************************************************************)

(***************************************************************************)
(* Stand(p, m) -- the directory a walk stands on that has crossed member m.*)
(* A covered member and a copy of one (sf) are that directory. From any    *)
(* other the walk goes on while something is mounted where it stands, each *)
(* time to the first member there (stalk_cross_src's chain): it stops      *)
(* before a covered one, for it stands on it, and on one with sf. The chain*)
(* ends because the graph has no cycle; `n` ends it where a planted fault  *)
(* made one.                                                               *)
(***************************************************************************)
RECURSIVE Follow(_, _, _)
Follow(p, d, n) ==
    IF n = 0 \/ PointOf[d] = NONE THEN d
    ELSE IF morder[p][PointOf[d]] = << >> THEN d
    ELSE LET f == morder[p][PointOf[d]][1]
         IN  IF f.cv THEN d ELSE IF f.sf THEN f.s ELSE Follow(p, f.s, n - 1)

Stand(p, m) == IF m.cv \/ m.sf THEN m.s ELSE Follow(p, m.s, Cardinality(Paths))

(***************************************************************************)
(* HolderIdxs(p, pt, nm) — sequence indices of members whose directory     *)
(* holds component `nm`.                                                   *)
(***************************************************************************)
HolderIdxs(p, pt, nm) ==
    { i \in DOMAIN morder[p][pt] : nm \in holds[Stand(p, morder[p][pt][i])] }

FirstHolder(p, pt, nm) ==
    LET idxs == HolderIdxs(p, pt, nm)
    IN  IF idxs = {} THEN NONE ELSE Stand(p, morder[p][pt][SetMin(idxs)])

LastHolder(p, pt, nm) ==
    LET idxs == HolderIdxs(p, pt, nm)
    IN  IF idxs = {} THEN NONE ELSE Stand(p, morder[p][pt][SetMax(idxs)])

(***************************************************************************)
(* WalkSel — where walk `pt/nm` lands. Correct: the first holder. Buggy    *)
(* (BUGGY_WALK_LAST_HIT): the last holder.                                 *)
(***************************************************************************)
WalkSel(p, pt, nm) ==
    IF BUGGY_WALK_LAST_HIT THEN LastHolder(p, pt, nm)
                           ELSE FirstHolder(p, pt, nm)

(***************************************************************************)
(* Names held by ANY member at pt.                                         *)
(***************************************************************************)
NamesAt(p, pt) == UNION { holds[Stand(p, morder[p][pt][i])] : i \in DOMAIN morder[p][pt] }

(***************************************************************************)
(* ReaddirSel — the union directory listing: one <<nm, member>> per name   *)
(* held by any member. Correct: member = first holder (dedup, first-wins). *)
(* Buggy (BUGGY_READDIR_LAST_WINS): member = last holder.                  *)
(***************************************************************************)
ReaddirSel(p, pt) ==
    { <<nm, IF BUGGY_READDIR_LAST_WINS THEN LastHolder(p, pt, nm)
                                       ELSE FirstHolder(p, pt, nm)>>
      : nm \in NamesAt(p, pt) }

ReaddirCorrect(p, pt) ==
    { <<nm, FirstHolder(p, pt, nm)>> : nm \in NamesAt(p, pt) }

(***************************************************************************)
(* CreateSel — where a create at the union lands. Correct: the first       *)
(* member with mc=TRUE, else NONE. Buggy (BUGGY_CREATE_ANY_MEMBER): the    *)
(* first member regardless of mc (NONE only if there are no members).      *)
(***************************************************************************)
McIdxs(p, pt) == { i \in DOMAIN morder[p][pt] : morder[p][pt][i].mc }

FirstCreateMember(p, pt) ==
    LET idxs == McIdxs(p, pt)
    IN  IF idxs = {} THEN NONE ELSE Stand(p, morder[p][pt][SetMin(idxs)])

CreateSel(p, pt) ==
    IF BUGGY_CREATE_ANY_MEMBER
    THEN IF morder[p][pt] = << >> THEN NONE ELSE Stand(p, morder[p][pt][1])
    ELSE FirstCreateMember(p, pt)

(***************************************************************************)
(* RemoveSel — where a REMOVE (unlink / rmdir / rename source) at a union  *)
(* lands. Correct: the FIRST HOLDER (the member whose directory holds nm)  *)
(* -- the entry is removed from the member that actually has it. This is   *)
(* identical to WalkSel: a remove first RESOLVES the leaf (first-hit), then *)
(* mutates that member. Buggy (BUGGY_REMOVE_MCREATE_MEMBER): the create    *)
(* target (FirstCreateMember) -- the UM-7 F3 bug, which routed remove       *)
(* through STALK_CREATE and so acted on the writable member instead of the *)
(* holder (`rm foo && test -e foo` could be TRUE, or a shadow was unlinked).*)
(***************************************************************************)
RemoveSel(p, pt, nm) ==
    IF BUGGY_REMOVE_MCREATE_MEMBER THEN FirstCreateMember(p, pt)
                                   ELSE FirstHolder(p, pt, nm)

(***************************************************************************)
(* ============================== ACTIONS ================================= *)
(***************************************************************************)

Next ==
    \/ \E p \in Procs, src \in Paths, dst \in Paths : Bind(p, src, dst)
    \/ \E p \in Procs, src \in Paths, dst \in Paths : BuggyBind(p, src, dst)
    \/ \E p \in Procs, src \in Paths, dst \in Paths : Unbind(p, src, dst)
    \/ \E p \in Procs, s \in Srcs, pt \in Paths, mc \in BOOLEAN : MountBefore(p, s, pt, mc)
    \/ \E p \in Procs, s \in Srcs, pt \in Paths, mc \in BOOLEAN : MountAfter(p, s, pt, mc)
    \/ \E p \in Procs, s \in Srcs, pt \in Paths, b, mc \in BOOLEAN : Reposition(p, s, pt, b, mc)
    \/ \E p \in Procs, s \in Srcs, pt \in Paths                 : MountRepl(p, s, pt)
    \/ \E p \in Procs, pt \in Paths               : MountOwn(p, pt)
    \/ \E p \in Procs, q, pt \in Paths, how \in Hows, mc \in BOOLEAN : MountUnion(p, q, pt, how, mc)
    \/ \E p \in Procs, pt \in Paths               : UnmountOwn(p, pt)
    \/ \E p \in Procs, s \in Srcs, pt \in Paths : BuggyMountNoRefbump(p, s, pt)
    \/ \E p \in Procs, s \in Srcs, pt \in Paths : BuggyMountOrder(p, s, pt)
    \/ \E p \in Procs, pt \in Paths               : BuggySelfMount(p, pt)
    \/ \E p \in Procs, s \in Dirs, pt \in Paths : Unmount(p, s, pt)
    \/ \E p \in Procs, s \in Dirs, pt \in Paths : BuggyUnmountNoRefdrop(p, s, pt)
    \/ \E p \in Procs, s \in Spoors                 : Chroot(p, s)
    \/ \E p \in Procs, s \in Spoors                 : BuggyChrootNoRefbump(p, s)
    \/ \E parent, child \in Procs                   : ForkClone(parent, child)
    \/ \E p \in Procs                               : DropRoot(p)
    \/ \E p \in Procs                               : BuggyDropKeepsMounts(p)
    \/ \E p \in Procs                               : BuggyDestroyLeak(p)

Spec == Init /\ [][Next]_vars

(***************************************************************************)
(* ============================== INVARIANTS ============================== *)
(***************************************************************************)

(***************************************************************************)
(* NoCycle — the bind graph in every proc's territory is acyclic (I-3).    *)
(***************************************************************************)
NoCycle ==
    \A p \in Procs, x \in Paths :
        x \notin Reachable(p, bindings[p][x])

(***************************************************************************)
(* MountRefcountConsistency — refcount[s] equals member occurrences across *)
(* all morder sequences + root_spoor contributions.                        *)
(***************************************************************************)
MountRefcountConsistency ==
    \A s \in Dirs :
        refcount[s] = Cardinality(MountEntriesForSpoor(s))
                    + Cardinality({p \in Procs : root_spoor[p] = s})

MountRefcountNonNegative ==
    \A s \in Dirs : refcount[s] >= 0

(***************************************************************************)
(* DropShedsAll (I-28) — a Proc whose root goes away keeps no mount. This  *)
(* is a property of the step and not of a state, because a Territory that  *)
(* never had a root may hold mounts (kproc's, before its chroot).          *)
(***************************************************************************)
DropShedsAll ==
    [][\A p \in Procs :
          (root_spoor[p] # NONE /\ root_spoor'[p] = NONE)
              => \A pt \in Paths : morder'[p][pt] = << >>]_vars

(***************************************************************************)
(* OwnStays -- while other members are mounted beside an own entry, only a *)
(* mount that replaces the group or the loss of the root takes it away: no *)
(* unmount leaves the point empty. A property of the step, because a point *)
(* that lost its own entry looks like one that never had one.              *)
(***************************************************************************)
OwnStays ==
    [][\A p \in Procs, pt \in Paths :
          (unioned[p][pt] = "own" /\ Len(morder[p][pt]) > 1 /\ morder'[p][pt] = << >>)
              => \A q \in Paths : morder'[p][q] = << >> /\ root_spoor'[p] = NONE]_vars

(***************************************************************************)
(* UnionGoesWhole (vote 247) -- a union mounted elsewhere is found there   *)
(* whole: a name leads to the directory it led to at q, and what is beside *)
(* the union at pt comes after it (MREPL has nothing beside it) or, with   *)
(* MAFTER, before. A property of the step: later mounts at q are q's alone.*)
(***************************************************************************)
FindIn(p, sq, nm) ==
    LET idxs == { i \in DOMAIN sq : nm \in holds[Stand(p, sq[i])] }
    IN  IF idxs = {} THEN NONE ELSE Stand(p, sq[SetMin(idxs)])

UnionGoesWhole ==
    [][\A p \in Procs, q, pt \in Paths, how \in Hows, mc \in BOOLEAN :
          MountUnion(p, q, pt, how, mc) =>
              \A nm \in Names :
                  LET union == FindIn(p, morder[p][q], nm)
                      other == FindIn(p, Beside(p, q, pt, how), nm)
                  IN  FirstHolder(p, pt, nm)' =
                          IF how = "after"
                          THEN IF other # NONE THEN other ELSE union
                          ELSE IF union # NONE THEN union ELSE other]_vars

(***************************************************************************)
(* UnionCreateIsTheCalls (vote 247) -- of a union mounted elsewhere, the   *)
(* first member takes creates if the call said MCREATE, and no other does, *)
(* whatever they did at q.                                                 *)
(***************************************************************************)
UnionCreateIsTheCalls ==
    [][\A p \in Procs, q, pt \in Paths, how \in Hows, mc \in BOOLEAN :
          MountUnion(p, q, pt, how, mc) =>
              \A i \in DOMAIN morder'[p][pt] :
                  morder'[p][pt][i].s \in GroupDirs(p, q) =>
                      morder'[p][pt][i].mc = (mc /\ morder'[p][pt][i].s = morder[p][q][1].s)]_vars

(***************************************************************************)
(* WalkFirstHit (UM, I-28 union walk) — a union walk lands on the earliest *)
(* member holding the name. Stated as: WalkSel = FirstHolder always. The   *)
(* correct action makes them equal; BUGGY_WALK_LAST_HIT makes WalkSel the  *)
(* last holder, which differs whenever >=2 members hold the name.          *)
(***************************************************************************)
WalkFirstHit ==
    \A p \in Procs, pt \in Paths, nm \in Names :
        WalkSel(p, pt, nm) = FirstHolder(p, pt, nm)

(***************************************************************************)
(* ReaddirDedupFirstWins (UM) — the union listing is complete, deduplicated*)
(* by name, and each name resolves to its first holder.                    *)
(***************************************************************************)
ReaddirDedupFirstWins ==
    \A p \in Procs, pt \in Paths :
        ReaddirSel(p, pt) = ReaddirCorrect(p, pt)

(***************************************************************************)
(* CreateTargetCorrect (UM) — a create at a union lands in the first       *)
(* MCREATE member (or nowhere if none is MCREATE).                         *)
(***************************************************************************)
CreateTargetCorrect ==
    \A p \in Procs, pt \in Paths :
        CreateSel(p, pt) = FirstCreateMember(p, pt)

(***************************************************************************)
(* RemoveTargetCorrect (UM, UM-7 F3) — a remove of nm at a union acts on   *)
(* the FIRST member holding nm, never the MCREATE member by virtue of      *)
(* being writable. Stated as RemoveSel = FirstHolder always; the correct   *)
(* action makes them equal, BUGGY_REMOVE_MCREATE_MEMBER makes RemoveSel    *)
(* the create target, which differs whenever the first holder is not the   *)
(* first MCREATE member (the F3 mis-selection).                            *)
(***************************************************************************)
RemoveTargetCorrect ==
    \A p \in Procs, pt \in Paths, nm \in Names :
        RemoveSel(p, pt, nm) = FirstHolder(p, pt, nm)

(***************************************************************************)
(* OrderCorrect (UM) — in every mount sequence, every MBEFORE member       *)
(* precedes every MAFTER member (declared search order).                   *)
(***************************************************************************)
OrderCorrect ==
    \A p \in Procs, pt \in Paths :
        \A i, j \in DOMAIN morder[p][pt] :
            (i < j /\ ~morder[p][pt][i].mb) => ~morder[p][pt][j].mb

(***************************************************************************)
(* ======================= THE COVERED DIRECTORY ========================= *)
(***************************************************************************)

CvIdxs(p, pt) == { i \in DOMAIN morder[p][pt] : morder[p][pt][i].cv }

(* A union started at a fresh point keeps its covered member...            *)
UnionHasCovered ==
    \A p \in Procs, pt \in Paths : unioned[p][pt] # "no" => CvIdxs(p, pt) # {}

(* ...and nothing else ever grows one (an MREPL group, a reposition).      *)
CoveredOnlyInUnion ==
    \A p \in Procs, pt \in Paths : CvIdxs(p, pt) # {} => unioned[p][pt] # "no"

(* At most one, it is pt's own directory, and it is never MBEFORE. It is   *)
(* MCREATE exactly when it was mounted for that (MountOwn): the covered    *)
(* member of a plain union never is (creates at a union need a member      *)
(* mounted MCREATE, Plan 9).                                               *)
CoveredIsItsPoint ==
    \A p \in Procs, pt \in Paths :
        /\ Cardinality(CvIdxs(p, pt)) <= 1
        /\ \A i \in CvIdxs(p, pt) :
               /\ morder[p][pt][i].s = Covered[pt]
               /\ ~morder[p][pt][i].mb
               /\ morder[p][pt][i].mc = (unioned[p][pt] = "own")

(* Plan 9 order: every member ahead of the covered one was mounted MBEFORE,*)
(* every member behind it MAFTER.                                          *)
CoveredPlacement ==
    \A p \in Procs, pt \in Paths :
        \A i, j \in DOMAIN morder[p][pt] :
            i < j => /\ (morder[p][pt][j].cv => morder[p][pt][i].mb)
                     /\ (morder[p][pt][i].cv => ~morder[p][pt][j].mb)

(* The covered member never stands alone: it leaves with the last member   *)
(* mounted at the point. An own entry may, for it was mounted itself.      *)
NoOrphanCovered ==
    \A p \in Procs, pt \in Paths :
        (CvIdxs(p, pt) # {} /\ unioned[p][pt] # "own") => \E i \in DOMAIN morder[p][pt] : ~morder[p][pt][i].cv

(* I-3: a point's own directory is never grafted at it as a mounted member.*)
NoSelfMount ==
    \A p \in Procs, pt \in Paths :
        \A i \in DOMAIN morder[p][pt] :
            ~morder[p][pt][i].cv => morder[p][pt][i].s # Covered[pt]

(* I-3, the live graph: no walk that crosses mounts comes back to where it *)
(* was. Its shortest case is NoSelfMount.                                  *)
NoMountCycle ==
    \A p \in Procs, pt \in Paths :
        Covered[pt] \notin MReach(p, MStep(p, Covered[pt]))

(* A covered member is a directory: a file point never grows one.         *)
NoCoveredFile ==
    \A p \in Procs, pt \in FilePaths : CvIdxs(p, pt) = {}

(* SYS_MOUNT refuses every mount at a file point (every source here is a   *)
(* directory), so none holds a member. mount()'s kernel callers are not    *)
(* held to it (KERNEL_MOUNTS).                                             *)
NoMemberAtFile ==
    KERNEL_MOUNTS \/ \A p \in Procs, pt \in FilePaths : morder[p][pt] = << >>

Invariants ==
    /\ TypeOk
    /\ NoCycle
    /\ MountRefcountConsistency
    /\ MountRefcountNonNegative
    /\ WalkFirstHit
    /\ ReaddirDedupFirstWins
    /\ CreateTargetCorrect
    /\ RemoveTargetCorrect
    /\ OrderCorrect
    /\ UnionHasCovered
    /\ CoveredOnlyInUnion
    /\ CoveredIsItsPoint
    /\ CoveredPlacement
    /\ NoOrphanCovered
    /\ NoSelfMount
    /\ NoMountCycle
    /\ NoCoveredFile
    /\ NoMemberAtFile

(***************************************************************************)
(* StateConstraint — a TLC exploration bound (NOT part of the spec's      *)
(* meaning). Caps the number of non-empty mount points so the ordered-    *)
(* member state space stays finite-and-small; every buggy counterexample  *)
(* needs at most two non-empty points (one point with two members for the *)
(* walk/readdir/order/create bugs, plus a fork target), so the bound does *)
(* not hide any modeled defect.                                            *)
(***************************************************************************)
StateConstraint ==
    Cardinality({ pp \in Procs \X Paths : Len(morder[pp[1]][pp[2]]) > 0 }) <= 2

(***************************************************************************)
(* Symm — a TLC symmetry set for the large clean configurations (NOT       *)
(* part of the spec's meaning). Init, Next, every invariant and the        *)
(* constraint name Procs and Spoors only under quantifiers or as whole     *)
(* sets, and the one CHOOSE over model values (Covered) ranges over        *)
(* [Paths -> CovDirs], which neither permutation touches. So permuting     *)
(* either set maps a behaviour to a behaviour and a violation to a         *)
(* violation: the reduction is sound for these safety properties. The      *)
(* buggy configurations stay unreduced (their traces read directly).       *)
(***************************************************************************)
Symm == Permutations(Procs) \cup Permutations(Spoors)

====

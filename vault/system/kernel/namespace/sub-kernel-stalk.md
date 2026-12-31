---
id: sub-kernel-stalk
type: sub
title: "stalk — the per-Proc pathname resolver"
parent: moc-kernel-namespace
code: ["kernel/stalk.c", "kernel/include/thylacine/stalk.h", "kernel/test/test_stalk.c"]
audit: hard
guarded-by: [inv-i28, inv-i33]
validated-by: [gate-smp]
locks: []
hazards: []
abis: []
design: ["docs/STALK-DESIGN.md", "docs/POUNCE-DESIGN.md", "docs/FID-LIFECYCLE-DESIGN.md", "docs/DISTRO.md", "docs/VIVARIUM.md"]
created: 2026-08-01
updated: 2026-12-31
---
## Purpose

`stalk` is the multi-component pathname resolver — Plan 9 `namec`, renamed
for the bestiary (the predator **stalks** its **quarry** along a **trail**
through the per-Proc namespace). One engine resolves every absolute path in
the OS: `SYS_OPEN = 65` and `SYS_STAT = 88`, exec-from-namespace (#58 —
every spawn), `SYS_CHDIR`'s target check, and `SYS_MOUNT`/`SYS_UNMOUNT`'s
mount-point naming. The calls that take a directory by a descriptor are
resolutions too: `SYS_WALK_OPEN` of its one component, a create, a removal and a
rename of `/` from there, for what is mounted on it. It adds Plan 9
`domount` mount crossing keyed by the full `(dc, devno, qid.path)` Spoor
identity, and since POUNCE batches runs of components through one fused
walk+getattr RPC with the per-component checks preserved kernel-side.

Three features have since widened it, each documented below: **union
resolution** (a mount point with several grafted members, first-hit walk +
writable-member create + holder-member remove — the `STALK_CREATE`/`STALK_REMOVE`
parent amodes the path-mutation family #50 added), **symlink expansion** (DISTRO
D-1 — `QTSYMLINK` targets spliced into the component stream, absolute targets
re-anchored inside the caller's own container), and the **phenotype accumulator**
(VIVARIUM Design D — the exec resolver learns whether the binary was reached
through an `MPHENO_LINUX` mount).

## Contract

**The open-failure cause is now per-Dev (U, 2026-09-23).** The resolver tail
read a failed `Dev.open`'s cause through `dev9p_open_errno`, which is gated on
the dev9p Dev char and so returned -1 (the generic EIO) for every other Dev. It
now reads through `spoor_open_errno` ([[sub-kernel-dev]]), which dispatches by
Dev char, so a `/srv` connect refused by the (U) capability gate surfaces as
EACCES -- "permission denied" -- rather than as EIO. Behaviour for dev9p and for
Devs with no channel is unchanged. Read strictly after a NULL open and before
the Spoor is clunked.


```c
#define STALK_WALK   0  // resolve only (O_PATH / navigation base); quarry crossed
#define STALK_OPEN   1  // resolve + Dev.open(quarry, omode); quarry crossed
#define STALK_MOUNT  2  // mount point's OWN identity (final NOT crossed); no open
#define STALK_STAT   3  // metadata only; final run may be the no-fid walk-QUERY
#define STALK_CREATE 4  // create PARENT; at a UNION quarry -> first MCREATE member
#define STALK_REMOVE 5  // remove PARENT; at a UNION quarry -> UNCROSSED (holder-select)
#define STALK_NOFOLLOW   0x100  // don't follow a FINAL symlink (lstat/O_NOFOLLOW/mount)
#define STALK_AMODE_MASK 0xFF
#define STALK_MAX_FOLLOWS 40    // per-resolution symlink budget (Linux SYMLOOP)->T_E_LOOP
#define STALK_MAX_DEPTH   40

struct Spoor *stalk     (p, start, path, pathlen, amode, omode);
struct Spoor *stalk_err (p, start, path, pathlen, amode, omode, int *errp);
struct Spoor *stalk_exec(p, start, path, pathlen, amode, omode, errp, bool *crossed_pheno);
int           stalk_stat(p, start, path, pathlen, u32 flags, struct t_stat *out, int *errp);
int           stalk_cross_mounts(p, probe, struct Spoor **out, bool *crossed_pheno);
// union helpers (UM), exposed for the fd/rename create-dest and remove-parent:
struct Spoor *stalk_union_member_holding(p, point, const char *leaf, const struct Spoor *want, int *errp);
struct Spoor *stalk_union_create_member (p, point, int *errp);
int           stalk_union_has_child(p, dir, const char *name, u32 namelen);  // 1 / 0 / -T_E_INTR / a shortage
bool          stalk_shortage(int why);  // EMFILE, ENFILE, ENOMEM: no hole in a union
bool          stalk_call_ended(void);   // a caught note or a death ended this call
```

- `start` is **BORROWED** — stalk never clunks it, and refs it only to answer with it: a `STALK_REMOVE`
  that comes to a union on the base answers with `start` itself, or with the point that a union's handle keeps.
  Others hold that Spoor and may have opened it, so its reader looks at its identity and its name and clunks it. Since #844 every
  syscall caller holds a real ref across the call (`sys_lookup_spoor`
  transfers one; `FROM_ROOT` uses `territory_root_ref`, the RW-4 SA-F1
  atomic read+ref), retiring the stalk-1 F3 N-hop TOCTOU
  ([[fnd-stalk1-r1-f3]]).
- `path` is `pathlen` bytes, NUL-free (the caller copied it from user space
  and rejected embedded NUL). Separator runs collapse; `.` is a no-op;
  `..` pops the trail, contained at `start`; each real component is
  ≤ `SYS_WALK_OPEN_NAME_MAX`.
- Returns the quarry (`ref == 1` but for that shared point, opened iff `STALK_OPEN`) or NULL.
  `stalk_err` writes the cause to `*errp` as a POSITIVE `T_E_*` code —
  `T_E_NOENT` / `T_E_ACCES` / `T_E_INVAL` / propagated / `T_E_IO` default —
  and **never `T_E_PERM`** (== 1, which collides with the generic `-1`
  sentinel; `err_code` collapses `-1` to `T_E_IO` for exactly this reason).
  The ER-1 keystone: `SYS_OPEN` returns `-*errp`, so a missing path is
  `-T_E_NOENT` (Go `os.IsNotExist`) instead of a bare `-1` (which Go's
  Linux-shaped decode renders EPERM).
- The `amode` guard is **fail-closed**: after masking off `STALK_NOFOLLOW`
  with `STALK_AMODE_MASK`, anything outside {WALK, OPEN, MOUNT, STAT, CREATE,
  REMOVE} returns NULL at entry, and any bit outside
  `(STALK_AMODE_MASK | STALK_NOFOLLOW)` is rejected loudly (stalk-1 F1). A new
  amode MUST be added to the guard AND given its final-hop dispatch arm.
- `stalk_cross_mounts` is the cross by itself, for the kernel's tests
  (`SYS_WALK_OPEN` called it while it had a walk of its own). `probe` is never
  consumed; `*out` is owned when non-NULL; `-1` means "is a mount point but the
  cross failed". Its `crossed_pheno` out-param accumulates the pheno-mount flag;
  see the phenotype accumulator below.
- `stalk_exec` is `stalk_err` plus the phenotype report: the only caller is the
  exec resolver, which needs to know whether the resolved binary was reached
  through an `MPHENO_LINUX` mount. `stalk_stat` gained a `flags` word
  (`STALK_NOFOLLOW` = the lstat shape; any other bit `T_E_INVAL`).

## Mechanism

### The per-component loop

For each tokenized component: `.` continues; `..` does
`spoor_clunk(trail[--depth])` — at the bottom a hard no-op, so resolution
can never escape above `start` (the chroot/pivot boundary, I-28). The bottom
is `floor_depth`, not 0: a base that one directory is mounted on CROSSES before
the loop, and its mounted root sits on the trail as `trail[0]`. If a union answers for it
(`stalk_stand_at_base`: of a union handle its own point while that hosts a member, else the base itself
when two or more are mounted on it), nothing is crossed and `depth` stays 0: each step from the base
asks the members, as one from a point on the trail does (since 2026-12-31; until then such a base was
its first member alone). `an.base_point` holds that point for the pass, and each step asks the table
again: a peer thread can have taken the union apart since, and then the base is crossed as any other, or the walk would go on in the directory UNDER what is mounted there now
(`stalk.union_taken_apart`, whose hooks change the table between the look and the step, and before the
last cross; a host run of the resolver with a change at each such moment found the wrong file 213 times in
97,000 without this, and never with it, for a path of one name without links). Nothing has to stand for the base then: an opened directory, whose server
lets nobody walk from it, or one whose server is gone, does not stop the other members from answering
(`stalk.union_on_an_opened_base`). Only a path that ENDS on the base needs a clone of it, and not
one that ends there to change it: a create and a remove take the point itself as the quarry (a reference, no walk), for
they act in a member and never on the covered directory's own fid. The dot gates
ask the base itself for its type and for search permission, as they ask a point on the trail, so
`./f` is `EACCES` where the covered directory denies search and `f` is found in a member. Popping the crossed
entry left resolution standing on the uncrossed base — the directory the
mount COVERS — so `"../x"` off such a base read under a mount that `"x"` read
over (found 2026-09-21 by reading the arm while fixing the dissolved-union
rule; `stalk.dotdot_crossed_base_floor` pins it, control legs included).
`floor_depth` is set at the base cross on every pass. A real
component: X-search the parent (on a `perm_enforced` Dev,
`spoor_stat_native` + `perm_check(p, &st, PERM_X)` — fail-closed if the Dev
cannot vouch); reject trail-full BEFORE the push; `nc = spoor_clone(parent)`;
NUL-terminate into `namebuf`; `parent->dev->walk(parent, nc, {name}, 1)`;
on success `spoor_path_extend(nc, ...)` (I-33, never load-bearing) and push
`nc` — now owning its own fid — onto the trail.

**The lifetime discipline** (the audit-critical part): `spoor_clone` copies
`aux` SHALLOWLY — for dev9p a SHARED fid — until a successful walk replaces
it. Three failure shapes:

| shape | cleanup | why |
|---|---|---|
| walk returns NULL | `nc->aux = NULL; spoor_unref(nc)` | nc still shares the parent's fid — detach, never clunk |
| `w->spoor != nc` (reuse-nc violated) | free w; detach + unref | same shared-aux state; defense-in-depth |
| `w->nqid != 1` (devramfs miss) | free w; `spoor_clunk(nc)` | nc was reused with a non-heap aux — clunk-safe |

On return `stalk_unwind` clunks every trail ancestor exactly once; the
quarry is popped first so it is never double-clunked; the `fail:` path
clunks the quarry (if popped) then unwinds. Zero real components (`"/"`,
`"."`, a netted-out `..` run) mint the quarry via `clone_walk_zero(start)`
(for `stalk_stat`, which only asks for its metadata, `spoor_lend(start)`)
— Plan 9 cclone: clone + 0-element walk so dev9p allocates a fresh fid
(9P forbids Twalk from an opened fid). `clone_walk_zero` validates
`w->nqid == 0` with the same rigor as the main loop (RW-4 R1-F1,
[[fnd-rw4-rev1-f1]]).

### The POSIX shape gates, and the one ordering rule behind all of them

Five commits added four gates, and they read as one design rather than four
patches because a single rule governs every one: **type before permission,
always.**

| gate | asks | subject |
|---|---|---|
| through-a-file | is the parent I am walking through a directory? | the **crossed** parent |
| dot-out-of-a-file | is the position `.`/`..` resolve in a directory? | the **uncrossed** tip |
| trailing slash | is the quarry a directory, as the path asserted? | the **crossed** quarry |
| dot-search | may the caller search the directory the dot resolves in? | the **uncrossed** tip |

**The ordering is argued, not conventional.** The x bit on a non-directory says
nothing about whether it can be traversed, so gating on permission first would
answer `EACCES` for a path that can never resolve *as written*. A `0000`
regular file is `ENOTDIR`, and an unreadable `file/` is `ENOTDIR` rather than
`EACCES`. Every one of the four sits before the permission check it is adjacent
to. For `..` there is a second ordering: the search check runs **before the
pop**, while the directory being popped out of is still the subject.

**Two gates read the same field and disagree about crossing, deliberately.**
The dot gates read `qid.type` **uncrossed**; the trailing-slash gate reads it
**crossed**. That is not an inconsistency to tidy — they ask different
questions of one field. `.` and `..` are about **where resolution stands**, so
`/mnt/.` must equal `/mnt` and crossing would move it; a trailing slash is
about **what the quarry is**, so a directory mounted over a file legitimately
makes `file/` resolve. (`SYS_MOUNT` never installs that mount -- it refuses
it, Plan 9's `Emount`, ARCH 9.6.1 -- but a kernel caller of `mount()` can, and
a 9P server can answer a later walk to a directory point with a file's type.)
Unifying them would silently break whichever one lost.

The dot gates also had to be written **separately from** the through-a-file
gate, for a structural reason worth keeping: `.` and `..` are handled by stalk
itself and **never reach `Dev.walk`**, so a gate sitting on the real-component
arm cannot see them. `a/b/..` popped back to `a` and `a/b/.` handed back `b`
while `/bin/ls/foo` was correctly refused.

Containment is **strengthened, never touched**. At depth 0 the subject of a dot
gate is `start` itself, and answering `ENOTDIR` there is strictly more
restrictive than the old no-op — the gate can only turn a success into a
failure, never move a pop further up. So no path that previously stopped at
`start` can now pass it ([[inv-i28]]).

### A gate binds only what it SEES

All four gates live here, so they bound only the paths that reach here — and
the **cwd join did not let the commonest form in a shell reach here**. It
resolved `.` and `..` and dropped a trailing separator *before* calling stalk,
so every gate above was bypassed for every relative path.

Seven consequences were **measured on the pre-fix tree**, from a working
directory holding a regular file `f`: `open("f/..")`, `open("f/.")`,
`open("f/")` all returned working descriptors; `stat("f/")` and `stat("f/..")`
succeeded; and the two that make it a resolution bug rather than a conformance
nit — **`open("nope/..")` returned a working fd**, because a lexical `..` pops
a component without proving it exists, and **`chdir("f/..")` succeeded**,
having run its directory check against the parent it had already massaged the
path into. Checking the wrong object entirely.

**The fix was a unification, not a fifth gate.** Joining and canonicalising had
been one function; they were separated, leaving exactly one production caller
of the canonicalising half. That is the same move [[sub-libthyla-rs]] made at
the same time and for the same reason: **three layers independently normalised
paths — this join, the ported libc's splitter, the native runtime's — and each
was wrong differently.**

**Correction, same day, from the third layer** ([[chg-2026-08-16-pouch-trailing-slash]]):
this note first stated the lesson as "all three were repaired by DELETING the
normalisation". Two of them were. The **pouch splitter could not be** —
splitting `(parent, leaf)` is structurally required, because the kernel's
mutation primitives take a parent fd and a leaf name rather than a path, so the
separator genuinely has to come off there.

The rule that covers all three is not *never transform*, it is **never
DECIDE**: a layer that must transform a path may strip, but it may not
adjudicate — it reports what the original asserted and re-asks the authority.
Pouch does exactly that, spending one extra `SYS_STAT` of the un-stripped path
so **this** resolver's audited gate answers. For the two layers with nothing to
transform, "do not decide" simply collapses to "delete the cleaning", which is
why the collapsed form looked like the general one until a third instance
disagreed.

### Mount crossing (Plan 9 domount, stalk-2)

Crossing is **on descent**: a trail Spoor is crossed the moment it is used
as a directory to walk THROUGH (replaced in place by the mounted root,
which is then X-checked — the MOUNTED root's perms govern, not the shadowed
point's); the base is crossed before the loop (the owned crossed clone
becomes `trail[0]` since `start` is borrowed); the quarry is crossed at the
end — EXCEPT under `STALK_MOUNT`, so `SYS_MOUNT`'s MREPL re-keys the same
underlying point. `stalk_cross_mounts` loops a mount-over-mount chain to
the leaf, bounded by `PGRP_MOUNT_CAP` (a chain cannot hold more mounts than the table can) — I-3 acyclicity is ENFORCED at
`mount()` time (`would_create_mount_cycle`, the stalk-2 F1 fix,
[[fnd-stalk2-r1-f1]]); the bound is a defensive backstop. `mount_lookup`
returns a **ref-held** source under the Territory `ns_lock` (RW-4 SA-F1,
[[fnd-rw4-sa-f1]]) so a concurrent unmount cannot free it mid-cross; the
crossed Spoor takes the MOUNT-POINT's namespace name via
`spoor_path_transplant` (I-33, cosmetic).

**A crossed root is lent or cloned (2026-12-22).** `stalk_stand_on` decides.
A root that stays on the trail, a union member's root while it is searched (by a walk, and
by a change that looks for the member holding its name), and a
quarry whose metadata alone is wanted are LENT ([[sub-kernel-spoor]]): they stand
on the source's fid, so a lookup binds nothing on its way through a mount, neither
meets the Proc's fid share nor costs a clone and its Tclunk. A path with a `..`, with a
`.` after a name, or of more than 16 names is not walked in one go, and binds where it is
taken up again. Only `stalk_stat` gets a lent quarry (`lend_quarry`: the amode and the sink
for the metadata); `STALK_STAT` through `stalk`, which returns a Spoor, is `STALK_WALK`
(until 2026-12-24 that one was lent as well; it had no caller). A root that leaves the
resolver is cloned (`clone_walk_zero`): the final cross of every other amode, a
union member that is opened or handed out, and a lent root that a `..` pops back to,
which is cloned as it becomes the quarry. `stalk_own` gives the member that a change was
looking for its own fid when it is handed out: a member that cannot be cloned is passed by where a
walk would have opened the name in it, so until 2026-12-31 a remove could take another file than the path
named (`stalk.a_change_takes_what_the_walk_finds`). A caught note in that clone is `EINTR`, as in the search
(`stalk.union_note_ends_the_search`). Two sources are always cloned: one that is
an opened file, and one that its Dev does not lend (`Dev.lends`: that of a 9P server that
has gone, and every other Dev's). `stalk_cross_mounts`, one
cross for the kernel's tests, always clones.

**A source whose server is gone is replaced (vote 226, `docs/NET-SUPERVISION-DESIGN.md`).**
`stalk_stand_on_source` is `stalk_stand_on` with one question before it, `Dev.again`
([[sub-kernel-dev]]): is there a session that took this one's place? Both hops of
`stalk_cross_src` ask it, the first source and each one mounted over it. With an answer the new
root goes into the caller's own mount entries in the old one's place
(`mount_source_replace`, [[sub-kernel-territory]]) and the path goes on in it. Would the new
root close a ring of mounts, the crossing fails with `ELOOP`; has this namespace a mount upon a
directory of the old tree, the old source stays and the crossing fails as a dead mount's does. A
caller out of memory or interrupted gets that errno, and the server itself `EIO`. In every other case the old source is crossed as before, whose
walk says why it fails. A covered member (`MCOVERED`) is never asked: it is the mount point's own
directory, not a tree somebody serves here. Nothing else in the resolver asks: an open file, a
working directory, a root and a dirfd stay in the session they were opened in (I-11).

A session is replaced only when the kernel knows that its server is gone
(`p9_client_is_gone`). A server that vanished without its connection saying so fails one
crossing with `EIO`; that failure marks the session dead, and the next crossing opens the
name again.

### Union resolution (the UM arc)

A mount point with >= 2 members is a **union** (grafted sources, plus, since
B-1d-u, the covered directory that an `MBEFORE` / `MAFTER` mount at an empty
directory point keeps — [[sub-kernel-territory]]), and the resolver does
not cross it the way it crosses a single mount — it leaves the mount POINT as
the trail tip (so a later `..` lands on the union, and the recorded parent stays
accurate) and iterates the members itself. A union DIRFD used as a base carries
`union_snap->point` and routes its components the same way (UM-8c F5).

**One look at the table for each decision.** `stalk_cross_from` takes the first member, its flags and
the number of members in one hold (`mount_first`): a lone mount is crossed from the very source that
was counted, and a union is told in `*several` and left. Where a union's members are taken after
that, in a second hold, and there are fewer than a union has by then (`STALK_GONE`; for a handle's
point fewer than one), the answer of that hold is thrown away and the walk asks again what it stands on
(`stand_again`, `cross_quarry`). An opened handle is crossed from the first member of its own
snapshot. So with a peer thread's mount or unmount in the middle, each step comes to what it came to
before the change or to what it comes to after it; a path of several steps can meet one table at its
beginning and the other at its end. Until 2026-12-31 the count and the first member were two
looks, and in 1.3 percent of the moments between them a name that was there before and after was
`ENOENT`, or a handle was on a union of one. `stalk.union_changes_on_the_way` puts the change after each
look in turn (`mount_look_hook_for_test`), for twelve shapes. Each repeat needs another change by a
thread of the same Proc. `stalk_look_again` counts all repeats of one walk together, its restarts included, and ends it
with `ELOOP` after 40 (`STALK_MAX_FOLLOWS`), for a peer that keeps step with the walk would hold it for good
(`stalk.a_call_ends_beside_a_busy_peer`). A call that resolves first and picks the
member afterwards (`unlink`, `rename`: `entry_dir`) is told the same and resolves its names once more
(`ENTRY_AGAIN`, `stalk.union_changes_under_a_change`); a rename has a rule of its own for its two
directories ([[sub-kernel-syscall-dispatch]]).

**A link with a file mounted on it.** A mount can stand on a symbolic link itself (`STALK_MOUNT` does not follow one),
and a walk then comes to what is mounted and not to the link's target. When a peer's unmount
takes that mount away between the table's look and the cross, the name is a link again, and the walk has passed
the place where it would have followed it. `link_left` remembers that, and the resolution starts over from its base
(`begin_again`), which is one of the repeats that `stalk_look_again` counts; the links it followed stay counted too. Until 2026-12-31 the
answer was the link itself (`stalk.a_link_under_a_mount`).

Per real component, `stalk_union_child` does what one member's walk does, once
per member in declared order, and returns the **first hit**:

- **Snapshot the members ATOMICALLY** (`mount_members_snapshot`, one `ns_lock`
  hold — UM-8 F4), then cross the *exact* snapshot source, never a re-derived
  index: a concurrent unmount between snapshot and cross would otherwise shift a
  different member into slot k and cross the wrong tree. The snapshot takes all
  the members or none (`union_members_take`, below), so a union is never
  searched cut short.
- **Plan 9 union-skip on every non-fatal outcome.** A member that fails to cross
  (a dead 9P session — UM-8 F8), is not a directory,
  denies X-search, or simply lacks the component is **skipped**, not an error —
  unlike a lone directory, where an X denial is `EACCES`. Only exhausting all
  members is a miss (`ENOENT`), unless a member could not say: a failed cross or
  X-stat, or a walk whose reason is not `ENOENT`. Then "absent" is not known, and
  `*errp` carries the first such reason when no member holds the name
  (`union_walk_failure`). The skip is the correction
  for the bug where an earlier member's fault hid a name a later member held, and
  the reason keeps a lookup that could not answer from creating the file in an
  `MCREATE` member (`stalk.union_walk_failure`,
  `stalk.create_refuses_on_a_failed_walk`).
- **A caught note or a death ends the search** (audit round 10 of M15, F1). A
  member failure while the call's note mark is set (`t->note_call_unwound`,
  set by every caught-note unwind and kept until an op's own reply stands) or
  while a death is pending is no skip: `stalk_call_ended()` is asked at the top
  of each member and where the loop ends, and the search returns `EINTR` (ARCH
  8.8.3: a call that sees a caught note returns EINTR and sleeps no more). A
  later member would be walked with the note claimed, and an op whose reply
  beats its Tflush clears the mark and succeeds, so a hit there would be a file
  the path does not name. A server's own `EINTR` leaves no mark: that member
  refused, and is skipped. The same holds in `stalk_union_member_holding`, at
  the union create's target cross (`EINTR`, not `EIO`), in the union open's
  member snapshot (the open fails rather than list short for its life), and in
  `stalk_union_has_child` (`-T_E_INTR`). Pinned by
  `stalk.union_note_ends_the_search`: a noted arm and a control one variable
  away (the same refusal as a server's own) at each site, and a death arm.
- **A shortage of the caller's is no hole** (operator vote 230, 2026-12-25). `stalk_shortage(why)` is
  true of `EMFILE` (its fid share), `ENFILE` (the session's table) and `ENOMEM`. The
  member is whole and may hold the name; the next one's entry would be a file the
  path does not name, and until then a Proc at its share could open or remove it.
  So the path walk and `stalk_union_member_holding` end with that reason, at the
  cross, the X-stat and the walk alike; the union open fails rather than list
  short; `stalk_union_has_child` answers it, and the listing stops there. By value,
  not by origin: a server that says it is short is taken at its word. Every other
  failure stays a hole. Pinned by `stalk.union_shortage_is_no_hole` (each reason at
  each site; the control is the same refusal as `EIO`). Known: a dead FIRST member
  fails the open of the whole union, since the fd itself is that member.
- **First-hit wins**, in declared order, mirroring the readdir dedup —
  `stalk_union_has_child` is the name-presence probe that merge uses (no perm
  check, no symlink follow, because dedup is about presence, not access).
- The crossed member leaf takes the **mount POINT's** namespace name
  (`spoor_path_transplant`, I-33), so `/bin/<x>` reports as `/bin/<x>` whichever
  member served it.
- **The covered member is resolved, never crossed** (B-1d-u).
  `stalk_cross_src(p, src, src_flags, pheno)` takes the snapshot entry's flags:
  an `MCOVERED` member IS the point's own directory, so it is cloned and
  returned uncrossed (crossing it would re-enter the union it belongs to), and
  a mount-over-mount chain that reaches a point whose member[0] is covered
  stops there, on that directory, marked as itself (`CITSELF`, next item): without the mark
  the root on the trail was asked again at the next step, and was a union then, so
  `/s/sub/../x` found what `/s/x` did not (`stalk.union_seen_one_way`). Every union consumer — the walk, the readdir
  snapshot, the create member, the remove holder — passes the flags through.
  Pinned by the seven `stalk.union_covered_*` tests (MBEFORE and MAFTER order,
  the readdir dedup, create `EACCES` with no `MCREATE` member, unmount back to a
  plain directory, a dissolve whose member[0] is covered, the remove holder).
  A point's own entry (`MCOVERED|MCREATE`, [[sub-kernel-territory]]) is the one
  covered member that a create may choose, and it is resolved by the same rule, so
  the create lands in the point's own directory (`stalk.union_own_create`: alone,
  with a second `MCREATE` member behind it, and alone again).
- **A covered directory that a mounted union took along is stood on as itself** (`MSELF`, vote 247;
  [[sub-kernel-territory]]). `stalk_cross_src` crosses such an entry like any mounted one, a dead server's source
  replaced, and marks the Spoor it then stands on with `CITSELF`: its own identity is the point the union was copied from, and
  crossing that would lead to the first member there. The mark is asked in the table's lookups and not here, so the
  crossing, the union test, a `..` that comes back to it, a handle on it used as a base or a root, and a
  mount of that handle all get the same answer. `clone_walk_zero` and `spoor_lend` hand it on, and a step to a child
  does not. Pinned by `stalk.union_elsewhere` (walk and listing, two Devs), `union_elsewhere_itself` (the
  handle, `.`, `..`, a loan, a chain, a sole copy as a source), `union_elsewhere_and_back` and
  `union_elsewhere_create`.
- **A union whose point is where the walk begins** is pinned by `stalk.union_on_the_base`: a directory held before the
  mounts, and a handle on the union, each step off either and each after a `..`, `.` as an open, as a mount and as a
  create, and the directory alone again when the members have gone; on two Devs. `union_seen_one_way`
  has the handle whose first member is mounted on later: it is on the whole union still, where it was on
  that mount alone, and a child with that root had lost the covered directory's files.
- **The phenotype is the winning member's**: its entry's own `MPHENO_LINUX`, or that of a link behind it, and no other
  member's. `stalk.union_marks`: the mark on the first member, on the second and on neither, on every member of a copy whose mount
  carried it, and on the one that had it in a copy whose mount did not; and with a symlink in the marked member whose
  target an earlier member has. (Until 2026-12-31 the entry's own mark was not looked at, for a mount of a union was one of its first member.)

Two amodes exist because create and remove must pick *different* members:

- **`STALK_CREATE`** crosses a union quarry to the **first `MCREATE` member**
  (`stalk_union_create_member`) — a create lands in the union's writable mount;
  a union with no `MCREATE` member is `-T_E_ACCES` (no writable target). A point
  holding ONE member is not a union (ARCH 9.5: several mounts): the resolver
  crosses it plainly, and since shed r4 F5 the helper answers that member too,
  MCREATE or not, decided on its own atomic snapshot -- before, the dirfd routes
  (`SYS_WALK_CREATE`, rename's destination) refused with `EACCES` a create that
  `openat(O_CREAT)` through the same point performed. MCREATE routes a create
  inside a union; the authority to create is the member Dev's own check.
- **`STALK_REMOVE`** returns a union quarry **uncrossed** (like `STALK_MOUNT`),
  and the caller then calls `stalk_union_member_holding` to act on the member
  that actually **holds** the leaf (UM-7 F3) — not member 0, not the writable
  member. Both helpers snapshot atomically and cross the exact source, the same
  F4 discipline as `stalk_union_child`.

I-3 acyclicity and I-1 isolation stay the territory's to keep (a union is a
member SET at one identity, added under `ns_lock`); stalk only *resolves* across
it. `union_snap_point_only` (UM-8c R2-F2) is the point-only retained snapshot a
union DIRFD holds so the union can be re-reached off the handle.

`stalk_build_union_snap` adds the list of opened members for an OREAD open. What the list costs
(`union_list_pages`) is counted on the caller's calls before the first member is opened, and stays
so until the resolution ends: the members' server may be slow to answer, and many threads could
stand there. From then on the table that names the handle pays ([[inv-i32]]). No room is
`T_E_NOMEM`, with nothing opened. `union_snap_attach` also keeps, apart from the list, the unopened
twin of the member the handle was opened on: the handle resolves from it once its union has
dissolved, also when the list is gone.

**The POINT is consulted in exactly two places, and each carries two
obligations** (2026-09-21; ARCH 9.6.10). The places: the `union_base` of a step from
depth 0 (a component off a union handle is searched through the members keyed at
the point; since 2026-12-31 a later one too, when `..` led back to the handle) and the zero-component `zbase` (`"/"` of a union root, `"."` of a
union dirfd clone the point so the final cross keeps the union). The
obligations:

1. **Each is a SEED of the mount-table shed's closure**
   ([[sub-kernel-territory]]). The point is a Spoor the walk never WALKED to —
   it lives in whatever tree the union was mounted in — so a closure seeded from
   the root alone sheds the union's own entries at the next `chroot` onto such
   a handle (shed audit r1 F1: every name under the new root `ENOENT`). A NEW
   base-time consult in this file is a new seed there, and no spec can notice
   one missing from BOTH the rule and the walker. A change here fires the stalk
   and UM audit rows, not the shed's; this paragraph and the two WHY comments
   in the code are the back-pointer.
2. **The point is consulted only while it still hosts a member in the caller's
   Territory.** It is the directory the union was mounted OVER. Once its
   entries are gone — a plain `unmount("/")` loop does it, no shed needed, and
   so does a `chroot` elsewhere whose shed drops them — the uncrossed point IS
   the covered directory: one the handle never named, in a tree its holder may
   have no other path into (shed audit r2 F1). (Since B-1d-u the covered
   directory can also be member[0] itself — an `MAFTER` union — and then the
   handle DID name it at open; the degrade below lands on it, correctly.) So `stalk_handle_point`
   asks what is mounted at the point before a step or a path's end is routed through the point, and
   the zero-component site enforces it as a POST-condition of the cross as well
   (`zero_from_point`: a point clone that does not cross is replaced by a clone
   of member[0], which is then crossed itself), so a peer Thread's `unmount` opens no window between a check
   and the cross. A dissolved union is a plain handle on member[0], which is
   what `base` is — but a `STALK_OPEN` union handle is member[0] OPENED, and a
   Dev may refuse to walk an opened Spoor (9P forbids a `Twalk`, the
   zero-element clone included, from an opened fid; the test fixture refuses
   what Stratum refuses). While the union lives that never shows, because every
   resolution leaves through the point. Dissolved, both sites therefore resolve
   from `stalk_union_handle_walkable(base)`: the UNOPENED clone of that member
   which the full snap already retains for the readdir dedup probe, matched by
   identity `(dc, devno, qid.path)` and never by index — the snap skips a member
   it could not open, and a mount landing between the snapshot and the quarry's
   own cross can make `m[0]` a different member than the handle. No match (the
   point-only snap of an `O_PATH` handle, itself unopened) returns the handle.
   The first version of this rule cloned `base` directly and was caught by its
   own kernel test on the fixture, not by the on-device probe, whose members
   are `/proc` and `/ctl` — kernel Devs that walk an opened Spoor happily. The
   base-set site records the choice in `wbase` (where a depth-0 component is
   walked from), recomputed on every pass since a symlink restart may re-anchor
   `base`. `STALK_MOUNT` never degrades — it takes a mount point as a KEY
   and hands no Spoor to EL0: a path THROUGH a union point keys the point,
   live or dissolved (the point-unreachable fallback is skipped for it), and a
   path that nets to a union HANDLE used as its base keys member[0], the
   identity that handle names, once the union has gone (see item 4). Since 2026-12-31
   the consult stands in the step itself, in its arm for depth 0 (`stalk_stand_at_base`), so
   it holds for every step from the base.
3. **Round 3 (2026-09-21) widened both to every consumer of the handle.**
   `wbase` is the unopened form whenever the handle carries a snap, live or
   dissolved: while the union lives every step from the base goes through the
   members (until 2026-12-31 the first one only: a `..` back to the base, or a
   relative symlink found at the union's top level, walked from `wbase`, and before
   r3 F2 from the opened handle, ENOENT on dev9p). A dissolved handle's point is not
   asked for a clone (its session can be gone): `"."` is member[0]. A `STALK_REMOVE` parent that is a union point is
   reported by the resolver itself (`stalk_remove_parent`'s `union_point`),
   whose callers are `dir_entry_of_kpath` and `dir_to_change`
   ([[sub-kernel-syscall-dispatch]]: every unlink, rmdir and rename, native and phenotype),
   because the consumer's old re-probe of the table after `stalk` returned read
   a dissolve to ZERO members as "an ordinary directory" -- the covered one (r3
   F3). And the calls that change a directory by its descriptor resolve `/` from it
   (`dir_to_change`), so a dissolved union is member[0] for them exactly as for
   `openat` (r3 F5). `readdir` keeps the members it opened, by design.
4. **`STALK_MOUNT` names the base at the bottom of a crossed base** (r3 F4). A
   base that is a mount point crosses before the loop; under `STALK_MOUNT` a
   resolution that ends at `floor_depth` (`"/"`, `"."`, a `..` run back down)
   unwinds that crossed clone and names the base, so `unmount("/")` names a
   mount over the root and `MREPL` re-keys instead of stacking. Before, the key
   was the mounted root's identity, which nothing is keyed on; d5c58d76's floor
   had removed `"/.."`, the one spelling that reached the root's own key. For a
   union HANDLE as the base (`.` on a union dirfd), it is the union's point,
   as for the path that the handle was opened by: the base is not crossed while the
   union stands. With the union gone and something mounted on member[0], the base
   is crossed, and "the base" is `wbase`, member[0] (shed r4 F4, `mount_names_base`;
   `stalk.mount_names_the_handles_union`).

### The unopened form of a handle (`stalk_unopened`)

`stalk_unopened(h, &why)` gives a fresh, unopened Spoor for the directory that `h` is open on:
`clone_walk_zero` of the handle's walkable form, and for a union handle a point-only
`union_snap`, so the whole union stays reachable from it. It resolves nothing, so it asks for no
search permission and crosses no mount. SYS_SPAWN_FULL_ARGV makes a child's root with it
([[sub-kernel-syscall-dispatch]]), and SYS_CHROOT and SYS_PIVOT_ROOT the caller's own when they are
given a directory that is open ([[sub-kernel-territory]]): resolution walks from the root itself,
where a mount's opened source is copied at each crossing. It once was a lookup of ".", which did both: it refused a
directory the spawner may not search, and dropped the `noexec` mark of a mount on it, because the
child's root was then the mounted one (audit round 2, B2-2). Witnesses: `spawn_root.a_union`,
`spawn_root.the_directory_itself`.

### Symlink expansion (DISTRO D-1)

A walked component whose qid carries `QTSYMLINK` (dev9p maps `P9_QTSYMLINK`;
native Devs never mint it) and whose disposition says FOLLOW is expanded by
`stalk_expand_link`, which reads the target and splices it into the component
stream. Three dispositions, and the split between "splice in place" and "restart
the whole resolution" is a **soundness** decision, not an optimization:

- **Absolute target -> RESTART, re-anchored at the caller's OWN Territory
  root.** Never a global root — so a confined Proc's `/bin/sh -> /bin/busybox`
  resolves *inside its container by construction*, not by a call-site audit
  (I-28). The root is taken with `territory_root_ref` (the RW-4 SA-F1 atomic
  read+ref, so a concurrent `pivot_root` cannot free it mid-expansion) and held
  for the rest of the resolution. The restart is free of re-walk cost: the
  rebuilt buffer is exactly `target ++ remaining` resolved from the anchor.
- **Relative target bearing `..` -> RESTART.** The load-bearing case: a `..` pop
  must land on a 1:1 trail entry, and only a fresh resolution — POUNCE disabled
  by the `..` now in the path — guarantees the whole trail is 1:1. Compressed
  (pounced) trail entries and `..` pops can **never coexist**, which is
  *precisely why* a `..`-bearing target cannot be spliced in place.
- **Relative, `..`-free -> splice in place**, trail intact, resolution
  continues at the spliced target.

Guards, all of the hostile-Dev-defense class this file already runs elsewhere:
the `readlink` return is bounded (`> SYS_OPEN_PATH_MAX` rejected *before* it is
used as a length — a Dev returning more than it was handed would read past the
buffer at the NUL scan otherwise); an embedded NUL in the target is `T_E_INVAL`
(the namebuf is NUL-terminated, so a NUL would silently truncate a component
into a different name); the follow count is bounded at `STALK_MAX_FOLLOWS` (40,
Linux SYMLOOP parity) -> `T_E_LOOP`, and cycles simply burn the budget with no
visited-set, exactly like Linux. Intermediate symlinks are ALWAYS followed (they
are directory positions); `STALK_NOFOLLOW` governs only the FINAL component, and
a trailing slash overrides it (POSIX 4.13: `link/` names the directory the link
resolves to). **Mount membership wins over a symlink** at a component that is
both.

### Served links — contained beneath their mount (DISTRO 4.6)

A link whose Spoor's Dev answers `remote` is **served**: a remote server wrote
it, so the caller's own root (the boundary above) is the wrong one for it — an
export could otherwise serve `talks -> /home/u` or `deck -> ../../../etc` and
steer any guest resolution that crossed the link. dev9p answers from the
session's remote declaration (`dev9p_spoor_remote`, HAUL-DESIGN 4.8), which
Haul sets on its direct mount (`SYS_ATTACH_9P_REMOTE`) and on `--post`
(`DMSRVREMOTE`, stamped on every attach over the service). `stalk_expand_link`
hands a served link to `stalk_expand_served`, which always RESTARTS, from the
link's **anchor**:

- **The anchor** is the root of the innermost mount crossed on the way to the
  link. `stalk_core` keeps `struct stalk_anchors` beside the trail: a bit per
  entry that a crossing produced (the base cross, a descent cross), set where
  the crossing happens and cleared by the `..` pop and at `restart:`, so no bit
  ever stands at or above `depth`. At a union's top level the anchor is the member
  holding the link, never the union point, where a relative target would search the
  other members first: `stalk_union_child` leaves that member's root with a link it
  finds (`held`), and nothing is looked up again. A union child on the trail sets its
  bit in `umask` too, for its member's root is not there; `stalk_expand_served` finds
  it by the child's name with `stalk_union_member_holding`, the remove path's own
  first-hit selection, and names the child it wants. With no crossing on the trail the anchor is the base (a
  dirfd inside the served tree); a union handle's base anchors at its walkable
  form (`clone_walk_zero`), never with its union.
- **The member that held the child, or none.** A peer Thread can change the union between
  the step and the expansion. Another member may hold the name then, in the same export,
  where the session check below sees nothing: until 2026-12-31 the link of one member was
  resolved in the other's tree, a file that the path names neither before nor after the change.
  With `want` the search takes only the entry the walk went through, and anything else is
  `STALK_GONE`: the whole path as it stands is asked again from the base
  (`stalk_expand_again`, a restart that counts as a follow). `stalk.union_changes_on_the_way`
  brings the change behind every look at the table, `stalk.served_same_session` during the
  readlink.
- **The anchor is that directory, not what is mounted on it.** It is not crossed when the restart begins
  (the base is `ex->owned_anchor` then), and if it is a mount point, which only a union's own directory is, it carries `CITSELF`, so
  a path that ends on it (a target `.`, `/`, `../..` to the top) ends there as well, for an open, a create's
  parent and a remove's. Without the mark `rm link/name` acted in the union's first member. The base is
  never marked: it was no point when the walk began, and others can hold it.
- **A Proc without a root** has nothing to re-anchor at: an absolute target answers
  `T_E_NOENT`, from a directory it holds as well (`stalk.symlink_follow`).
- **The rebuild** is the components walked below the anchor, then the target
  (an absolute one drops those components), then the rest, and the restart
  begins FROM the anchor — so its `..` stops there, the target's and the
  caller's alike. The components come from the LOGICAL stream (the consumed
  record, then the current buffer) at the offset the crossing recorded
  (`loff`), which survives a splice because a splice never moves a consumed
  component. A `..`-free relative served target takes the restart too, not the
  in-place splice: every later restart — a local link's `..` rebuild included —
  then begins at the anchor, where a restart from an earlier base would re-walk
  an earlier target's `..` with nothing to stop it (the nested trap the design
  pass found; `stalk.served_contain`'s `n1 -> ../d2/n2` leg).
- **Fail-closed.** No anchor, an anchor whose Dev does not answer remote, or
  one on a different session than the link (`dc`/`devno` differ) refuses the link with
  `T_E_ACCES`. The anchor is always on the link's own
  session — everything after the innermost crossing is walked inside it — so
  the check is a backstop. A union
  handle's walkable clone that fails to mint is `T_E_IO`, the failure a
  crossing reports, never the refusal.
- **Lifetime.** The anchor is ref-held in `owned_anchor` until
  `stalk_expand_free`; a new one is referenced before the old one is let go,
  since a second served link with no crossing since the first re-anchors at the
  same Spoor. Every expansion counts toward `STALK_MAX_FOLLOWS`.

The remote declaration only NARROWS: a false one, by an attacher about its own
session or a poster about its own service, can only confine resolutions through
it. Not every 9P mount is contained — the boot's pool mounts carry absolute
links that must resolve at the caller's root (`sh -> /viv/abin/sh`). The edges
(a local bind of part of an export anchors narrower; a local bind beneath a
remote mount is not remote; `/n/haul/deck/../..` with `deck` served stops at
`/n/haul`) are DISTRO 4.6's. So is the scope limit: containment is the
resolver's, and `readlink` still returns the server's text verbatim, so a
program that re-resolves that text itself (musl's `realpath(3)` runs its own
readlink loop) gets the Linux answer, an absolute target from the caller's
root.

### The landed name (`stalk_landed`, SYS_CHDIR's store)

Since 2026-10-06 ([[dec-2026-10-06-chdir-physical]]; STALK-DESIGN 4.3)
`stalk_landed` reports the name of where a `STALK_WALK` landed, relative to
its start: `""` for the start itself, else `/c1/.../cn`. Change-directory
stores it ([[sub-kernel-territory]]), so the cwd holds no `.`, `..` or link
component, and `cd link/..` lands where `ls link/..` reads. Change-directory and
a spawn's cwd tail reach it through one resolver, `sys_dir_landed_name`
([[sub-kernel-syscall-dispatch]]), which adds the directory and search checks
and answers each refusal's errno; `stalk.dir_landed_name` runs it over the
fixture (ENOENT, ENOTDIR, the 0644 `nox` for EACCES, EINVAL, a relative path
joined to the cwd).

The name is built the way the trail is, in a `struct stalk_name` that
`stalk_core` takes as an optional argument (NULL for every other caller):
- a push appends the components its entry consumed, the same names the
  entry's `Path` gets: one for a per-component hop, the whole run for a
  pounced or split run, none for a base cross;
- a `..` pop truncates to the entry below;
- a crossing in place keeps the name, because a mount point's namespace name is
  the mounted root's;
- a restart truncates to the new base's name: the root's (`""`) for an
  absolute target, unchanged for a `..`-rebuild, and for a served link the
  anchor's, which is the name of the crossing entry it stands on or of the
  union point its member covers.

`end[d]` records the length once `trail[d]` stands, and `base` the current
base's length. Nothing in the resolver reads the name. It is never taken from a
Spoor's `Path` either: I-33 makes a Path non-load-bearing, a Path may be
absent, and under a chroot a Path carries the outer prefix. A name that
outgrows the caller's buffer latches `overflow` and the walk fails with
`T_E_INVAL`, even if a later `..` would have shortened it.

The name is then walked once more from the same start, and the result must be
the same node (Dev class, instance and qid path, the mount table's identity) or
the call fails with `T_E_INVAL`. Building the name alongside the trail makes it
the name of the landed node everywhere but one place: a served link resolved
from a union member re-anchors at that member, so it can land on a node that an
earlier member shadows at the same name, and such a node has no name in the
caller's namespace. The check also makes `start` a contract: an absolute link
re-bases the name at the Territory root, so a start other than the root fails
it.

Two walks can meet two mount tables, when a peer Thread changes it between them, and a
difference says nothing about the name then. So `stalk_landed` reads the count of the
table's edits (`territory_edits`, [[sub-kernel-territory]]) before the first, and
begins again if the results differ and the count does, 40 times at most; then the name is refused with
`EINVAL`, as one that leads elsewhere.

`stalk.landed_name` names each landing: plain, `.`, a trailing separator,
`..`, an in-place splice, the absolute and `..`-rebuild restarts, a chain, a
mount crossing, three served links (contained at the anchor), and the same
`d/up` link run local as the control that climbs out. Through the union
`[uL, uR]` two served links in `uR` are named from the union point, at the top
level and one level down, and a served link that lands on a node `uL` shadows
is refused, while the same link run local is named. An absolute local link
reached below a served anchor (`phx` mounted over the export's `d2`) re-bases
the name at the root, and absolute served targets are named from the
crossing. A buffer overflow fails with EINVAL.

`stalk.landed_roots` stands on roots the battery does not: a Territory
chrooted below an attach whose root names itself `/`, where every Path
carries the outer prefix (`/a/deep`) and the landed name must not (the I-33
negative); a served Territory root, where a served link with no crossing on
its trail names from the base; and a mount over the Territory root, crossed
at the base. `stalk.landed_identity` replaces a crossing's mount while the
walk follows a served link in it, so the name walks into the replacement:
the same source again is named, while one on another Dev or from another
attach, each holding the same qid path, is refused. The base-cross push
(`stalk_name_push` with no components) has no witness that can turn red:
`end[]` starts zeroed, which is the base's length on a first pass, so only a
base cross after a served re-anchor (an anchor that is itself a mount point)
could tell, and since 2026-12-31 there is none: an anchor is taken as it is. It is
a root that a crossing led to already. A union's own directory can be one, as the member that
holds the link, and crossing it again looked for the link's target in the first member.

### The phenotype accumulator (Design D)

`crossed_pheno` is a boolean the exec resolver threads through the
crossing path: true iff the resolution stands behind an `MPHENO_LINUX` mount (the
`/viv/bin` subtree — VIVARIUM section 13's second phenotype-declaration
channel). A crossing only ever sets it. A `..`, and a symlink that is spliced in place, take it back to
what is left on the trail: `stalk_pheno_left` reads the innermost crossing's bit of `pmask`, or the seed when
no crossing is left. So `/viv/bin/../../bin/ut` is a native program, and so is what a link in a marked
member leads to in an unmarked one (`stalk.pheno_after_dotdot`, `stalk.union_marks`; the mark stayed until
2026-12-31). It is recorded **before the cross can fail**, so the *fact* that a
pheno-mount lay on the path is never lost to a cross failure (the cross fails
closed; the flag does not). In a union, only the **winning** member's phenotype
is OR'd — a losing member's Linux mount must not stamp a resolution that landed
elsewhere.

The seed is the subtle part. The accumulator is initialized at the `restart:`
label to `territory_root_pheno` — the *resolving* Territory's own declaration
(the container's, since chroot swaps `root_spoor` and no crossing ever fires
from inside a container) — NOT to false. It must sit at the shared label, not
above it: a seed hoisted to the first pass only would let an absolute symlink
inside a container (`/viv/bin/helper -> /bin/ut`) drop the declaration and
revert its target to native. Both outcomes are then preserved — in the user
namespace the same symlink lands native; in a container it stays Linux. This is
I-43's shape-not-authority kept at the resolver: stalk decides which ABI
numbering the exec'd image will present, never what it may do; the enforcement
half is [[sub-kernel-syscall-dispatch]]'s execve re-decision and
[[sub-kernel-proc]]'s commit.

A served re-anchor (above) is the one restart that is not a departure: the
resolution stays beneath the anchor, so the mounts crossed to REACH the anchor
still stand above the final location. `stalk_anchors.pmask` records the
accumulator at each crossing, the expansion stores the anchor's in
`anchor_pheno`, and the seed ORs it in while the anchor is the base (`base ==
owned_anchor`; a later local absolute link moves the base to the Territory root
and drops it). Without the carry a relative served link inside a Linux-declared
export would lose the phenotype it kept before containment, when it spliced in
place (`stalk.served_pheno`, whose sabotage run turned exactly that leg red).

### The POUNCE (fused component batching)

When the path has no `..` (`path_has_dotdot` — a pop into a compressed run
has no Spoor to land on), the Dev has `walk_attrs`, and logical depth
remains, the resolver gathers the maximal run of real components (budget =
`min(STALK_MAX_DEPTH - logical_depth, DEV_WALK_ATTRS_MAX = 16)`; a `.` /
`..` / over-long token ends the run and is left for the outer loop) and
issues ONE `Dev.walk_attrs` call — on dev9p one `Twalkgetattr` RPC
returning each walked component's full attributes. Then:

- **Base X-check** — one `stat_native` per run, or the previous run's
  `carried` leaf record (both server-fresh samples of THIS resolution; the
  same unsynchronized-snapshot TOCTOU envelope as the per-component loop).
- **The sentinel latch**: `DEV_WALK_ATTRS_UNSUPPORTED` (a STATIC object
  that must NEVER reach `walkqid_free`) means this session's server lacks
  the extension (dev9p latches the first ENOSYS), or, unlatched, that a walk of
  several names failed with something other than ENOENT and cannot say at which
  name (B-3h audit round 3). Release the untouched
  clone, rewind to `ends[0]`, `goto per_component` — the whole resolution
  degrades to the per-component loop with identical results, so its X gates and
  mount split run in order. Leg: `stalk.walk_attrs_unknown_failure`.
  The re-walk of a prefix, at a mount or link split, takes the same fallback: it
  binds a fid of its own, which the caller's share can refuse although the batch
  went through. Until 2026-12-24 it failed closed instead, and a program at its share read
  `T_E_IO` for any path whose mount point lies two names deep (`/home/NAME`), where
  `/tmp` gave `T_E_MFILE`. Leg: `stalk.walk_attrs_unknown_mount_split`.
- **The shape contract** (P-3 SA-11): a full BIND walk must have
  transitioned `nc` (`w->spoor == nc`); partial and query forms must carry
  `w->spoor == NULL`. Violations fail closed — pushing an untransitioned
  `nc` would later clunk the parent's SHARED fid.
- **The fail-ordering post-scan, LEFT-TO-RIGHT** (the audit's #1 target):
  component j's X-gate is `sts[j-1]` (the base pre-batch); an X-denial at
  j MASKS everything past j INCLUDING a partial walk's miss —
  `T_E_ACCES`, never `T_E_NOENT` — so a caller cannot existence-probe
  under a forbidden directory. The mount test of j precedes j's own
  X-check, byte-identical in order to the per-component loop.
- **Mount-mid-run split**: the batch may have walked PAST a mount point
  server-side (everything deeper is the UNDERLYING tree's answer — junk).
  On a `mount_is_point_id` hit: discard the batch and cross at once. The reply
  has the point's `(dc, devno, qid)`, which is all the mount table is keyed on, so
  nothing walks to it: a throwaway Spoor with that identity and the point's name
  finds the source, and the lent root goes on the trail as ONE entry for
  `split_at + 1` names, with its anchor, its landed name and its phenotype, and no
  carried attrs. `tip_crossed` tells the next step that the crossing is done: a root
  that is itself a union point with a covered member is searched as the directory
  it is, as a cross-on-descent leaves it. A union is searched from its point, so
  there, and where the mount has gone since the scan, the validated prefix
  `[0..split_at]` is walked again (one extra RPC) and the next iteration's
  cross-on-descent does the rest. A full BIND walk's leaf is exempt (the
  quarry/descent machinery owns it). A prefix re-walk that no longer matches (racing
  unlink/rename) fails `T_E_NOENT`, as a sequential racer would.
- **A failed run**: NULL with a reason other than a miss or a caught note's `EINTR`
  is taken one component at a time, whose X-checks come first. A run of one name too: the reason may be a
  write-behind leg's, about a file that a mount covers or that this walk does not open. A server may
  answer a failure past its first name with an Rlerror for the whole op, as Stratum
  does for a mid-run EIO, and only the base was checked, so the reason would otherwise
  tell a caller with no search on `secret` that `secret/x` exists
  (`stalk.fused_failure_keeps_the_x_gate`, for the cached open's reason too). The whole run goes that
  way (`pounce_past`): a fused walk of what is left would ask for the same failure once for each name,
  and a write-behind leg waits before it gives one (`stalk.a_failed_run_is_not_asked_again`). A miss with a run of one is reported as it
  stands. A caught note's `EINTR` names no component, and a step would walk again with
  the note claimed, so the resolution fails with it at once (M15 round 6 F4;
  `dev9p.m23_stalk_eintr_names_no_component`).
- **Partial, no split**: the miss at component k is real; report NOENT
  only after `sts[k-1]` passes the X-check (the invariant's last
  obligation).
- **Carried attrs**: a run's leaf record seeds the next run's base X-check
  and the `STALK_OPEN` final R/W check (open = walkgetattr + lopen = 2
  RPCs); invalidated on EVERY tip-changing event — cross-on-descent,
  quarry cross, `..` pop, split push, any per-component hop.
- **`logical_depth`** counts REAL components consumed (runs compress the
  trail array), enforcing the `STALK_MAX_DEPTH` surface `depth` no longer
  measures; monotone because `pounce_ok` excludes `..`. The per-component
  arm enforces BOTH caps when pouncing is possible, so a
  `walk_attrs`-less tail cannot resolve where the pure loop would INVAL.

### STALK_STAT — the walk-query (1-RPC stat)

The FINAL run of a `stalk_stat` resolution passes `nc == NULL` — dev9p
sends `newfid = P9_NOFID`, nothing binds on either end, and the leaf's
fused record is the answer: no handle, Spoor, or fid ever exists.
`stat_out->devno` is stamped from the run parent (#100 — the fused leaf
inherits the session identity `Chan.dev`, matching `spoor_stat_native`).
The success exit never touches `*errp`. Fallbacks (a `walk_attrs`-less
final Dev, a mount-point leaf — POSIX: stat reports the MOUNTED root — or
a zero-component path) materialize a quarry, `spoor_stat_native` it, and
clunk it: the old O_PATH+fstat shape minus the handle-table round trip.

`STALK_NOFOLLOW` makes the final component's own record the answer, so a
link reports `T_S_IFLNK`. Its callers are native `SYS_LSTAT` (136) and the
phenotype's `newfstatat` with AT_SYMLINK_NOFOLLOW; native `SYS_STAT` passes 0
and follows. The readlink core takes the same no-follow subject through
`stalk_err` with `STALK_WALK | STALK_NOFOLLOW` ([[sub-kernel-syscall-dispatch]]).
`sys_stat.lstat_readlink_for_proc` drives both over the D-1 symlink fixture:
lstat of a live, a dangling and a self-looping link answers the link where
stat answers the file, `T_E_NOENT` and `T_E_LOOP`; a link earlier in the
path is followed; readlink reads relative and absolute targets verbatim and
answers `T_E_INVAL` for a file or a directory, `T_E_NOENT`, `T_E_ACCES` at a
component without X-search, and `T_E_LOOP` through an intermediate loop.

### The FID-LIFECYCLE cached-open arm

The FINAL run of a plain read-only `STALK_OPEN` (`omode == 0` exactly —
OTRUNC / write / OEXEC / O_PATH never take it) on a Dev with `open_cached`
may be served from a snapshot: the Dev revalidates server-fresh (a forced-wire
walk that binds the fid the open keeps unopened; on a B1 LOOSE client the records
may be cache-served and nothing binds until the open first needs a fid),
snapshots the fully-page-cached content, and returns an OPENED Spoor plus
the walk's records in `sts`. **The resolver keeps every permission
decision** — the same left-to-right X post-scan, then the final R/W gate,
identical fail ordering. ANY mount hit in the run (leaf included — this
path has no quarry-cross) discards the cached open (`spoor_clunk` waits for
nothing: a loose open sends nothing, and a strict open's kept fid clunks
asynchronously) and falls back to the normal walk, whose split/cross machinery
owns the crossing. A NULL return reveals nothing — the observable outcome
is the normal path's — unless the Dev recorded why with `dev_walk_failed`:
the resolver clears `walk_errno` before the call, and a NULL with it set fails
the open with that errno (dev9p's holder leg, interrupted by a caught note,
ended by a death or left without room for the run, which is held still; M15 round 5, R5b-F3), but
only EINTR does so at once: any other reason goes name by name first, as **A failed run** above.

### The final hop

`STALK_WALK` / `STALK_MOUNT` / `STALK_STAT` return the quarry unopened
(navigation / create / chroot / mount / metadata bases are exempt from the
R/W gate — the single-hop O_PATH carve-out; POSIX stat authority is the
path X-search only). `STALK_OPEN` runs `perm_check(perm_want_for_omode)`
(consuming `carried` when valid — the quarry's own walk-fused record) then
`Dev.open`. Open returns EITHER the same Spoor opened in place (dev9p /
devramfs) OR a DIFFERENT owned Spoor that REPLACES the quarry (devsrv
open=connect consumes the `/srv/<name>` node and returns the connection
endpoint — stalk-3b-β). The adoption arm clunks the spent quarry, adopts
the replacement, and transplants the walked name onto it (#66a F2,
[[fnd-66a-r1-f2]] — fd2path must report `/srv/corvus`, not the endpoint's
born-"/" name).

A failed final `Dev.open` reads the 9P open errno before unwinding its
unpublished quarry. `stalk_err` returns its positive magnitude to SYS_OPEN;
unknown/non-9P errors remain EIO. Resource admission errors no longer collapse
into transport failure. [[sub-kernel-ninep-dev9p]] owns the per-open record.

**Only the final open may unwind for a caught note.** A walk that a note unwound has no
answer about the name, and a connect or an accept would fail for it. `stalk_core` wraps
`stalk_resolve`: it saves the thread's `note_interruptible` and clears it for the
resolution, the final `dev->open` alone runs with the saved value, and the wrapper
restores it on the way out. The walk rides the note out, as a Linux path lookup does, and
the open's wait then takes it. Test: `stalk.open_is_the_only_interruptible_step`.

## Data structures

None persistent. Per call: `struct Spoor *trail[STALK_MAX_DEPTH]` (40
pointers), `char namebuf[SYS_WALK_OPEN_NAME_MAX + 1]` per component, and
`struct stalk_anchors` (three `u64` masks + 40 `u16`
logical offsets = 104 B, the served-link anchor record) — all on the 16 KiB
kernel stack. The POUNCE run (`struct stalk_run`: `names`/`lens`/`ends[16]` +
`struct t_stat sts[16]`, 1.8 KiB) is not: every crossing, link and 9P call of a
resolution would lie below it. The first batched run takes it (`proc_stage_try`: the bounce budget's, or
what is free), each way out gives it back, and without memory for it the
path is walked one name at a time, which refuses nothing and is told to nobody. It goes back as soon as the walk goes on by single names, and
before the leaf's own steps: kept, it took the last page of a budget from the buffers of a link or the members of a large
union, and refused a walk that has no need of it (`stalk.a_walks_memory_is_counted`). `stalk_landed` adds a `struct stalk_name` on its own frame (40
`u16` ends + the caller's buffer pointer, ~104 B); the name buffer is the
caller's. Symlink expansion allocates a
`struct stalk_expand` on demand (two pages of the walking thread's bounce budget, or of its calls' once that is spent: `proc_stage_alloc`, [[inv-i32]]; the double path buffer it flips
between, a target scratch, a consumed-prefix record, the follow counter, the
ref-held `owned_base` re-anchor root, and the ref-held `owned_anchor` served
re-anchor with its `anchor_pheno`) — freed at `stalk_expand_free`;
resolutions that never cross a symlink allocate nothing. A union component
snapshots its member sources into a `struct union_members`: 16 inline, on the
stack, and for a larger union an array of call pages sized from the count that
`mount_members_snapshot` answers, taken again if the union grew in between
(the room doubles, up to `PGRP_MOUNT_CAP`). No stack array is sized from the
cap, which a 16 KiB kernel stack could not hold at 1024. That allocation is
one a union walk can fail (the other is a member's Spoor, whose refusal ends the walk
with `T_E_NOMEM` too, lent or cloned): `union_members_take` answers `T_E_NOMEM` with
nothing held, and each of its four callers (the union walk, the create
member, the remove holder, the union-open snapshot) ends the resolution with
it. The mount-table entry
(`struct PgrpMount`, 64 B, under its point's `struct PgrpMhead`, which holds
the `(dc, devno, qid_path)` key; both private to `territory.c` since the
dynamic table) and `Spoor.devno` (Plan 9 `Chan.dev`,
minted per attach session by `spoor_next_devno`) belong to the territory
and spoor dossiers; the key's `devno` axis exists because every dev9p
session shares `dc = '9'` and every attach root has `qid.path == 0` — two
concurrent sessions' mount points are indistinguishable without it.

## Concurrency

stalk itself takes NO locks and keeps all resolution state on the stack.
Its two shared-state touchpoints:

- **The mount table** — read via `mount_lookup` (ref-held return), `mount_first` (the same, with the
  number of members), `mount_is_point_id` (membership only), and `mount_members_snapshot` (the
  whole union set + flags, atomically — UM-8 F4), all under the per-Territory
  `ns_lock` (RW-4 SA-F1; the lock lives territory-side and is never held
  across `clone_walk_zero` or a walk). Any new mount-table / `root_spoor`
  reader MUST go through these — a bare lock-free read reopens the multi-thread
  UAF the P6 lift exposed. The symlink re-anchor's `territory_root_ref` is the
  same accessor, so an absolute-target expansion cannot race a `pivot_root`.
- **The borrowed `start`** — pinned by the CALLER's ref since #844
  (`sys_lookup_spoor` transfers one; `territory_root_ref` for FROM_ROOT).
  stalk's borrow is safe exactly because the callers hold it.

The X-search is open-time-only: perms are snapshotted at resolve time;
`SYS_READ`/`SYS_WRITE` re-check only the handle RIGHT (the A-3 model).

## Invariants enforced

- **[[inv-i28]]** — containment (`..` pops the in-call trail, clamped at
  `start`; the cwd join is convenience, not authority — stalk re-clamps),
  the per-component X-search on every hop including crossed roots, the
  POUNCE fail-ordering equivalence, and mount-cross by full Spoor
  identity. **Symlink expansion is contained by the same machinery** (D-1):
  an absolute target re-anchors at the caller's OWN Territory root, never a
  global one, so a confined Proc's absolute link resolves inside its container
  by construction; expanded components re-enter the per-component gate family;
  follows are bounded at 40. A **served** link (DISTRO 4.6) is contained
  narrower still: the resolution re-anchors at the root of the mount it was
  reached through and restarts from there, so neither an absolute target nor a
  `..` (the target's or the caller's) leaves the export; a served link with no
  remote anchor on its own session is refused (`T_E_ACCES`).
- **[[inv-i33]]** — the resolver is WRITE-ONLY to `Spoor.path`
  (`spoor_path_extend` / `spoor_path_transplant` at the walk/cross/adopt
  hooks); no resolution or permission decision reads it; a path-alloc
  failure leaves it NULL and the walk still succeeds.
- **I-1 / I-3** (composed, union) — a union is a member SET at one mount
  identity; acyclicity and per-Proc isolation are the territory's to enforce
  (`would_create_mount_cycle` at `mount()`; the set added under `ns_lock`).
  stalk only *resolves* across it, atomically snapshotting the set so a
  concurrent unmount cannot cross a member it did not inspect (UM-8 F4).
- **I-43** (composed, pheno-mount) — stalk THREADS the phenotype (`crossed_pheno`,
  seeded from `territory_root_pheno` at `restart:`, OR'd on a winning cross, and after
  a `..` or a link that of what is left on the trail), deciding which ABI numbering the exec'd image will present. It reads
  no capability and confers no authority; the shape-not-authority enforcement is
  [[sub-kernel-syscall-dispatch]]'s and [[sub-kernel-proc]]'s.
- **I-3** (consumed) — cycle-freedom is enforced at `mount()`
  (`would_create_mount_cycle`); the cross loop's bound is a backstop, not
  the proof.
- **I-22** (composed) — no `principal_id` bypasses `perm_check`; only
  `CAP_HOSTOWNER`/`CAP_DAC_OVERRIDE` do, inside `perm_check` itself.

## Error paths

`stalk_err` writes exactly one cause per NULL return: `T_E_NOENT` (walk
miss — a NULL with no reason, a server's `ENOENT`, devramfs `nqid != 1`, partial-run
miss, split re-walk race), a failed walk's own reason through `dev_walk`, by value
(ERRORS.md ER-2: only a miss reads `ENOENT`), `T_E_ACCES` (any X-search or final R/W `perm_check` denial),
`T_E_INVAL` (unknown amode, NULL start/path, over-long component, trail /
logical-depth overflow, Dev without walk/open, a NUL-bearing symlink target),
`T_E_LOOP` (D-1: the symlink follow budget of 40 exhausted, or `O_NOFOLLOW`
meeting a final symlink under `STALK_OPEN`), a propagated stat errno
via `err_code` (magnitude of `[-4095,-2]`; `-1` and out-of-range collapse
to `T_E_IO` — never errno 1), `T_E_NOMEM` (no Spoor, no Walkqid, no room for a link's
text or a union's members), or `T_E_IO` (a cross failure with no recorded reason,
transport). Until 2026-12-25 a Spoor that could not be made read `EIO`, against ERRORS.md;
`stalk.no_memory_is_said` refuses each allocation of nine resolutions in its turn, by runs
and name by name, and wants the same file or `ENOMEM`, and nothing left behind.
`stalk_stat` additionally returns `-1` with `*errp` on a NULL `out`.
The kernel's own `perm_check` is the ACCES authority for what the resolver gates; a
server's own `EACCES` crosses by value like any other reason, and so does a cross
failure's (FT-2, 2026-11-30): `clone_walk_zero(src, int *why)` walks through `dev_walk`,
and when the Dev refuses with a recorded reason (a full fid table's `T_E_NFILE`, ARCH
21.12) sets `*why` to it; a Spoor that cannot be made is `T_E_NOMEM`, there and in
`stalk_stand_on`; a malformed reply or no reason leaves `T_E_IO`, and success
sets 0. `stalk_cross_src`, `stalk_cross_from` and the public
`stalk_cross_mounts(p, probe, out, crossed_pheno, int *why)` thread it. Every resolve
site starts a local at `T_E_IO` and fails the walk with it, quarry clones and union
members included (`union_walk_failure` takes the member's reason). Until this a crossing or a zero-component walk answered `EIO` for every refusal,
so a full table read as a device fault. Test: `stalk.cross_mount_reason` (the tip
crossing, the final quarry and a "." quarry each answer `ENFILE`; a refusal with no
reason answers `EIO`; with the clone allowed the walk reaches its target).
`stalk_union_has_child` is the readdir merge's presence probe. A broken member that
cannot answer it reads as not holding the name, so the later entry is still
listed: a name may show twice. The listing's cookie is an ordinal into the merged
sequence, so a member that answers on one page and not on the next moves it by one, and
a name can be passed over: known for a broken member, and why a shortage ends the
listing. A probe a caught note or a death ended answers `-T_E_INTR`, one the caller was
short for that reason, and the caller fails the call with it: the merged readdir returns
what it has gathered, else the reason, and create's existence check returns it
([[sub-kernel-syscall-dispatch]]). No create or
unlink follows from it; both ask `stalk_union_member_holding`.
A failure past the first name of a batched walk reaches the walk-NULL arm only from the
per-component loop, after dev9p's sentinel or the arm's own fallback, so the gate before
that name has run.

## Performance

Pre-POUNCE: one `Tgetattr` (X-search) + one `Twalk` per component on
dev9p. Post-POUNCE: one base `Tgetattr` + one `Twalkgetattr` per ≤16-run
(the 1:1 residual signature — the remaining Tgetattr IS the per-stalk base
X-check), with `carried` eliding the next run's base and the open's R/W
stat. The P-4 close: gofmt-91-pkg cold 21.8/22.1 s (−19–21% vs pre-POUNCE
fresh-pool), warm 8.3/8.2 s; the RT recount collapsed Twalk 23.3k → 10
(warm window) and the metadata trio ~75k → ~17k (cold); go4c build2-warm
4192 → 3006 ms (−28%) on the controlled pair. The Phase-2 attr cache was
DEFERRED on the recount (the fd-fstat class it targeted collapsed into
the fused op); the base-Spoor attr memo is the recorded seam. The
cached-open arm makes a fully-cached re-open 0-RT; devramfs and fixtures
resolve locally.

## Prosecution

Standing obligations for any change (the ARCH §25.4 POUNCE row is the
authoritative audit-trigger copy):

- **Each source that a path crosses is asked for its newer session, the covered member is
  not.** `stalk_cross_src` has two such places, the first hop and each mount upon a mount
  (`srv_again.a_mount_upon_a_mount_is_followed`). A replacement that would close a ring of
  mounts ends the path with `ELOOP` and leaves the entry as it was
  (`srv_again.a_ring_through_the_newer_tree_is_refused`). A restart uncovers nothing that a
  namespace had covered (`srv_again.a_covered_directory_stays_covered`).
- **Every trail push, pop and restart moves the landed name with it.** A new
  push site without `stalk_name_push`, or a new re-anchor without setting
  `nm->base`, stores a cwd that names a different directory from the one the
  walk validated. The name is write-only inside the resolver; nothing may
  branch on it. `stalk_landed`'s second walk is the backstop, so a change that
  weakens it (a looser identity, a skipped walk for some case) reopens the
  union-shadow case. Its identity is `stalk_same_place`: the directory, whether what is mounted on it
  counts (`CITSELF`), and the union the handle is on. A served link that ends at the top of a union's first
  member has the directory of the union's name and is not that place, so it is no working directory (`EINVAL`); until
  2026-12-31 the `chdir` was taken, and names in it were the union's.
- **The fail-ordering invariant**: an X-denial at component k masks
  everything past k including a deeper miss — ACCES never NOENT. Pinned
  by `stalk.pounce_acces_masks_noent`.
- **Pounce ≡ per-component parity** on every observable (`.`/`..` runs,
  mount-mid-run split, partial walk, both depth caps) — the whole stalk
  battery runs THROUGH the pounce (the fixture implements `walk_attrs`)
  plus the explicit A/B `stalk.pounce_parity_nowa`.
- **The three-shape lifetime discipline** (detach-vs-clunk on every
  failure branch; the sentinel intercepted before `walkqid_free` at ALL
  THREE call sites; the split re-walk's four exit shapes).
- **The amode guard**: a new amode must extend the entry guard AND land a
  final-hop arm — a missed arm must fail closed, not skip an open / a
  cross / a parent check (stalk-1 F1).
- **Carried-attrs invalidation completeness**: set only at full-push;
  cleared at every tip change. A stale record consumed after a cross is a
  wrong-Spoor permission check.
- **The cached-open arm keeps resolver-side checks**: any change must
  preserve the post-scan + final R/W gate + the ANY-mount discard
  (crossing is never the Dev's decision).
- **No lent Spoor leaves the resolver**, and none is opened: `stalk_stand_on` with
  `lend` only where the result is walked from, searched or asked for its metadata; a
  popped quarry with a lender is cloned first, and `open_cached`, which keeps the
  directory it is given, keeps the lender ([[sub-kernel-ninep-dev9p]]). A leak is an
  extinction, since `spoor_fd_ref` and `spoor_keep` refuse one. Pinned by
  `stalk.crossed_answer_fid`, with `stalk.cross_takes_no_fid` for the other
  side (nothing cloned that need not be) and `stalk.cross_parity` for the batched
  walk and the walk by single names landing in one place, under one name.
- **`..` containment**: the pop guard (`depth > 0`) and the borrowed-start
  no-op are I-28's floor. No call crosses a mount outside the resolver any
  more, so there is no second place to keep in step with it.
- **The served-link anchor record (DISTRO 4.6)**: a site that pushes or
  replaces a trail entry by CROSSING must set its `stalk_anchors` bit at the
  crossing's logical offset, and a site that pops must clear it. A missed set
  anchors a served link at an outer mount (wider, or refused); a missed clear
  leaves a bit above `depth` for a later push to inherit. A served link must
  never take the in-place splice (the nested trap). Pinned by ten
  `stalk.served_*` tests, each run both ways: with the declaration ignored the
  first six turn red; with the phenotype carry or the union re-derivation
  removed, their own legs do. `served_covered_member` has the link in the directory that a union
  covers, whose tree is that directory, and links that end at its top: it turns red when the anchor is taken for the point it
  also is. The other three, from the pre-audit self-review,
  each turn red alone under their own sabotage: `served_handle_base` (a union
  handle's index-0 point), `served_handle_popped` (a step after a `..`, through the union
  while it stands and from the walkable-form anchor when it is gone, and the `T_E_IO` of a killed clone) and `served_same_session`
  (a readlink hook swaps the union's members for another session's mid-walk:
  one leg differs from the link's session in its Dev alone, one in its
  `devno` alone -- the only difference between two dev9p sessions, which
  share a Dev -- so each half of the check turns red alone; audit round 1's
  F1 found the `devno` half untested). On the device, `haul-links`.
- **Type before permission, at every gate.** A non-directory answers
  `ENOTDIR`, never `EACCES` — the x bit on a non-directory says nothing
  about traversability, so a permission-first order answers the wrong
  question about a path that can never resolve as written. And `..`'s
  search check runs **before the pop**, while the directory being popped
  out of is still the subject.
- **The dot gates read the tip UNCROSSED; the trailing-slash gate reads the
  quarry CROSSED.** They ask different questions of one field — *where
  resolution stands* versus *what the quarry is* — and unifying them
  silently breaks whichever loses. `/mnt/.` must equal `/mnt`; a directory
  mounted over a file must make `file/` legal (`SYS_MOUNT` never installs
  one, but a kernel caller of `mount()` can, and a 9P server can re-type the
  point after the mount).
- **A dot arm needs its own copy of every gate.** `.` and `..` never reach
  `Dev.walk`, so anything added to the real-component arm does not cover
  them. Both tokens, not just `..`: two separate tasks named only `..` and
  the measurement showed both behaved identically in every row.
- **No caller may DECIDE before calling stalk.** Every gate here binds only
  what stalk sees, so a caller that resolves dots or strips a trailing
  separator and then acts on its own reading bypasses all of them for
  whatever path form it handles. This is the single defect class that has
  recurred at three independent layers. Joining and canonicalising stay
  separate operations and only stalk does the second — but a caller that
  *must* transform (the pouch splitter, whose kernel primitives take a
  parent fd and a leaf, not a path) is not thereby exempt: it strips, carries
  the assertion forward explicitly, and spends a `SYS_STAT` so **this**
  resolver adjudicates. Transforming is sometimes forced; adjudicating never
  is.
- **`STALK_STAT` and the cached-open arm are separate success exits and
  each needs the quarry-shaped gates repeated.** The trailing-slash check
  lives at three sites for exactly this reason — two of the three exits
  never reach the ordinary `return quarry`, and they read the leaf's fused
  record instead.
- **A union crosses the EXACT snapshot source, never a re-derived index.** The
  member set is snapshot atomically under one `ns_lock` hold; crossing the
  snapshot's `src[k]` (not "member k, looked up again") is what makes a concurrent unmount
  unable to cross a member the walk never inspected (UM-8 F4). Any new union
  operation snapshots the same way.
- **Union resolution SKIPS a faulting member; it does not fail the walk.** A
  member that fails to cross, is not a directory, denies X, or lacks the
  component is skipped (Plan 9 union semantics) so a later member's entry is not
  hidden behind an earlier member's fault (UM-8 F8). Only all-miss is `ENOENT`;
  only a clone OOM sets `*errp`. An X denial in a *union* member is a skip; an X
  denial in a *lone* directory is `EACCES` — do not conflate them.
- **Create and remove pick DIFFERENT union members.** Create routes to the first
  `MCREATE` member (`-T_E_ACCES` if none); remove returns the point uncrossed and
  the caller selects the member that HOLDS the leaf. A change that unifies them
  breaks one (UM-7 F3).
- **A symlink target's `readlink` is bounded before it is used as a length, and
  an embedded NUL is rejected.** Both are hostile-Dev defenses of the same class
  as the reuse-nc and walk-shape checks — an over-long return reads past the
  buffer at the NUL scan; a NUL truncates a component into a different name.
- **An absolute symlink target re-anchors at the caller's OWN Territory root**,
  and a `..`-bearing relative target MUST take the restart, never the in-place
  splice — because a `..` pop requires a 1:1 trail, and only a POUNCE-disabled
  fresh resolution guarantees it. Splicing a `..`-bearing target in place is the
  soundness bug the restart exists to prevent. Follows are bounded at 40.
- **The `crossed_pheno` seed lives AT the `restart:` label**, not above it, and
  is `territory_root_pheno`, not false. A seed hoisted to the first pass only
  lets an absolute symlink inside a container drop the declaration and revert its
  target to native — over-declaration is I-43-safe, but under-declaration
  silently changes an image's ABI shape.

- **A union handle's point is a capability on the COVERED directory unless
  the two rules above hold.** Prosecute every amode through the zero-component
  arm for a path that returns an uncrossed point clone to EL0, and every new
  consult of `union_snap->point` for both obligations. Device witnesses:
  `usr/symlink-probe` stages `union-a` (chroot ONTO a union of `/proc` + `/ctl`
  over a Stratum directory — point and member[0] in different instances, the
  only shape that discriminates — then dissolve it and open `"/"`) and
  `union-b` (hold the dirfd, chroot elsewhere, open `"."`); a marker file in the
  covered directory makes "which directory is this" a fact read back.

## Seams

- [[seam-372-latched-double-xcheck]] — on a `wga_unsupported`-latched
  session the pounce block pays its base X-check Tgetattr before the
  sentinel returns, then `per_component` re-stats the same parent (2×
  Tgetattr per component on `/net`-class fallbacks; idempotent).
- [[seam-posix-pathname-form-gates]] — the POSIX pathname-form family
  (resolution through a file reports NOENT not ENOTDIR; `.`/`..` out of a
  file resolve; a trailing slash is dropped; name-op errno loss). The fix
  family (#79–#84 + ER-2) is landed on the unmerged vivarium branch
  (`aux-2`, commits `6790c125..a0d146a7`, 2026-07-29) and reconciles into
  this lineage at its merge.
- [[seam-fid-monotonic-reclaim]] — a failed clone-walk / partial walk
  abandons a monotonic fid NUMBER (stalk-2 F2; RW-4 R3-F2 re-registered
  the ~2^32 burn bound; G2's dirfid cache recycles walk-fresh DIR fids
  but the general allocator never reclaims).
- The base-Spoor attr memo (the `carried` idea extended across stalks) —
  recorded at the P-4 close, NOT built: it needs an invalidation story
  and the data said the next lever was elsewhere.
- The handle-based dot + cross-mount `..` fidelity (Plan 9 `Chan->mh`
  back-pointers) — v1.x, lands with symlinks; v1.0's in-call trail
  containment is the audited invariant ([[fnd-stalk2-r1-f3]]).

## Caveats

- **A quarry cloned from a snap's `walkable` carries the member SOURCE's Path**,
  not the point's name (`stalk_build_union_snap` never transplants it), so
  `fd2path` of a file reached through a dissolved OREAD union dirfd names the
  source's original path, while an `O_PATH` handle falls back to a point-named
  Spoor. Cosmetic under I-33 -- every `->path->s` reader is introspection
  (devproc, exec's diagnostics, the ns render, `SYS_FD2PATH`) -- recorded so a
  future reader that resolves from a Path knows it is not the union's name.
- **`..` is contained at `start`, not the dirfd's real parent** — for a
  relative resolve from a dirfd, `..` at the base is a no-op.
  Over-restrictive vs POSIX `openat` (safe: it cannot escape).
- **The cwd join is a layer above** (LS-4, territory-owned):
  `territory_resolve_cwd` joins + lexically cleans `dot_path` with a
  relative path BEFORE stalk runs (only for the FROM_ROOT sentinel), so
  I-28 gains no new mechanism — but the join is combined-length-bounded
  (`SYS_OPEN_PATH_MAX` for dot + input together, LS-4 audit F1), cleans
  `.`/`..`/trailing-`/` lexically (why the in-flight #83 parity task
  exists), and the name-based `dot_path` goes stale if an ancestor is
  renamed. The handle-based dot is the v1.x upgrade. Mechanism detail
  pends the territory sweep's dossier.
- **O_PATH handles are navigation-only** (#81, June): `STALK_WALK` skips
  the final R/W check AND `Dev.open`, so the walk-open sites set
  `CWALKONLY` on the returned Spoor and `sys_read`/`sys_write`/
  `sys_readdir` reject it — else the perm_check-exempt O_PATH open is a
  read-bypass (it once leaked the 0400 `/system.key`). Never inherited by
  `spoor_clone` (the create-from-O_PATH-base pattern must do its own
  I/O). Enforcement lives syscall-side ([[adt-81-r1]] carries the round).
- **Superseded doc claims** (`docs/reference/104-stalk.md`, now a stub,
  carried these stale): stalk-3 is LANDED (see [[sub-kernel-devsrv]]);
  the "no batching at v1.0" performance note predates POUNCE; the
  "borrowed-start TOCTOU deferred" caveat predates #844 (closed); the
  `#848` pivot-vs-walk note predates RW-4's `ns_lock` (closed).
  Its mount-table figures predate the dynamic table ([[sub-kernel-territory]]).

## Provenance

(generated — incoming `touched` backlinks, newest first; never
hand-written)

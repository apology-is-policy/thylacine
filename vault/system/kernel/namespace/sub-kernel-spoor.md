---
id: sub-kernel-spoor
type: sub
title: "Spoor — the Plan 9 Chan: lifecycle, identity, and what a clone inherits"
parent: moc-kernel-namespace
code: ["kernel/spoor.c", "kernel/include/thylacine/spoor.h"]
audit: hard
guarded-by: [inv-i33]
validated-by: [gate-smp]
locks: []
hazards: []
abis: []
design: ["docs/ARCHITECTURE.md section 9", "docs/STALK-DESIGN.md"]
created: 2026-08-03
updated: 2026-12-31
---
## Purpose

A `struct Spoor` is Thylacine's Plan 9 `Chan`: a position inside one
Dev's namespace, plus the cursor and per-Dev state that position
carries. It is the object every namespace operation flows through —
`dev->attach` mints one at a mount, `dev->walk` advances it,
`dev->open` turns it into a read/write cursor, `spoor_clunk` retires it
— and the object every `KOBJ_SPOOR` handle points at, so it is also
what an EL0 file descriptor ultimately names.

This dossier covers the SUBSTRATE: allocation, the refcount, cloning,
retirement, and the identity fields. What is done WITH a Spoor lives in
[[sub-kernel-stalk]] (resolution), [[sub-kernel-territory]] (the mount
table that keys on its identity), and each Dev's own dossier. The
`Path` it carries is [[sub-kernel-path]] — a field of this struct with
its own note because its lifetime rules are separable.

## Contract

```c
void          spoor_init(void);                       // SLUB cache; extincts on re-call
struct Spoor *spoor_alloc(struct Dev *d);             // ref 1; NULL on d==NULL / OOM
void          spoor_ref(struct Spoor *c);             // +1; extincts on NULL/corrupt/pre<=0
bool          spoor_tryref(struct Spoor *c);          // +1 only while ref > 0; false once it reached 0
void          spoor_unref(struct Spoor *c);           // -1, free at 0; NO dev->close
void          spoor_clunk(struct Spoor *c);           // -1, dev->close THEN free at 0
int           spoor_clunk_rc(struct Spoor *c);        // spoor_clunk; returns dev->close's result
void          spoor_keep(struct Spoor *c);            // the caller's reference becomes a keep
void          spoor_unkeep(struct Spoor *c);          // drops one; the last hold of either kind closes c
bool          spoor_others_hold(const struct Spoor *c);   // anything but the caller's one reference?
bool          spoor_keep_is_last(const struct Spoor *c);  // would dropping the caller's keep close c?
void          spoor_fd_ref(struct Spoor *c);          // a handle slot now names c
bool          spoor_fd_drop(struct Spoor *c);         // a slot left; true on the last; full fence
bool          spoor_fd_open(const struct Spoor *c);   // does any slot name c? sequentially consistent
struct Spoor *spoor_clone(struct Spoor *c);           // fresh Spoor, copied state, ref 1
u64           spoor_next_devno(void);                 // monotonic from 1; never wraps, never reused
int           spoor_stat_native(struct Spoor *c, struct t_stat *out);
u64           spoor_file_size(struct Spoor *c);       // the stat's size, or BURROW_FILE_LIMIT_UNKNOWN
u64           spoor_file_size_vers(struct Spoor *c, u32 *vers_out);   // and the qid version it answered with

struct Walkqid *walkqid_alloc(int max_qids);          // >= 1 slot even at 0
void            walkqid_free(struct Walkqid *w);

u64 spoor_total_allocated(void);  u64 spoor_total_freed(void);   // diagnostics (tests build only)
```

The two release entry points are NOT interchangeable, and picking the
wrong one is a live bug class rather than a style question:

- **`spoor_clunk` is the general "I am done with this" entry.** On the
  last drop it runs `dev->close` before freeing. Dev close hooks may
  assume one-shot semantics — nothing calls them twice on one Spoor.
  `spoor_clunk_rc` is the same drop returning the hook's result: 0, or the
  hook's negative error when this drop was the last (2026-10-07; the
  handle layer carries it to `close(2)`'s `EIO`, [[sub-kernel-handle]]).
- **`spoor_unref` is the pure refcount drop**, for a caller that knows
  the per-Dev state was never wired up or has already been torn down.
  Its production use is the failure-unwind in the walk syscalls, where
  the clone's `aux` is still a shallow copy of the source's and running
  the close hook would release the SOURCE's state (see Prosecution).

**A keep is the image cache's hold** (2026-12-21, vote M110; ARCH 21.12 part 7),
and that of an open the cache keeps on the directory it was opened from. It keeps
the Spoor open as a reference does and is nobody's: when the last reference goes
and a keep is left, `Dev.handover` runs, once, before any close, and what the Spoor
holds stops counting against whoever opened it. Whichever hold goes last runs the
close hook, `spoor_unref`'s drop included, since a kept Spoor was opened. The holder
of a keep may use the Spoor through its Dev (a page-in's `dev->read`) but takes no
reference through it: with keeps alone `ref` is 0, `spoor_ref` and `spoor_clone`
extinct and `spoor_tryref` answers false. Code asking whether something else still
holds a Spoor calls `spoor_others_hold`; `ref > 1` misses the cache.

`spoor_ref` extincts on a NULL or zero-ref argument; `spoor_unref` and
`spoor_clunk` treat NULL as a no-op (the `burrow_unref` convention) but
extinct on a corrupted magic or a non-positive pre-value. After the drop
that reaches zero, the pointer is invalid.

**A readdir record's type byte is a d_type, not a qid type.** A
`SYS_READDIR` record is the 9P2000.L dirent: qid(13), offset(8), type(1),
name_len(2), name. The qid's own type is byte 0; the lone type byte at
offset 21 is Linux's `d_type`, which is how 9P servers write it (Stratum
and every `ninep::pack_dirent` server) and how its readers take it (Pouch's
`readdir`, Vivarium's `getdents64`). A native Dev derives it with
`qid_type_to_dtype` (`spoor.h`): `QTDIR` is `DIRENT_DT_DIR` (4),
`QTSYMLINK` `DIRENT_DT_LNK` (10), anything else `DIRENT_DT_REG` (8).
devenv, devhw, devpci and devramfs wrote the qid type there until
2026-10-21, so a reader saw 0x80, no `d_type` at all, for their
directories; native readers (`libthyla-rs`'s `DirEntry`, joey) read byte 0
and were not affected. A union passes each member's records through
unchanged, so this rule is what makes a mixed union's listing uniform.

## Mechanism

**Allocation.** `spoor_alloc_internal` is the single constructor behind
both `spoor_alloc` and `spoor_clone`: a `KP_ZERO` SLUB allocation from
the `spoor` cache, then `magic`, `dc` (cached from the Dev for
dispatch without a back-pointer chase), `dev`, a relaxed `ref = 1`, and
explicit zeroing of `flag`/`mode`/`offset`/`aux`. `devno` is the Dev's
own, minted when it was registered; multi-instance Devs overwrite it at
attach. The relaxed init store is correct because the Spoor is not
reachable from another CPU until the caller publishes the pointer.

**Retirement.** `spoor_free_internal` re-checks the magic, asserts the
refcount actually reached zero, drops the `Path` ref, then **zeroes the
magic explicitly** before handing the slot back to SLUB. That last step
is not redundant with SLUB's own freelist write: it closes the window
between the free and the allocator's bookkeeping in which a stale
pointer would otherwise read plausible-looking fields.

**Cloning** copies `qid`, `mode`, `offset`, `aux`, `devno` and `flag`,
and shares the `Path` by increment. Each has a stated reason in the
source; the one that matters is the flag mask, discussed below.
`aux` is copied SHALLOW and `spoor_clone` does not interpret it — a Dev
whose `aux` owns refcounted state must take its own reference inside
`dev->walk` before populating the new Spoor. Between the clone and that
moment the two Spoors alias one `aux` with one reference, which is the
window the walk syscalls' failure paths exist to handle.

**Lending** (`spoor_lend`, 2026-12-22) is a clone that keeps the alias for good. The
new Spoor has its own `Path` and flags and no Dev state: `aux` is its lender's, and
it holds a reference of the lender until it is freed, so the state outlives it. Its
Dev's close never runs for it, whichever way it is let go; the lender's runs once, at
the lender's own last reference. A loan of a loan has the first one's lender, so the
chain is one deep. The resolver uses it for a mounted root it only walks from
([[sub-kernel-stalk]]), on the Devs that say so (`Dev.lends`, [[sub-kernel-dev]]);
`spoor_fd_ref` and `spoor_keep` extinct on one, because a descriptor, or a holder past
the call, needs Dev state of its own. A Dev hook that holds on to its argument takes
`c->lender` where there is one. A `spoor_clone` of a lent Spoor is not lent: it
aliases `aux` for the moment before a walk, as every clone does.

**Device numbering.** `spoor_next_devno` mints a monotonic per-instance
id so the mount table can key on the full Plan 9 `(type, dev, qid)`
identity. This is load-bearing for dev9p specifically: every 9P session
shares `dc='9'` and every session root has `qid.path == 0`, so without
`devno` two concurrent sessions' roots would be indistinguishable to
the mount table. Three identity keys rest on a live instance's devno
being unique -- the mount key and `MNOEXEC` coverage
([[sub-kernel-territory]]) and the Image cache key ([[sub-kernel-image]])
-- and every Dev at its registration, every Env and every dev9p / devsrv
attach mints one, so an
unprivileged fork loop drives the counter. It is therefore 64 bits wide
(2^64 mints at one per nanosecond is ~584 years) and never reused: a
recycled number could match an Image cache entry that outlived its Spoor.
`t_stat.devno` carries all 64 bits ([[abi-t-stat]]). A stat reports no
`dc`, so the static Devs need numbers of their own too: their qid paths
are small numbers of a table each, and with one devno for all of them
`/dev/consctl` and `/ctl/cons` passed for one file.
`spoor_devno_advance_for_test` moves the counter forward, never back.

**Walkqid** is the Plan 9 walk result, preserved verbatim: the Spoor at
the deepest successful step plus the qid of every step that succeeded,
in a flexible-array tail. `walkqid_alloc(0)` still allocates one slot,
avoiding a zero-sized allocation for the zero-element clone-walk that
mount crossing depends on.

## Data structures

```c
struct Qid { u64 path; u32 vers; u8 type; u8 pad[3]; };   // 16 B, asserted

struct Spoor {
    u64          magic;    // SPOOR_MAGIC, offset 0 — asserted
    int          dc;       // cached dev->dc
    u64          devno;    // per-instance device number; never wraps
    struct Dev  *dev;
    struct Qid   qid;
    spin_lock_t  lock;     // DEAD — see Caveats
    int          ref;      // atomic in practice; plain `int` in the type
    int          kept;     // keeps, plus one for all of `ref` together; born 1
    int          fd_refs;  // descriptors among the references
    u32          flag;     // COPEN | CMSG | CSRVCLIENT | CWALKONLY | CDEBUGOWNER | CCONSWINSZONLY | CITSELF
    int          mode;     // omode after open
    s64          offset;   // byte cursor
    void        *aux;      // dev-private, opaque here
    struct Path *path;     // #66 namespace name; I-33 non-load-bearing
    struct union_snap *union_snap;  // UM: non-NULL iff opened ON a union point
    struct Spoor *lender;  // non-NULL iff lent: whose `aux` this one stands on
};

struct union_snap { struct Spoor *point, *self; struct union_list *list; u32 pages; };
struct union_list { int refs; int n; struct union_member m[]; };
```

**The list lives with the descriptors, the rest with the Spoor** (2026-12-24). `list` holds every
member twice, opened for the listing and unopened for the look for a name, and each table that names
the handle pays for it (`pages`, [[sub-kernel-handle]]). When the last descriptor closes,
`spoor_union_left` takes the list away, though a mount, a root or a ring keeps the Spoor: none of
them lists through it, and nobody would be counted. A listing in flight holds the list by itself
(`union_list_ref`, under one lock for all lists, `g_union_lists`, held for a few loads), so a peer
thread's close cannot free it underneath; one that comes too late reads `-T_E_BADF`. `self` is the
unopened twin of the member that the handle stands on, for resolution after the union has dissolved.

`union_snap` was missing from this listing until 2026-09-21, and the
header's own comment on it was wrong in a way that mattered. It said
"ONLY `spoor_readdir_run` consults it". True of the MEMBERS (the list, the
per-member directories opened at open time, merged by readdir); false of
the retained **`point`** since UM-8c F5: stalk reads it whenever a union
dirfd — or a union ROOT — is a resolution base
(`union_base = base->union_snap->point`), the fd mutation handlers read
it, and the mount-table shed seeds its reachability closure from it
([[sub-kernel-territory]]; the omission there was a P1). The opened
Spoor's own identity is member[0], so the point is the one Spoor a
resolution consults without having walked to it — in exactly two places
(the base-set `union_base` and the zero-component `zbase`), and only while
the point still hosts a member in the caller's Territory: it names the
directory the union was mounted OVER, so a dissolved union degrades to
member[0], never to it ([[sub-kernel-stalk]]). A POINT-ONLY snap
(no list) tags an `O_PATH` (STALK_WALK) open of a union; a STALK_OPEN
carries the full one — the header comment said "opened (STALK_OPEN)" alone
until 2026-09-21. `CITSELF` says the opposite of a
point: the Spoor stands on a directory that a mounted union took along, and its identity, though it is one, is
looked up as no mount point ([[sub-kernel-stalk]], since 2026-12-31). The resolver sets it before anybody else can
see the Spoor; a clone of no steps and a loan keep it, `spoor_clone` drops it. The snap is set once before
the Spoor is published, never inherited by `spoor_clone` (a clone is a
walk position, not a union open), and freed at `spoor_free_internal`,
which is why the point needs no lock beyond a ref on the Spoor. Its list
goes earlier, with the last descriptor, under a lock of its own (above).
An open that gets no descriptor (`sys_open_private`, the resolution of a
program) drops the whole snap at once, `spoor_union_forget`: nobody would
list through it, and no table would pay for its members.

`magic` at offset 0 is pinned by a `_Static_assert` whose message names
the mechanism it defends: SLUB's freelist write at free lands at offset
0, so a use-after-free dereference hits a corrupted magic rather than
stale-but-plausible fields. There is **no assert on the struct's total
size** — the offset is pinned, the footprint is not.

`ref` is declared a plain `int` and manipulated exclusively through
`__atomic` / `t_atomic_*` accessors. The type does not carry the
contract; five separate comments in `spoor.c` do.

The six `flag` bits are not one kind of thing. `COPEN`/`CMSG` describe
the Spoor's I/O state; `CWALKONLY` marks an `O_PATH` navigation handle;
`CSRVCLIENT` records which END of a `/srv` byte connection this is;
`CDEBUGOWNER` records that this ctl Spoor holds a debug attach slot;
`CCONSWINSZONLY` restricts a renderer-minted `consctl` to one verb.
Three of the six are therefore not state but PROVENANCE — assertions
about how the Spoor came to exist — which is what makes the clone rule
load-bearing.

`CSLOWKNOWN` and `CSLOW` (2026-09-29) are a learned fact about the OPEN file:
whether its Dev's stat type is a pipe, FIFO or character device, which decides
whether a Linux read or write on it is note-interruptible
([[sub-kernel-vivarium]]). They are set at runtime with `spoor_flag_set`, since
fork shares the Spoor, and `spoor_clone` strips them with `COPEN` and
`CWALKONLY`: a clone may walk to a different file, and a directory's "known, not
slow" inherited by a pts below it would make the pts read uninterruptible.

`fd_refs` counts handle-table slots and waiting offers ([[sub-kernel-mycelium]]). Every other
reference is no descriptor.

## Concurrency

The refcount is the whole concurrency story. `spoor_ref` uses
`t_atomic_fetch_add_acqrel_int`; `spoor_unref` and `spoor_clunk` use
`fetch_sub` and act on the PRE value, so under concurrent release from
two CPUs **exactly one sees `pre == 1`** and owns the free — and, in
`spoor_clunk`, owns the `dev->close` call. The close hook runs after
the decrement (so the count reads 0) but before the free, so it can
still safely read `aux`, `dev` and `qid`. A `pre <= 0` on any path is
treated as a use-after-free diagnostic and extincts.

**The two counts are Arc's strong and weak pair, turned round.** `ref` counts
references as it always did, so the hot path is still one `fetch_sub`. `kept`
counts keeps, plus one that all references share. The drop that takes `ref` to 0
owns that shared one: if `kept` is 1 nothing else holds the Spoor, and the value is
final, because only a holder of a reference can add a keep, so it closes; otherwise
it runs `Dev.handover` first, with the shared hold still counted so that no
`spoor_unkeep` elsewhere can be the last, and then drops it. If the keeps went
meanwhile, that drop is the last and it closes. No lock and no CAS loop, and an
install on another CPU cannot race it, since the installer holds a reference.
`spoor_others_hold` reads `ref` first and `kept` second: `spoor_keep` adds its keep
before it drops its reference, so a holder changing sides is seen in one of them.

`spoor_tryref` (2026-11-15, vote M23) is the one exception to that: a CAS loop
that increments only while the count is above 0 and returns false once it
reached 0, when the last holder's close is running. It is for a caller that
finds the Spoor through a registry its close leaves, under that registry's
lock, so the storage is still valid when it looks (dev9p's holder registry,
[[sub-kernel-ninep-dev9p]]; a refused leg waits for the close to hand the run
on).

`fd_refs` counts handle slots and waiting offers, where `ref` counts every holder (B-3h
audit round 3, 2026-11-02; ARCH 7.9.1). A spawn's files go from slot to slot in one hold
(`handle_table_endow`), so none is ever between the two. Its last drop is the file's last close and `ref`'s is
its last reference. `spoor_fd_drop` extincts on a drop below zero, and
the last reference's drop on finding `fd_refs` non-zero, so a slot site
missing its count shows in either direction. The fence in `spoor_fd_drop` pairs
with `spoor_fd_open` in a take that has just recorded its grant
([[sub-kernel-filelock]]).

`spoor_clone` reads the source's ref atomically for diagnosis only; it
does not mutate it, and the caller is responsible for holding the
source alive across the call.

`qid`, `dev`, `dc`, `devno` and `path` are written before the Spoor is
published and read freely afterward — no lock. The per-Spoor
`spin_lock_t lock` is initialized on every allocation and **acquired
nowhere in the tree**; see Caveats.

## Invariants enforced

No section-28 invariant is enforced *here*. The Spoor is the object the
namespace invariants are stated ABOUT — [[inv-i1]]'s isolation,
[[inv-i28]]'s containment and per-component X-search, and
[[inv-i3]]'s composition graph are all enforced by
[[sub-kernel-stalk]] and [[sub-kernel-territory]] over Spoors this
layer merely mints and retires. Recording that plainly matters: a
reader looking for where a Spoor's authority is checked must not stop
here and conclude the answer is "nowhere".

- **[[inv-i33]]** is the exception, and only half of it: this layer
  owns the `path` field and implements three of the four hooks that
  maintain it (`spoor_clone` shares by increment,
  `spoor_path_extend` copy-on-walks, `spoor_path_transplant`
  re-points at a mount cross, `spoor_free_internal` releases). The
  fail-soft property — an allocation failure leaves the name NULL and
  the WALK STILL SUCCEEDS — is implemented in
  [[sub-kernel-path]]'s constructors and honored here by never
  checking the result.

## Error paths

`spoor_alloc` returns NULL on a NULL Dev or SLUB exhaustion; every
caller must handle it, and the walk syscalls do (a clone failure
clunks the source and returns -1). `walkqid_alloc` returns NULL on a
negative count or OOM, and for the latter records `ENOMEM` for the walk that asked
(`dev_walk_failed`, [[sub-kernel-dev]]): without it a Dev's NULL reads as "no such name"
(`stalk.no_memory_is_said`, `stalk.no_memory_is_no_miss`). SYS_FSTAT alone does not come through `spoor_stat_native` on a Dev with a `stat_landed`
([[sub-kernel-syscall-dispatch]]). `spoor_stat_native` returns -1 when the Spoor,
the output buffer, or the Dev's `stat_native` slot is absent — the
NULL-slot arm that makes an fstat on a slotless Dev fail, which has
been a live bug class twice ([[sub-kernel-dev]], Caveats) — and
otherwise the Dev's own answer, which for dev9p is the server's -errno
([[sub-kernel-syscall-dispatch]] has how fstat maps it).

Everything else on this surface is an extinction rather than an error
return: allocating before `spoor_init`, initializing twice, a corrupted
magic, a non-positive refcount, or a premature free. That is the
deliberate split — a lifetime violation is a kernel bug with no correct
recovery, while an allocation failure is a userspace-reachable
condition that must never extinct.

## Performance

`spoor_clone` is on the hot walk path — one per resolution hop,
including hops that fail and unwind — so it is deliberately a shallow
field copy plus an O(1) `Path` increment, with no string work. The
allocation is a SLUB fast-path. `spoor.alloc_10k_no_leak` is the
standing 10,000-cycle leak check inherited from the ROADMAP section 6.2
exit criterion.

The one avoidable cost is `spin_lock_init` on a field nothing acquires,
executed on every allocation and every clone.

## Prosecution

- **The refcount balances on every path.** `spoor_total_allocated` /
  `spoor_total_freed` exist so tests can assert the balance without
  dereferencing freed pointers; `(allocated - freed)` is the live count
  at any instant.
- **A keep never becomes a reference.** Walk every reader of a Spoor pointer held
  by a keep (a cached Burrow's `spoor`, a kept open's `co_start`): each must stop at
  the Dev's ops. Witnesses: `spoor.keep_outlives_references` (every order of the two
  kinds of drop), `spoor.keep_gone_during_handover` (the last keep goes inside the
  hook: open until it returns, closed once after).
- **The clunk/unref choice must match the state of `aux`.** A clone
  whose `dev->walk` failed still aliases the source's `aux`; releasing
  it with `spoor_clunk` runs the Dev close hook against the SOURCE's
  state. So a clone that was not walked, or whose Dev answered with another
  Spoor, gets `aux = NULL` and a `spoor_unref`; one that was walked is
  clunked. The resolver and the create by descriptor do that at each of
  their failure exits.
- **Flag inheritance is a policy, not a copy.** `spoor_clone` masks
  exactly one bit. Any new flag must be classified as state (inherit)
  or provenance (must not), and the classification must be written at
  the mask rather than at the flag's definition.
- **The magic must stay at offset 0** — the assert says so and names
  why. Reordering the struct silently disarms the use-after-free
  defense.
- **`spoor_ref` on a zero-ref Spoor increments before it extincts.**
  Harmless because extinction halts, but the ordering is deliberate and
  a future "log and continue" variant would be unsound.

Covered by `spoor.alloc_unref_round_trip`, `ref_lifecycle`,
`clone_lifecycle`, `clone_copies_state`, `clunk_dispatches_close`,
`alloc_10k_no_leak`, `stat_native_stamps_devno`; the minter by
`territory_mount.devno_minter_crosses_2_32` and the stamp's width by
`cons.stat_devno_full_width`.

## Seams

- **The struct has no size assert.** Every other ABI-adjacent struct in
  the tree that grew unexpectedly was caught (or missed) by exactly
  this kind of pin — see the `t_stat` mirror finding. `struct Spoor` is
  kernel-internal so a growth breaks no ABI, but it does silently
  enlarge a hot SLUB cache.
- **`CMSG` has no production consumer.** It is defined, documented as
  message-style read semantics, copied by the clone, and read by
  nothing outside a test. Either a Dev was meant to honor it or it
  should go.

## Caveats

- **`spoor_clone` strips `COPEN` beside `CWALKONLY` (since 2026-09-21, aux's
  c1b25cdf, carried onto main by the browser B-0 landing).** `COPEN` now means
  "`open()` succeeded on THIS Spoor"; `dev->open` sets it fresh and dup / fork
  share by `spoor_ref`, not by clone, so nothing loses open state. Until then a
  clone of an opened Spoor read as opened, and `devdev_close`'s
  `qid.path == DEV_KIND_CONSDRAIN && (flag & COPEN)` arm disarmed the live
  console drain from a Spoor that never opened it. The reach was wider than first
  recorded (H9 assumed a holder of the drain fd): the shed audit round 3 (F1)
  showed ANY Proc could do it -- open the `/dev` directory itself (kind 0 has no
  gate), walk `consdrain` off it, close. Pinned by `devdev.drain_opath_clone_no_disarm`
  (the drain-fd route) and `devdev.drain_walk_off_opened_dev_no_disarm` (the
  unprivileged route, through the real resolver), plus `spoor.clone_copies_state`
  for the mechanism. Still inherited, and why that is safe: `CDEBUGOWNER`
  (the release matches `debug_owner` on POINTER identity), `CCONSWINSZONLY`
  (restrictive, so inheriting fails safe), `CSRVCLIENT` (`devsrv_walk` refuses a
  non-registry source), `CMSG` (no production consumer). `mode` is still copied;
  its one reader masks it to the access mode (`handle.c`, `& 3`) and handle
  rights govern I/O, so an inherited `mode` is cosmetic. The rule the ABI states
  -- "a normally-opened handle is not a valid base for walking children"
  (`syscall.h`) -- is enforced only by 9P servers; kernel Devs walk an opened
  Spoor. With `COPEN` stripped that is no longer a way to forge an open, but it
  is still an unenforced ABI sentence (tracked).
- **`struct Spoor.lock` is dead.** The `spin_lock_init` inside
  `spoor_alloc_internal` is the only reference in the tree; nothing
  acquires it. The header reserves it so "the SMP-safe refcount upgrade
  (Phase 5+) doesn't need a struct change" — but that upgrade shipped
  as atomics and never used the lock (task #77).
- **The header describes its own refcount as future work.** Its
  preamble calls the Spoor "Single-CPU at v1.0", and its Phase 4+
  extension list still carries "Spoor refcount becomes atomic when the
  syscall surface goes SMP". It is atomic now, and `spoor.c` says so
  five times. A reader who trusts the header reaches the opposite
  conclusion about the current concurrency story (same task).
- **A `Walkqid` is caller-owned.** `dev->walk` allocates it; the caller
  frees it. The Spoor inside it may or may not be the `nc` the caller
  passed, and the syscall handlers reject the "or may not" case rather
  than support it.

## Provenance

(generated -- incoming `touched` backlinks, newest first; never hand-written)

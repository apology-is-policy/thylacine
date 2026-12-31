// Process group (territory) — Plan 9 Territory, Thylacine adaptation
// (P2-Eb + P5-attach-mount).
//
// Per ARCHITECTURE.md §9.1 + §9.6 + specs/territory.tla. A Territory owns
// a process's namespace: two parallel tables —
//
//   binds[]   : path-to-path bind edges (Plan 9 `bind`, the symbolic
//               mapping). Walking `dst` produces `src`. Cycle-checked at
//               every bind() — invariant I-3 (mount points form a DAG).
//
//   mounts    : (mount point, Spoor *) grafts (Plan 9 `mount`, the
//               filesystem-as-Spoor primitive of §9.6), allocated per mount
//               and grouped by mount point, as Plan 9's Mhead holds its
//               Mount list (territory.c). Walking a mount point dispatches
//               through the source Spoor's Dev vtable. Each entry holds one
//               refcount on its source.
//
// At v1.0 path_id_t is `u32` — abstract path tokens. The fd-syscall
// surface (deferred) populates these with real path identifiers; tests
// pick numeric IDs.
//
// State invariants (proven in specs/territory.tla):
//
//   NoCycle (I-3): for every Territory `p` and every path `x`, x is not
//   reachable from its own binding set via the transitive closure.
//   Enforced by would_create_cycle inside bind().
//
//   MountRefcountConsistency (§9.6.6): for every Spoor s, the kernel's
//   refcount agrees with the cardinality of mount entries referencing s.
//   Maintained structurally by mount() / unmount() / territory_clone() /
//   territory_unref()'s final-release path.
//
//   Isolation (I-1): bind/mount tables are per-Territory. No action
//   updates two Territories simultaneously. RFNAMEG (shared territory)
//   is deferred to Phase 5+ syscall surface.
//
// Naming (P5-attach-mount): the verb `unmount` is reserved for the
// mount-table primitive; `unbind` is the inverse of `bind`. This matches
// Plan 9's syscall surface (bind / unbind / mount / unmount). Prior to
// this chunk the C function was misnamed `unmount`.

#ifndef THYLACINE_PGRP_H
#define THYLACINE_PGRP_H

#include <thylacine/spinlock.h>
#include <thylacine/types.h>

struct Spoor;
struct Path;   // <thylacine/path.h> -- #66 namespace name retention (I-33)

// PGRP_MAGIC — sentinel set at territory_alloc; checked at territory_unref
// final release. SLUB's freelist write at kmem_cache_free clobbers offset
// 0, catching double-free.
#define PGRP_MAGIC 0x50475250C0DEFADEULL    // 'PGRP' || 0xC0DE'FADE

// Bind-table size. Per the original P2-Eb sizing rationale: small fixed
// cap (8 edges per Territory). Sufficient for v1.0's bind tests + the
// eventual ramfs + /proc + /dev + /net binds.
#define PGRP_MAX_BINDS  8

// The mount table's bound (ARCH 9.1): at most this many entries per Territory,
// a union's covered directory included. Entries are allocated per mount, so
// this is not a usage limit but a DoS floor, as Linux's fs.mount-max is (100,000
// per mount namespace -- which Linux shares by default, where a Territory is
// copied at every spawn). Use measured 19 entries in a login shell on
// 2026-10-19 (17 that joey makes at boot, login's /home/<user> and ut's /tmp),
// and a container runner adds up to 11 recipe mounts. At the cap a Territory
// holds 1024 entries at up to 1024 points: 1024 x (64 + 64) B = 128 KiB of slab,
// copied at every spawn from it -- 1/32 of the per-Proc VMA ceiling
// (PROC_VMA_MAX). A mount past it answers ENOSPC.
//
// History worth keeping: the table was a fixed array, and its size went 8 -> 12
// -> 16 -> 20 -> 32. Up to 32 it grew for one cause: a root swap left the
// previous generation's entries in the table -- unreachable, and
// un-unmountable because unmount takes a resolved mount point -- so the boot
// generation rode along in every Proc (#80). That fix was never a bigger
// number: territory_pivot_root / territory_chroot shed what the new root cannot
// reach (ARCH 9.6.10). Then use itself reached 32, and the table stopped
// being an array (dec-2026-10-19-mount-table-dynamic).
#define PGRP_MOUNT_CAP   1024

// Hash chains per Territory: a mount point is found by hashing its (dc, devno,
// qid.path) key, as Plan 9 hashes into its 32-chain mnthash. 64 chains keep
// measured use near one point per chain and the cap near 16.
#define PGRP_MOUNT_HASH  64

// Path identifier. At v1.0 abstract `u32` — bind/mount take whatever
// numeric ID the caller decides on (tests pick small integers). The
// fd-syscall surface (deferred) will translate strings to path IDs
// before reaching this layer.
typedef u32 path_id_t;

// One edge in the bind graph: walking `dst` produces `src` per ARCH §9.1
// ("bind(old, new) — attach old's contents at new"). Spec maps:
//   - PgrpBind.dst   <- spec's `dst` (the mount point)
//   - PgrpBind.src   <- spec's `src` (the bound content)
// An edge `(src, dst)` is `dst -> src` in the walk direction.
struct PgrpBind {
    path_id_t src;
    path_id_t dst;
};

// The mount table's nodes, defined in territory.c so that nothing outside it
// walks the table without ns_lock: a PgrpMount per mount, under a PgrpMhead
// per mount point.
struct PgrpMount;
struct PgrpMhead;

// Mount flags (ARCH §9.6.1 — mirror Plan 9). MREPL replaces every member at
// the point; MBEFORE / MAFTER place the new member first / last in the union's
// search order, and at a point hosting no member they also make the covered
// directory a member (MCOVERED below); MCREATE marks where a create in the
// union lands.
#define MREPL     0x0001
#define MBEFORE   0x0002
#define MAFTER    0x0004
#define MCREATE   0x0008

// MNOEXEC (#217) -- the one non-Plan-9 flag: the mounted device instance may
// not back an executable mapping. Refuses BOTH exec resolution and the
// file-backed PROT_EXEC phenotype mmap arm, because a mount that still permits
// exec is not noexec.
//
// Why a mount flag at all: ARCH 6.5 arm (b) lets a phenotype map a readable
// file PROT_READ|PROT_EXEC -- bytes into a live address space with no ELF
// validation, no X bit, at any offset. W^X (I-12) bounds what a PAGE may be at
// one instant and says nothing about PROVENANCE, so a file that is writable
// now and mapped executable later never violates it. The vouching has to come
// from somewhere that is not the mapper; the mount is the Fuchsia answer (an
// executable filesystem hands out executable mappings; a scratch one does not).
//
// GRANULARITY, recorded rather than discovered: the flag is consulted per
// DEVICE INSTANCE -- the (dc, devno) a file necessarily shares with its mount
// source, since spoor_clone propagates devno through every walk and cross --
// not per mount POINT. One device instance mounted twice therefore cannot
// carry two different verdicts.
//
// **AND IT DOES NOT REACH EVERY DEV. #217 F1 (Fable 5) falsified the original
// claim here -- "sound for every mount we make (each Env / dev9p session mints
// its own devno)".** dev9p and devsrv mint a devno per SESSION at attach, and
// walked descendants inherit it via spoor_clone, so the key holds for them.
// devenv does NOT: devenv_walk stamps the env devno of the Proc whose walk
// resolved the name (an I-1 fix
// -- entry ids restart at 1 per Env, so without it two Procs' unrelated
// variables claim to be the same file and the REVENANT Image cache serves one
// the other's bytes). A container's /env files therefore never share an
// identity with the /env mount source its runner installed, and NO MNOEXEC
// mount can ever cover devenv. That is why `Dev.may_back_exec` exists as a
// FLOOR beneath this flag; do not re-derive the coverage claim from the key.
#define MNOEXEC   0x0010

// MPHENO_LINUX (VIVARIUM section 13) -- the phenotype-declaration mount flag: a
// binary whose exec RESOLUTION CROSSES a mount carrying this flag is stamped
// PHENO_LINUX, even outside any vivarium. The SECOND (and, at v1.0, last)
// declaration channel besides the container manifest's pheno_flags spawn arg
// (section 12.1 rule 1); the two are OR-combined at the single exec-time phenotype
// stamp. This is how /viv/bin ships bare Linux binaries (git) on the user's PATH:
// the location IS the declaration (the settled Q3 answer -- a static binary has no
// reliable intrinsic ABI marker, so a phenotype is declared, never sniffed).
// FreeBSD's /compat/linux path-prefix brand in a Plan 9 mount-flag form.
//
// SCOPE is per MOUNT POINT, detected by the RESOLVER, NOT the (dc, devno)
// device-instance key MNOEXEC uses. This is deliberate and load-bearing: a devno
// is minted per 9P SESSION (dev9p.c: "one devno == one session"), so a
// device-instance key would scope to a WHOLE session -- flagging a subdir of the
// shared pool would declare EVERY file in it, native /bin/ut included. Instead
// stalk reports whether a resolution crossed a pheno-mount (stalk_cross_mounts ->
// stalk_err's crossed_pheno out-param -> exec_resolve_from_namespace), giving the
// exact "/viv/bin subtree" semantics with no coarseness footgun: the SAME file
// reached through /viv/bin is Linux, reached by another path is native -- because
// the phenotype is a property of HOW you named it, not of the bytes.
//
// FAIL-SAFE: a resolution that crosses no pheno-mount leaves the binary
// PHENO_NATIVE (section 12.1 rule 3's default) -- a Linux binary that does not get
// the phenotype makes Linux-numbered calls that hit native handlers and fails
// cleanly (rule 4's diagnostic), never a silent privilege gain.
//
// I-43: confers ABI SHAPE via the namespace and NO authority -- caps come solely
// from the spawn cap_mask. Every translated Linux number collides with a live
// native one, so a mis-declared Proc mis-decodes its own calls behind its own
// gates and reaches nothing new (ARCH section 28 I-43). Deliberately UNGATED like
// MNOEXEC: composing a mount is a namespace edit that confers no authority, and
// /viv/bin is composed by PRINCIPAL_SYSTEM at boot.
#define MPHENO_LINUX 0x0020

// MCOVERED -- KERNEL-INTERNAL, never accepted from userspace (SYS_MOUNT's valid
// mask excludes it). Marks the entry that makes a mount point's OWN directory a
// member of its union: Plan 9's cmount adds `old` to the mount chain when an
// MBEFORE / MAFTER mount lands on a directory with nothing mounted there, so
// `bind -b new old` shows new's names, then old's. A point that is not a
// directory has nothing to search, so its mount stays plain (Plan 9 refuses
// it: Emount). The entry's source is the
// covered directory itself (its identity IS the mount point's), so three rules
// keep it from being an ordinary self-mount:
//   - it is never crossed: stalk_cross_src stops at the clone, and a
//     mount-over-mount chain stops at it, because crossing it again re-enters
//     the union it belongs to;
//   - it is never unmounted by itself, and leaves with the last member mounted
//     at the point (unmount), so no point is left holding only its own
//     directory;
//   - it carries no other flag: not MCREATE (a create at the union needs a
//     member mounted MCREATE, as in Plan 9), and never MNOEXEC or MPHENO_LINUX,
//     which would otherwise restrict or re-declare the covered device.
// MREPL replaces it along with the rest. A flagless mount never adds it (Plan
// 9's flag 0 is MREPL).
//
// The point's OWN entry, MCOVERED|MCREATE, is what `mount(d, d, MREPL|MCREATE)`
// at a directory leaves (Plan 9's `bind -c d d`; ARCH 9.5, M158): the covered
// directory as the member that takes the union's creates. The first rule holds
// for it. The other two differ: it carries MCREATE, and somebody mounted it, so
// it stays when the last other member is unmounted and goes when it stands
// alone and the point is unmounted once more. A point holds one of the two
// kinds at most.
#define MCOVERED  0x0040

// MSELF -- KERNEL-INTERNAL like MCOVERED. Marks the copy that a mounted union takes
// along of a covered member (ARCH 9.5, vote 247), and the copy of such a copy: the
// directory itself, at another point than its own. No walk crosses what is mounted
// on that directory, which would lead back to the union it was copied from and hide
// the directory's own names behind the first member there. A member that
// somebody mounted in every other respect: it carries the call's flags, unmount takes it,
// and it counts as an edge of the mount graph (I-3). A plain mount of the very Spoor
// that the entry holds takes the mark off. From EL0 that cannot be said: each open is a
// Spoor of its own, so there the directory becomes a second member.
#define MSELF     0x0080

// Design D (VIVARIUM 13.10.3): the NAMESPACE-LEVEL phenotype declaration, a bit
// in Territory.flags. Set => every image load (any spawn variant, execve) whose
// resolution starts from this Territory decides PHENO_LINUX: stalk_core seeds
// crossed_pheno from it at its restart: label, so the seed covers both the first
// pass and every symlink re-anchor. The container's declaration -- chroot SWAPS
// root_spoor (territory_chroot), so a container reaches its binaries from INSIDE
// any rootfs mount and a crossing can never fire; the namespace object itself
// must carry it. Set ONCE, on a CHILD's freshly cloned Territory in the
// FULL_ARGV spawn thunk before EL0 (SPAWN_PHENO_LINUX); copied by
// territory_clone under ns_lock next to root_spoor; KP_ZERO at alloc declares
// nothing (fail-safe native). Ungated for I-43's reason: shape, never authority.
#define TERRITORY_ROOT_PHENO_LINUX 0x1u

struct Territory {
    u64                  magic;      // PGRP_MAGIC
    int                  ref;        // refcount; rfork(RFNAMEG) shares (Phase 5+)
    int                  nbinds;
    int                  nmounts;    // mount entries, <= PGRP_MOUNT_CAP
    u32                  flags;      // TERRITORY_* bits; occupies the old alignment pad
                                     // (Design D) so the pinned size/offsets below hold
    // P5-stratumd-stub-bringup-e2: the pivoted root Spoor (NULL until the
    // first territory_chroot). When SYS_WALK_OPEN is called with the
    // spoor_fd == -1 sentinel, the handler uses this Spoor as the walk
    // source. Holds one refcount on its target Spoor (taken at chroot,
    // dropped at re-chroot OR at territory_unref final release).
    struct Spoor        *root_spoor;
    struct PgrpBind      binds[PGRP_MAX_BINDS];
    // The mount table (ARCH 9.1; territory.c): each mount point that hosts an
    // entry, by its key's hash, and every entry in table order -- the order
    // /proc/<pid>/ns prints and territory_clone copies.
    struct PgrpMhead    *mhash[PGRP_MOUNT_HASH];
    struct PgrpMount    *mfirst;
    struct PgrpMount    *mlast;
    int                  npoints;    // PgrpMheads in mhash[], each hosting >= 1 entry
    u32                  mvisit;     // the current visit pass (territory.c mvisit_next)
    // LS-4: per-Proc cwd (the Plan 9 "dot"), name-based. A cleaned absolute
    // path string; NULL means "/" (the common case -- heap-allocated lazily
    // only when a Proc chdir's away from root, kfree'd at territory_unref).
    // dot_lock is a LEAF lock (a swap takes it under ns_lock) guarding ONLY dot_path: held for the short
    // copy/swap, NEVER across stalk (which may block on 9P).
    // Threads of a Proc SHARE dot_path (POSIX per-process cwd); a child gets an
    // independent snapshot via territory_clone. A handle-based dot Spoor is the
    // v1.x upgrade (landing with symlinks). See LIFE-SUPPORT.md LS-4 +
    // STALK-DESIGN.md 4.3.
    spin_lock_t          dot_lock;
    u32                  edits;      // territory_edits; wraps; under ns_lock
    char                *dot_path;
    // RW-4 SA-F1: serializes the mount table (its points, entries, counts and
    // visit marks), the bind table (binds[]/nbinds), and root_spoor against
    // concurrent access by peer Threads of a Proc (which share the Territory)
    // and by rfork(RFNAMEG)-sharing Procs. Before SA-F1 these were unlocked -- a
    // concurrent pivot_root/unmount on one thread could free a Spoor a walking
    // thread was mid-read on (root_spoor / mount-source UAF). A near-leaf lock:
    // held ONLY for the table read-modify-write, NEVER across stalk, a
    // spoor_clunk (the Dev close hook may sleep) or an allocation -- a removed
    // entry is unlinked under the lock and released outside it, and a new one
    // is allocated before it is taken (ARCH 9.1).
    spin_lock_t          ns_lock;
    // The struct's lifetime, apart from its contents: one count per weak holder
    // plus one the strong refs hold as a set. `ref` counts the strong refs; the
    // last strong drop releases the contents and then this one count; the last
    // weak drop frees the struct. A weak holder reads the table under ns_lock
    // and finds it empty once the contents are gone.
    int                  weak;
};

_Static_assert(sizeof(struct Territory)
               == 32 + 8 * PGRP_MAX_BINDS + 8 * PGRP_MOUNT_HASH + 24 + 24,
               "struct Territory size pinned: 24 header + 8 root_spoor, "
               "8*PGRP_MAX_BINDS, the mount table (8*PGRP_MOUNT_HASH chains + "
               "mfirst[8] + mlast[8] + npoints[4] + mvisit[4] = 24), then "
               "dot_lock[4] + edits[4] + dot_path[8] + ns_lock[4] + weak[4] = 24");
_Static_assert(__builtin_offsetof(struct Territory, magic) == 0,
               "magic must be at offset 0 (SLUB freelist write "
               "clobbers it on free, double-free defense)");
// F5 close (P5-stratumd-stub-bringup audit): pin the load-bearing field
// offsets, not just the size.
_Static_assert(__builtin_offsetof(struct Territory, root_spoor) == 24,
               "root_spoor pinned at offset 24 (after 8B magic + "
               "4B ref + 4B nbinds + 4B nmounts + 4B flags [Design D: was _pad])");
_Static_assert(__builtin_offsetof(struct Territory, binds) == 32,
               "binds[] pinned at offset 32 (after the 32B header)");
_Static_assert(__builtin_offsetof(struct Territory, mhash)
               == 32 + 8 * PGRP_MAX_BINDS,
               "mhash[] pinned after binds[]");
_Static_assert(__builtin_offsetof(struct Territory, dot_lock)
               == 32 + 8 * PGRP_MAX_BINDS + 8 * PGRP_MOUNT_HASH + 24,
               "dot_lock pinned after the mount table");
_Static_assert(__builtin_offsetof(struct Territory, dot_path)
               == 32 + 8 * PGRP_MAX_BINDS + 8 * PGRP_MOUNT_HASH + 24 + 8,
               "dot_path pinned after dot_lock (4B lock + 4B pad)");

// Bring up the territory subsystem. Allocates the Territory SLUB cache
// and kproc's initial Territory (empty bindings, empty mounts; ref=1).
// Must be called after slub_init and BEFORE proc_init.
void territory_init(void);

// Accessor for kproc's initial Territory.
struct Territory *kpgrp(void);

#ifdef KERNEL_TESTS
// SLUB-allocate a fresh empty Territory with ref=1. Returns NULL on OOM.
struct Territory *territory_alloc(void);
#endif // KERNEL_TESTS

// Allocate a new Territory and deep-copy parent's bindings + mounts into
// it. For every cloned mount entry, spoor_ref(source) is called — each
// clone contributes one new reference per mount entry. Returns NULL on
// OOM (parent unchanged). Models the spec's ForkClone action.
struct Territory *territory_clone(struct Territory *parent);

// Strong refs, one per Proc that uses the namespace. The last territory_unref
// releases the contents on the caller's thread -- every mount entry's source
// and root_spoor by spoor_clunk, which may sleep, then dot_path -- and drops
// the strong refs' weak count.
//
// Weak refs keep only the struct, for a reader of ANOTHER Proc's namespace
// (devproc's ns read), which must never be the thread that releases it.
// territory_weak_ref needs a strong ref held or pinned by a lock (devproc takes
// it under g_proc_table_lock while the Proc still names the Territory).
// territory_weak_unref never releases contents and never sleeps; the last drop
// of either kind frees the struct. All four are safe to call on NULL.
void territory_unref(struct Territory *p);
void territory_weak_ref(struct Territory *p);
void territory_weak_unref(struct Territory *p);

// =============================================================================
// Per-Proc cwd ("dot") -- LS-4. Name-based: a cleaned absolute path string
// with no link component -- the name of where the last chdir landed
// (stalk_landed) -- NULL == "/". All three take dot_lock internally where they touch dot_path
// (the leaf lock). See LIFE-SUPPORT.md LS-4 + STALK-DESIGN.md 4.3.
// =============================================================================

// Copy the current cwd (or "/" when dot_path is NULL) into `buf`,
// NUL-terminated, bounded by `cap`. Returns the path length (excluding the
// NUL), or -1 on bad args / buffer too small.
int territory_getdot(struct Territory *p, char *buf, u64 cap);

// Join `input` (len `inlen`, NOT NUL-terminated) onto `p`'s cwd, producing an
// absolute path in `out` (NUL-terminated, capacity `outcap`). An absolute
// `input` ignores the cwd; a relative one is appended to it. Reads dot_path
// UNDER dot_lock (the join is bounded CPU -- no alloc, no block -- so it is
// safe under the leaf lock). Returns the output length (excluding NUL) or -1
// if it would not fit. The SYS_OPEN / SYS_STAT / exec relative-path entry
// point, and the first half of SYS_CHDIR.
//
// #83: the join is VERBATIM -- it does NOT resolve "." / ".." and does NOT
// drop a trailing separator. Those are stalk's to interpret, so that a
// cwd-relative path reaches the SAME #79/#81/#82 gates as the absolute
// spelling of the same path. Resolving them here made `f/..`, `f/.`, `f/` and
// even `nonexistent/..` succeed on a cwd-relative path while the absolute
// spelling correctly answered ENOTDIR/ENOENT.
//
// I-28 is unaffected: containment has never rested on this function. stalk
// clamps ".." at its trail floor (`start` == root_spoor) exactly as it does
// for an absolute path containing "..", which is the case ARCH's LS-4 row
// already reasons about ("a hostile un-cleaned join cannot escape").
int territory_join_cwd(struct Territory *p, const char *input, u64 inlen,
                       char *out, u64 outcap);

// Replace dot_path with a kmalloc'd copy of `cleaned` (which MUST be a cleaned
// absolute path), freeing the old; the swap is one edit (territory_edits). "/" is stored as the NULL
// sentinel (no allocation). Returns 0, or -1 on OOM (dot_path unchanged).
int territory_setdot(struct Territory *p, const char *cleaned);

// Pure verbatim join (no locks, no allocation) -- the testable core of
// territory_join_cwd. `dot` is the cwd string (NULL or "/" == root).
int cwd_join(const char *dot, const char *input, u64 inlen,
             char *out, u64 outcap);

// =============================================================================
// Bind (path-to-path).
// =============================================================================

#ifdef KERNEL_TESTS
// bind: add the edge `dst -> src` to `territory`'s bind graph. Walking
// `dst` in this territory will subsequently produce `src`. Cycle-checked:
// rejects if adding the edge would create a cycle.
//
// Return values:
//    0   success.
//   -1   would create a cycle (rejects per `WouldCreateCycle` in
//        territory.tla; corresponds to Plan 9's "namespace cycle:
//        cannot bind X onto Y" errstr).
//   -2   the edge already exists (idempotent rebind is a no-op-error
//        at v1.0; future MREPL/MBEFORE/MAFTER union semantics treat
//        this differently).
//   -3   binds[] full (PGRP_MAX_BINDS reached).
//   -4   trivial self-bind (src == dst); treated as a cycle.
int bind(struct Territory *territory, path_id_t src, path_id_t dst);

// unbind: remove the edge `dst -> src` from `territory`'s bind graph.
// Returns 0 on success, -1 if the edge does not exist.
//
// (Renamed from `unmount` at P5-attach-mount — `unmount` is now the
// mount-table primitive below.)
int unbind(struct Territory *territory, path_id_t src, path_id_t dst);
#endif // KERNEL_TESTS

// =============================================================================
// Mount (graft-a-Spoor-at-a-path).
// =============================================================================

// mount: graft Spoor `source` at the MOUNT POINT `mountpoint` in
// `territory`'s mount table (stalk-2: was an abstract path_id_t target).
// The entry records `mountpoint`'s (dc, devno, qid.path) IDENTITY (the caller
// stalk's it, mount() copies the key, the caller clunks it); only a union's
// covered member, below, retains `mountpoint` itself. Bumps source's refcount;
// the entry holds that reference until unmount() or Territory destruction
// releases it.
//
// `flags` mirror Plan 9 (MREPL / MBEFORE / MAFTER / MCREATE): MREPL replaces
// every member at the point (their source refs dropped); MBEFORE inserts the
// new member ahead of the point's members, MAFTER and a flagless mount append
// it. An MBEFORE / MAFTER mount at a DIRECTORY hosting no member first installs
// the covered directory as a member (MCOVERED): the union is <new, covered> or
// <covered, new>. That entry retains `mountpoint` itself (one ref); it and the
// own entry below are the only cases in which mount() keeps the Spoor rather
// than copying its key.
//
// A `source` that is a handle on a union (its union_snap names the point) stands for
// every member that point hosts in `territory` now, as in Plan 9's cmount: all are
// mounted, in their order, or none (ARCH 9.5). MCREATE goes to the first alone;
// MNOEXEC and MPHENO_LINUX come along with each member and, given in `flags`, hold for
// all; a covered member comes as MSELF. A point that hosts none any more makes the
// handle a plain one. On its own point a union is refused (-3), but for the own entry:
//
// A directory on itself with exactly MREPL|MCREATE (source identity ==
// mountpoint identity) installs the point's own entry, MCOVERED|MCREATE, in
// place of what the point hosted: a create in a union made there afterwards
// lands in the directory itself (ARCH 9.5).
//
// Idempotency: mount(t, S, mp, flags) where (key(mp), S) is already in the
// mount table adds no entry and bumps no refcount (the spec's
// `<<path, s>> \notin mounts[p]` precondition under the re-keyed identity),
// but it DOES converge the existing entry's `flags` to the requested set
// (#219). Before that it returned 0 having consulted nothing, so a re-mount
// ADDING MNOEXEC reported success and left the pair unrestricted -- fail-open.
// Convergence is symmetric (a re-mount without MNOEXEC drops it from THIS
// ENTRY), so a 0 always means "this entry now says what you asked for" -- NOT
// "the restriction is gone": mount_noexec_covers is an ANY-scan, so a device
// instance mounted at two points stays covered while either entry has the bit.
// Symmetry is safe
// rather than merely convenient: mount flags are deliberately NOT locks --
// unmount() is ungated and MREPL overwrites `flags` wholesale -- so the
// loosening direction grants nothing that was not already two calls away.
// `mp_path` is deliberately not re-captured (I-33: Path is write-only,
// cosmetic to /proc/<pid>/ns, and the fresh Spoor keys to the same identity).
//
// Return values:
//    0   success (entry added, or the existing entry's flags converged).
//   -1   source or mountpoint is NULL / has corrupted magic.
//   -2   the table holds PGRP_MOUNT_CAP entries, or would past it (a mount
//        that starts a union adds one more, for the covered directory).
//   -3   would create a mount cycle (I-3) -- a self-mount (source identity ==
//        mountpoint identity) other than the one above, or a cross-tree
//        oscillation, by any member of a union; or a union on its own point.
//   -4   the entries could not be allocated. Allocation precedes ns_lock, so
//        the table is unchanged.
//   -5   `mountpoint` has CITSELF: the name leads to a directory that a mounted union took
//        along, where nothing mounted on that directory is seen.
// A refusal leaves the table as it was. SYS_MOUNT answers ENOSPC, ELOOP, ENOMEM and
// EINVAL for -2, -3, -4 and -5.
int mount(struct Territory *territory, struct Spoor *source,
          struct Spoor *mountpoint, u32 flags);

// unmount: remove ONE mount entry whose mount-point identity matches
// `mountpoint`'s (dc, devno, qid.path) from `territory`'s mount table and
// drop the source's refcount. Models the spec's Unmount action.
//
// If multiple entries exist at the same mount point (union mount), this
// removes the FIRST found that is not the covered directory (MCOVERED);
// subsequent calls drop the others one by one. When the removed entry was the
// last one mounted there, the covered directory's entry goes with it and the
// point is a plain directory again. A point's own entry (MCOVERED|MCREATE)
// stays then, and is what the next call removes.
//
// Return values:
//    0   success (entry removed; refcount dropped).
//   -1   no entry exists at `mountpoint`'s identity / mountpoint is NULL.
int unmount(struct Territory *territory, struct Spoor *mountpoint);

// mount_lookup: the `stalk` cross-mount probe (Plan 9 `domount`). Returns a
// REF-HELD source Spoor of the FIRST mount entry whose mount-point identity
// matches `probe`'s (dc, devno, qid.path), or NULL if `probe` is not a mount
// point. RW-4 SA-F1 changed the contract from borrow to OWNED: the lookup +
// spoor_ref happen atomically under ns_lock so a concurrent unmount cannot free
// the source between the lookup and the caller's use. THE CALLER MUST
// spoor_clunk the returned Spoor when done (stalk_cross_mounts clunks it after
// clone_walk_zero mints the independent crossed Spoor).
struct Spoor *mount_lookup(struct Territory *territory, struct Spoor *probe,
                           u32 *flags_out);

// mount_first: mount_lookup, which also tells in *members_out (if non-NULL) how many
// members are mounted there, under the same hold: 0 with NULL returned, 1 for a plain
// mount, more for a union. A step that has to know both asks here, never twice.
struct Spoor *mount_first(struct Territory *territory, struct Spoor *probe,
                          u32 *flags_out, u32 *members_out);

#ifdef KERNEL_TESTS
// The `index`-th member of the point `probe` is, ref-held, in search order; NULL past the last.
struct Spoor *mount_member_at(struct Territory *territory, struct Spoor *probe,
                              int index, u32 *flags_out);
// `fn` is called after every look at t's table, its lock let go; NULL ends that.
void mount_look_hook_for_test(struct Territory *t, void (*fn)(struct Territory *t));
#endif

// mount_members_snapshot (UM, union mounts): the ATOMIC whole-union snapshot.
// Returns the number of members of the union at `probe` (0 = not a mount
// point). When they fit in `max`, refs EVERY one in ONE ns_lock hold, in
// declared search order, into out[], recording each member's flags in
// flags_out[] (if non-NULL); THE CALLER MUST spoor_clunk every returned Spoor.
// When the count exceeds `max`, nothing is written or ref'd and the caller
// retries with room for the count -- every caller needs the whole union, and a
// truncated one would hide its later members. One hold, for a concurrent unmount
// shifts the member set between two (UM-7 F4).
int mount_members_snapshot(struct Territory *territory, struct Spoor *probe,
                           struct Spoor **out, u32 *flags_out, int max);

// How often what a path means was changed here: a member of the mount table linked, unlinked
// or given another source, another root, another working directory. Two readings that differ
// enclose a change, by a peer Thread or by the walk itself (a source replaced), so what was
// looked up between them may come from two tables. 0 without a Territory.
u32 territory_edits(struct Territory *territory);

// mount_is_point_id: MEMBERSHIP-only mount-point test by raw (dc, devno,
// qid_path) identity — no Spoor needed, no ref minted. The stalk POUNCE
// post-scan uses it on batch-walked components that were never materialized as
// Spoors (their would-be identity = the run parent's (dc, devno) + the walk
// reply's qid.path): a hit means the batch walked PAST a mount point
// server-side, so the resolver splits the run and crosses via the normal
// mount_lookup path on a re-walked Spoor. Same ns_lock discipline as
// mount_lookup; the boolean is a snapshot (the resolver's cross machinery
// re-tests via mount_lookup on the materialized Spoor, so a racing
// mount/unmount degrades to today's unsynchronized-snapshot behavior).
bool mount_is_point_id(struct Territory *territory, int dc, u64 devno,
                       u64 qid_path);

// mount_noexec_covers (#217): does ANY mount entry in this Territory carry
// MNOEXEC over the device instance (dc, devno)? The SOURCE-side twin of
// mount_is_point_id, which keys on the mount POINT.
//
// Answering from (dc, devno) is what makes the check total: a file Spoor is
// always a clone-descendant of the mount source it was reached through, and
// spoor_clone copies devno, so the identity survives every walk and every
// mount-over-mount cross without anything having to carry a flag forward.
//
// FAIL-CLOSED on a corrupted-but-non-NULL Territory would be wrong here (an
// extinction is the honest answer to corruption, and matches its siblings).
// FAIL-OPEN on a NULL Territory is right on the merits -- a Proc with no
// namespace has no mount that could have conferred the restriction -- but the
// arm is DEFENSIVE AND UNREACHABLE, not load-bearing, and an earlier version of
// this comment claimed otherwise ("the kernel's own boot-time exec runs in
// exactly that state"). It does not: kproc is given kpgrp() at proc.c's init,
// exec's own path returns on territory_root_ref(NULL) BEFORE reaching the gate,
// and the mmap path is PHENO_LINUX-only where every Proc carries a cloned
// Territory. Recorded because the false version actively warned a reader off a
// change that would have broken nothing.
bool mount_noexec_covers(struct Territory *territory, int dc, u64 devno);
// The same of a file, which may lie in a session that took the place of the source's, or in one
// whose place was taken (Dev.family): the restriction is the mount's, whichever session serves it.
bool mount_noexec_covers_file(struct Territory *territory, const struct Spoor *sp);

// Put `now` in the place of `old` as the source of every entry of this namespace that has it. The
// caller holds a reference on both. 0, also where no entry has it any more. MOUNT_REPLACE_RING
// where that would close a cycle of mounts (I-3): then an entry keeps `old`. MOUNT_REPLACE_INSIDE
// where this namespace has a mount upon a directory of the old tree, which the new tree would show
// uncovered: then every entry keeps `old`.
enum { MOUNT_REPLACE_RING = -1, MOUNT_REPLACE_INSIDE = -2 };
int mount_source_replace(struct Territory *territory, struct Spoor *old, struct Spoor *now);

// territory_root_ref: atomically read root_spoor + take a ref under ns_lock, so
// the read+ref cannot race a concurrent territory_pivot_root / territory_chroot
// that swaps root_spoor + clunks the displaced one to zero (RW-4 SA-F1). Returns
// a REF-HELD root Spoor (caller spoor_clunks it) or NULL if no root is set. This
// is the ONLY sound way to obtain the FROM_ROOT walk base in a multi-thread Proc.
struct Spoor *territory_root_ref(struct Territory *territory);

// Design D (VIVARIUM 13.10.3): the namespace-level phenotype declaration.
// territory_root_pheno: does this Territory declare Linux? NULL-safe (false).
// A plain acquire load -- the flag is set once, before the declaring child's
// EL0, so no lock is needed to read it (the set-once-before-EL0 discipline of
// the identity / allowance / page-budget stamps).
// territory_declare_linux: set it (idempotent; release-ordered). Precondition:
// called in the spawn thunk on the CHILD's own cloned Territory before EL0.
bool territory_root_pheno(const struct Territory *territory);
void territory_declare_linux(struct Territory *territory);

// =============================================================================
// Chroot (root-Spoor pivot) — P5-stratumd-stub-bringup-e2.
// =============================================================================

// territory_chroot: stamp `source` as `territory`'s pivoted root Spoor.
// The root is the Spoor at which name resolution starts when a userspace
// SYS_WALK_OPEN is called with the spoor_fd == -1 sentinel — i.e., when
// the caller asks the kernel to walk "from my root" rather than from an
// explicitly-named handle.
//
// Lifecycle: bumps source's refcount (the Territory holds one reference
// until either a subsequent territory_chroot replaces it OR Territory
// destruction releases it). If a previous root was set, its refcount is
// dropped via spoor_clunk (so the Dev's close hook runs if this was the
// last holder — same lifecycle discipline as mount()/MREPL displacement).
//
// Idempotency: territory_chroot(territory, S) where root_spoor == S is a
// no-op success (returns 0; refcount not bumped). Mirrors mount()'s
// idempotent-same-source REFCOUNT semantics, but not its flag convergence --
// chroot carries no flags word to converge (#219).
//
// Mount table: a real swap sheds the entries unreachable from the new root,
// as territory_pivot_root does -- see the block there and ARCH 9.6.10.
//
// Spec: maps to `specs/territory.tla::Chroot(p, s)`. Refcount discipline
// pinned by MountRefcountConsistency (refcount[s] = mount-table-count +
// |{p : root_spoor[p] = s}|).
//
// Return values:
//    0   success (root stamped or idempotent no-op).
//   -1   source is NULL.
int territory_chroot(struct Territory *territory, struct Spoor *source);

// territory_drop_root: no root, no mount, "/" as the cwd. For proc_confine, on the
// child's own clone. May sleep.
void territory_drop_root(struct Territory *territory);

// =============================================================================
// Pivot root (long-running-Proc root swap) — P6-pouch-stratumd-boot 16c.
// =============================================================================

// territory_pivot_root: atomically replace `territory`'s root_spoor with
// `source`, dropping the displaced root's reference. Unlike
// territory_chroot (which is documented for initial chroot use and is
// what kproc calls at boot to stamp devramfs), territory_pivot_root is
// the LONG-RUNNING-Proc primitive: it requires an existing root
// (root_spoor != NULL) and swaps it for a new one.
//
// Joey's v1.0 usage: stamp stratumd's mounted FS root over the
// devramfs root, AFTER all bringup spawns (those resolve through the
// devramfs root). The pivot is the LAST bringup step before
// `Thylacine boot OK`. Closes the v1.x note in usr/joey/joey.c around
// line 293-304 ("v1.x adds SYS_UNCHROOT or a proper pivot_root").
//
// Semantics mirror territory_chroot's atomicity + refcount discipline:
//   - if root_spoor == source: idempotent no-op success (returns 0;
//     no refcount change). Matches Plan 9 / Linux pivot-to-same.
//   - else: spoor_ref(source) BEFORE swap; territory->root_spoor =
//     source; spoor_clunk(old) AFTER swap.
//
// spoor_clunk (NOT spoor_unref) on the displaced root so if this was
// the last holder, the Dev's close hook runs — for joey's pivot the
// old devramfs root is held by:
//   (a) joey's territory root_spoor (the holder this call drops)
//   (b) kproc's territory root_spoor (unaffected; kproc is alive)
//   (c) any child Proc that inherited via territory_clone before
//       pivot (each holds its own ref)
// so joey's pivot does NOT free the devramfs root structurally --
// kproc keeps it alive for the lifetime of the system. The clunk is
// per-Territory discipline, not a system-wide tear-down.
//
// Pre-condition refusal: REQUIRES root_spoor != NULL (this is
// "swap an existing root", not "establish initial root"). Returns -1
// if the caller has no current root_spoor. Use territory_chroot for
// the initial-chroot case (kproc's boot-time setup).
//
// Spec posture: the ROOT swap has the shape of `specs/territory.tla::Chroot(p,
// s)` under a renamed action; the no-cycle invariant (I-3) holds trivially
// because pivot adds no edge, and refcount consistency (§9.6.6) holds via the
// matched bump + drop pattern. The MOUNT-TABLE half does not refine that
// action (it is `UNCHANGED bindings` there): the shed is
// `specs/territory_shed.tla::Pivot`, and no module models refcounts together
// with the shed -- kernel tests + the audit carry that.
//
// Mount table across the swap (ARCH 9.6.10, #80): in the same ns_lock hold
// that installs the new root, every mount entry whose mount point lies in a
// device instance UNREACHABLE from the new root is dropped -- its source
// clunked (outside the lock), its mp_path unref'd, exactly as unmount() would.
// Such an entry can never be named again (unmount takes a resolved mount
// point), so without this it is dead weight copied into every child; seven of
// them is what filled the table and broke the container runner. Entries in
// reachable trees survive in their original order. The idempotent same-root
// call swaps nothing and sheds nothing. territory_chroot does the same.
// bind[] is untouched. Spec: specs/territory_shed.tla (ShedLosesNothing,
// NoResidueAfterPivot).
//
// Return values:
//    0   success (root swapped or idempotent no-op).
//   -1   territory has no current root_spoor (pre-condition fail) OR
//        source is NULL.
int territory_pivot_root(struct Territory *territory, struct Spoor *source);

#ifdef KERNEL_TESTS
// Diagnostic.
int  territory_nbinds(struct Territory *territory);
int  territory_nmounts(struct Territory *territory);
int  territory_npoints(struct Territory *territory);
u64  territory_total_created(void);
u64  territory_total_destroyed(void);
// Live mount entries and mount points, system-wide (their slab counts).
u64  territory_mount_entries_live(void);
u64  territory_mount_points_live(void);
// territory_mount_check: walk the mount table under ns_lock and check that
// its lists, hash and counts agree. Returns 0, or the number of the first rule
// it finds broken (the list is at the definition, territory.c).
int  territory_mount_check(struct Territory *territory);
// Tests: the `n`-th mount-node allocation from now (mount(), territory_clone)
// fails as an allocation failure would; 0 for none. Returns how far off it still was.
u32  territory_mount_fail_nodes_for_test(u32 n);
#endif // KERNEL_TESTS

// territory_format_ns (#66): the namespace listing of /proc/<pid>/ns. One line
// per mount entry, in table order:
//   "mount <mountpoint-name> <source-name-or-#dc>\n"
// then "binds: <N>\n", then -- iff the Territory declares the Linux phenotype
// (territory_root_pheno; Design D, VIVARIUM 13.10.3) -- "root: pheno-linux\n".
// The mount-point name is the entry's ref-held mp_path (I-33; "?" when unknown);
// the source name is its Spoor's ->path, or "#<dc>" (the Plan 9 device spec)
// when the source is a device root with no namespace name. A name writes space,
// tab, newline and backslash as \040 \011 \012 \134 (operator vote 97).
//
// The listing is as long as the table, so this copies a window of it: the
// listing's bytes from `off`, at most `cap` of them, ending at the last line end
// among them when there is one. A read that starts on a line therefore gets
// whole lines, and a window shorter than a line still gets its bytes, so a
// reader looping to the end receives the whole listing (`binds:` last). Returns
// the count, 0 when `off` is at or past the end; NUL-NOT-appended. NULL/zero-cap
// -> 0. Each call renders afresh UNDER ns_lock (the entries + their ref-held,
// immutable Path strings are stable for it), so two windows of a table edited
// between them are two renders. The CALLER must hold the target Proc alive
// (devproc runs this inside a proc_for_each callback under g_proc_table_lock,
// which keeps p->territory alive -- the #57a F2 envelope); the resulting
// g_proc_table_lock -> ns_lock lock edge is acyclic (nothing under ns_lock
// takes g_proc_table_lock).
u64  territory_format_ns(struct Territory *territory, u64 off, char *buf, u64 cap);

#endif // THYLACINE_PGRP_H

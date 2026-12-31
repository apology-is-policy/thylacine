// Spoor — kernel-internal handle to a position within a Dev's namespace
// (P4-A).
//
// Per ARCHITECTURE.md §9 + ROADMAP.md §6. A Spoor is the Plan 9 `Chan`
// (renamed at the Phase 4 entry per the marsupial-naming pass): the
// thing that flows through walk / open / read / write / close. Created
// by `dev->attach()` at namespace mount; advanced by `dev->walk()`;
// converted to a read/write cursor by `dev->open()`; freed by
// `spoor_clunk()` (which calls `dev->close()` on its way out).
//
// At v1.0 P4-A:
//   - SLUB-allocated. SLUB freelist write at free clobbers `magic` at
//     offset 0; subsequent dereference of a freed Spoor extincts on
//     the magic check (use-after-free defense, mirroring burrow.c).
//   - Refcount + per-Spoor spinlock. Single-CPU at v1.0; the lock is
//     here so the SMP-safe refcount upgrade (Phase 5+) doesn't need a
//     struct change.
//   - The Walkqid pattern is preserved verbatim from Plan 9 — `walk`
//     returns a Walkqid carrying the resulting Spoor + the qids of the
//     successfully-walked path components (variable-length tail).
//
// State invariant:
//   alive iff (kept > 0)
//   ref tracks BOTH handle holders AND in-flight walk/open/read paths
//   (any code path that has a `struct Spoor *` it intends to dereference
//   holds a ref; the ref is released by spoor_unref or spoor_clunk), and
//   all of them together are one of `kept`. The rest of `kept` are the
//   image cache's holds (spoor_keep), which outlive every other holder.
//
// Phase 4+ extensions:
//   - Spoor identity for 9P-mounted namespaces (the dev becomes the 9P
//     client; aux carries the session + fid).
//   - Spoor refcount becomes atomic when the syscall surface goes SMP.
//
// Naming (post-rename, see handoff 024):
//   - Plan 9 `Chan` -> Spoor (animal-track word, follows the walk verb).
//   - Plan 9 `Walkqid` kept (no thylacine-themed alternative reads
//     better than the standard term — it's a 9P concept).

#ifndef THYLACINE_SPOOR_H
#define THYLACINE_SPOOR_H

#include <thylacine/spinlock.h>
#include <thylacine/types.h>

struct Dev;
struct Spoor;
struct Path;   // <thylacine/path.h> -- the #66 namespace-name retention (I-33)

// Plan 9 9P qid — identity of a path within a single Dev. Wire format
// is 1 byte type + 4 bytes vers + 8 bytes path (13 bytes). The in-kernel
// struct adds padding so it's pointer-aligned for cheap copy.
struct Qid {
    u64 path;       // unique within the dev
    u32 vers;       // file version (modify counter)
    u8  type;       // QTDIR | QTAPPEND | QTFILE | ...
    u8  pad[3];
};

_Static_assert(sizeof(struct Qid) == 16,
               "struct Qid pinned at 16 bytes (8 path + 4 vers + 1 type + 3 pad)");

// 9P qid type bits per 9P2000.
#define QTDIR     0x80      // is a directory
#define QTAPPEND  0x40      // append-only
#define QTEXCL    0x20      // exclusive use (only one open allowed)
#define QTAUTH    0x08      // authentication file
#define QTTMP     0x04      // not-backed-up temporary file
#define QTSYMLINK 0x02      // is a symbolic link (DISTRO D-1). Matches the wire's
                            // P9_QTSYMLINK bit value; carried through
                            // qid_type_p9_to_kernel so the resolver can expand
                            // (docs/DISTRO.md section 4). Only dev9p mints it at
                            // v1.0 -- native Devs have no symlink surface, so
                            // native behavior changes only on dev9p trees that
                            // actually contain symlinks.
#define QTPOLL    0x01      // Thylacine ext (net-6b-2b): pollable file -- dev9p.poll
                            // probes it (a netd `ready` file); P9_QTPOLL on the wire
#define QTFILE    0x00      // plain file

// The type byte of a SYS_READDIR record (offset 21; the 9P2000.L Rreaddir
// dirent) is Linux's d_type, not the qid type: Pouch's readdir and Vivarium's
// getdents64 hand it on as d_type, and 9P servers write it so. A native Dev
// derives it from the entry's qid type.
#define DIRENT_DT_DIR  4
#define DIRENT_DT_REG  8
#define DIRENT_DT_LNK 10

static inline u8 qid_type_to_dtype(u8 qtype) {
    if (qtype & QTDIR)     return DIRENT_DT_DIR;
    if (qtype & QTSYMLINK) return DIRENT_DT_LNK;
    return DIRENT_DT_REG;
}

// Spoor flag bits.
#define COPEN     (1u << 0)    // open() has succeeded; offset is meaningful
#define CMSG      (1u << 1)    // message-style (read returns whole records)
#define CWALKONLY (1u << 3)    // #81: a T_OPATH (O_PATH) navigation handle -- NOT
                               // opened for byte I/O; sys_read/write/readdir reject
                               // it (-1) so the perm_check-exempt O_PATH open is not
                               // a read-bypass (IDENTITY-DESIGN section 9.4 #81)
#define CDEBUGOWNER (1u << 4)  // 8a-1b: this /proc/<pid>/ctl Spoor holds the target's
                               // one-debugger attach slot (Proc.debug_owner == this).
                               // Set at the `attach` verb; makes devproc_close release
                               // the slot on the fd's close (the handle-lifetime-tied
                               // stop ownership -- close/detach/debugger-death = resume,
                               // docs/DEBUG-FS-DESIGN.md section 7.2). Never cleared:
                               // it only GATES the release-walk (a stale flag after
                               // detach finds debug_owner already NULL -> no-op).
#define CCONSWINSZONLY (1u << 5) // #55 audit F2: a /dev/consctl Spoor minted by the
                               // console RENDERER (the widened mint gate) -- NOT the
                               // trusted attached chain. cons_set_mode_cmd rejects the
                               // five termios flag tokens on it (winsize verb ONLY), so
                               // a compromised renderer cannot flip the GLOBAL termios
                               // (e.g. +echo) to unmask a concurrent SERIAL-input
                               // password into the drain it reads -- the ECHO-off HARD
                               // guarantee (cons.h) holds across the input domains the
                               // renderer's consfeed authority does NOT dominate. Set at
                               // devdev_open on the renderer branch; the attached chain's
                               // consctl (login/ut, #94-B) is unmarked -> full grammar.
#define CSRVCLIENT (1u << 2)   // devsrv byte-conn Spoor: CLIENT endpoint (read s2c
                               // / write c2s, the mirror of the server endpoint).
                               // Set on the Spoor devsrv_open returns for a byte-
                               // mode connect; clear = server endpoint (from
                               // SYS_SRV_ACCEPT, read c2s / write s2c). stalk-3b-β.
#define CNBFRAME  (1u << 6)    // frame-atomic NON-BLOCKING write: a write commits the
                               // WHOLE buffer or returns -T_E_AGAIN having written
                               // NOTHING -- never partial, never sleeps. Honored by the
                               // pipe Dev (devpipe_write) only; set on the tx Spoor of
                               // the byte-pipe 9P transport (p9_spoor_transport_init).
                               // Why it exists: the 9P client holds c->lock across
                               // p9_transport_send (9p_client.h "never held across a
                               // blocking wait") and recovers from a full transport via
                               // P9_TRANSPORT_EAGAIN (client_pump_or_park_locked drops
                               // c->lock). A BLOCKING pipe write under that lock is the
                               // #360 lock-across-sleep extinction, and a PARTIAL write
                               // strands a 9P-frame fragment + desyncs the shared stream
                               // (do_send treats a mid-frame EAGAIN as fatal, #349). A
                               // frame <= msize <= PIPE_BUF_SIZE always fits an empty
                               // pipe, so progress is guaranteed once the reader drains.
#define CNONBLOCK (1u << 7)    // #91-follow: POSIX O_NONBLOCK on this open-file. Set/
                               // cleared by the phenotype fcntl(F_SETFL) shell; read by
                               // devpipe_read/devpipe_write, which return -T_E_AGAIN
                               // instead of sleeping when the op would block. Standard
                               // BYTE semantics (partial read/write is fine; EAGAIN only
                               // when FULLY would-block) -- distinct from CNBFRAME's
                               // frame-atomic 9P-tx mode above. Per-Spoor (=
                               // per-open-file-description), copied on the Spoor clone.
#define CITSELF   (1u << 10)   // stands on its directory itself, for a mount showed that
                               // directory without what is mounted on it (MSELF): its
                               // identity is looked up as no mount point (mount_lookup and
                               // its kin), and it is no place to mount on. Set by the
                               // resolver before anybody else can see it. A clone of no
                               // steps and a loan keep it; spoor_clone, which every step
                               // starts from, does not.
#define CSLOWKNOWN (1u << 8)   // ARCH 8.8.3: CSLOW below has been learned for this open
                               // file, from its Dev's stat type on its first Linux read
                               // or write. Set with spoor_flag_set (runtime, and fork
                               // shares the Spoor). A walk clone never inherits either
                               // bit: the clone may walk to a different file.
#define CSLOW      (1u << 9)   // ...and the file is signal(7)-"slow" (a pipe, FIFO or
                               // character device), so a caught note may interrupt a
                               // Linux read or write on it.

// SPOOR_MAGIC — sentinel set at spoor_alloc; checked at spoor_ref /
// spoor_unref / spoor_clunk. SLUB's freelist write at free clobbers
// offset 0; subsequent operations on a freed Spoor see magic != SPOOR_MAGIC
// and extinct cleanly.
#define SPOOR_MAGIC 0x53504F4F52BAD2EAULL    // 'SPOOR\0' || 0xBA 0xD2 0xEA

// UM (union mounts): the opened-member snapshot retained on a union-directory
// fd -- Plan 9's Chan.umh/umc. Built ONCE at STALK_OPEN of a union mount point
// (>= 2 grafted members): every member is crossed to its leaf root, R-gated
// (PERM_R; a denied member is SKIPPED, Plan 9 union semantics), and OPENED
// (OREAD). The open is load-bearing, not incidental: a backend that gates
// readdir on an opened fid (dev9p -> Stratum h_readdir's is_open check) EINVALs
// a Treaddir on a clone-walked-but-unopened member, so an un-opened member is
// silently dropped from the listing (UM-7 F1, the P0). `n` may be 0 (every
// member denied/failed -> the union reads as empty). Immutable after the open;
// the members are clunked with the last descriptor (struct union_list below), the
// rest goes with its Spoor. m[] is a snapshot
// of the members that existed at open time (F4: taken atomically under one
// ns_lock; F7: immune to later namespace edits) in declared search order.
// UM-8c (R2-F1): each union member carries TWO fids. `opened` is OREAD-opened
// for the per-member readdir (dev9p's Treaddir is accepted only on an opened
// fid). `walkable` is an UNOPENED clone-walk minted BEFORE the open, used for
// the readdir dedup Twalk -- a 9P server (Stratum h_walk) REJECTS a Twalk from
// an OPENED fid (is_open -> EINVAL), so the dedup cannot reuse `opened`. For a
// native Dev that opens in place both point at distinct Spoors; when Dev.open
// returns a fresh Spoor, `opened` is that one and `walkable` is the pre-open clone.
// Since 2026-09-21 `walkable` is ALSO what the resolver walks a union handle's
// base from (stalk_union_handle_walkable: member[0] in its unopened form, matched
// by identity), and the source a mutation clones once the union has dissolved --
// so it now reaches EL0 by way of a fresh clone, and must stay unopened for the
// snap's whole life.
struct union_member {
    struct Spoor *opened;      // OREAD-opened dir -- the per-member readdir source
    struct Spoor *walkable;    // UNOPENED clone -- the dedup existence-probe source
};

// The members an OREAD open of a union opened, for the listings of that handle. They
// live while a descriptor names the handle, or a listing that one began still runs,
// and each Proc whose table names it pays for them (I-32, union_snap.pages). A mount,
// a root or a ring that keeps the handle for itself keeps no member open.
struct union_list {
    int refs;                  // the handle's, up to its last descriptor, and a listing's each
    int n;
    struct union_member m[];   // (opened, walkable) per member, declared order
};

struct retain_unit;
struct union_snap {
    struct Spoor *point;       // UM-8c (F5): the ref-held UNION MOUNT POINT this
                               // snapshot was taken at. Lets an fd-relative
                               // resolution / mutation off a union dirfd re-reach
                               // the members via the mount table (the LIVE union;
                               // readdir uses the list instead).
    struct Spoor *self;        // the directory this handle was opened on, UNOPENED: what
                               // it resolves from once its union has dissolved. NULL when
                               // the handle itself is unopened, or its member was skipped
    struct union_list *list;   // NULL in a POINT-ONLY snapshot (an O_PATH union base,
                               // R2-F2) and after the last descriptor
    u32           pages;       // what the list costs who names the handle; fixed with it
    struct retain_unit *retain;  // the claims on those pages (retain.h)
};

// What a list of n members costs, in pages: its array, and two Spoors a member.
u32 union_list_pages(u32 n);

// The handle's list, for as long as one listing reads it; NULL when it has none. The
// pair takes no other lock; the last unref clunks every member, and may sleep.
struct union_list *union_list_ref(struct Spoor *c);
void union_list_unref(struct union_list *list);

// The last descriptor naming c has gone: so does c's list. NULL-safe in the snapshot.
void spoor_union_left(struct Spoor *c);

// c, just opened, is its opener's alone and no descriptor will name it: what the open of a
// union keeps for listings and for resolution goes at once, and c is member[0]'s directory.
void spoor_union_forget(struct Spoor *c);

// union_snap_free -- drop the list, `self` and the point, and the snapshot. NULL-safe.
// Used by spoor_free_internal (a union fd's teardown) and by the STALK_OPEN
// union path's error / no-cross cleanup.
void union_snap_free(struct union_snap *snap);

struct Spoor {
    u64           magic;       // SPOOR_MAGIC; clobbered by SLUB on free
    int           dc;          // matches dev->dc; cached for cheap dispatch
    u64           devno;       // Plan 9 Chan.dev: per-instance device number.
                               // qid.path is unique only WITHIN a (dc, devno)
                               // pair -- e.g. every dev9p session shares dc='9'
                               // but gets a distinct devno (spoor_next_devno),
                               // so two attach sessions' roots (both qid.path=0)
                               // do not collide. A single-instance Dev's Spoors
                               // (devramfs/devproc/...) have the Dev's own, since
                               // a stat reports no dc: (devno, qid.path) has to
                               // name one file without it. What is no file may
                               // share a pair: all connections to /srv have
                               // devsrv's number and qid.path 0, and all note
                               // descriptors devnotes's. 64 bits:
                               // the minter never wraps (spoor.c), which is
                               // what keeps (dc, devno, qid.path) an identity.
                               // The mount table keys on (dc, devno, qid.path)
                               // -- the full Plan 9 (type, dev, qid) identity.
    struct Dev   *dev;         // back-pointer; set at spoor_alloc

    struct Qid    qid;         // path identity within the (dev, devno)

    spin_lock_t   lock;        // per-Spoor lock; reserved for Phase 5+ SMP
    int           ref;         // refcount; spoor_alloc sets to 1
    int           kept;        // the image cache's holds (spoor_keep), plus one for
                               // all of `ref` together: born 1. The last to go
                               // closes c. When `ref` reaches 0 with a keep left,
                               // Dev.handover runs. Only a holder of a ref adds a
                               // keep, so once `ref` is 0 this only falls.
    int           fd_refs;     // handle-table slots naming this Spoor, and waiting
                               // offers of it (mycelium.h), each of
                               // which also holds a ref; every other ref (a map,
                               // a mount, a Loom registration, a lock call) is no
                               // descriptor. spoor_fd_ref / spoor_fd_drop.
    u32           flag;        // COPEN | CMSG
    int           mode;        // omode after open() succeeds; 0 pre-open

    s64           offset;      // read/write cursor; advanced on read/write

    void         *aux;         // dev-private state; opaque to spoor.c

    struct Path  *path;        // #66: the namespace name this Spoor was reached
                               // by (the Plan 9 Chan.path), refcounted +
                               // copy-on-walk. NULL == "name unknown". STRICTLY
                               // non-load-bearing (I-33): set-before-publish by
                               // the walk path, read-after by the introspection
                               // readers; the resolver NEVER consults it. Shared
                               // by spoor_clone (path_ref), dropped at
                               // spoor_free_internal. Lifetime subset of the
                               // Spoor's; the field needs no lock (like qid/dev)
                               // -- only path->ref is concurrent (atomic).

    struct union_snap *union_snap;  // UM (union mounts): NON-NULL iff this Spoor
                               // is the final quarry of a stalk onto a UNION
                               // mount point (>= 2 grafted members): a
                               // STALK_OPEN carries the full snapshot below, a
                               // STALK_WALK (O_PATH) a point-only one (no list).
                               // The full one holds the member
                               // directories OPENED (OREAD) + R-gated + ref-held
                               // AT OPEN TIME, in declared order (Plan 9's
                               // Chan.umh/umc). spoor_readdir_run consults the
                               // MEMBERS, to merge their entries (dedup
                               // first-member-wins; specs/territory.tla
                               // ReaddirDedupFirstWins); the retained POINT is
                               // also read by stalk (a union dirfd or union
                               // root as a resolution base), the fd mutation
                               // handlers, and the mount-table shed's closure
                               // seed (ARCH 9.6.10). The opened Spoor's OWN
                               // identity is member[0] (the final cross), so
                               // fstat/type/every non-readdir op sees member[0].
                               // Captured ONCE at open (UM-8 F1/F2/F7: dev9p
                               // readdir needs an OPENED fid -- a clone-walked
                               // member EINVALs Stratum's is_open gate; the
                               // per-member R-gate; a stable snapshot immune to
                               // later namespace edits); only its list goes
                               // before the Spoor does (spoor_union_left), under
                               // a lock of its own. NEVER inherited by
                               // spoor_clone (a clone is a walk position, not a
                               // union open). The rest is freed at
                               // spoor_free_internal.

    struct Spoor *lender;      // NON-NULL iff this Spoor is lent (spoor_lend): it has no
                               // Dev state of its own, `aux` is its lender's, and it holds
                               // a reference of the lender until it is freed. Its Dev's
                               // close never runs for it. Set before anybody else can see
                               // it, never changed; spoor_clone does not inherit it.
};

_Static_assert(__builtin_offsetof(struct Spoor, magic) == 0,
               "magic must be at offset 0 — SLUB freelist write on free "
               "clobbers it (use-after-free defense)");

// Spoor->flag carries independent bits mutated from DIFFERENT lock domains at
// RUNTIME -- CNONBLOCK via the phenotype fcntl(F_SETFL) shell under the per-Proc
// handle-table lock, CDEBUGOWNER via debug-attach under g_proc_table_lock -- on
// a Spoor that fork SHARES between two Procs (fork refs the SAME object, it does
// not copy it), so the two run concurrently on two CPUs. Two plain RMWs of one
// word from two lock domains lost-update each other (a dropped CDEBUGOWNER leaks
// the debug close-hook release gate), and the pipe fast path reads `flag`
// locklessly. So every RUNTIME mutation and every LOCKLESS read of `flag` MUST
// go through these atomics. One-time open/setup writes (COPEN/CSRVCLIENT/
// CCONSWINSZONLY/CWALKONLY/CNBFRAME, set before the fd is installed and thus
// before any peer Proc can reach the Spoor) may stay plain -- they cannot race a
// runtime RMW. RELAXED is sufficient: the bits are independent and carry no
// data-dependent ordering; atomicity, not ordering, is what a lost-update needs.
static inline void spoor_flag_set(struct Spoor *c, u32 bits) {
    __atomic_or_fetch(&c->flag, bits, __ATOMIC_RELAXED);
}
static inline void spoor_flag_clear(struct Spoor *c, u32 bits) {
    __atomic_and_fetch(&c->flag, ~bits, __ATOMIC_RELAXED);
}
static inline u32 spoor_flag_get(const struct Spoor *c) {
    return __atomic_load_n(&c->flag, __ATOMIC_RELAXED);
}

// Walkqid: the result of `dev->walk` — carries the Spoor positioned at
// the deepest successful step plus the qids of every step that walked
// successfully. Plan 9 idiom; preserved verbatim per ARCH §9.2.
//
// The flexible array `qid[]` is a flat tail allocated alongside the
// Walkqid itself; total size is `sizeof(struct Walkqid) + nqid *
// sizeof(struct Qid)`.
struct Walkqid {
    struct Spoor *spoor;       // Spoor at the deepest successful step
    int           nqid;        // count of qids in qid[] (0 if walk failed at first step)
    struct Qid    qid[];       // flexible array
};

// Bring up the spoor subsystem. Allocates the SLUB cache. Idempotent
// guard extincts on re-call. Must run after slub_init.
void spoor_init(void);

// SLUB-allocate a fresh Spoor backed by `d`. ref starts at 1 (the caller's
// reference), magic set, dc cached from d->dc, qid zeroed, flag/mode/offset
// zeroed, aux NULL, lock initialized. Returns NULL on:
//   - d == NULL
//   - SLUB OOM
//
// The caller is the sole holder of the returned ref; spoor_unref or
// spoor_clunk drops it.
struct Spoor *spoor_alloc(struct Dev *d);

// Increment ref. Maps to "another consumer is taking the Spoor"
// (handle_dup of a KOBJ_SPOOR; Phase 4 9P client tag holders).
//
// Extincts on NULL / corrupted magic / ref <= 0 (UAF defense).
void spoor_ref(struct Spoor *c);

// Take a reference only while one is held: false once the count reached 0,
// when the last holder's close is running (the storage stays valid until
// that close returns), or when only keeps are left (spoor_keep). For a caller that finds c through a registry its
// close leaves, under the registry's lock (dev9p's holder registry).
bool spoor_tryref(struct Spoor *c);

// Decrement ref. If ref reaches 0, free the Spoor (releases SLUB slot;
// magic is clobbered).
//
// Extincts on corrupted magic or ref <= 0. NULL is a safe no-op (mirrors
// burrow_unref).
//
// IMPORTANT: after the unref that drops ref to 0, `c` is INVALID.
void spoor_unref(struct Spoor *c);

// Clone: allocate a fresh Spoor copying dc / dev / qid / flag / mode /
// offset / aux from `c`. ref of the new Spoor starts at 1; `c`'s ref is
// unchanged. Used by `dev->walk` when it needs an independent cursor for
// the new position.
//
// Returns NULL on:
//   - c == NULL or corrupted
//   - SLUB OOM
//
// At v1.0 P4-A the clone is a shallow field copy. Devs that hold an aux
// pointing to ref-counted state (e.g., a 9P fid) MUST take their own ref
// inside dev->walk before populating the new Spoor's aux; spoor_clone
// itself does NOT touch aux semantics.
struct Spoor *spoor_clone(struct Spoor *c);

// Lend: a Spoor that stands where `c` stands, under a name of its own, on `c`'s Dev state
// (a 9P fid) instead of one that a walk would bind. The resolver walks from it and asks
// for its metadata, as it does with the Spoor a caller starts from. It is not for opening,
// creating in or removing through, and it never leaves the resolver: spoor_fd_ref and
// spoor_keep extinct on it, and a Dev hook that holds on to the Spoor it is given
// (dev->open_cached) holds the lender instead. A Spoor lent from a lent one has the same
// lender. NULL on c == NULL or OOM.
struct Spoor *spoor_lend(struct Spoor *c);

// Mint a fresh per-instance device number (Plan 9 Chan.dev) for a
// multi-instance Dev's attach. Monotonic from 1; 0 is the static
// single-instance default. dev9p stamps each attach session's root Spoor
// with one of these so the mount table's (dc, devno, qid.path) key
// distinguishes two concurrent 9P sessions whose roots both have qid.path 0.
u64 spoor_next_devno(void);
#ifdef KERNEL_TESTS
// Move the minter forward to `v`, never back, so a test can straddle 2^32.
void spoor_devno_advance_for_test(u64 v);
#endif

// Clunk: the canonical "I'm done with this Spoor" entry. Calls dev->close
// (if non-NULL and the Spoor was opened) before dropping the caller's ref
// via spoor_unref.
//
// At v1.0 P4-A `dev->close` is invoked unconditionally (devnone's close
// is a no-op; per-Dev close hooks decide what to do based on flag &
// COPEN). After the call returns the Spoor pointer is INVALID.
//
// NULL is a safe no-op.
void spoor_clunk(struct Spoor *c);

// spoor_clunk that returns the Dev close hook's result: 0, or the hook's
// negative error on the last drop (0 while another holder keeps the Spoor).
int spoor_clunk_rc(struct Spoor *c);

// A keep is the image cache's hold on an open file (ARCH 21.12 part 7), and a
// kept open's hold on what it was opened from. It keeps c open as a reference
// does, but it is nobody's: when only keeps are left, the Dev is told
// (Dev.handover), and what c holds stops counting against whoever opened it.
//   spoor_keep       -- turns the caller's reference into a keep.
//   spoor_unkeep     -- drops one. The last hold of either kind closes c, so it
//                       may sleep, as spoor_clunk may.
//   spoor_others_hold -- does anything but the caller's one reference hold c?
//   spoor_keep_is_last -- would dropping the caller's keep close c? True stays
//                       true; false may be out of date at once.
// A keep's holder may use c through its Dev, but must not take a reference:
// there may be none left to add to.
void spoor_keep(struct Spoor *c);
void spoor_unkeep(struct Spoor *c);
bool spoor_others_hold(const struct Spoor *c);
bool spoor_keep_is_last(const struct Spoor *c);

// Descriptors, as opposed to references. A handle slot counts itself here when
// it comes to name c; the slot that takes the count to zero is c's last close
// (Dev.fd_close), and c may live on behind other references. spoor_fd_drop
// answers whether it was the last, and is ordered before whatever the caller
// reads next: a lock call that stores its grant and then asks spoor_fd_open
// either sees the close or has its grant seen by it.
void spoor_fd_ref(struct Spoor *c);
bool spoor_fd_drop(struct Spoor *c);
bool spoor_fd_open(const struct Spoor *c);

#ifdef KERNEL_TESTS
// Cumulative diagnostic counters. Tests use these to verify lifecycle
// transitions:
//   - spoor_total_allocated increments on every successful spoor_alloc /
//     spoor_clone.
//   - spoor_total_freed increments on every actual SLUB free.
//   - At any state, (allocated - freed) == live Spoor count.
u64 spoor_total_allocated(void);
u64 spoor_total_freed(void);

// > 0: the walkqid_alloc, or the Spoor, so many from now finds no memory.
extern int g_walkqid_fail_in;
extern int g_walkqid_fail_more;
extern int g_spoor_fail_in;
#endif // KERNEL_TESTS

// =============================================================================
// Walkqid allocation (P4-C — devs that implement non-trivial walks).
// =============================================================================
//
// walkqid_alloc: kmalloc a Walkqid + room for `max_qids` qids in the
// flexible array. Returns NULL on OOM. The caller fills in `spoor` +
// `nqid` + `qid[]` and returns it from `dev->walk`. The walk caller
// owns the Walkqid memory and must walkqid_free when done.
//
// Devs that always succeed in O(1) walk (single-file leaves like devnull)
// don't use this — they return NULL from walk to signal "no walking
// supported". Devs with a directory namespace (devproc, future devctl,
// devramfs) use walkqid_alloc.
struct Walkqid *walkqid_alloc(int max_qids);
void            walkqid_free(struct Walkqid *w);

// spoor_stat_native — fetch a Spoor's native metadata via its Dev's
// stat_native vtable slot (the perm_check / fstat companion). Returns 0 on
// success (out populated), -1 if `c`/`out` is NULL or the Dev has no
// stat_native, or the Dev's own failure (dev9p's is the server's -errno).
// Shared by the syscall handlers (walk-open / wstat / open / SEEK_END) and the
// stalk resolver (the per-component X-search stat fetch). SYS_FSTAT asks the
// Dev's stat_landed where there is one.
struct t_stat;
int spoor_stat_native(struct Spoor *c, struct t_stat *out);

// #194: the backing file's size in bytes, or BURROW_FILE_LIMIT_UNKNOWN when
// the Dev cannot answer (no stat_native / stat error). The caller owns the
// failure policy -- see image.h's file_limit contract.
u64 spoor_file_size(struct Spoor *c);

// The same, and the version the stat answered with in *vers_out (untouched on
// UNKNOWN): a file mapping keys its Image on it (image_lookup_or_create_at).
u64 spoor_file_size_vers(struct Spoor *c, u32 *vers_out);

// =============================================================================
// Namespace name retention (#66 -- the Plan 9 Chan.path; I-33). The bridge
// between the resolver (which knows the walked component) and the per-Spoor
// Path. Both are called on a THREAD-LOCAL Spoor before it is published to a
// handle table, so the c->path field needs no lock; only path->ref is concurrent.
// =============================================================================

// spoor_path_extend -- a successful walk step: extend `c`'s namespace name by
// one component `name` (`namelen` bytes). `c` was just spoor_clone'd from its
// parent, so `c->path` currently SHARES the parent's Path; this reads that
// shared Path as the base, allocates the extended one (copy-on-walk -- the
// shared Path is never mutated), and installs it (dropping the shared ref).
// Handles the three forms (`.` keeps the shared parent Path unchanged; `..`
// pops; else append). On allocation failure / overflow `c->path` becomes NULL
// ("unknown") and the WALK STILL SUCCEEDS -- the Path is non-load-bearing
// (I-33). NULL-safe in `c`.
void spoor_path_extend(struct Spoor *c, const char *name, u64 namelen);

// spoor_path_transplant -- a mount cross: REPLACE `dst`'s Path with a ref to
// `src`'s. Used by stalk_cross_mounts to stamp the MOUNT-POINT's namespace name
// onto the crossed clone (the user is "at /mnt" regardless of the mount
// source's internal name). NULL-safe.
void spoor_path_transplant(struct Spoor *dst, struct Spoor *src);

#endif  // THYLACINE_SPOOR_H

// Spoor lifecycle — alloc / ref / unref / clone / clunk (P4-A).
//
// Per ARCHITECTURE.md §9 + handoff 024. Mirrors burrow.c's magic +
// counter discipline: SPOOR_MAGIC at offset 0 catches use-after-free;
// cumulative counters let tests verify lifecycle without dereferencing
// freed pointers.

#include <thylacine/dev.h>
#include <thylacine/errno.h>
#include <thylacine/extinction.h>
#include <thylacine/path.h>     // #66: the per-Spoor namespace-name Path (I-33)
#include <thylacine/spinlock.h>
#include <thylacine/retain.h>
#include <thylacine/spoor.h>
#include <thylacine/types.h>
#include <atomic_lse.h>   // t_atomic_fetch_{add,sub}_acqrel_int (W1.5 LSE-patchable refcount)

#include "../mm/slub.h"

static struct kmem_cache *g_spoor_cache;
static u64                g_spoor_allocated;
static u64                g_spoor_freed;
static u64                g_spoor_devno_ctr;   // monotonic; spoor_next_devno()
_Static_assert(sizeof(g_spoor_devno_ctr) == 8 &&
               sizeof(((struct Spoor *)0)->devno) == sizeof(g_spoor_devno_ctr),
               "the devno minter is 64 bits and as wide as the field it stamps");

void spoor_init(void) {
    if (g_spoor_cache) extinction("spoor_init called twice");

    // Spoors are reachable from userspace via the syscall surface
    // (Phase 5+) and via 9P-mounted dev paths; userspace OOM must NOT
    // extinct the kernel. Cache flag chosen for matching contract:
    // spoor_alloc returns NULL on cache OOM.
    g_spoor_cache = kmem_cache_create("spoor",
                                      sizeof(struct Spoor),
                                      8,
                                      0);
    if (!g_spoor_cache) {
        extinction("kmem_cache_create(spoor) returned NULL");
    }
}

// Internal: SLUB-allocate + initialize fields common to spoor_alloc and
// spoor_clone. dc / dev fields are set by the caller (clone copies from
// the source, alloc takes them from the Dev arg).
#ifdef KERNEL_TESTS
int g_spoor_fail_in;
#endif

static struct Spoor *spoor_alloc_internal(struct Dev *d) {
    if (!g_spoor_cache) extinction("spoor_alloc before spoor_init");
    if (!d) return NULL;
#ifdef KERNEL_TESTS
    if (g_spoor_fail_in > 0 && --g_spoor_fail_in == 0) return NULL;
#endif

    struct Spoor *c = kmem_cache_alloc(g_spoor_cache, KP_ZERO);
    if (!c) return NULL;

    c->magic = SPOOR_MAGIC;
    c->dc    = d->dc;
    c->devno = d->devno;     // the Dev's own; multi-instance Devs (dev9p) overwrite
                             // it with spoor_next_devno() at attach. The clone path
                             // copies it (a walked child inherits its session's devno).
    c->dev   = d;
    spin_lock_init(&c->lock);
    // R15 F233 close: ref is updated atomically. Init is safe with a
    // relaxed store — the Spoor isn't published to any other CPU until
    // we return + the caller stores the pointer somewhere observable.
    __atomic_store_n(&c->ref, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&c->kept, 1, __ATOMIC_RELAXED);   // all of `ref` together
    c->flag   = 0;
    c->mode   = 0;
    c->offset = 0;
    c->aux    = NULL;
    c->union_snap = NULL;    // UM: set only by stalk_core, on the final quarry
                             // of an OPEN or a WALK (O_PATH) onto a union point.
    // qid is left zeroed (KP_ZERO already cleared it); the dev's
    // attach/walk hooks populate it as appropriate.

    g_spoor_allocated++;
    return c;
}

struct Spoor *spoor_alloc(struct Dev *d) {
    return spoor_alloc_internal(d);
}

// Every union_snap.list and union_list.refs. A listing takes the list while another
// thread may close the last descriptor. Held for a few loads, never across a clunk.
static spin_lock_t g_union_lists = SPIN_LOCK_INIT;

u32 union_list_pages(u32 n) {
    u64 bytes = sizeof(struct union_list) +
                (u64)n * (sizeof(struct union_member) + 2u * sizeof(struct Spoor));
    return (u32)((bytes + PAGE_SIZE - 1u) / PAGE_SIZE);
}

struct union_list *union_list_ref(struct Spoor *c) {
    struct union_snap *snap = c->union_snap;
    if (!snap) return NULL;
    spin_lock(&g_union_lists);
    struct union_list *list = snap->list;
    if (list) list->refs++;
    spin_unlock(&g_union_lists);
    return list;
}

// Each member is a distinct Spoor, never the handle itself (which is member[0]'s cross,
// held apart), so this is no self-clunk. A member's Dev close hook may sleep: callers
// hold no spinlock.
void union_list_unref(struct union_list *list) {
    if (!list) return;
    spin_lock(&g_union_lists);
    int left = --list->refs;
    spin_unlock(&g_union_lists);
    if (left < 0) extinction("union_list_unref: a list that nobody held");
    if (left > 0) return;
    for (int i = 0; i < list->n; i++) {
        if (list->m[i].opened)   spoor_clunk(list->m[i].opened);    // readdir fid
        if (list->m[i].walkable) spoor_clunk(list->m[i].walkable);  // R2-F1 dedup fid
    }
    kfree(list);
}

void spoor_union_left(struct Spoor *c) {
    struct union_snap *snap = c->union_snap;
    if (!snap) return;
    spin_lock(&g_union_lists);
    struct union_list *list = snap->list;
    snap->list = NULL;
    spin_unlock(&g_union_lists);
    union_list_unref(list);
}

void union_snap_free(struct union_snap *snap) {
    if (!snap) return;
    union_list_unref(snap->list);
    retain_object_gone(&snap->retain);
    if (snap->self)  spoor_clunk(snap->self);
    if (snap->point) spoor_clunk(snap->point);   // UM-8c (F5): the retained point
    kfree(snap);
}

void spoor_union_forget(struct Spoor *c) {
    struct union_snap *snap = c->union_snap;
    c->union_snap = NULL;
    union_snap_free(snap);
}

static void spoor_free_internal(struct Spoor *c) {
    if (c->magic != SPOOR_MAGIC)
        extinction("spoor_free_internal of corrupted Spoor");
    // R15 F233 close: atomic load. By contract this is only called on
    // a Spoor whose last drop already brought ref to 0; the load is
    // for diagnostic detection of a premature-free bug.
    if (__atomic_load_n(&c->ref, __ATOMIC_ACQUIRE) != 0)
        extinction("spoor_free_internal with ref > 0 (premature free)");
    if (__atomic_load_n(&c->kept, __ATOMIC_ACQUIRE) != 0)
        extinction("spoor_free_internal with kept > 0 (premature free)");

    // #66: drop this Spoor's hold on its namespace-name Path. A Path frees
    // exactly when its last referencing Spoor frees (lifetime subset of the
    // Spoor's, I-33); path_unref is NULL-safe.
    path_unref(c->path);
    c->path = NULL;

    // UM: the snapshot a STALK_OPEN of a union directory attached here (Chan.umh), with
    // its list when no descriptor ever named c. A member clunk's Dev close hook may
    // sleep -- spoor_free_internal is never called under a spinlock (spoor_clunk is the
    // release seam), so this is safe here.
    union_snap_free(c->union_snap);
    c->union_snap = NULL;

    struct Spoor *lender = c->lender;
    c->lender = NULL;

    // Clobber magic explicitly so a stale-pointer dereference between
    // free and SLUB-list-write extincts on the magic check rather than
    // returning plausible-looking stale fields.
    c->magic = 0;

    kmem_cache_free(g_spoor_cache, c);
    g_spoor_freed++;
    // Last: this may be the lender's end too, and its close hook may sleep. A lender is
    // never lent itself, so this goes one level deep.
    if (lender) spoor_clunk(lender);
}

void spoor_ref(struct Spoor *c) {
    if (!c)                       extinction("spoor_ref(NULL)");
    if (c->magic != SPOOR_MAGIC)  extinction("spoor_ref of corrupted Spoor");

    // R15 F233 close: atomic increment. fetch_add returns the PRE
    // value; pre == 0 means the Spoor was already last-dropped (a
    // use-after-free in the caller — extinct). The increment has
    // already happened by the time we extinct, but that's fine since
    // extinction halts.
    int pre = t_atomic_fetch_add_acqrel_int(&c->ref, 1);
    if (pre <= 0)
        extinction("spoor_ref of zero-ref Spoor (already freed?)");
}

bool spoor_tryref(struct Spoor *c) {
    if (!c)                       extinction("spoor_tryref(NULL)");
    if (c->magic != SPOOR_MAGIC)  extinction("spoor_tryref of corrupted Spoor");
    int cur = __atomic_load_n(&c->ref, __ATOMIC_ACQUIRE);
    while (cur > 0) {
        if (__atomic_compare_exchange_n(&c->ref, &cur, cur + 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return true;
    }
    return false;
}

// Nothing holds c any more. The close hook sees both counts at 0 and the
// storage intact.
static int spoor_close_and_free(struct Spoor *c) {
    int rc = 0;
    if (!c->lender && c->dev && c->dev->close) rc = c->dev->close(c);   // lent: nothing of its own
    spoor_free_internal(c);
    return rc;
}

// The caller dropped c's last reference, so the hold all references share is the
// caller's to drop. `close` false frees without the close hook where no keep
// does the closing instead (spoor_unref's contract).
static int spoor_last_ref_gone(struct Spoor *c, bool close) {
    // Every slot holds a ref, so a slot still counted here is a release that
    // went round the count.
    if (__atomic_load_n(&c->fd_refs, __ATOMIC_ACQUIRE) != 0)
        extinction("last reference of a Spoor a descriptor names");
    // Nobody is left who could add a keep, so 1 is final.
    if (__atomic_load_n(&c->kept, __ATOMIC_ACQUIRE) == 1) {
        __atomic_store_n(&c->kept, 0, __ATOMIC_RELAXED);
        if (close) return spoor_close_and_free(c);
        spoor_free_internal(c);
        return 0;
    }
    // The hook runs before the shared hold goes: until then no other CPU's
    // spoor_unkeep can be the last, so c is still open.
    if (c->dev && c->dev->handover) c->dev->handover(c);
    // The other keeps may all have gone meanwhile, and left the close to this.
    if (t_atomic_fetch_sub_acqrel_int(&c->kept, 1) == 1) return spoor_close_and_free(c);
    return 0;
}

void spoor_keep(struct Spoor *c) {
    if (!c)                       extinction("spoor_keep(NULL)");
    if (c->magic != SPOOR_MAGIC)  extinction("spoor_keep of corrupted Spoor");
    if (__atomic_load_n(&c->ref, __ATOMIC_ACQUIRE) <= 0)
        extinction("spoor_keep without a reference");
    if (c->lender)                extinction("spoor_keep of a lent Spoor");
    if (t_atomic_fetch_add_acqrel_int(&c->kept, 1) <= 0)
        extinction("spoor_keep of a Spoor nothing holds");
    spoor_clunk(c);       // the keep holds c, so this closes nothing
}

void spoor_unkeep(struct Spoor *c) {
    if (!c) return;
    if (c->magic != SPOOR_MAGIC)
        extinction("spoor_unkeep of corrupted Spoor (use-after-free?)");
    int pre = t_atomic_fetch_sub_acqrel_int(&c->kept, 1);
    if (pre <= 0) extinction("spoor_unkeep: nothing keeps this Spoor");
    if (pre > 1) return;
    if (__atomic_load_n(&c->ref, __ATOMIC_ACQUIRE) != 0)
        extinction("spoor_unkeep took the references' own hold");
    (void)spoor_close_and_free(c);
}

bool spoor_others_hold(const struct Spoor *c) {
    // `ref` first: spoor_keep adds its keep before it drops its reference, so a
    // holder that moves between the two reads is seen by the second.
    return __atomic_load_n(&c->ref, __ATOMIC_ACQUIRE) > 1 ||
           __atomic_load_n(&c->kept, __ATOMIC_ACQUIRE) > 1;
}

bool spoor_keep_is_last(const struct Spoor *c) {
    // At 1 with no reference left, the one hold is the caller's keep.
    return __atomic_load_n(&c->ref, __ATOMIC_ACQUIRE) == 0 &&
           __atomic_load_n(&c->kept, __ATOMIC_ACQUIRE) == 1;
}

// Pure refcount drop. If the ref hits 0 the Spoor's storage is freed
// but `dev->close` is NOT invoked — use this entry point only when the
// caller knows the per-Spoor Dev state has already been torn down, OR
// when the Spoor was never "opened" (e.g., spoor_alloc + early
// rollback before any device-side state was wired up). The general
// "release my hold on this Spoor" entry point is spoor_clunk, which
// runs the Dev close hook on last drop. A Spoor something keeps was opened, so
// there the hook does run, whichever drop is the last.
void spoor_unref(struct Spoor *c) {
    if (!c) return;                                  // NULL-safe (mirrors burrow_unref)
    if (c->magic != SPOOR_MAGIC)
        extinction("spoor_unref of corrupted Spoor (use-after-free?)");

    // R15 F233 close: atomic decrement. fetch_sub returns the PRE
    // value; pre == 1 means we were the last holder (post == 0) and
    // own the free. pre <= 0 is the use-after-free diagnostic case.
    int pre = t_atomic_fetch_sub_acqrel_int(&c->ref, 1);
    if (pre <= 0)
        extinction("spoor_unref of zero-ref Spoor");
    if (pre == 1) (void)spoor_last_ref_gone(c, /*close=*/false);
}

struct Spoor *spoor_clone(struct Spoor *c) {
    if (!c)                       return NULL;
    if (c->magic != SPOOR_MAGIC)
        extinction("spoor_clone of corrupted Spoor");
    // R15 F233 close: atomic load. This is diagnostic only (clone
    // doesn't mutate the source ref); the caller is responsible for
    // keeping a hold on c across this call.
    if (__atomic_load_n(&c->ref, __ATOMIC_ACQUIRE) <= 0)
        extinction("spoor_clone of zero-ref Spoor (already freed?)");

    struct Spoor *nc = spoor_alloc_internal(c->dev);
    if (!nc) return NULL;

    // Copy walked-state fields. Each field has a deliberate semantic:
    //   - qid: the position the new Spoor inherits (walks update this
    //     in-place on the new Spoor afterwards).
    //   - flag / mode: pre-open flags carry over so a walk of a CMSG
    //     parent inherits message-style semantics. EXCEPT the per-final-handle
    //     markers, which a fresh navigation clone must NOT inherit:
    //       * CSLOWKNOWN / CSLOW (ARCH 8.8.3): the learned type of THIS open
    //         file. A clone may walk to a different file, and inheriting "known,
    //         not slow" from a directory would make a pts read under it one a
    //         caught signal can no longer interrupt.
    //       * CWALKONLY (#81): a T_OPATH "navigation-only, no byte I/O" marker,
    //         set EXPLICITLY at the two handle-creation sites -- inheriting it
    //         would make a child CREATED or normally-opened from a T_OPATH parent
    //         (the FS-delta create-from-O_PATH base pattern) reject its own
    //         legitimate read/write.
    //       * COPEN (H9): "open() has succeeded on THIS Spoor". It is set by
    //         dev->open (dev_simple_open), never by a walk -- a clone is a walk
    //         position that has not been opened, so it must start COPEN-clear
    //         and let its own dev->open set it. Inheriting it made a COPEN-gated
    //         close with a GLOBAL side effect fire on the wrong handle: an
    //         O_PATH re-open of the console-drain fd (SYS_OPEN(fd, ".", O_PATH))
    //         clone-walks the drain Spoor, and pre-fix the clone carried COPEN +
    //         qid CONSDRAIN, so closing that navigation handle ran devdev_close's
    //         cons_drain_close() and DISARMED the live drain under the renderer
    //         (a re-open then reset reader_busy for a fresh epoch -> the
    //         single-waiter drain Rendez could take two sleepers, an extinction).
    //         The sweep (2026-09-16) found devdev's drain the ONLY COPEN-gated
    //         close whose effect is global rather than keyed on this Spoor's
    //         identity/aux; stripping COPEN here is the root fix and no consumer
    //         relies on a clone reading COPEN (the sole reader, dev9p's dir-fid
    //         donate gate, WANTS COPEN==0 on a never-opened walk clone).
    //   - offset: 0 by default; cloning a positioned Spoor and the
    //     caller wanting the cursor preserved sets it explicitly. We
    //     copy here to match Plan 9 cclone behavior; tests verify.
    //   - aux: shallow-copied. Devs whose aux owns refcounted state
    //     MUST take their own ref in dev->walk before populating the
    //     new Spoor's aux; spoor_clone does not interpret aux.
    //   - union_snap (UM): deliberately NOT inherited -- spoor_alloc_internal
    //     left it NULL. A clone is a walk position (an intermediate cross, a
    //     dirfd re-clone), never a union open; only the STALK_OPEN final cross
    //     attaches it. Inheriting it would double-free the opened members and
    //     misroute readdir of a plain child through the parent's union.
    nc->qid    = c->qid;
    nc->flag   = c->flag & ~(CWALKONLY | COPEN | CSLOWKNOWN | CSLOW | CITSELF);   // never inherit the per-final-handle markers (see above)
    nc->mode   = c->mode;
    nc->offset = c->offset;
    nc->aux    = c->aux;
    // devno is the per-instance device identity (Plan 9 Chan.dev). A walk /
    // clone of a Spoor stays within the SAME device instance (a dev9p walk
    // stays in the session; a cross-mount clone stays in the source tree), so
    // the clone inherits it. Together with dc + qid.path this is the mount-key.
    nc->devno  = c->devno;

    // #66: SHARE the parent's namespace-name Path (Plan 9 cclone -- O(1) incref,
    // copies no string; the hot walk path runs this on every hop, including the
    // ones that fail + unwind). A successful resolution step then REPLACES this
    // shared Path with an extended private one via spoor_path_extend; a mount
    // cross replaces it via spoor_path_transplant; a clone that is neither (the
    // "/" quarry, the clone_walk_zero cross source) inherits the parent's name.
    // path_ref is NULL-safe (a NULL parent Path == "unknown" stays unknown).
    nc->path = c->path;
    path_ref(nc->path);

    return nc;
}

struct Spoor *spoor_lend(struct Spoor *c) {
    struct Spoor *nc = spoor_clone(c);
    if (!nc) return NULL;
    nc->flag  |= spoor_flag_get(c) & CITSELF;      // it stands where c does
    nc->lender = c->lender ? c->lender : c;
    spoor_ref(nc->lender);
    return nc;
}

// spoor_next_devno -- mint a fresh per-instance device number (Plan 9 Chan.dev)
// for a Dev at its registration and for a multi-instance Dev's attach. Monotonic
// from 1; 0 is nobody's.
//
// UNIQUE AMONG LIVE INSTANCES, and three identity keys rest on that: the mount
// key (territory.c mhead_find), MNOEXEC coverage (mount_noexec_covers -- #217,
// a security decision) and the REVENANT Image cache (image.c key_match, where a
// collision would serve one instance's cached pages for another's file, an I-1
// alias). Every Env (env_alloc) and every dev9p / devsrv attach mints one, so an
// unprivileged fork loop drives the counter: at 32 bits it wrapped after 2^32
// mints and devno d aliased d + 2^32. At 64 bits it cannot wrap in a real boot
// (2^64 mints at one per nanosecond is ~584 years), so nothing checks for it.
//
// Never reused, deliberately: a freed-number allocator (Linux's anonymous dev_t)
// would be unsound here, because an Image cache entry outlives the Spoor it was
// keyed from, so a recycled number could match a dead instance's cached pages.
// A Proc cannot choose or influence its devno; the counter is kernel-internal.
u64 spoor_next_devno(void) {
    return __atomic_add_fetch(&g_spoor_devno_ctr, (u64)1, __ATOMIC_RELAXED);
}

#ifdef KERNEL_TESTS
void spoor_devno_advance_for_test(u64 v) {
    u64 cur = __atomic_load_n(&g_spoor_devno_ctr, __ATOMIC_RELAXED);
    while (cur < v &&
           !__atomic_compare_exchange_n(&g_spoor_devno_ctr, &cur, v, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}
#endif

int spoor_clunk_rc(struct Spoor *c) {
    if (!c) return 0;
    if (c->magic != SPOOR_MAGIC)
        extinction("spoor_clunk of corrupted Spoor (use-after-free?)");

    // Plan 9 cclose semantics: drop a ref; the Dev's close hook runs
    // ONLY on the last drop (ref hits 0). This is what ARCH §9.6.6's
    // "Caller can close the attach_9p fd after mount — the mount
    // table holds the ref" lifecycle requires: extra refs (dup'd
    // handles, mount-table entries) keep the underlying Dev state
    // alive even after some holders clunk. P5-mount-syscall exposed
    // that the prior "run dev->close on every clunk" design tore
    // down Dev state too eagerly — closing one of two handle holders
    // freed the pipe endpoint while the other holder still observed
    // an alive Spoor with a dangling aux. Now: dev->close is invoked
    // strictly when the last holder relinquishes.
    //
    // Dev close hooks need NOT be idempotent under this contract;
    // they may assume one-shot semantics + that no other clunk will
    // call them again on the same Spoor.
    //
    // R15 F233 close: atomic decrement under ACQ_REL ordering. The
    // PRE value determines whether this CPU owns the last-drop close;
    // exactly one CPU sees pre == 1 even under concurrent spoor_clunk
    // from two CPUs. The dev->close runs AFTER the decrement (so
    // post == 0); the storage is still valid (no spoor_free_internal
    // yet), the hook can safely inspect c->aux, c->dev, c->qid.
    int pre = t_atomic_fetch_sub_acqrel_int(&c->ref, 1);
    if (pre <= 0)
        extinction("spoor_clunk of zero-ref Spoor");
    return pre == 1 ? spoor_last_ref_gone(c, /*close=*/true) : 0;
}

void spoor_clunk(struct Spoor *c) {
    (void)spoor_clunk_rc(c);
}

void spoor_fd_ref(struct Spoor *c) {
    if (c->magic != SPOOR_MAGIC) extinction("spoor_fd_ref of corrupted Spoor");
    if (c->lender) extinction("spoor_fd_ref: a descriptor for a lent Spoor");
    (void)t_atomic_fetch_add_acqrel_int(&c->fd_refs, 1);
}

bool spoor_fd_drop(struct Spoor *c) {
    if (c->magic != SPOOR_MAGIC) extinction("spoor_fd_drop of corrupted Spoor");
    int pre = t_atomic_fetch_sub_acqrel_int(&c->fd_refs, 1);
    if (pre <= 0) extinction("spoor_fd_drop: no descriptor names this Spoor");
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return pre == 1;
}

bool spoor_fd_open(const struct Spoor *c) {
    return __atomic_load_n(&c->fd_refs, __ATOMIC_SEQ_CST) > 0;
}

#ifdef KERNEL_TESTS
u64 spoor_total_allocated(void) { return g_spoor_allocated; }
u64 spoor_total_freed(void)     { return g_spoor_freed; }
#endif // KERNEL_TESTS

// =============================================================================
// Namespace name retention (#66 -- the Plan 9 Chan.path; I-33).
// =============================================================================

void spoor_path_extend(struct Spoor *c, const char *name, u64 namelen) {
    if (!c) return;
    // `c->path` is the parent's Path (shared via spoor_clone). "." -- a no-op
    // step (same place + name): keep it. Nothing to do.
    if (namelen == 1 && name && name[0] == '.') return;

    // ".." pops; any other component appends. path_addelem reads c->path (the
    // shared parent Path) as the base and allocates a FRESH owned Path (ref ==
    // 1) -- it NEVER mutates the shared Path (immutable-string property), so
    // reading c->path then replacing it below is safe. NULL on OOM / overflow /
    // unknown-parent -> the name becomes "unknown" and the walk still succeeds.
    struct Path *np = path_addelem(c->path, name, namelen);

    // Replace c's currently-shared Path with the new one. The drop releases the
    // ref spoor_clone took on the parent's Path; the parent keeps its own.
    struct Path *old = c->path;
    c->path = np;
    path_unref(old);
}

void spoor_path_transplant(struct Spoor *dst, struct Spoor *src) {
    if (!dst) return;
    struct Path *np = src ? src->path : NULL;
    path_ref(np);                 // NULL-safe; take dst's own hold on src's Path
    struct Path *old = dst->path;
    dst->path = np;
    path_unref(old);              // drop the Path the clone-walk shared from the source
}

// =============================================================================
// Walkqid allocation (P4-C).
// =============================================================================
//
// kmalloc-backed; the Walkqid is per-call temporary that the walk caller
// owns until done. walkqid_alloc(0) returns a Walkqid with a 1-slot
// tail to avoid zero-sized-allocation edge cases (the caller decides
// nqid; an unused slot is fine).
#ifdef KERNEL_TESTS
int g_walkqid_fail_in;
int g_walkqid_fail_more;

// The one that fail_in counts down to, and as many behind it as fail_more says.
static bool walkqid_refused(void) {
    if (g_walkqid_fail_in == 0 || --g_walkqid_fail_in != 0) return false;
    if (g_walkqid_fail_more > 0) { g_walkqid_fail_more--; g_walkqid_fail_in = 1; }
    return true;
}
#endif
struct Walkqid *walkqid_alloc(int max_qids) {
    if (max_qids < 0) return NULL;
    int slots = max_qids > 0 ? max_qids : 1;
    size_t bytes = sizeof(struct Walkqid) + (size_t)slots * sizeof(struct Qid);
    struct Walkqid *w = NULL;
#ifdef KERNEL_TESTS
    if (!walkqid_refused())
#endif
    w = kmalloc(bytes, KP_ZERO);
    // Said here for every Dev: a walk's NULL without a reason is "no such name",
    // and a caller may then make what is there already.
    if (!w) { dev_walk_failed(-T_E_NOMEM); return NULL; }
    w->spoor = NULL;
    w->nqid  = 0;
    return w;
}

void walkqid_free(struct Walkqid *w) {
    if (!w) return;
    kfree(w);
}

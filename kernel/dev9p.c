// dev9p — Dev vtable proxying to a kernel 9P client (P5-attach-dev).
//
// Per `kernel/include/thylacine/dev9p.h` + ARCHITECTURE.md §9.6. Each
// dev9p-backed Spoor carries a (`p9_client *`, `fid`) pair in its aux;
// Dev vtable ops route through the high-level p9_client API.

#include <thylacine/9p_attach.h>
#include <thylacine/9p_client.h>
#include <thylacine/9p_spoor_transport.h>
#include <thylacine/9p_wire.h>
#include <thylacine/burrow.h>  // G-2: burrow_unmap for the weave clunk-unmap
#include <thylacine/dev.h>
#include <thylacine/dev9p.h>
#include <thylacine/cons.h>
#include <thylacine/notes.h>   // thread_death_reaches: may the clunk wait
#include <thylacine/poll.h>    // poll_readable: a terminal's read waits here
#include <thylacine/proc.h>    // G-2: the mapping Proc's as->lock + pid
#include <thylacine/rendez.h>
#include <thylacine/sched.h>   // sleep, tsleep -- the ager, and the waits for a flush
#include <thylacine/thread.h>  // G-2: current_thread for the clunk-unmap pid match
#include <thylacine/page.h>
#include <thylacine/path.h>
#include <thylacine/pts.h>     // pts_reader_of
#include <thylacine/spoor.h>
#include <thylacine/extinction.h>
#include <thylacine/image.h>   // image_cache_reclaim_dev: the reclaim's images
#include <thylacine/syscall.h>
#include <thylacine/visibility.h>
#include <thylacine/weft.h>
#include <thylacine/types.h>

#include "../arch/arm64/timer.h"     // timer_now_ns -- the age of a held run
#include "../mm/slub.h"

_Static_assert(DEV9P_PRIV_MAGIC == 0x44395050u, "dev9p priv magic drift");

// The Dev table closes the file; the constructor and dev9p_init name it first.
VISIBLE_IF_KERNEL_TESTS struct Dev dev9p;

// Clunk a fid nobody uses any more (docs/FID-LIFECYCLE-DESIGN.md section 9).
// The Tclunk goes out without waiting for its Rclunk. One the caller cannot
// send on a live session -- the caller is dying, or may not wait for a tag or for
// room -- comes back -P9_E_AGAIN with the fid still bound, and goes to
// the closer through the session's owner. A fid still held by a live session
// after that is a leak, reported; on a dead session it died with the session,
// and a fid that was never bound (a failed walk's) had nothing to leak. A walk
// that waits for that Tclunk is told that none is coming.
// A thread no kill can pull out of a wait -- a kernel thread, an exit close --
// never waits for the server here: where the clunk would wait for a tag or
// for room in the request ring, the fid goes to the closer (ARCH 8.8.1.1).
static void dev9p_clunk_settle(struct p9_client *cl, struct p9_attached *owner,
                               u32 fid, int rc) {
    if (rc == 0) return;
    if (rc == -P9_E_AGAIN && owner && p9_attached_defer_clunk(owner, fid) == 0)
        return;
    p9_client_fid_unqueue(cl, fid);
    if (p9_client_fid_held(cl, fid)) p9_clunk_refused(fid, rc);
}

static void dev9p_clunk_fid(struct p9_client *cl, struct p9_attached *owner,
                            u32 fid) {
    int rc = thread_death_reaches(current_thread())
                 ? p9_client_clunk_async(cl, fid)
                 : p9_client_clunk_nowait(cl, fid);
    dev9p_clunk_settle(cl, owner, fid, rc);
}

// A closing Spoor's clunk (Dev.close, at its last hold): it can fall on any thread, so it never
// waits, even where a kill could end the wait.
static void dev9p_close_clunk(struct p9_client *cl, struct p9_attached *owner,
                              u32 fid) {
    dev9p_clunk_settle(cl, owner, fid, p9_client_clunk_nowait(cl, fid));
}

// An op the server refuses for want of room, sent while a close handed to a
// closer before it was not yet sent: that close may give the room back, and the
// server orders only what it has been sent. So the op waits for it and goes out
// once more (docs/FID-LIFECYCLE-DESIGN.md section 9, vote 214).
struct room_try {
    struct p9_attached *owner;
    u64                 owed;    // the newest close the op is behind; 0: none
};

// Before the op is sent.
static struct room_try room_try_begin(const struct dev9p_priv *p) {
    return (struct room_try){ .owner = p->attached_owner,
                              .owed  = p9_attached_closes_owed(p->attached_owner) };
}

// The op answered *rc: whether to send it once more, after the wait. A wait that
// a death or a caught note ended puts that in *rc: the op applied nothing. One
// that gave up leaves the server's ENOSPC.
static bool room_try_again(struct room_try *t, int *rc) {
    if (*rc != -T_E_NOSPC || t->owed == 0) return false;
    int wr = p9_attached_closes_wait(t->owner, t->owed);
    t->owed = 0;
    if (wr != 0) *rc = wr;
    return wr == 0;
}

// =============================================================================
// Internal: priv allocation + lookup.
// =============================================================================

// F2: priv_alloc takes an `attached_owner` so the new priv contributes
// one p9_attached_ref. Pre-fix the walked dev9p_priv had no link to the
// attached, so the root's close could destroy the attached while walked
// privs were still alive — R15 F236 UAF. The bump-on-alloc / drop-on-close
// discipline is the F236 close.
//
// `attached_owner` may be NULL for the test-path (dev9p_attach_client called
// with an externally-owned p9_client and no p9_attached wrapper). In that
// case the priv carries no ref and dev9p_close skips the unref.
static struct dev9p_priv *priv_alloc(struct p9_client *client, u32 fid,
                                       bool fid_owned,
                                       struct p9_attached *attached_owner) {
    struct dev9p_priv *p = kmalloc(sizeof(*p), KP_ZERO);
    if (!p) return NULL;
    p->magic          = DEV9P_PRIV_MAGIC;
    p->client         = client;
    p->fid            = fid;
    p->fid_owned      = fid_owned;
    p->attached_owner = attached_owner;
    spin_lock_init(&p->wb_lock);   // KP_ZERO already unlocked it; explicit
    if (attached_owner) {
        p9_attached_ref(attached_owner);
    }
    return p;
}

// A priv never published: its session reference goes, then the priv.
static void priv_discard(struct dev9p_priv *p) {
    if (p->attached_owner) p9_attached_unref(p->attached_owner);
    p->magic = 0;
    kfree(p);
}

static struct dev9p_priv *priv_of(struct Spoor *c) {
    if (!c) return NULL;
    if (c->dc != DEV9P_DC) return NULL;
    struct dev9p_priv *p = (struct dev9p_priv *)c->aux;
    if (!p) return NULL;
    if (p->magic != DEV9P_PRIV_MAGIC) return NULL;
    return p;
}

// Exposed for kernel/dev9p_poll.c (the readiness bridge needs p->poll +
// p->client + p->fid). Same dc + magic gate as priv_of.
struct dev9p_priv *dev9p_priv_of(struct Spoor *c) {
    return priv_of(c);
}

bool dev9p_spoor_remote(struct Spoor *c) {
    struct dev9p_priv *p = priv_of(c);
    return p && p->client && p->client->remote;
}

// Vote 114: a session is versioned content once its server has proven it the
// way the Larder already requires (the L1e latch, set by an answered
// Twalkgetattr). Before that, and for every server that never answers one
// (netd, ptyfs, a Haul export), a mapping is private. So is one made through
// an open that can stage (vote M29): its read serves staged bytes the server
// may yet refuse. wb_eligible is fixed before the open is published.
static bool dev9p_content_versioned(struct Spoor *c) {
    struct dev9p_priv *p = priv_of(c);
    return p && p->client && !p->wb_eligible &&
           __atomic_load_n(&p->client->cacheable, __ATOMIC_RELAXED);
}

// Dev.stored: a plain file of a server that versions content (Stratum). One that streams
// (netd, ptyfs) may hold a read for as long as it likes.
static bool dev9p_stored(struct Spoor *c) {
    struct dev9p_priv *p = priv_of(c);
    return p && p->client && c->qid.type == 0 &&
           __atomic_load_n(&p->client->cacheable, __ATOMIC_RELAXED);
}

// Only the image cache holds the open now (ARCH 21.12 part 7), so every fid it
// holds is the kernel's: its own, those a lock or a Loom registration bound,
// and, once nothing else holds the run's base, the base's. Neither co_ fid can
// be bound after this: binding one takes a reference.
static void dev9p_handover(struct Spoor *c) {
    struct dev9p_priv *p = priv_of(c);
    if (!p || !p->client) return;
    // The holder registry waits for a holder whose last reference has gone, since
    // its close follows. A kept one's does not: content_versioned refuses it.
    if (p->wb_eligible) extinction("dev9p: the image cache keeps an open that can stage");
    if (p->fid_owned) (void)p9_client_fid_keep(p->client, p->fid);
    if (p->cached_open) {
        u32 rfid = __atomic_load_n(&p->co_rfid, __ATOMIC_ACQUIRE);
        u32 kfid = __atomic_load_n(&p->co_kfid, __ATOMIC_ACQUIRE);
        if (rfid != P9_NOFID) (void)p9_client_fid_keep(p->client, rfid);
        if (kfid != P9_NOFID) (void)p9_client_fid_keep(p->client, kfid);
        if (p->co_start) {
            p->co_start_kept = true;
            spoor_keep(p->co_start);
        }
    }
    // Last: this may close the session's other kept files, and take the cache's hold on
    // this one. The hold of the references is still the caller's, so c stays.
    p->unheld = true;
    p9_attached_unhold(p->attached_owner);
}

// Dev.unheld: nothing but the image cache holds c's session.
static bool dev9p_unheld(struct Spoor *c) {
    struct dev9p_priv *p = priv_of(c);
    return p && p9_attached_unheld(p->attached_owner);
}

void dev9p_stamp_origin(struct Spoor *root, const struct Spoor *transport) {
    struct dev9p_priv *p = priv_of(root);
    if (!p || !transport) return;
    // The root's priv is the one fid-bearing priv dev9p does not own (a cached-open
    // priv owns no fid either, and has none).
    if (p->fid_owned || p->cached_open || p->origin || p->origin_dc) return;
    if (transport->path && transport->path->len) {
        path_ref(transport->path);
        p->origin = transport->path;
    } else {
        p->origin_dc = (char)transport->dc;
    }
}

bool dev9p_spoor_origin(struct Spoor *c, const struct Path **name, char *dc) {
    struct dev9p_priv *p = priv_of(c);
    if (!p || (!p->origin && !p->origin_dc)) return false;
    if (name) *name = p->origin;
    if (dc)   *dc   = p->origin_dc;
    return true;
}

// #99: propagate the real create errno (see the header contract). The clamp to
// the [-4095, -2] passthrough range makes a hostile/garbage Rlerror ecode (I-14
// bounds them, but be defensive) fail safe to -1 rather than smuggle an
// out-of-range value into the syscall return.
s64 dev9p_create_errno(struct Spoor *c) {
    struct dev9p_priv *p = priv_of(c);
    if (!p) return -1;
    int e = p->create_errno;
    return (e <= -2 && e >= -4095) ? (s64)e : -1;
}

// M7: see the header contract. The dc test comes first so that a dev9p Spoor
// whose priv fails the magic check refuses rather than passing as "not 9P".
bool dev9p_create_admits(struct Spoor *c, u32 principal, caps_t caps) {
    if (!c) return false;
    if (c->dc != DEV9P_DC) return true;
    struct dev9p_priv *p = priv_of(c);
    if (!p || !p->client || principal == PRINCIPAL_INVALID) return false;
    u32 client_end = p->client->client_end, server_end = p->client->server_end;
    if (principal == client_end || principal == server_end) return true;
    // The two that perm_check lets past every mode. One system end is not
    // enough: login attaches a home as system, and the home's server would name
    // its user as the creator. Nor are two of a session that is a relay of
    // somebody else's server, which names whom it likes.
    return (caps & (CAP_HOSTOWNER | CAP_DAC_OVERRIDE)) &&
           client_end == PRINCIPAL_SYSTEM && server_end == PRINCIPAL_SYSTEM &&
           !p->client->cape && !p->client->remote;
}

// Like create, open is performed on a freshly walked, unpublished Spoor.
// Preserve resource refusals so callers can distinguish admission from I/O
// failure. Non-9P devices and invalid/unspecified wire errors keep EIO.
s64 dev9p_open_errno(struct Spoor *c) {
    struct dev9p_priv *p = priv_of(c);
    if (!p) return -1;
    int e = p->open_errno;
    return (e <= -2 && e >= -4095) ? (s64)e : -1;
}

// #80: bound a wire errno on its way to becoming a syscall return.
//
// Unlike the create path (#99), the mutation vtable slots ALREADY have an errno
// channel -- `Dev.rename` / `Dev.unlink` return `int`, and p9_client_renameat /
// _unlinkat return the server's `-errno`. The #99 `create_errno` side-channel
// exists only because `Dev.create` returns a Spoor* with no room for a cause;
// here the value merely has to stop being discarded. This helper is the one
// gate it passes on the way out.
//
// map_error() already collapses ecode 0 and anything past 4095 to -EIO, so `rc`
// arrives in [-4095,-1]. Exactly one value cannot cross the syscall boundary
// intact: -1 (the server said EPERM) collides with the flat generic-failure
// sentinel that the pouch boundary-line renders as EIO -- see the T_E_PERM
// warning in <thylacine/errno.h>. Fold it onto T_E_ACCES, the registry's
// sanctioned stand-in for the permission-denied class, so the caller at least
// learns the class instead of "something broke". Anything outside the window is
// a 9P-client-layer bug rather than a server verdict -> EIO.
//
// Note what does NOT need a registry entry: a server errno crosses BY VALUE,
// named or not (EMLINK 31 has no T_E_* name). pouch's __syscall_ret and
// libthyla-rs's Error::from_syscall_return both map numerically, so the
// motivating cases (unlink-a-directory, rmdir-a-non-empty-directory) reached
// userspace correctly with no ABI append at all. Only errnos the KERNEL
// originates need a name in the registry; a server's (EROFS, EFBIG) gets one
// only so userspace can say it in words.
static int dev9p_wire_errno(int rc) {
    if (rc == -T_E_PERM) return -T_E_ACCES;
    return (rc <= -2 && rc >= -4095) ? rc : -T_E_IO;
}

// -- G2: the dir-fid cache (docs/FID-LIFECYCLE-DESIGN.md section 4) ------------
//
// The table lives on p9_client (per-session, like the Larder;
// p9_client_dirfid_*); ALL policy is here. Parked entries hold walk-fresh
// (never-opened) DIRECTORY fids keyed by qid.path. Ownership is exclusive at
// every step: a take removes the entry (one Spoor per live fid -- I-11); a put
// parks a fid the closing priv OWNED and stops owning (the clunk is elided, not
// deferred). An entry is stamped with the Larder epoch read before its fid was
// found good: one from before a forget may name an object an op with no owner
// removed, so it is no answer and is clunked. A drop is the reuse-hazard defense
// (create at a possibly-reused ino, rmdir, a rename-replace victim): the fid
// references a dead inode, and a fresh walk re-resolving a REUSED qid.path would
// otherwise be served a fid for the WRONG object. Parked fids die with the
// session (no destroy-time wire teardown -- the session close unbinds every fid
// server-side).

// Reclaim (ARCH 21.12 part 7): the idle images first, since closing one may park
// the directory it was opened from; then every parked fid leaves the table. Each
// Tclunk goes out in the walk's class, a dying caller's to the closer.
int dev9p_reclaim(struct p9_client *cl, struct p9_attached *owner, bool exempt) {
    if (!cl) return 0;
    int closed = image_cache_reclaim_dev(dev9p.dc, cl->spoor_devno);
    u32 fids[P9_DIRFID_ENTRIES];
    u32 n = p9_client_dirfid_drain(cl, fids, exempt);
    for (u32 i = 0; i < n; i++)
        dev9p_clunk_settle(cl, owner, fids[i], p9_client_clunk_async_for(cl, fids[i], exempt));
    return (int)n + closed;
}

// =============================================================================
// FID-LIFECYCLE cached-open support (docs/FID-LIFECYCLE-DESIGN.md section 3.3).
// =============================================================================

// The global outstanding-snapshot-bytes budget (the CF-3 bounce-budget class:
// the snapshot is user-drivable kernel heap). GLOBAL, not per-Proc -- a
// cached-open fd crosses Proc boundaries (rfork inheritance, handle transfer),
// so a per-Proc charge would unbalance at close-by-inheritor. Charge at mint,
// uncharge at dev9p_close's cached_open arm; exhaustion degrades the fast path
// only (the caller falls back to the normal fid open).
static u64 g_co_budget_used;

static bool co_budget_charge(u64 n) {
    u64 cur = __atomic_load_n(&g_co_budget_used, __ATOMIC_RELAXED);
    for (;;) {
        if (cur + n > (u64)DEV9P_CO_BUDGET) return false;
        if (__atomic_compare_exchange_n(&g_co_budget_used, &cur, cur + n,
                                        false, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED))
            return true;
    }
}

static void co_budget_uncharge(u64 n) {
    __atomic_fetch_sub(&g_co_budget_used, n, __ATOMIC_RELAXED);
}

#ifdef KERNEL_TESTS
// Diagnostics accessor (tests + a future /ctl exposure): the bytes currently
// held by live cached-open snapshots.
u64 dev9p_co_budget_used(void) {
    return __atomic_load_n(&g_co_budget_used, __ATOMIC_RELAXED);
}
#endif // KERNEL_TESTS

// Word-wise copy for the snapshot serve (the larder_pagecopy shape; the kernel
// links no memcpy).
static void co_copy(u8 *dst, const u8 *src, u64 n) {
    if ((((u64)dst | (u64)src) & 7u) == 0) {
        u64 i = 0;
        for (; i + 8 <= n; i += 8) *(u64 *)(dst + i) = *(const u64 *)(src + i);
        for (; i < n; i++) dst[i] = src[i];
    } else {
        for (u64 i = 0; i < n; i++) dst[i] = src[i];
    }
}

// =============================================================================
// F1 write-behind (LARDER-DESIGN section 12): per-open-file append-run
// staging on a loose + cacheable client. The run state lives on dev9p_priv
// under wb_lock, a PURE LEAF -- only byte copies + state reads happen under
// it (wire I/O never; the only lock ever acquired below it is the buddy
// zone lock via kmalloc/kfree, the established Larder leaf->buddy order).
// =============================================================================

// The global outstanding-staged-bytes budget (the DEV9P_CO_BUDGET twin --
// GLOBAL, not per-Proc: the priv crosses Proc boundaries via handle_dup /
// rfork inheritance / the #926 close-at-exit, so a per-Proc charge has no
// sound uncharge site). Charged at buffer alloc/growth by the DELTA,
// uncharged in full at dev9p_close's buffer release. Denial degrades to
// write-through (the strict-mount behavior).
static u64 g_wb_budget_used;

static bool wb_budget_charge(u64 n) {
    u64 cur = __atomic_load_n(&g_wb_budget_used, __ATOMIC_RELAXED);
    for (;;) {
        if (cur + n > (u64)DEV9P_WB_BUDGET) return false;
        if (__atomic_compare_exchange_n(&g_wb_budget_used, &cur, cur + n,
                                        false, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED))
            return true;
    }
}

static void wb_budget_uncharge(u64 n) {
    __atomic_fetch_sub(&g_wb_budget_used, n, __ATOMIC_RELAXED);
}

#ifdef KERNEL_TESTS
u64 dev9p_wb_budget_used(void) {
    return __atomic_load_n(&g_wb_budget_used, __ATOMIC_RELAXED);
}

// The bias a test put on the budget, so the runner can take back what a failed
// test left (round 9 F4).
static s64 g_wb_test_budget_bias;

void dev9p_wb_budget_bias_for_test(s64 n) {
    __atomic_fetch_add(&g_wb_test_budget_bias, n, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_wb_budget_used, (u64)n, __ATOMIC_RELAXED);
}
#endif

// Write a run as msize-max Twrites. 0 or a negative errno.
static int wb_write_run(struct p9_client *cl, u32 fid, u64 off, u32 total,
                        const u8 *buf) {
    u32 done = 0;
    while (done < total) {
        u32 acc = 0;
        int rc = p9_client_write(cl, fid, off + (u64)done, total - done,
                                 buf + done, &acc);
        if (rc != 0)  return rc;           // already a -errno
        if (acc == 0) return -P9_E_IO;     // no progress: fail, don't spin
        done += acc;
    }
    return 0;
}

// Flush the visible run over the wire as msize-max Twrites. The caller HOLDS
// wb_lock; returns still holding it (the lock is dropped across the wire I/O
// -- blocking 9P never under a spinlock, #360). Returns 0 or a negative
// errno (also latched into wb_err).
//
// SINGLE-FLIGHT (the SA-F1 close, scripture @3c889c09): a second flush-
// needing party (fsync / non-append write / wstat on a dup-shared fd)
// waits here until the in-flight flush retires. A DUPLICATE flush
// would be unsound, not merely redundant: it completes while the FIRST
// flusher's remaining chunks are still in flight, an ordering-dependent
// through-write then lands, and the first flusher's stale residual chunks
// silently overwrite it. The flusher may be a peer on the same open, or a closer
// with the ager's job (12.7), which every open that is written to for longer than a
// second meets. Whoever ends a flight wakes all that wait (wb_unlock; a list, for
// there can be many). A kill and a caught note end the wait with the run kept, as
// they do inside the flush.
//
// Only its server can hold a flusher up. A stop waits for the flush (stop_held):
// parked with its Twrite in the air, the flusher would hold the file's writers and
// readers, and the session's closer with all it serves, for as long as its user
// likes. Linux's writeback is not stopped either: a SIGSTOP takes effect behind it.
//
// The flusher count freezes the run: while it is nonzero, stagers wait and
// growth reallocation is impossible, so the
// out-of-lock reads of the captured wb_buf cannot race a kfree/move.
// Retirement re-checks the run is still the captured one (belt; with
// single-flight no other retirer exists).
//
// On failure the run is DROPPED and the errno latched (the voted NFS-async
// posture: the bytes are lost, the latch reports it via every subsequent
// write/fsync and the last close -- retry-forever would wedge close). The
// buffer itself stays allocated until staging has stopped for good
// (wb_release_dead_locked, dev9p_close at the latest). A thread dying inside
// the flush is the exception: a death refuses its send or abandons its Twrite,
// which says nothing about the server, and write() already reported those
// bytes written. The run stays staged and nothing is latched, so the next
// flusher -- the last close or a closer at the latest -- sends it; a prefix
// that landed is rewritten with the same bytes at the same offsets.
// Was this flush's EINTR a caught note cancelling the Twrite? The call's mark says
// a wait unwound for one (thread_caught_note_unwinds), whichever way the note came:
// a thread-directed note unwinds with no claim. client_run takes the mark back when
// the op's own reply stood, so a server that answers Rlerror(EINTR) itself reaches
// here as the same value with no mark, note or none: that is the server failing the
// write, and it latches.
_Static_assert(P9_E_INTR == T_E_INTR,
               "a cancelled flush leaves dev9p as -T_E_INTR (Dev.lock, dev.h)");
static bool wb_note_cancelled(int err) {
    struct Thread *t = current_thread();
    return err == -P9_E_INTR && t && t->note_call_unwound;
}

static u64 g_wb_flush_sleeps;          // waits for another thread's flight

#ifdef KERNEL_TESTS
struct wb_window {
    void (*open)(void *);
    void  *arg;
};
static struct wb_window g_wb_windows[DEV9P_WINDOWS];

void dev9p_wb_test_window(enum dev9p_window w, void (*fn)(void *), void *arg) {
    g_wb_windows[w].arg = arg;
    __atomic_store_n(&g_wb_windows[w].open, fn, __ATOMIC_RELEASE);
}

// Taken by exchange, here or by the runner's release: exactly one of them.
static void wb_test_window(enum dev9p_window w) {
    void (*fn)(void *) = __atomic_exchange_n(&g_wb_windows[w].open, NULL, __ATOMIC_ACQ_REL);
    if (fn) fn(g_wb_windows[w].arg);
}

static u32 g_wb_fail_buffers;

u32 dev9p_wb_fail_buffers_for_test(u32 n) {
    return __atomic_exchange_n(&g_wb_fail_buffers, n, __ATOMIC_RELAXED);
}

u64 dev9p_wb_flush_sleeps(void) {
    return __atomic_load_n(&g_wb_flush_sleeps, __ATOMIC_RELAXED);
}
#else
#define wb_test_window(w) ((void)0)
#endif // KERNEL_TESTS

// A refused run is reported as EIO unless the server refused for space (vote
// M28, Linux's mapping_set_error): a server's EINTR or EAGAIN would tell the
// caller to try again, and the retry would find nothing held and return 0.
static int wb_refusal_errno(int err) {
    return (err == -T_E_NOSPC || err == -T_E_DQUOT) ? err : -T_E_IO;
}

// One file (vote M31): the same number, and the same generation where both names
// carry one.
static bool wb_same(struct dev9p_fkey k, u64 path, bool has_gen, u64 gen) {
    return k.path == path && (!k.has_gen || !has_gen || k.gen == gen);
}

// An open's name for its file: the one fixed where its fid was made.
static struct dev9p_fkey wb_key_of(const struct dev9p_priv *p, u64 path) {
    bool g = p->wb_name == DEV9P_WB_GEN;
    return (struct dev9p_fkey){ .path = path, .has_gen = g, .gen = g ? p->wb_gen : 0,
                                .unnamed = p->wb_name == DEV9P_WB_FAILED ||
                                           p->wb_name == DEV9P_WB_UNASKED };
}

// Whose serve a read, a fill or an fstat through a handle is (LARDER-DESIGN 13,
// votes M34 and M34a): its file's generation; by number on a server that reports
// none, and for a directory with no name; else a plain file with no name, which
// no own page or attribute answers.
static struct larder_who wb_who_of(const struct dev9p_priv *p, const struct Spoor *c) {
    if (p->wb_name == DEV9P_WB_GEN)
        return (struct larder_who){ .kind = LARDER_WHO_GEN, .gen = p->wb_gen };
    if (p->wb_name == DEV9P_WB_NONE || (c->qid.type & QTDIR))
        return (struct larder_who){ .kind = LARDER_WHO_NUMBER };
    return (struct larder_who){ .kind = LARDER_WHO_UNNAMED };
}

// A name a holder can register under: a generation, or a server that has none.
static bool wb_named(const struct dev9p_priv *p) {
    return p->wb_name == DEV9P_WB_GEN || p->wb_name == DEV9P_WB_NONE;
}

// A session that stages (loose and cacheable) names every plain file it opens
// (vote M33); a strict one keeps nothing to name against.
static bool wb_session_names(const struct p9_client *cl) {
    return cl->loose && __atomic_load_n(&cl->cacheable, __ATOMIC_RELAXED);
}

// What a Tgetattr asking GEN answered, for write-behind and the file locks alike.
// Before the priv is published.
static void wb_name_from_attr(struct dev9p_priv *p, const struct p9_attr *a) {
    if (a->valid & P9_GETATTR_GEN) {
        p->wb_gen  = a->gen;
        p->wb_name = DEV9P_WB_GEN;
        __atomic_store_n(&p->lock_gen, a->gen, __ATOMIC_RELAXED);
        __atomic_store_n(&p->lock_ident, (u8)DEV9P_IDENT_GEN, __ATOMIC_RELEASE);
    } else {
        p->wb_name = DEV9P_WB_NONE;
        __atomic_store_n(&p->lock_ident, (u8)DEV9P_IDENT_NONE, __ATOMIC_RELEASE);
    }
}

static void t_stat_from_p9_attr(struct t_stat *out, const struct p9_attr *attr,
                                const struct p9_client *client);

// Ask the generation of the file p's new fid names, once (votes M31, M33). A fid
// that cannot learn it has no name; the file locks may still ask later. With
// `fill` (a plain walk's, vote M36) the same request asks the basic attributes,
// and the reply fills the Larder under the guard the attribute-returning walk
// uses. The Tgetattr's answer goes back to the caller.
static int wb_name_learn(struct dev9p_priv *p, u64 path, bool fill) {
    struct larder *l = &p->client->larder;
    u64 seq0 = larder_gen_snapshot(l);
    struct p9_attr a;
    int rc = p9_client_getattr(p->client, p->fid,
                               fill ? (P9_GETATTR_BASIC | P9_GETATTR_GEN) : P9_GETATTR_GEN,
                               &a);
    if (rc != 0) {
        p->wb_name = DEV9P_WB_FAILED;
        return rc;
    }
    wb_name_from_attr(p, &a);
    if (fill && (a.valid & P9_GETATTR_BASIC) == P9_GETATTR_BASIC && a.qid.path == path &&
        __atomic_load_n(&p->client->cacheable, __ATOMIC_RELAXED)) {
        struct t_stat st;
        t_stat_from_p9_attr(&st, &a, p->client);
        larder_attr_install(l, seq0, path, a.qid.version, &st,
                            (a.valid & P9_GETATTR_GEN) ? &a.gen : NULL);
    }
    return 0;
}

// The name a holder registered under, fixed before its entry was linked.
static struct dev9p_fkey wb_holder_key(const struct dev9p_priv *p, u64 path) {
    return (struct dev9p_fkey){ .path = path, .gen = p->wb_reg.gen,
                                .has_gen = p->wb_reg.has_gen };
}

// A lost run (LARDER-DESIGN 12.6, votes M27, M30a) is recorded against the file
// on its client, as Linux's errseq records a writeback error against the inode:
// a refused run at its refusal, under the holder's wb_lock, and a closer's run
// where its job gives it up. An open samples the file's record at its open, and
// an fsync whose sample is behind the record reports it once. The table's lock
// is a leaf: nothing is taken under it.
static void wb_loss_record(struct p9_client *cl, struct dev9p_fkey k, int err) {
    struct p9_wb_losses *t = &cl->wb_loss;
    spin_lock(&t->lock);
    struct p9_wb_loss *r = NULL;
    for (u32 i = 0; i < P9_WB_LOSS_MAX && !r; i++) {
        const struct p9_wb_loss *q = &t->rec[i];
        if (q->seq && q->path == k.path && q->has_gen == k.has_gen &&
            (!k.has_gen || q->gen == k.gen))
            r = &t->rec[i];
    }
    // Else a free slot, else the oldest record, whose loss keeps only its
    // console line.
    for (u32 i = 0; i < P9_WB_LOSS_MAX && !r; i++)
        if (!t->rec[i].seq) r = &t->rec[i];
    if (!r) {
        r = &t->rec[0];
        for (u32 i = 1; i < P9_WB_LOSS_MAX; i++)
            if (t->rec[i].seq < r->seq) r = &t->rec[i];
    }
    r->path    = k.path;
    r->gen     = k.gen;
    r->has_gen = k.has_gen;
    r->err     = -wb_refusal_errno(err);
    r->seen = false;
    __atomic_store_n(&t->seq, t->seq + 1u, __ATOMIC_RELEASE);
    r->seq  = t->seq;
    spin_unlock(&t->lock);
}

// Let wb_lock go. If a flight ended in this hold, whoever waits for one is woken
// behind it: nothing bounds how many there are. A run lost in it past the open's last
// close is told on the console: no write, fsync or close of that open is left to tell it.
static void wb_unlock(struct dev9p_priv *p) {
    bool ended   = p->wb_ended;
    int  untold  = p->wb_untold;
    p->wb_ended  = false;
    p->wb_untold = 0;
    spin_unlock(&p->wb_lock);
    if (ended) poll_waiter_list_wake(&p->wb_waiters);
    if (untold != 0 && p9_client_fid_held(p->client, p->fid)) p9_close_job_lost(p->fid, untold);
}

static int wb_flight_ended(void *arg) {
    return ((const struct poll_waiter *)arg)->ready ? 1 : 0;
}

// Sleep until a flight ends. The caller holds wb_lock and saw one in the air; the
// lock is let go meanwhile, behind the hook, so no end is missed. What stands now is
// for the caller to look at. 0, or -T_E_IO for a death and -T_E_INTR for a caught
// note: the call applied nothing, and the run stays staged.
static int wb_flight_wait_locked(struct dev9p_priv *p) {
    struct Rendez      r;
    struct poll_waiter pw;
    rendez_init(&r);
    poll_waiter_init(&pw, &r);
    poll_waiter_list_register(&p->wb_waiters, &pw);
    wb_unlock(p);
    __atomic_fetch_add(&g_wb_flush_sleeps, 1u, __ATOMIC_RELAXED);
    int sr = sleep_noteintr(&r, wb_flight_ended, &pw);
    poll_waiter_list_unregister(&pw);
    spin_lock(&p->wb_lock);
    return sr == SLEEP_INTR ? -T_E_IO : sr == SLEEP_NOTEINTR ? -T_E_INTR : 0;
}

// The held run goes: the failure is latched on its open, and recorded for the file's other
// opens before the latch can be seen, for a leg reads it under this lock (vote M30a).
static void wb_run_lost_locked(struct dev9p_priv *p, u64 qid_path, int rep) {
    if (p->wb_err == 0) p->wb_err = -rep;   // positive errno
    wb_loss_record(p->client, wb_holder_key(p, qid_path), rep);
    if (p->wb_closed) p->wb_untold = rep;
    p->wb_len   = 0;
    p->wb_known = false;
}

// One try at the flush of run number `run`, or of whatever is held (WB_ANY_RUN).
// Another's flight is waited for; a run that is gone behind it is owed no more, and
// one begun since is nobody's debt. With `may_retry`, a run refused for want of room
// stays staged with nothing latched, and the answer is WB_FLUSH_AGAIN.
#define WB_FLUSH_AGAIN 1
#define WB_ANY_RUN     0ull
static int wb_flush_try_locked(struct dev9p_priv *p, u64 qid_path, u64 run, bool may_retry) {
    const bool any = run == WB_ANY_RUN;
    while (p->wb_flushers != 0 && (any || p->wb_run == run)) {
        int wr = wb_flight_wait_locked(p);
        if (wr != 0) return wr;
    }
    if (p->wb_len == 0 || !(any || p->wb_run == run)) return p->wb_err ? -(p->wb_err) : 0;
    u64 off   = p->wb_off;
    u32 total = p->wb_len;
    u8 *buf   = p->wb_buf;
    bool inside_open = p->wb_known;
    p->wb_flushers++;
    wb_unlock(p);
    // The own install's guard (LARDER-DESIGN 13): a change whose drop comes
    // before this snapshot reached the server before the run did.
    u64 seq0 = larder_gen_snapshot(&p->client->larder);

    struct Thread *t = current_thread();
    const bool held = t->stop_held;
    t->stop_held = true;
    int err = wb_write_run(p->client, p->fid, off, total, buf);
    t->stop_held = held;
    // Own-write invalidates move per-write -> per-FLUSH (fs_cache.tla
    // OwnWrite realized at the wire moment). The attr drops on BOTH arms
    // (size/mtime/cvers changed server-side even on a partial land). Pages:
    // a FAILED/partial flush drops the whole file fail-safe (the landed
    // range is unknown); a FULL land INSTALLS the run's pages as OWN instead
    // -- the G1 write-populate (fs_cache.tla FlushClose -> Refetch, the
    // EnableFlushPopulate arm; the buggy_populate_unflushed cfg pins this
    // err==0 coupling). An append run never overlaps previously-cached
    // content except the shared boundary page, which install_own extends
    // only when it is an OWN page ending exactly at our start; bytes outside
    // the run stay valid. Runs while wb_flushers > 0 (the frozen run pins
    // wb_buf AND excludes same-file stagers and this client's changes: a
    // changing leg waits it out, or pinned the file before this open became the
    // holder -- LARDER-DESIGN 12.6). The install's gen guard is the second layer:
    // an event naming the file since the snapshot skips it and drops the file's
    // pages (votes M24/M24a). The premise is the open's: a flush past the last
    // close (the anchor is gone) lands unordered with the file's later writers,
    // so it drops as a failure does. Outside wb_lock (the larder lock is its own
    // leaf; wb_lock never nests with it).
    if (err || !inside_open) {
        larder_attr_invalidate(&p->client->larder, qid_path);
        larder_page_invalidate(&p->client->larder, qid_path);
    } else {
        // The pages carry the name the holder registered under (vote M34).
        struct dev9p_fkey hk = wb_holder_key(p, qid_path);
        struct larder_who writer = { .kind = hk.has_gen ? LARDER_WHO_GEN : LARDER_WHO_NUMBER,
                                     .gen  = hk.gen };
        (void)larder_page_install_own_run(&p->client->larder, seq0, qid_path, off,
                                          total, buf, &writer);
    }

    spin_lock(&p->wb_lock);
    p->wb_flushers--;
    p->wb_ended = true;
    if (err) {
        // Neither a death nor a caught note is the server failing the write:
        // the one refused or abandoned the Twrite, the other had it cancelled
        // (flush(5): EINTR means never applied). The run stays staged for the
        // next flusher; resending a landed prefix rewrites the same bytes.
        if (wb_note_cancelled(err) || thread_die_pending(current_thread()))
            return err;
        if (may_retry && err == -T_E_NOSPC) return WB_FLUSH_AGAIN;
        int rep = wb_refusal_errno(err);
        wb_run_lost_locked(p, qid_path, rep);
        return rep;
    }
    u64 fend = off + (u64)total;
    if (p->wb_known && fend > p->wb_base) p->wb_base = fend;
    // Retire iff the run is still the captured one (a duplicate flusher may
    // have retired it first).
    if (p->wb_len == total && p->wb_off == off)
        p->wb_len = 0;
    return 0;
}

// Land run number `run`, or whatever is held. The wait for the closes a refused run is
// behind holds no flusher's place: one of them may be a job that flushes this same run,
// and it waits for that place. The run it leaves staged may be gone when the wait ends,
// landed or its refusal latched, or room may have come from elsewhere: so there is a try
// behind a wait that gave up too. Refused there, with `keep`, the run is held still and the
// answer is -T_E_NOSPC with nothing latched. An unlock, and a close that gives a lock up, do
// not keep it: they cannot be refused, and it would land behind the next owner's bytes.
static int wb_flush_run_locked(struct dev9p_priv *p, u64 qid_path, u64 run, bool keep) {
    struct room_try room = room_try_begin(p);
    int rc = wb_flush_try_locked(p, qid_path, run, room.owed != 0);
    if (rc != WB_FLUSH_AGAIN) return rc;
    rc = -T_E_NOSPC;
    wb_unlock(p);
    bool again = room_try_again(&room, &rc);
    spin_lock(&p->wb_lock);
    if (!again && rc != -T_E_NOSPC) return rc;
    rc = wb_flush_try_locked(p, qid_path, run, keep && !again);
    return rc == WB_FLUSH_AGAIN ? -T_E_NOSPC : rc;
}

// For a caller that owes what was written before it came: the run that stands now.
// It waits for no later one, however busy the file's writer is.
static int wb_flush_locked(struct dev9p_priv *p, u64 qid_path) {
    return wb_flush_run_locked(p, qid_path, p->wb_run, /*keep=*/true);
}

// For a caller that changes the file: on 0 nothing is held and nothing in the air, and
// neither can be before the caller lets the lock go.
static int wb_flush_all_locked(struct dev9p_priv *p, u64 qid_path) {
    return wb_flush_run_locked(p, qid_path, WB_ANY_RUN, /*keep=*/true);
}

// Staging has stopped for good (the anchor is gone, never set again) and no
// run is left, so the buffer can never be used again: give it and its budget
// share back now, not at the last close. Every reader of wb_buf is gated on
// wb_len > 0. Holds wb_lock (kfree under it: the Larder leaf -> buddy order).
static void wb_release_dead_locked(struct dev9p_priv *p) {
    if (p->wb_known || p->wb_len || p->wb_flushers || !p->wb_buf) return;
    kfree(p->wb_buf);
    wb_budget_uncharge((u64)p->wb_cap);
    p->wb_buf = NULL;
    p->wb_cap = 0;
}

// Under t's lock: the file's newest record, or NULL. Only a name with no
// generation can match two (vote M31).
static struct p9_wb_loss *wb_loss_find_locked(struct p9_wb_losses *t,
                                              struct dev9p_fkey k) {
    struct p9_wb_loss *best = NULL;
    for (u32 i = 0; i < P9_WB_LOSS_MAX; i++) {
        struct p9_wb_loss *r = &t->rec[i];
        if (r->seq && wb_same(k, r->path, r->has_gen, r->gen) &&
            (!best || r->seq > best->seq))
            best = r;
    }
    return best;
}

// An open's sample: the record's sequence once some open has been told of it,
// the one before while none has, so an open made after a loss nobody heard is
// told too; 0 for a file with no record. A loss racing the open may be told to
// it, as if the open came first.
static u64 wb_loss_sample(struct p9_client *cl, struct dev9p_fkey k) {
    struct p9_wb_losses *t = &cl->wb_loss;
    if (__atomic_load_n(&t->seq, __ATOMIC_ACQUIRE) == 0) return 0;
    u64 s = 0;
    spin_lock(&t->lock);
    const struct p9_wb_loss *r = wb_loss_find_locked(t, k);
    if (r) s = r->seen ? r->seq : r->seq - 1u;
    spin_unlock(&t->lock);
    return s;
}

// The sample an open takes where it is made: by its name, or, with none, the
// current sequence, so it is told only what is lost after it (vote M33).
static u64 wb_open_sample(struct dev9p_priv *p, u64 path) {
    if (p->wb_name == DEV9P_WB_FAILED)
        return __atomic_load_n(&p->client->wb_loss.seq, __ATOMIC_ACQUIRE);
    return wb_loss_sample(p->client, wb_key_of(p, path));
}

// fsync's report: the file's record, once, when this open's sample is behind it.
// An open with no name marks nothing told: it may be a deleted file's (vote M35),
// and the file's own later opens are told still (votes M27, M30a).
static int wb_loss_report(struct dev9p_priv *p, struct dev9p_fkey k) {
    struct p9_wb_losses *t = &p->client->wb_loss;
    if (__atomic_load_n(&t->seq, __ATOMIC_ACQUIRE) == 0) return 0;
    int rc = 0;
    spin_lock(&t->lock);
    struct p9_wb_loss *r = wb_loss_find_locked(t, k);
    if (r && r->seq > p->wb_errseq) {
        p->wb_errseq = r->seq;
        if (!k.unnamed) r->seen = true;
        rc           = -r->err;
    }
    spin_unlock(&t->lock);
    return rc;
}

#ifdef KERNEL_TESTS
void dev9p_wb_test_loss(struct p9_client *cl, u64 path, int err) {
    wb_loss_record(cl, (struct dev9p_fkey){ .path = path }, err);
}

void dev9p_wb_test_loss_gen(struct p9_client *cl, u64 path, u64 gen, int err) {
    wb_loss_record(cl, (struct dev9p_fkey){ .path = path, .gen = gen, .has_gen = true },
                   err);
}
#endif // KERNEL_TESTS

static void wb_ager_arm(void);
static void wb_holders_queue(struct dev9p_priv *self, u64 path);

// The write goes to the server itself. What is held goes FIRST, so the server has the
// older bytes before this op, whatever the two ranges are: an interior pwrite that
// overlaps the run must land after it, and an append that landed before it would leave
// zeros in its place. wb_flush_locked single-flights: a flush in the air is waited for,
// so no stale residual chunk can land after the write (the SA-F1 close). With nothing
// held it is the strict mount's plain write-through (a non-append, an oversize write, a
// priv with no anchor). Lets wb_lock go. 0, or a negative errno with nothing written.
static long wb_go_through_locked(struct dev9p_priv *p, struct Spoor *c) {
    int fe = p->wb_len ? wb_flush_all_locked(p, c->qid.path) : 0;
    wb_unlock(p);
    return (long)fe;
}

static u8 *wb_buffer(u32 cap) {
#ifdef KERNEL_TESTS
    u32 n = __atomic_load_n(&g_wb_fail_buffers, __ATOMIC_RELAXED);
    if (n != 0) {
        __atomic_store_n(&g_wb_fail_buffers, n - 1u, __ATOMIC_RELAXED);
        return NULL;
    }
#endif
    return kmalloc(cap, KP_NOWAIT);
}

// The dev9p_write staging decision. Returns:
//   > 0  -- staged (== count); no wire op, no invalidate (moved to flush)
//   == 0 -- not staged; any ordering-required flush already done; the caller
//           proceeds with the write-through
//   < 0  -- the latched flush errno (the NFS error model), or a flush
//           failure hit while preparing this write
static long wb_write_prepare(struct dev9p_priv *p, struct Spoor *c,
                             u32 count, u64 offset, const u8 *data) {
    spin_lock(&p->wb_lock);
    for (;;) {
        if (p->wb_err) {
            int e = p->wb_err;
            wb_unlock(p);
            return -(long)e;
        }
        // The append anchor for this write: the live run's end, else the
        // known base. No known anchor -> never stages (an opened-existing
        // file; a post-truncate priv). A run can outlive the anchor (a death
        // kept it through a wstat): its end anchors while it lives.
        bool anchored  = p->wb_len ? true : p->wb_known;
        u64 append_at  = p->wb_len ? (p->wb_off + (u64)p->wb_len) : p->wb_base;
        bool stageable = anchored && offset == append_at &&
                         count <= DEV9P_WB_STAGE_MAX;
        // Behind a flush in the air an append waits, and is held. Sent beside the run
        // it could reach the server first, and a commit between the two would keep
        // zeros where the run belongs.
        if (stageable && p->wb_flushers != 0) {
            int we = wb_flight_wait_locked(p);   // then all is looked at anew
            if (we != 0) {
                wb_unlock(p);
                return (long)we;
            }
            continue;
        }
        if (!stageable) return wb_go_through_locked(p, c);
        // Cap: a full run flushes inline, then the loop retries the stage
        // into the emptied run (wb_base advanced to exactly this write's
        // offset by the flush; with the anchor gone the retry writes
        // through).
        if ((u64)p->wb_len + (u64)count > (u64)DEV9P_WB_CAP) {
            int fe = wb_flush_locked(p, c->qid.path);
            if (fe != 0) {
                wb_unlock(p);
                return (long)fe;
            }
            continue;
        }
        // Capacity: grow by doubling; budget-charge the delta. Denial (or
        // alloc failure) -> write-through fallback, graceful -- the budget
        // is a DoS floor, not a correctness surface -- and the write goes through behind
        // what is held, as every write that is not held does. kmalloc/kfree under
        // wb_lock follow the Larder leaf -> buddy order (non-blocking).
        u32 need = p->wb_len + count;
        if (need > p->wb_cap) {
            u32 ncap = p->wb_cap ? p->wb_cap : 4096u;
            while (ncap < need) ncap <<= 1;
            if (ncap > (u32)DEV9P_WB_CAP) ncap = DEV9P_WB_CAP;
            if (!wb_budget_charge((u64)(ncap - p->wb_cap)))
                return wb_go_through_locked(p, c);
            u8 *nb = wb_buffer(ncap);
            if (!nb) {
                wb_budget_uncharge((u64)(ncap - p->wb_cap));
                return wb_go_through_locked(p, c);
            }
            if (p->wb_len) co_copy(nb, p->wb_buf, p->wb_len);
            if (p->wb_buf) kfree(p->wb_buf);
            p->wb_buf = nb;
            p->wb_cap = ncap;
        }
        bool begins = p->wb_len == 0;
        if (begins) {
            p->wb_off   = offset;
            p->wb_since = timer_now_ns();
            p->wb_run++;
        }
        co_copy(p->wb_buf + p->wb_len, data, count);
        p->wb_len += count;
        wb_unlock(p);
        if (begins) wb_ager_arm();
        return (long)count;
    }
}

// A COMPLETED write-through advances the append anchor: the file provably
// extends at least to offset+accepted, and every byte below came through
// this priv (create/OTRUNC-born) or an earlier completed op -- so max() keeps
// wb_base == the known end and a subsequent cursor write can stage again.
static void wb_note_through(struct dev9p_priv *p, u64 offset, u32 accepted) {
    spin_lock(&p->wb_lock);
    if (p->wb_known && offset + (u64)accepted > p->wb_base)
        p->wb_base = offset + (u64)accepted;
    wb_unlock(p);
}

// Asked for the size alone, the open that holds a run answers max(server view, the run's
// end) and keeps it held: a program that seeks to the end before each write would lose
// the write-behind otherwise. The times are the server's from before the run. fstat
// through this open, and any stat through another, lands the run first (LARDER-DESIGN 12.6).
//
// The end is taken BEFORE the size is asked for, by the server or the Larder. The ager
// can land the run at any moment (12.7): looked at behind the answer it may be gone,
// with the answer from before it landed, and a program that seeks to such an end
// writes over its own last bytes. Of what was written before the look, either the run
// is seen here, or it has landed and dropped the attr first, so the answer has it.
static u64 wb_held_end(struct dev9p_priv *p) {
    if (!p->wb_eligible) return 0;
    spin_lock(&p->wb_lock);
    u64 end = p->wb_len ? p->wb_off + (u64)p->wb_len : 0;
    wb_unlock(p);
    return end;
}

// =============================================================================
// The file's holder (LARDER-DESIGN 12.6, vote M23): on one client a file's held
// bytes are the client's, so another open's operation on the file lands them
// first. One entry per client and file: the holder's, or past its last
// reference the closer job carrying its run.
// =============================================================================

// A bucket lock guards its two chains, entries and pins, and the linked flag of
// every entry and pin in them. It is taken before a holder's wb_lock and never
// under one. The array starts zeroed, and a zeroed lock is unlocked
// (SPIN_LOCK_INIT).
#define WB_REG_BUCKETS 64u
// A changing operation's pin (votes M24, M24a): from its leg until its wire
// operation has answered and its drops are done, no open becomes the file's
// holder. It lives on the operation's stack, and only its owner links or unlinks
// it, so the owner reads `linked` without the lock.
struct wb_pin {
    struct wb_pin           *next;
    const struct p9_client  *cl;
    u64                      path;
    u64                      gen;      // the file's name (vote M31)
    bool                     has_gen;
    bool                     linked;
};
struct wb_reg_bucket {
    spin_lock_t          lock;
    struct dev9p_wb_reg *head;
    struct wb_pin       *pins;
    u64                  seq;     // the last registration's order
};
static struct wb_reg_bucket g_wb_reg[WB_REG_BUCKETS];
static u32 g_wb_reg_count;          // linked entries: the legs' fast path
static u64 g_wb_holder_flushes;
static u64 g_wb_leg_waits;

#ifdef KERNEL_TESTS
u64 dev9p_wb_holder_flushes(void) {
    return __atomic_load_n(&g_wb_holder_flushes, __ATOMIC_RELAXED);
}

u32 dev9p_wb_holders(void) {
    return __atomic_load_n(&g_wb_reg_count, __ATOMIC_RELAXED);
}

u64 dev9p_wb_leg_waits(void) {
    return __atomic_load_n(&g_wb_leg_waits, __ATOMIC_RELAXED);
}
#endif // KERNEL_TESTS

static struct wb_reg_bucket *wb_reg_bucket_of(const struct p9_client *cl, u64 path) {
    u64 h = ((u64)(uintptr_t)cl >> 6) ^ (path * 0x9E3779B97F4A7C15ull);
    h ^= h >> 32;
    return &g_wb_reg[h & (u64)(WB_REG_BUCKETS - 1u)];
}

static struct dev9p_wb_reg *wb_reg_find_locked(struct wb_reg_bucket *b,
                                               const struct p9_client *cl,
                                               struct dev9p_fkey k) {
    struct dev9p_wb_reg *e = b->head;
    while (e && !(e->cl == cl && wb_same(k, e->path, e->has_gen, e->gen))) e = e->next;
    return e;
}

// Under b's lock: the link that points at e.
static struct dev9p_wb_reg **wb_reg_link_locked(struct wb_reg_bucket *b,
                                                const struct dev9p_wb_reg *e) {
    struct dev9p_wb_reg **pp = &b->head;
    while (*pp && *pp != e) pp = &(*pp)->next;
    if (*pp != e) extinction("dev9p: a registered holder missing from its bucket");
    return pp;
}

static bool wb_pin_find_locked(struct wb_reg_bucket *b, const struct p9_client *cl,
                               struct dev9p_fkey k) {
    for (struct wb_pin *q = b->pins; q; q = q->next)
        if (q->cl == cl && wb_same(k, q->path, q->has_gen, q->gen)) return true;
    return false;
}

static void wb_pin_link_locked(struct wb_reg_bucket *b, struct wb_pin *pin,
                               const struct p9_client *cl, struct dev9p_fkey k) {
    pin->cl      = cl;
    pin->path    = k.path;
    pin->gen     = k.gen;
    pin->has_gen = k.has_gen;
    pin->next   = b->pins;
    b->pins     = pin;
    pin->linked = true;
}

static void wb_pin_unlink_locked(struct wb_reg_bucket *b, struct wb_pin *pin) {
    struct wb_pin **pp = &b->pins;
    while (*pp && *pp != pin) pp = &(*pp)->next;
    if (*pp != pin) extinction("dev9p: a pin missing from its bucket");
    *pp         = pin->next;
    pin->next   = NULL;
    pin->linked = false;
}

// The change has answered and dropped what it staled: an open may become the
// holder again. A no-op for a pin never linked or already released.
static void wb_unpin(struct wb_pin *pin) {
    if (!pin || !pin->linked) return;
    struct wb_reg_bucket *b = wb_reg_bucket_of(pin->cl, pin->path);
    spin_lock(&b->lock);
    wb_pin_unlink_locked(b, pin);
    spin_unlock(&b->lock);
}

// A create- or OTRUNC-born open becomes the file's holder, or stays ineligible
// and writes through when another open, or a closer job carrying a run, already
// holds the file, or a changing operation's pin stands on it (12.6). `pin` is the
// truncating open's own, released here either way, under the lock that decides.
// Before c is published, so p's own fields take plain stores, the anchor among
// them, before the entry is linked: a leg that finds the entry finds the anchor.
static bool wb_register(struct dev9p_priv *p, struct Spoor *c, struct wb_pin *pin) {
    u64 path = c->qid.path;
    struct dev9p_fkey k = wb_key_of(p, path);
    struct wb_reg_bucket *b = wb_reg_bucket_of(p->client, path);
    if (pin && pin->linked && wb_reg_bucket_of(pin->cl, pin->path) != b)
        wb_unpin(pin);
    spin_lock(&b->lock);
    if (pin && pin->linked) wb_pin_unlink_locked(b, pin);
    if (wb_reg_find_locked(b, p->client, k) ||
        wb_pin_find_locked(b, p->client, k)) {
        spin_unlock(&b->lock);
        return false;
    }
    p->wb_eligible   = true;
    p->wb_known      = true;
    p->wb_base       = 0;
    p->wb_reg.cl     = p->client;
    p->wb_reg.holder = p;
    p->wb_reg.path   = path;
    p->wb_reg.gen    = k.gen;
    p->wb_reg.has_gen = k.has_gen;
    p->wb_reg.seq    = ++b->seq;
    p->wb_spoor      = c;
    p->wb_reg.next   = b->head;
    b->head          = &p->wb_reg;
    __atomic_store_n(&p->wb_reg.linked, true, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_wb_reg_count, 1u, __ATOMIC_RELEASE);
    spin_unlock(&b->lock);
    return true;
}

// Leave the registry. Only e's owner calls it, and only once e can no longer
// be linked by anyone else, so the unlocked look at `linked` is its own store.
static void wb_reg_leave(struct dev9p_wb_reg *e) {
    if (!__atomic_load_n(&e->linked, __ATOMIC_ACQUIRE)) return;
    struct wb_reg_bucket *b = wb_reg_bucket_of(e->cl, e->path);
    spin_lock(&b->lock);
    if (e->linked) {
        struct dev9p_wb_reg **pp = wb_reg_link_locked(b, e);
        *pp     = e->next;
        e->next = NULL;
        __atomic_store_n(&e->linked, false, __ATOMIC_RELEASE);
        __atomic_fetch_sub(&g_wb_reg_count, 1u, __ATOMIC_RELEASE);
    }
    spin_unlock(&b->lock);
}

// The holder leaves: at its last close once its run is gone, or at its last
// reference when it holds none, before anything of the priv is torn down.
static void wb_unregister(struct dev9p_priv *p) {
    wb_reg_leave(&p->wb_reg);
}

#ifdef KERNEL_TESTS
u32 dev9p_wb_pins(struct p9_client *cl, u64 path) {
    struct wb_reg_bucket *b = wb_reg_bucket_of(cl, path);
    u32 n = 0;
    spin_lock(&b->lock);
    for (struct wb_pin *q = b->pins; q; q = q->next)
        if (q->cl == cl && q->path == path) n++;
    spin_unlock(&b->lock);
    return n;
}

static struct wb_pin       g_wb_test_pin;
static struct dev9p_wb_reg g_wb_test_job;

void dev9p_wb_test_pin(struct p9_client *cl, u64 path, bool on) {
    if (on == g_wb_test_pin.linked) return;
    struct wb_reg_bucket *b = on ? wb_reg_bucket_of(cl, path)
                                 : wb_reg_bucket_of(g_wb_test_pin.cl, g_wb_test_pin.path);
    spin_lock(&b->lock);
    if (on) wb_pin_link_locked(b, &g_wb_test_pin, cl, (struct dev9p_fkey){ .path = path });
    else    wb_pin_unlink_locked(b, &g_wb_test_pin);
    spin_unlock(&b->lock);
}

static void wb_test_job_set(struct p9_client *cl, u64 path, bool has_gen, u64 gen, bool on) {
    if (!on) {
        wb_reg_leave(&g_wb_test_job);
        return;
    }
    if (__atomic_load_n(&g_wb_test_job.linked, __ATOMIC_ACQUIRE)) return;
    struct wb_reg_bucket *b = wb_reg_bucket_of(cl, path);
    spin_lock(&b->lock);
    g_wb_test_job.cl     = cl;
    g_wb_test_job.holder = NULL;
    g_wb_test_job.path   = path;
    g_wb_test_job.gen    = gen;
    g_wb_test_job.has_gen = has_gen;
    g_wb_test_job.seq    = ++b->seq;
    g_wb_test_job.next   = b->head;
    b->head              = &g_wb_test_job;
    __atomic_store_n(&g_wb_test_job.linked, true, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_wb_reg_count, 1u, __ATOMIC_RELEASE);
    spin_unlock(&b->lock);
}

void dev9p_wb_test_job(struct p9_client *cl, u64 path, bool on) {
    wb_test_job_set(cl, path, false, 0, on);
}

void dev9p_wb_test_job_gen(struct p9_client *cl, u64 path, u64 gen, bool on) {
    wb_test_job_set(cl, path, true, gen, on);
}

// A test that fails with a holder registered leaks the open, and its entry
// outlives the client it names: a fixture reinitialised at the same address
// would find a holder. A pin is counted, and only the static test pin unlinked:
// any other belongs to an operation still running, whose wb_unpin would find it
// gone.
u32 dev9p_wb_test_purge(struct p9_client *cl) {
    u32 n = 0;
    for (u32 i = 0; i < WB_REG_BUCKETS; i++) {
        struct wb_reg_bucket *b = &g_wb_reg[i];
        spin_lock(&b->lock);
        struct dev9p_wb_reg **pp = &b->head;
        while (*pp) {
            struct dev9p_wb_reg *e = *pp;
            if (e->cl != cl) { pp = &e->next; continue; }
            *pp     = e->next;
            e->next = NULL;
            __atomic_store_n(&e->linked, false, __ATOMIC_RELEASE);
            __atomic_fetch_sub(&g_wb_reg_count, 1u, __ATOMIC_RELEASE);
            n++;
        }
        struct wb_pin **qq = &b->pins;
        while (*qq) {
            struct wb_pin *q = *qq;
            if (q->cl == cl) n++;
            if (q != &g_wb_test_pin || q->cl != cl) { qq = &q->next; continue; }
            *qq       = q->next;
            q->next   = NULL;
            q->linked = false;
        }
        spin_unlock(&b->lock);
    }
    return n;
}
#endif // KERNEL_TESTS

// Waiting out a run on its way to a closer (12.6), which no leg can flush: a
// closer job carries it, or a holder whose last reference has gone is handing
// it on. A closer retries a refused run for about a second and a hung server
// holds it for as long as it likes, so the wait sleeps, doubling to a bound, on
// every thread; a death or a caught note ends the sleep, and the operation does
// not happen.
static u64 g_wb_leg_sleeps;

#ifdef KERNEL_TESTS
u64 dev9p_wb_leg_sleeps(void) {
    return __atomic_load_n(&g_wb_leg_sleeps, __ATOMIC_RELAXED);
}
#endif // KERNEL_TESTS

#define WB_LEG_WAIT_NS_MIN 1000000ull
#define WB_LEG_WAIT_NS_MAX 64000000ull

static int wb_never_cond(void *arg) { (void)arg; return 0; }

static int wb_leg_wait(u64 *backoff) {
    __atomic_fetch_add(&g_wb_leg_waits, 1u, __ATOMIC_RELAXED);
    struct Rendez r;
    rendez_init(&r);
    p9_closers_look();
    int sr = tsleep_noteintr(&r, wb_never_cond, NULL, timer_now_ns() + *backoff);
    if (*backoff < WB_LEG_WAIT_NS_MAX) *backoff *= 2;
    if (sr == TSLEEP_INTR)     return -T_E_IO;
    if (sr == TSLEEP_NOTEINTR) return -T_E_INTR;
    __atomic_fetch_add(&g_wb_leg_sleeps, 1u, __ATOMIC_RELAXED);
    return 0;
}

// Before an open's operation on a plain file: land what the file's holder
// holds. `self` is the operating open (NULL for a stat by name); the holder's own
// operations land nothing here. A changing leg (a write, a truncating open, a
// wstat, a Loom registration) passes its `pin`: it pins the file from its first
// look until the caller's wb_unpin, after the change's wire operation and drops,
// so no open becomes the holder in between (votes M24, M24a), the holder's own
// change included (vote M26: its wire operation runs outside its wb_lock, and
// its entry can leave meanwhile); another open's change also drops the holder's
// anchor, so the holder's later writes go through. An observing leg passes NULL.
// A strict client runs no leg: it never stages, and `loose` is fixed at attach.
// 0: nothing was held. 1: a run was flushed -- landed, or dropped on a server
// failure, which latched on the holder for its next write, fsync or last close
// and is also put in *refused when the caller asks (vote M25), as is a refusal
// that retired between this leg's look and its flush -- or a run on its way to a
// closer was waited out. Negative: the operation must not go on, the pin is
// released, and a run this leg flushed stays held for the next flusher --
// -T_E_INTR when this thread's caught note cancelled the flush (flush(5): never
// applied) or ended a wait, -T_E_IO when a death reached this thread, -T_E_NOSPC
// when the server had no room and the wait for the closes that make some gave up
// (room_try_again): past bytes that are held still, an answer would be from before
// them, and a change would be undone by them later.
//
// A key with a generation matches one entry at most (wb_register refuses a
// second name the first could be). A key without one (an open with no name, a
// server that reports none, a stat by name the Larder cannot name) matches
// every holder at the number, any of which may hold its file's bytes, so the
// leg visits each in turn, newest first; a changing one stops each staging
// (vote M35a). An open with no name takes a refusal only from a holder with no
// generation either (vote M35): one named by a generation is a file it cannot
// know is its own. A wait, or a look that found more holders than it can carry,
// looks again from the first holder it has not passed (registration order), so
// the leg passes each holder once and ends.
//
// Who cannot be refused, an unlock and a close that gives a lock up, asks for the last
// try: a run the server has no room for is lost there, and never -T_E_NOSPC answered. And
// a close does not wait for a run that stands in the session's queue. That queue may be
// behind closers that nobody answers, and the exit it is part of holds the memory another
// closer would need. It answers -T_E_AGAIN with every other run landed, and the close
// queues its unlock behind that one.
enum wb_land { WB_LAND_KEEP, WB_LAND_LAST_TRY, WB_LAND_CLOSE };
#define WB_LEG_VISIT_MAX 8u

static bool wb_job_queued(const struct dev9p_wb_reg *e) {
    return e->job && __atomic_load_n(&e->job->queued, __ATOMIC_ACQUIRE);
}

static int wb_holders_land(struct p9_client *cl, struct dev9p_fkey k,
                           const struct dev9p_priv *self, struct wb_pin *pin,
                           int *refused, enum wb_land how) {
    if (!cl->loose) return 0;
    wb_test_window(DEV9P_WINDOW_LOOK);
    u64 path = k.path;
    bool changing = pin != NULL;
    if (!changing && __atomic_load_n(&g_wb_reg_count, __ATOMIC_ACQUIRE) == 0)
        return 0;
    struct wb_reg_bucket *b = wb_reg_bucket_of(cl, path);
    u64 backoff = WB_LEG_WAIT_NS_MIN;
    u64 lim     = ~0ull;    // the entries not yet passed registered before this
    int out     = 0;
    bool behind = false;    // a close passed a run that a closer has
    for (;;) {
        struct dev9p_priv *hs[WB_LEG_VISIT_MAX];
        struct Spoor      *ss[WB_LEG_VISIT_MAX];
        int                e0[WB_LEG_VISIT_MAX];
        bool               hg[WB_LEG_VISIT_MAX];
        u32  n    = 0;
        bool wait = false;
        bool more = false;
        spin_lock(&b->lock);
        if (pin && !pin->linked) wb_pin_link_locked(b, pin, cl, k);
        for (struct dev9p_wb_reg *e = b->head; e; e = e->next) {
            if (e->seq >= lim || e->cl != cl || !wb_same(k, e->path, e->has_gen, e->gen))
                continue;
            struct dev9p_priv *h = e->holder;
            if (h && h == self) continue;
            if (n == WB_LEG_VISIT_MAX) { more = true; lim = e->seq + 1u; break; }
            if (!h && how == WB_LAND_CLOSE && wb_job_queued(e)) { behind = true; continue; }
            if (!h) { wait = true; lim = e->seq + 1u; break; }  // a closer carries the run
            spin_lock(&h->wb_lock);
            bool held = h->wb_len || h->wb_flushers;
            int  err0 = h->wb_err;
            if (!held && changing && h->wb_known) {
                h->wb_known = false;
                wb_release_dead_locked(h);
            }
            wb_unlock(h);
            if (!held) continue;
            // A Spoor whose last reference has gone is closing (spoor_tryref
            // refuses it), and its dev9p_close hands the run to a job that
            // takes this entry, under this lock.
            if (!spoor_tryref(h->wb_spoor)) { wait = true; lim = e->seq + 1u; break; }
            hs[n] = h;
            ss[n] = h->wb_spoor;
            e0[n] = err0;
            hg[n] = e->has_gen;
            n++;
        }
        spin_unlock(&b->lock);

        if (n > 0) wb_test_window(DEV9P_WINDOW_LEG);
        int stop = 0;
        for (u32 i = 0; i < n; i++) {
            struct dev9p_priv *h = hs[i];
            if (stop == 0) {
                spin_lock(&h->wb_lock);
                int rc = 0;
                if (h->wb_len || h->wb_flushers)
                    rc = wb_flush_run_locked(h, path, changing ? WB_ANY_RUN : h->wb_run,
                                             /*keep=*/how == WB_LAND_KEEP);
                else if (h->wb_err && !e0[i])    rc = -(h->wb_err);   // refused since the look
                if (rc != 0 && wb_note_cancelled(rc))                  stop = -T_E_INTR;
                else if (rc != 0 && thread_die_pending(current_thread())) stop = -T_E_IO;
                else if (rc != 0 && h->wb_len)                         stop = rc;   // a latch holds no run
                if (changing && stop == 0) {
                    h->wb_known = false;
                    wb_release_dead_locked(h);
                }
                wb_unlock(h);
                __atomic_fetch_add(&g_wb_holder_flushes, 1u, __ATOMIC_RELAXED);
                if (stop == 0) {
                    out = 1;
                    // The server refused the run.
                    if (rc != 0 && refused && *refused == 0 && !(k.unnamed && hg[i]))
                        *refused = rc;
                }
            }
            spoor_clunk(ss[i]);  // may be the last reference: dev9p_close, which never waits
        }
        if (stop < 0) {
            wb_unpin(pin);
            return stop;
        }
        if (!wait && !more) return behind ? -T_E_AGAIN : out;
        if (wait) {
            int wr = wb_leg_wait(&backoff);
            if (wr < 0) {
                wb_unpin(pin);
                return wr;
            }
            out = 1;
        }
    }
}

// The leg of an operation that can be refused.
static int wb_holder_flush(struct p9_client *cl, struct dev9p_fkey k,
                           const struct dev9p_priv *self, struct wb_pin *pin,
                           int *refused) {
    return wb_holders_land(cl, k, self, pin, refused, WB_LAND_KEEP);
}

// Map a 9P qid type to a Plan 9 QT* bit. The wire constants
// (P9_QT*) and the in-kernel constants (QT*) happen to share the
// same numeric values for the bits we care about (DIR=0x80, FILE=0x00,
// SYMLINK=0x02, AUTH=0x08, TMP=0x04, APPEND=0x40). This is the 9P-spec
// mapping; pinned by test_dev9p_qid_type_from_wire. We copy explicitly
// rather than rely on the numeric coincidence.
VISIBLE_IF_KERNEL_TESTS u8 qid_type_p9_to_kernel(u8 p9) {
    // EXCL is not carried: nothing in the kernel reads it.
    u8 out = 0;
    if (p9 & P9_QTDIR)     out |= QTDIR;
    if (p9 & P9_QTAUTH)    out |= QTAUTH;
    if (p9 & P9_QTTMP)     out |= QTTMP;
    // A Plan 9 server marks a DMAPPEND file so (9P2000.L reserves the bit with
    // the same meaning). Both mapping cores refuse it, because a write lands at
    // the end whatever offset it names; uncarried, that refusal could not fire.
    if (p9 & P9_QTAPPEND)  out |= QTAPPEND;
    // DISTRO D-1: carry the symlink marker so the resolver can expand
    // (stalk.c; docs/DISTRO.md section 4). A server that never sets it ->
    // links are invisible, which is the pre-D-1 status quo (fail-safe).
    // P9_QTSYMLINK == QTSYMLINK == 0x02.
    if (p9 & P9_QTSYMLINK) out |= QTSYMLINK;
    // net-6b-2b: carry the readiness marker through so the readiness bridge's
    // QTPOLL gate (on the cached qid; dev9p_poll.c) sees it. A server that never
    // sets it -> the file is POSIX always-ready (fail-safe). P9_QTPOLL == QTPOLL
    // == 0x01.
    if (p9 & P9_QTPOLL)    out |= QTPOLL;
    return out;
}

// =============================================================================
// Public constructor.
// =============================================================================

struct Spoor *dev9p_attach_client(struct p9_client *client, u32 root_fid) {
    if (!client) return NULL;
    if (!p9_client_is_open(client)) return NULL;
    struct Spoor *c = spoor_alloc(&dev9p);
    if (!c) return NULL;
    // F2: test-path constructor — external p9_client lifecycle, no
    // p9_attached wrapper; attached_owner stays NULL. SYS_ATTACH_9P's
    // root Spoor goes through this constructor too, then gets its
    // attached_owner stamped in by sys_attach_9p_handler.
    struct dev9p_priv *p = priv_alloc(client, root_fid, /*fid_owned=*/false,
                                       /*attached_owner=*/NULL);
    if (!p) {
        // F238: uniform clunk-on-error (dev9p_close handles NULL c->aux
        // safely via priv_of's magic check). Pre-fix used spoor_unref;
        // both paths drop ref=1 → free in this case, but clunk is the
        // canonical Plan-9-shape teardown.
        spoor_clunk(c);
        return NULL;
    }
    p->at_root = true;
    c->aux = p;
    // Per-instance device number (Plan 9 Chan.dev). EVERY dev9p Spoor shares
    // dc='9' and every attach root has qid.path 0, so without a per-session
    // devno the mount table's (dc, qid.path) key cannot tell two concurrent
    // sessions apart (corvus + a per-user stratum-fs -- the A-5b case). One
    // fresh devno per attach session; walked + cloned descendants inherit it
    // via spoor_clone (the session is the instance). dev9p_attach_client is
    // called EXACTLY ONCE per session (SYS_ATTACH_9P / SYS_ATTACH_9P_SRV ->
    // p9_attached_root_spoor, both single-mint), so one devno == one session.
    c->devno = spoor_next_devno();
    client->spoor_devno = c->devno;
    // Root is always a directory; the qid path/vers come from the
    // server but at v1.0 we don't carry them at the Spoor layer (the
    // qid is meaningful per-walk via the Dev vtable). The cached qid
    // mostly matters when consumers stat the root; left as a placeholder.
    c->qid.type = QTDIR;
    c->qid.path = 0;
    c->qid.vers = 0;
    // #66: a 9P attach root is a filesystem root, named "/" (the namespace name
    // it carries when pivoted to OR before a cross overwrites it). Seeded HERE,
    // at birth, before the Spoor is published -> immutable thereafter (the I-33
    // set-before-publish discipline; no lock). This "/" is overwritten by a
    // transplant wherever the root is reached under another name: as a mount
    // SOURCE (stalk_cross_mounts stamps the mount-point name onto the crossed
    // clone) and as a devsrv open=connect endpoint (the stalk / walk_open
    // adoption arms stamp the opened path -- audit F2). So the raw "/" surfaces
    // where the root itself is named: as the namespace root (joey's pivot
    // target), and as a mount-table source, which /proc/<pid>/ns renders by
    // this name.
    // path_make_root NULL (OOM) -> "unknown", never fatal.
    c->path = path_make_root();
    return c;
}

int dev9p_client_fid(struct Spoor *c, struct p9_client **out_client, u32 *out_fid) {
    // Loom submit-time pin (I-30): resolve a registered dev9p Spoor to the
    // (client, fid) the engine dispatches an async op against. priv_of gates on
    // dc == DEV9P_DC + the priv magic, so a non-dev9p Spoor (devsrv conn,
    // devramfs, ...) is rejected, and Loom registers none (a lookup at submit is
    // its backstop). The returned client is valid only while the caller holds a ref on
    // `c`: a live dev9p Spoor implies a live client (dev9p's lifecycle invariant
    // -- the Spoor's own ops dereference the same pointer), and Loom holds an
    // independent spoor_ref pin across the op's lifetime.
    struct dev9p_priv *p = priv_of(c);
    if (!p) return -1;
    if (out_client) *out_client = p->client;
    // A cached open is registered only once its read fid is installed
    // (dev9p_loom_register); an unregistered one's ops are refused.
    if (out_fid)
        *out_fid = p->cached_open ? __atomic_load_n(&p->co_rfid, __ATOMIC_ACQUIRE)
                                  : p->fid;
    return 0;
}

static int co_read_live(struct dev9p_priv *p);
static int co_bind(struct dev9p_priv *p);

int dev9p_loom_register(struct Spoor *c) {
    // A Loom op drives the fid straight to the wire, past every write-behind
    // path, so a registered priv never stages: flush the run and drop the
    // append anchor, as a metadata write does (dev9p_wstat_native). A latched
    // flush error fails the registration: the ring's ops would never report
    // it.
    // wb_eligible stays set -- it gates the latch's report on write and fsync.
    struct dev9p_priv *p = priv_of(c);
    if (!p) return 0;
    bool plain = c->qid.type == 0;
    // A ring's ops pass no holder leg (LARDER-DESIGN 12.6), so registering an
    // open that is not the file's holder lands the holder's bytes and stops it
    // staging; every registration pins the file until its drops are done, the
    // holder's own included (vote M26).
    struct wb_pin pin = { .linked = false };
    if (plain) {
        int lr = wb_holder_flush(p->client, wb_key_of(p, c->qid.path), p, &pin, NULL);
        if (lr < 0) return lr;
    }
    int rc = 0;
    if (p->cached_open) {
        // A ring's ops go to the server: a cached open reads through a read fid
        // from now on.
        rc = co_read_live(p);
    } else if (p->wb_eligible) {
        spin_lock(&p->wb_lock);
        rc = p->wb_err ? -(p->wb_err) : 0;
        if (!rc && (p->wb_len || p->wb_flushers)) rc = wb_flush_all_locked(p, c->qid.path);
        if (!rc) {                   // a failure leaves the priv as it was
            p->wb_known = false;
            wb_release_dead_locked(p);
        }
        wb_unlock(p);
    }
    // A flush installed its run's pages as own pages -- this open's, or the
    // holder's through the leg above -- and the ring's WRITEs bypass the Larder,
    // which would leave them stale for every opener of the file (12.2).
    if (rc == 0 && plain) larder_page_invalidate(&p->client->larder, c->qid.path);
    wb_unpin(&pin);
    return rc;
}

// =============================================================================
// Dev vtable ops.
// =============================================================================

static void dev9p_reset(void)    { /* no-op */ }
static void dev9p_init_noop(void) { /* registration happens in dev9p_init */ }
static void dev9p_shutdown(void) { /* no-op */ }

static struct Spoor *dev9p_attach_spec(const char *spec) {
    (void)spec;
    // dev9p Spoors are constructed via dev9p_attach_client, not the
    // standard Dev attach() path — the attach takes (client, root_fid)
    // which can't be encoded in a spec string. Caller bug if reached.
    return NULL;
}

// A server's ENOSYS or EOPNOTSUPP to the base op says the server is broken, not that
// the kernel is missing a call: a Linux guest's T2 row reads ENOSYS as its own decline.
_Static_assert(P9_E_NFILE == T_E_NFILE,
               "a full fid table crosses dev9p's walk by value as ENFILE (ARCH 21.12)");
_Static_assert(P9_E_NOMEM == T_E_NOMEM,
               "a fid table that could not grow crosses dev9p's walk as ENOMEM (ARCH 21.12)");
_Static_assert(P9_E_MFILE == T_E_MFILE,
               "a walk past its Proc's fid share crosses dev9p's walk as EMFILE (ARCH 21.12)");
static int dev9p_walk_reason(int rc) {
    return (rc == -T_E_NOSYS || rc == -T_E_OPNOTSUPP) ? -T_E_IO : rc;
}

// A walk binds a fid, and only that, while its server is there. Of one that has gone it fails
// and says why, where the Larder would still answer; and that walk is what finds out, since a
// session latches its death only when it sends or reads.
static bool dev9p_lends(struct Spoor *c) {
    struct dev9p_priv *p = priv_of(c);
    return p && !p9_client_is_gone(p->client);
}

static struct Spoor *dev9p_again(struct Spoor *c, int *why) {
    struct dev9p_priv *p = priv_of(c);
    if (!p || !p->attached_owner) return NULL;
    return p9_attached_again(p->attached_owner, c, why);
}

static const void *dev9p_family(const struct Spoor *c) {
    const struct dev9p_priv *p = c ? (const struct dev9p_priv *)c->aux : NULL;
    return p && p->magic == DEV9P_PRIV_MAGIC && p->attached_owner ? p->attached_owner->again : NULL;
}

static u64 dev9p_newest(const struct Spoor *c) {
    const struct dev9p_priv *p = c ? (const struct dev9p_priv *)c->aux : NULL;
    return p && p->magic == DEV9P_PRIV_MAGIC && p->attached_owner
               ? p9_attached_newest(p->attached_owner, c) : 0;
}

static struct Walkqid *dev9p_walk(struct Spoor *c, struct Spoor *nc,
                                    const char **name, int nname) {
    struct dev9p_priv *src_priv = priv_of(c);
    if (!src_priv) { dev_walk_failed(-T_E_IO); return NULL; }
    if (src_priv->fid == P9_NOFID || src_priv->cached_open) {   // a cached open
        dev_walk_failed(-T_E_INVAL);
        return NULL;
    }
    if (nname < 0 || nname > (int)P9_MAX_WALK) { dev_walk_failed(-T_E_INVAL); return NULL; }

    // F3 close (P5-stratumd-stub-bringup audit): allocate the Walkqid
    // carrier FIRST, before the walk takes a fid slot: consume resources in
    // the order they can be released.
    int max_qids = (nname == 0) ? 1 : nname;
    struct Walkqid *w = walkqid_alloc(max_qids);
    if (!w) { dev_walk_failed(-T_E_NOMEM); return NULL; }

    // Issue the 9P walk. nname=0 → clone; nname>0 → walk path. The walk takes
    // the destination's number (ARCH 21.12 part 4).
    u32 new_fid = P9_NOFID;
    int rc;
    if (nname == 0) {
        // Clone: walk with empty name list.
        u16 nwqid = 0;
        struct p9_qid qids[P9_MAX_WALK];
        rc = p9_client_walk(src_priv->client, src_priv->fid, &new_fid,
                              0, NULL, NULL, &nwqid, qids);
        if (rc != 0) {
            dev_walk_failed(dev9p_walk_reason(rc));
            walkqid_free(w);
            return NULL;
        }
        // Clone returns 0 qids in 9P; we inherit src's cached qid for nc.
        w->nqid = 0;
    } else {
        // Path walk: pack names + lens.
        size_t lens[P9_MAX_WALK];
        for (int i = 0; i < nname; i++) {
            const char *s = name[i];
            size_t l = 0;
            while (s[l] != '\0') l++;
            lens[i] = l;
        }
        u16 nwqid = 0;
        struct p9_qid qids[P9_MAX_WALK];
        // Cast: const char ** → const u8 *const *. The codec
        // treats names as opaque bytes (it doesn't require NUL
        // termination — the explicit length arg defines extent).
        rc = p9_client_walk(src_priv->client, src_priv->fid, &new_fid,
                              (u16)nname, (const u8 *const *)name,
                              lens, &nwqid, qids);
        if (rc != 0) {
            dev_walk_failed(dev9p_walk_reason(rc));
            walkqid_free(w);
            return NULL;
        }
        // Caller asked for `nname` components; the server may have
        // walked fewer (partial walk). At v1.0 we treat that as a
        // failure — partial-walk handling is a Phase 5+ extension. A short
        // reply is how 9P says a later name is missing, so it stays a miss.
        if ((int)nwqid != nname) {
            walkqid_free(w);
            return NULL;
        }
        w->nqid = (int)nwqid;
        for (int i = 0; i < w->nqid; i++) {
            w->qid[i].path = qids[i].path;
            w->qid[i].vers = qids[i].version;
            w->qid[i].type = qid_type_p9_to_kernel(qids[i].type);
        }
    }

    // Install the new fid into nc (clone or walked target). nc was
    // pre-allocated by the caller (via spoor_clone-or-equivalent);
    // its aux is currently a shallow copy of src's aux (which we
    // must NOT free — src still uses it). Replace nc's aux with a
    // freshly allocated priv.
    // F2: walked priv inherits the source's attached_owner so the
    // walked Spoor's lifetime contributes a p9_attached_ref. dev9p_close
    // drops it; the last unref runs the attached's full teardown.
    // Pre-fix the walked priv had NO link to the attached → the root's
    // dev9p_close ran p9_attached_destroy immediately, leaving walked
    // privs dangling (R15 F236 UAF on subsequent walked Spoor close).
    struct dev9p_priv *new_priv = priv_alloc(src_priv->client, new_fid,
                                                /*fid_owned=*/true,
                                                src_priv->attached_owner);
    if (!new_priv) {
        // Clunk the fid the walk just bound; the walk fails either way.
        dev_walk_failed(-T_E_NOMEM);
        dev9p_clunk_fid(src_priv->client, src_priv->attached_owner, new_fid);
        walkqid_free(w);
        return NULL;
    }
    // A plain file the walk landed on, on a session that stages, is named before
    // it is published (votes M31, M33, M36). A caught note or a death during the
    // ask ends the walk, as every wait in a call does (ARCH 8.8.3); any other
    // failure leaves the open unnamed.
    if (nname > 0 && w->qid[w->nqid - 1].type == 0 &&
        wb_session_names(new_priv->client)) {
        int lr = wb_name_learn(new_priv, w->qid[w->nqid - 1].path, /*fill=*/true);
        bool cancelled = lr != 0 && wb_note_cancelled(lr);
        if (cancelled || (lr != 0 && thread_die_pending(current_thread()))) {
            dev_walk_failed(cancelled ? -T_E_INTR : dev9p_walk_reason(lr));
            dev9p_clunk_fid(src_priv->client, src_priv->attached_owner, new_fid);
            priv_discard(new_priv);
            walkqid_free(w);
            return NULL;
        }
    }
    nc->aux = new_priv;
    nc->qid.path = (w->nqid > 0) ? w->qid[w->nqid - 1].path : c->qid.path;
    nc->qid.vers = (w->nqid > 0) ? w->qid[w->nqid - 1].vers : c->qid.vers;
    nc->qid.type = (w->nqid > 0) ? w->qid[w->nqid - 1].type : c->qid.type;
    // A clone names its source's file, before it is published (votes M31, M33).
    if (nname == 0) {
        // The identity before its generation: the acquire orders the gen load after
        // it, so a GEN seen here carries the generation published with it.
        u8 ident = __atomic_load_n(&src_priv->lock_ident, __ATOMIC_ACQUIRE);
        __atomic_store_n(&new_priv->lock_gen,
                         __atomic_load_n(&src_priv->lock_gen, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
        __atomic_store_n(&new_priv->lock_ident, ident, __ATOMIC_RELEASE);
        new_priv->wb_gen  = src_priv->wb_gen;
        new_priv->wb_name = src_priv->wb_name;
        new_priv->at_root = src_priv->at_root;
    }
    // A navigation handle's sample (votes M22a, M27); an open takes its own.
    if (nc->qid.type == 0)
        new_priv->wb_errseq = wb_open_sample(new_priv, nc->qid.path);
    w->spoor = nc;
    return w;
}

static int dev9p_stat(struct Spoor *c, u8 *dp, int n) {
    // Stat surface is non-trivial — it composes Tgetattr + the Plan 9
    // stat wire format. Deferred to a follow-up chunk (the syscall +
    // mount integration chunks will exercise stat through the actual
    // syscall layer).
    (void)c; (void)dp; (void)n;
    return -1;
}

// p9_attr -> struct t_stat conversion, shared by dev9p_stat_native (Tgetattr)
// and dev9p_walk_attrs (the POUNCE Twalkgetattr per-component records — the
// two paths MUST report identical shapes for the same server attrs, or the
// pounce's X-search would diverge from the per-component loop's). It is also
// the ONE place the identity cape applies: the Larder caches the converted
// t_stat, and a cached-open's co_stat is a converted leaf, so every stat a
// caped session serves passes through here.
static void t_stat_from_p9_attr(struct t_stat *out, const struct p9_attr *attr,
                                const struct p9_client *client) {
    for (size_t i = 0; i < sizeof(*out); i++) ((u8 *)out)[i] = 0;
    out->size      = attr->size;
    out->qid_path  = attr->qid.path;
    out->atime_sec = attr->atime_sec;
    out->mtime_sec = attr->mtime_sec;
    out->ctime_sec = attr->ctime_sec;
    out->nlink     = (u32)attr->nlink;
    out->qid_vers  = attr->qid.version;
    out->qid_type  = qid_type_p9_to_kernel(attr->qid.type);
    out->blksize   = attr->blksize ? (u32)attr->blksize : 4096u;
    out->blocks    = attr->blocks;
    // A-2a F2 (closed in A-2d): respect the server's `valid` mask for the
    // security-critical trio. A server that did not fill mode/uid/gid must NOT
    // have us report stale wire bytes -- leaving the pre-zeroed field is
    // fail-closed (mode 0 = no rwx bits; uid 0 = PRINCIPAL_INVALID, gid 0 =
    // GID_INVALID -- a real principal matches none, so perm_check denies). v1.0
    // Stratum fills BASIC, so this is dormant for the reference server; it makes
    // the A-3 dev9p enforcement (which reads these) sound against any server.
    if (attr->valid & P9_GETATTR_MODE) out->mode = attr->mode;
    if (client->cape) {
        // IDENTITY-DESIGN 3.2: the server's ids are foreign here, so the owner
        // is the principal that attached and the group its primary group --
        // whatever the server said, or left out. The mode stays the server's,
        // under the same fail-closed rule as above.
        out->uid = client->cape_uid;
        out->gid = client->cape_gid;
    } else {
        if (attr->valid & P9_GETATTR_UID) out->uid = attr->uid;
        if (attr->valid & P9_GETATTR_GID) out->gid = attr->gid;
    }

    // D-1: the qid is the authority on symlink-ness -- it is what the RESOLVER
    // reads, so a server whose qid says QTSYMLINK gets its links expanded no
    // matter what its Tgetattr.mode says. Carry that same answer into the mode's
    // type field when the server left one out, so lstat cannot report a link as
    // a regular file whose size happens to be the target string's length. The
    // syscall.h registry claimed this derivation existed; it did not, and only a
    // server that sets the qid bit but omits S_IFLNK could tell -- which is the
    // I-14 case the claim was there to cover. Guarded on a ZERO type field: a
    // server that reported a real type keeps it (we do not overrule a server
    // that disagrees with itself -- that is its bug to surface, not ours to
    // paper over).
    if ((out->mode & T_S_IFMT) == 0 && (out->qid_type & QTSYMLINK))
        out->mode |= T_S_IFLNK;
}

// Native fstat surface (A-2a; IDENTITY-DESIGN.md §9.5) -> Stratum Tgetattr.
// Fills *out from the server's Rgetattr. uid/gid are the server-reported owner
// + group (the cape's on a caped session); for a per-user stratumd they are the
// connection's principal (A-3 completes per-user attribution). Unlike the .stat slot (the Plan 9 wire-stat,
// still deferred), this is the metadata source the kernel rwx layer (A-2d) and
// SYS_FSTAT consume. P9_GETATTR_BASIC covers mode/uid/gid/size/times/nlink.
// A cached open whose reads still serve its snapshot reports the snapshot's
// size and version, so a reader sized by fstat reads exactly what is there.
// The rest is the file's own, so a wstat through the open shows in it.
static void co_patch_stat(const struct dev9p_priv *p, struct t_stat *out) {
    if (!p->cached_open || __atomic_load_n(&p->co_rfid, __ATOMIC_ACQUIRE) != P9_NOFID)
        return;
    out->size     = p->co_size;
    out->qid_vers = p->co_stat.qid_vers;
}

// The fid a cached open's metadata and locks address: a strict open's kept fid,
// or the one a loose open bound on its first need (P9_NOFID until then). Any
// other open: its own.
static u32 lock_fid(const struct dev9p_priv *p) {
    if (p->fid != P9_NOFID || !p->cached_open) return p->fid;
    return __atomic_load_n(&p->co_kfid, __ATOMIC_ACQUIRE);
}

static const u64 *attr_gen_of(const struct p9_attr *a) {
    return (a->valid & P9_GETATTR_GEN) ? &a->gen : NULL;
}

// `lands`: c's own held bytes land first as well.
static int stat_of(struct Spoor *c, struct t_stat *out, bool lands) {
    struct dev9p_priv *p = priv_of(c);
    if (!p || !out) return -1;
    // FID-LIFECYCLE cached-open: a loose one that has bound no fid serves the
    // open-time stat (the attr cache's close-to-open discipline). One with a
    // fid asks as any open does, with its snapshot's size while reads serve
    // that (co_patch_stat).
    if (p->cached_open && lock_fid(p) == P9_NOFID) {
        *out = p->co_stat;
        return 0;
    }
    // LARDER-DESIGN 12.6: what the file's holder holds lands first. A run that is refused
    // and lost is told by the holder's next write, fsync or close, not here; past one that
    // is held still there is no answer.
    if (c->qid.type == 0) {
        int lr = wb_holder_flush(p->client, wb_key_of(p, c->qid.path), lands ? NULL : p, NULL, NULL);
        if (lr < 0) return lr;
    }
    struct larder *l = &p->client->larder;
    u64 key = c->qid.path;
    // L1e gate: the attr cache engages ONLY for a cacheable client (a proven
    // content-versioned FS). A stream/control server (netd /net) is never latched
    // cacheable, so its attrs -- which the network mutates out of band (own-write
    // invalidation cannot cover an external writer) -- are never served stale from
    // the Larder. This closes the latent L1c gap (attr caching had no server gate).
    bool cacheable = __atomic_load_n(&p->client->cacheable, __ATOMIC_RELAXED);
    // L1c serve (fs_cache.tla Read): a cached attr for this qid.path is served
    // with NO RPC -- the base X-check (stalk.c) re-stat storm (root ~96.8% warm)
    // + fstat redundancy, the Larder's biggest cheap win. Close-to-open coherent
    // via the own-write invalidation on the mutation paths below.
    u64 seq0 = 0;
    // Behind its own leg what is held is a write that runs beside this stat: with its
    // bytes the size would go with a time from before them.
    u64 held_end = lands ? 0 : wb_held_end(p);
    struct larder_who who = wb_who_of(p, c);
    if (cacheable && larder_attr_serve_who(l, key, &who, out, &seq0)) {
        wb_test_window(DEV9P_WINDOW_SERVE);
        if (held_end > out->size) out->size = held_end;
        co_patch_stat(p, out);
        return 0;
    }
    struct p9_attr attr;
    // errno-rollout: propagate the server's POSIX errno -- p9_client_getattr
    // returns -ecode on Rlerror, e.g. -T_E_NOENT for a vanished file.
    //
    // IT IS NOT BOUNDED AWAY FROM -1. This comment claimed I-14 bounds the value
    // to [-4095,-2] "so it is never the generic -1/-T_E_PERM", and that is
    // false: `map_error` rejects only `ecode == 0 || ecode > 4095`, so a server
    // EPERM (ecode 1) arrives here as -1, intact and indistinguishable from the
    // generic sentinel. `stalk`'s `err_code` already handles exactly that value
    // by name, and `dev9p_read`'s own comment already records the collision --
    // so this file contradicted itself, and the frame BELOW knew better than the
    // frame above. A guard is a load-bearing statement about reachability: when
    // one frame handles a value explicitly and its caller asserts the value
    // cannot occur, the guard wins, because somebody measured.
    //
    // (The likely origin: map_error's own comment names the passthrough window
    // as [-4095,-2], one value narrower than the clamp it sits above actually
    // implements. A mistake made once in a comment, read back as a fact.)
    //
    // Both callers apply one mapping to it: stalk's `err_code` for `*errp`
    // (ER-1) and `sys_fstat_for_proc`'s return (ER-2). A -errno in [-4095,-2]
    // crosses as itself; the -1, a server EPERM included, reads -T_E_IO. A
    // server's EBADF never arrives here: map_error reads it as -P9_E_IO, since
    // only the kernel's handle gate answers EBADF.
    int gr = p9_client_getattr(p->client, lock_fid(p),
                               P9_GETATTR_BASIC | P9_GETATTR_GEN, &attr);
    if (gr != 0)
        return gr;
    t_stat_from_p9_attr(out, &attr, p->client);
    // L1c populate (fs_cache.tla Refetch): install {attr, cvers} keyed by
    // qid.path; the seq0 gen guard skips it if an invalidate raced this getattr
    // (the populate-after-invalidate resurrection close -- larder.h note (2)).
    // Gated on `cacheable` (a non-content-versioned server is never cached).
    if (cacheable)
        larder_attr_install(l, seq0, key, attr.qid.version, out, attr_gen_of(&attr));
    if (held_end > out->size) out->size = held_end;
    co_patch_stat(p, out);
    return 0;
}

static int dev9p_stat_native(struct Spoor *c, struct t_stat *out) { return stat_of(c, out, false); }
static int dev9p_stat_landed(struct Spoor *c, struct t_stat *out) { return stat_of(c, out, true); }

// After a holder leg that found nothing held, for a stat by name whose answer came
// before the leg: whether the answer may be from before a run that landed in between
// (the ager's job, 12.7). A flush drops the file's attr before its run retires, so the
// Larder's events have it.
static bool wb_answer_is_older(struct p9_client *cl, u64 seq0, u64 path) {
    return cl->loose && larder_changed_since(&cl->larder, seq0, path);
}

// The POUNCE walk-fused getattr (docs/POUNCE-DESIGN.md §4) -> Twalkgetattr.
// Contract per <thylacine/dev.h> walk_attrs: bind form transitions nc ONLY on
// a full walk; query form (nc == NULL -> newfid = P9_NOFID) binds nothing on
// either end. The per-element p9_attr array is heap scratch (16 * ~152 B —
// too big to stack alongside stalk's own run arrays on the 16 KiB kstack).
_Static_assert(DEV_WALK_ATTRS_MAX == P9_MAX_WALK,
               "the vtable walk_attrs cap must equal the Twalkgetattr wire "
               "bound -- a resolver run must fit one wire op");
// `asked`: this pass follows a holder leg's flush (LARDER-DESIGN 12.6), so it
// asks the server and passes no leg of its own.
static struct Walkqid *walk_attrs_pass(struct Spoor *c, struct Spoor *nc,
                                       const char **name,
                                       const size_t *name_lens,
                                       int nname, struct t_stat *sts,
                                       bool asked) {
    struct dev9p_priv *src_priv = priv_of(c);
    if (!src_priv) { dev_walk_failed(-T_E_IO); return NULL; }
    if (src_priv->fid == P9_NOFID || src_priv->cached_open) {   // a cached open
        dev_walk_failed(-T_E_INVAL);
        return NULL;
    }
    if (nname <= 0 || nname > (int)P9_MAX_WALK || !name || !name_lens || !sts) {
        dev_walk_failed(-T_E_INVAL);
        return NULL;
    }

    // Per-session capability latch: Twalkgetattr is a Stratum extension.
    // netd's /net (and any plain 9P2000.L server) answers it Rlerror ENOSYS
    // -- latched below on the first probe, after which every walk_attrs on
    // this session degrades the resolver to the per-component loop with no
    // further RPC. Racy read is benign (one extra probe at worst).
    if (src_priv->client->wga_unsupported)
        return DEV_WALK_ATTRS_UNSUPPORTED;

    // L1d dentry serve (fs_cache.tla Read): resolve the whole run from the
    // dentry + attr sub-caches, skipping the Twalkgetattr. A FULL positive run
    // serves ONLY in the query form (nc == NULL -- there is no server fid to
    // bind, so no RPC is needed); a cached MISS (negative dentry) serves in
    // either form (a miss binds nothing). A bind-form full walk still RPCs (the
    // server must bind the fid) but re-populates below. Gated on `cacheable` (a
    // non-content-versioned server is never served from the Larder -- its caches
    // are provably empty, but the gate makes the invariant explicit + grep-able).
    if (__atomic_load_n(&src_priv->client->cacheable, __ATOMIC_RELAXED)) {
        int  nres    = 0;
        bool is_miss = false;
        bool leaf_po = false;
        u64  served0 = larder_gen_snapshot(&src_priv->client->larder);
        if (larder_walk_serve(&src_priv->client->larder, c->qid.path,
                              (const char *const *)name, name_lens, nname, sts,
                              &nres, &is_miss, &leaf_po)) {
            bool full = (!is_miss && nres == nname);
            // A held leaf (12.6) lands first; the serve would answer from the
            // attr the flush just dropped, so the walk asks the server.
            if (full && nc == NULL && !leaf_po && !asked &&
                sts[nname - 1].qid_type == 0) {
                struct dev9p_fkey lk = { .path = sts[nname - 1].qid_path };
                lk.has_gen = larder_attr_gen(&src_priv->client->larder, lk.path,
                                             &lk.gen);
                int lr = wb_holder_flush(src_priv->client, lk, NULL, NULL, NULL);
                if (lr < 0) { dev_walk_failed(lr); return NULL; }
                if (lr > 0 || wb_answer_is_older(src_priv->client, served0, lk.path)) {
                    asked = true;
                    full  = false;
                }
            }
            // A perm_only leaf record serves ONLY the bind-form dir-fid
            // consume below (its consumer reads mode/uid/gid + qid, all
            // fresh); the query form must refetch (STALK_STAT and the
            // carried-attrs chain read the staled fields).
            if (is_miss || (full && nc == NULL && !leaf_po)) {
                struct Walkqid *sw = walkqid_alloc(nname);
                if (sw) {
                    sw->nqid = nres;
                    for (int i = 0; i < nres; i++) {
                        sw->qid[i].path   = sts[i].qid_path;
                        sw->qid[i].vers   = sts[i].qid_vers;
                        sw->qid[i].type   = sts[i].qid_type;
                        sw->qid[i].pad[0] = sw->qid[i].pad[1] = sw->qid[i].pad[2] = 0;
                    }
                    sw->spoor = NULL;   // query form / miss: nothing bound
                    return sw;
                }
                // walkqid_alloc OOM -> fall through to the RPC (fail-safe).
            }
            // G2 consume: a BIND-form full-positive run's only wire purpose is
            // minting the server fid -- if the leaf is a DIRECTORY with a
            // parked fid, re-issue it and skip the RPC entirely (the 0-RT
            // repeat resolution; docs/FID-LIFECYCLE-DESIGN.md section 4). The
            // take is exclusive (the entry is removed), so exactly one Spoor
            // ever holds the fid (I-11). fid_gen snapshots the Larder gen NOW:
            // the donate-back gate re-parks only if no invalidation event
            // names this qid while the fid is checked out.
            if (full && nc != NULL && (sts[nname - 1].qid_type & QTDIR)) {
                struct p9_client *cl = src_priv->client;
                // Snapshot the gen BEFORE the take: an invalidation landing
                // in the serve->take window then falls INSIDE the donate
                // gate's (fid_gen, gen] scan (a false-stale clunk at worst
                // -- the fail-safe direction). Snapshotting after the take
                // would exclude exactly that window's death events, leaning
                // on the create/mkdir drop-hook backstop alone.
                u64 g2gen = larder_gen_snapshot(&cl->larder);
                // The re-issued fid is this walk's, charged as its walk would
                // be (ARCH 21.12 part 5); at the share it is clunked and the
                // RPC below answers EMFILE.
                s64 gone;
                s64 cfid = p9_client_dirfid_take(cl, sts[nname - 1].qid_path,
                                                 larder_epoch(&cl->larder), &gone);
                if (gone >= 0)
                    dev9p_close_clunk(cl, src_priv->attached_owner, (u32)gone);
                if (cfid >= 0) {
                    struct Walkqid *sw = walkqid_alloc(nname);
                    if (sw) {
                        struct dev9p_priv *np =
                            priv_alloc(cl, (u32)cfid, /*fid_owned=*/true,
                                       src_priv->attached_owner);
                        if (np) {
                            np->fid_gen = g2gen;
                            sw->nqid = nname;
                            for (int i = 0; i < nname; i++) {
                                sw->qid[i].path   = sts[i].qid_path;
                                sw->qid[i].vers   = sts[i].qid_vers;
                                sw->qid[i].type   = sts[i].qid_type;
                                sw->qid[i].pad[0] = sw->qid[i].pad[1] =
                                    sw->qid[i].pad[2] = 0;
                            }
                            nc->aux = np;
                            nc->qid = sw->qid[nname - 1];
                            sw->spoor = nc;
                            return sw;
                        }
                        walkqid_free(sw);
                    }
                    // Alloc failure: nothing consumed the fid -- clunk it.
                    dev9p_clunk_fid(cl, src_priv->attached_owner, (u32)cfid);
                }
            }
            // full positive in BIND form (no parked fid) -> must RPC to bind.
        }
    }

    // Carrier first (the F3 resource-order discipline shared with dev9p_walk).
    struct Walkqid *w = walkqid_alloc(nname);
    if (!w) { dev_walk_failed(-T_E_NOMEM); return NULL; }

    struct p9_attr *attrs = kmalloc(sizeof(struct p9_attr) * (size_t)nname, 0);
    if (!attrs) {
        dev_walk_failed(-T_E_NOMEM);
        walkqid_free(w);
        return NULL;
    }

    // Bind form takes the destination fid at the walk; query form sends
    // P9_NOFID. A walk that goes partial bound nothing: new_fid stays
    // P9_NOFID and its slot is free again.
    u32 new_fid = P9_NOFID;

    // L1c populate guard: capture the Larder gen BEFORE the RPC so a concurrent
    // own-write that invalidates during the walk skips our (now-stale) install.
    u64 wga_seq0 = larder_gen_snapshot(&src_priv->client->larder);
    u16 nwqid = 0;
    struct p9_qid qids[P9_MAX_WALK];
    int rc = p9_client_walkgetattr(src_priv->client, src_priv->fid,
                                   nc ? &new_fid : NULL,
                                   P9_GETATTR_BASIC | P9_GETATTR_GEN, (u16)nname,
                                   (const u8 *const *)name, name_lens,
                                   &nwqid, qids, attrs);
    if (rc == -T_E_NOSYS || rc == -T_E_OPNOTSUPP) {
        // The server does not speak the extension: its unknown-op arm answers
        // Rlerror E_NOSYS. That is the MAJORITY case, not an exception --
        // Stratum is the only v1.0 server that implements the op, and every
        // native userspace one (netd, ptyfs, tapestryd, and the VIVARIUM
        // diorama) falls through to E_NOSYS. Stated as a class rather than by
        // name because the list only grows, and because a reader reasoning
        // about which sessions the Larder caches must not conclude from a
        // single named example that the rest are cacheable: this latch is
        // exactly what keeps them out (L1e, the cacheability gate). Latch it
        // for the session and hand the resolver the fallback sentinel -- this
        // is NOT a walk failure
        // (nothing about the path was learned). Nothing was bound.
        //
        // EOPNOTSUPP IS THE SECOND SPELLING, and this comment predicted it
        // before a server that used it existed: "a future foreign server
        // replying EOPNOTSUPP would need that code appended to the errno
        // registry and classified here". It arrived -- npxf answers its
        // unknown-op arm with errno 95, and until this line it was not
        // classified, so the latch never fired and the fused walk was reported
        // as a WALK FAILURE. What userspace then saw was `no such file or
        // namespace entry`, which sent two separate investigations after the
        // wrong subsystem (a nested-mount theory, then a spawn-inheritance
        // theory) because the diagnostic named a missing FILE for what was
        // really a missing OPERATION.
        //
        // No registry change was needed after all: T_E_OPNOTSUPP was already
        // ABI-pinned at 95 (errno.h), reserved in as many words for "future
        // not-yet-supported dispositions". Both spellings mean one thing here --
        // this server cannot do the fused walk -- so both take the fallback.
        // A THIRD spelling is likely (ENOTSUP aliases 95 on Linux, but a server
        // could answer EINVAL): the durable fix is that an unimplemented
        // OPERATION must never surface as a missing PATH, whatever the code.
        src_priv->client->wga_unsupported = true;
        kfree(attrs);
        walkqid_free(w);
        return DEV_WALK_ATTRS_UNSUPPORTED;
    }
    if (rc != 0 && rc != -T_E_NOENT && nname > 1) {
        // Any other failure of a multi-name walk does not say which name failed.
        // A server may fail past the first name (Stratum: a read error, a wedged
        // pool), so the resolver's "the first name failed" reading would skip the
        // X gates of the names before it and the mount split, and report a path
        // that may exist as missing. Nothing was bound. Let it walk name by name;
        // this says nothing about the server's ability, so nothing latches.
        kfree(attrs);
        walkqid_free(w);
        return DEV_WALK_ATTRS_UNSUPPORTED;
    }
    if (rc != 0) {
        // L1d negative populate: a definitive first-component miss (Rlerror
        // ENOENT -- name[0] does not exist in c) is cacheable so a repeated
        // failed lookup serves RPC-free. Only for -T_E_NOENT (a clean "no such
        // name"); a transport/other error caches nothing. Gen-guarded.
        if (rc == -T_E_NOENT)
            larder_dentry_install(&src_priv->client->larder, wga_seq0,
                                  c->qid.path, name[0], name_lens[0], 0,
                                  /*negative=*/true);
        // Rlerror: a miss at the first component, or a one-name walk's failure.
        // Nothing was bound (the session layer binds new_fid only on a FULL
        // walk); nc untouched.
        dev_walk_failed(rc);
        kfree(attrs);
        walkqid_free(w);
        return NULL;
    }

    // L1e: a successful Twalkgetattr proves this mount's server speaks the POUNCE
    // extension -- the v1.0 proxy for "a content-versioned, offset-stable FS"
    // (Stratum). Latch cacheable so the Larder attr + page caches engage. A stream
    // / control server (netd /net -- Rlerror ENOSYS above, never reaching here)
    // stays non-cacheable, so its consuming reads are never page-cached. This runs
    // BEFORE any read of a walked file (a file is resolved via walk_attrs first),
    // so the gate is settled before the read path consults it. Monotonic false ->
    // true; a benign one-word race (concurrent walks both latch true). The latch
    // also stands for this server's Tfsync committing the whole pool whichever
    // fid carries it: dev9p_fsync syncs a loose cached open whose name is gone
    // through the start it kept. A server that walks with Twalkgetattr but syncs
    // only the fid's own file needs the explicit capability LARDER-DESIGN 3.3
    // names.
    __atomic_store_n(&src_priv->client->cacheable, true, __ATOMIC_RELAXED);

    w->nqid = (int)nwqid;
    // The parent of component i: c for i==0, else the previous walked component.
    u64 prev_path = c->qid.path;
    for (int i = 0; i < w->nqid; i++) {
        w->qid[i].path   = qids[i].path;
        w->qid[i].vers   = qids[i].version;
        w->qid[i].type   = qid_type_p9_to_kernel(qids[i].type);
        w->qid[i].pad[0] = w->qid[i].pad[1] = w->qid[i].pad[2] = 0;
        t_stat_from_p9_attr(&sts[i], &attrs[i], src_priv->client);
        // L1c populate (free -- attrs already fetched): install each walked
        // component's attr keyed by its qid.path, with its content-version. A
        // getattr/walk_attrs qid carries the true si_cvers (never a readdir qid
        // -- the L1a-2 audit-F1 rule; LARDER-DESIGN section 3.2).
        larder_attr_install(&src_priv->client->larder, wga_seq0,
                            w->qid[i].path, w->qid[i].vers, &sts[i],
                            attr_gen_of(&attrs[i]));
        // L1d populate: install the POSITIVE dentry (prev_path, name[i]) ->
        // qids[i].path. Same gen guard as the attr install (skipped if a
        // concurrent create/rename/unlink bumped gen during the RPC).
        larder_dentry_install(&src_priv->client->larder, wga_seq0, prev_path,
                              name[i], name_lens[i], w->qid[i].path,
                              /*negative=*/false);
        prev_path = w->qid[i].path;
    }
    // The leaf's name (vote M31): its generation, which this walk asked for.
    struct dev9p_fkey leaf = { .path = 0 };
    if (w->nqid == nname) {
        leaf.path    = w->qid[nname - 1].path;
        leaf.has_gen = (attrs[nname - 1].valid & P9_GETATTR_GEN) != 0;
        leaf.gen     = leaf.has_gen ? attrs[nname - 1].gen : 0;
    }
    kfree(attrs);

    // L1d negative populate: a PARTIAL walk (nwqid < nname, rc == 0) missed at
    // component nwqid -- name[nwqid] does not exist in prev_path (the last walked
    // component, or c for nwqid == 0). Cache the negative so the failed-lookup
    // storm is served RPC-free. (A first-component Rlerror ENOENT is cached at
    // the rc handling above.)
    if ((int)nwqid < nname)
        larder_dentry_install(&src_priv->client->larder, wga_seq0, prev_path,
                              name[nwqid], name_lens[nwqid], 0, /*negative=*/true);

    // 12.6: a stat by name of a file another open holds bytes of lands them and
    // asks once more, so it reports the file after the flush. A bind gives back
    // the fid it bound first. Bytes staged after the flush are concurrent.
    if (!asked && w->nqid == nname && w->qid[nname - 1].type == 0) {
        int lr = wb_holder_flush(src_priv->client, leaf, NULL, NULL, NULL);
        if (lr == 0 && wb_answer_is_older(src_priv->client, wga_seq0, leaf.path)) lr = 1;
        if (lr != 0) {
            if (nc)
                dev9p_clunk_fid(src_priv->client, src_priv->attached_owner, new_fid);
            walkqid_free(w);
            if (lr < 0) { dev_walk_failed(lr); return NULL; }
            return walk_attrs_pass(c, nc, name, name_lens, nname, sts, true);
        }
    }

    if (nc && w->nqid == nname) {
        // FULL walk: new_fid is bound server-side; install it into nc (the
        // dev9p_walk tail — same priv shape, same attached_owner inheritance).
        struct dev9p_priv *new_priv = priv_alloc(src_priv->client, new_fid,
                                                 /*fid_owned=*/true,
                                                 src_priv->attached_owner);
        if (!new_priv) {
            dev_walk_failed(-T_E_NOMEM);
            dev9p_clunk_fid(src_priv->client, src_priv->attached_owner,
                            new_fid);
            walkqid_free(w);
            return NULL;
        }
        // G2: the fid's birth gen is the pre-RPC snapshot -- an invalidation
        // event naming this qid DURING the walk already makes it unparkable.
        new_priv->fid_gen = wga_seq0;
        // The fid's file is the walk's leaf: its generation names it (votes M31,
        // M33; the file locks read the same). A reply without one is a server
        // that reports none: write-behind names the file by its number, and the
        // file locks ask later.
        if (leaf.has_gen) {
            new_priv->lock_gen   = leaf.gen;
            new_priv->lock_ident = (u8)DEV9P_IDENT_GEN;
        }
        new_priv->wb_gen  = leaf.has_gen ? leaf.gen : 0;
        new_priv->wb_name = leaf.has_gen ? (u8)DEV9P_WB_GEN : (u8)DEV9P_WB_NONE;
        nc->aux = new_priv;
        nc->qid = w->qid[w->nqid - 1];
        // An open samples the file's lost runs at its open; a navigation handle,
        // which fsync accepts (vote M22a), keeps its walk's (votes M27, M31).
        if (nc->qid.type == 0)
            new_priv->wb_errseq = wb_open_sample(new_priv, nc->qid.path);
        w->spoor = nc;
    } else {
        // Partial walk (bind form: new_fid was never bound; nc still
        // shallow-shares c's aux — the caller detaches + unrefs it) or the
        // query form. Nothing to clunk.
        w->spoor = NULL;
    }
    return w;
}

static struct Walkqid *dev9p_walk_attrs(struct Spoor *c, struct Spoor *nc,
                                        const char **name,
                                        const size_t *name_lens,
                                        int nname, struct t_stat *sts) {
    return walk_attrs_pass(c, nc, name, name_lens, nname, sts, false);
}

// A cached open that is not minted after all gives back the fid its walk
// bound, if it bound one.
static struct Spoor *co_abandon(struct dev9p_priv *src, u32 fid) {
    if (fid != P9_NOFID) dev9p_clunk_fid(src->client, src->attached_owner, fid);
    return NULL;
}

// The same after the budget was charged: what the mint held goes back too.
static struct Spoor *co_mint_fail(struct dev9p_priv *src, u32 fid, u8 *buf,
                                  u8 *names, u64 charge) {
    if (buf) kfree(buf);
    if (names) kfree(names);
    co_budget_uncharge(charge);
    return co_abandon(src, fid);
}

// FID-LIFECYCLE cached-open (docs/FID-LIFECYCLE-DESIGN.md section 3.3; refines
// I-38): the close-to-open open served from a snapshot. stalk calls this on the
// FINAL run of a plain read-only STALK_OPEN resolution, BEFORE the normal bind
// walk. Contract per <thylacine/dev.h> open_cached: on success the returned
// Spoor is OPENED with no opened fid (a strict open keeps its walk's unopened
// fid, a loose one holds none until it needs one) and sts[0..nname) holds the
// walk's FRESH per-component records for
// the RESOLVER's mandatory fail-ordering post-scan (permission policy stays in
// stalk -- I-28/I-22); on NULL nothing was bound or revealed and the caller's
// observable outcome comes from the normal path.
static struct Spoor *dev9p_open_cached(struct Spoor *c, const char *const *names,
                                       const size_t *name_lens, int nname,
                                       struct t_stat *sts) {
    struct dev9p_priv *src_priv = priv_of(c);
    if (!src_priv || !names || !name_lens || !sts) return NULL;
    if (nname <= 0 || nname > (int)P9_MAX_WALK) return NULL;
    // Never walk FROM a fidless Spoor or a cached open.
    if (src_priv->fid == P9_NOFID || src_priv->cached_open) return NULL;
    struct p9_client *client = src_priv->client;
    if (client->wga_unsupported) return NULL;
    if (!__atomic_load_n(&client->cacheable, __ATOMIC_RELAXED)) return NULL;
    // A server refuses a walk from an opened fid. A strict open learns that from
    // its wire query below; a loose one would learn it on its first need, as an
    // ESTALE on a file nothing moved.
    if (client->loose && (c->flag & COPEN)) return NULL;
    struct larder *l = &client->larder;
    // The gen witness (B1-audit F1): captured BEFORE the hint's coverage
    // decision; larder_pages_snapshot fails closed if ANY invalidate moves
    // the gen between here and the step-4 copy (the third-actor stale-fid
    // repopulate hole). Also serves as the strict path's install guard.
    u64 seq0 = larder_gen_snapshot(l);

    // 1. The RPC-free HINT: dentry-chain the run + the leaf attr + full page
    //    coverage, all from the caches under the Larder lock. A non-eligible
    //    open (chain not cached, negative, dir/special, oversize, not covered)
    //    costs the normal path nothing beyond this consult. On a STRICT
    //    client the hint is never authoritative -- step 3 re-checks against
    //    the FRESH records the step-2 wire query refills; on a LOOSE client
    //    (B1) the hint records ARE the post-scan input (no refill). It fills
    //    the CALLER's sts as scratch (the dev.h contract: sts may be scribbled
    //    on a NULL return) -- a second t_stat[16] here would stack ~1.3 KiB on top of
    //    stalk_core's own run arrays above the deep wire call chain.
    {
        int  nres    = 0;
        bool is_miss = false;
        if (!larder_walk_serve(l, c->qid.path, names, name_lens, nname, sts,
                               &nres, &is_miss, NULL))
            { return NULL; }
        if (is_miss || nres != nname)
            { return NULL; }
        const struct t_stat *hleaf = &sts[nname - 1];
        if (hleaf->qid_type != 0)
            { return NULL; }
        if (hleaf->size > (u64)DEV9P_CO_MAX_SIZE)
            { return NULL; }
        // Own pages count for the file the name reaches now: its generation,
        // or by number where its attributes carry none (votes M34, M34a).
        u64 hgen = 0;
        struct larder_who hwho = larder_attr_gen(l, hleaf->qid_path, &hgen)
            ? (struct larder_who){ .kind = LARDER_WHO_GEN, .gen = hgen }
            : (struct larder_who){ .kind = LARDER_WHO_NUMBER };
        if (!larder_pages_cover_who(l, hleaf->qid_path, hleaf->qid_vers,
                                    hleaf->size, &hwho))
            { return NULL; }
    }
    // LARDER-DESIGN 12.6: a file another open holds bytes of takes the normal
    // path once they land -- the hint's attr and pages are older than they. A
    // leg that ends the operation gives its reason, which stalk reads (the
    // walk's channel).
    struct dev9p_fkey hk = { .path = sts[nname - 1].qid_path };
    hk.has_gen = larder_attr_gen(&client->larder, hk.path, &hk.gen);
    int hl = wb_holder_flush(client, hk, NULL, NULL, NULL);
    if (hl < 0) {
        dev_walk_failed(hl);
        return NULL;
    }
    if (hl > 0) return NULL;

    // 2. The FORCED-WIRE revalidation: the query-form Twalkgetattr issued
    //    DIRECTLY at the client -- deliberately BYPASSING dev9p_walk_attrs and
    //    its L1d dentry serve (which would answer a query-form full-positive
    //    run from the caches). On a STRICT client the B2 revalidation MUST be
    //    server-fresh, or cached-open silently degrades to B1/loose (the
    //    FID-LIFECYCLE prosecution item). The walk binds a fresh fid (operator
    //    vote 20), which the open keeps unopened: fstat, a wstat and a lock
    //    address it, and the close clunks it. It also asks the leaf's
    //    generation, so the lock path knows the file without a question.
    //
    //    B1 per-attach loose mode (I-38 opt-in; user-voted option B
    //    2026-07-11, docs/chase/B1-VOTE.md + the ARCH I-38 row): a LOOSE
    //    client (client->loose, set once at attach before the root
    //    published) skips the wire query on a FULL hint hit -- the step-1
    //    records already in sts ARE the post-scan input (the same cached
    //    attrs the L1c base X-check serves; the permission axis is not
    //    weakened beyond L1c's accepted discipline), and step 4 snapshots
    //    at the CACHED cvers (hleaf->qid_vers) with the identical
    //    Larder-lock atomicity. Any hint miss returned NULL above -- a
    //    loose first touch takes the normal path and populates via its
    //    walk_attrs, so the wire is never skipped on unproven state.
    u32 cofid   = P9_NOFID;
    u64 cogen   = 0;
    u8  coident = DEV9P_IDENT_UNKNOWN;
    if (!client->loose) {
        struct p9_attr *attrs = kmalloc(sizeof(struct p9_attr) * (size_t)nname, 0);
        if (!attrs) return NULL;
        // A walk that fails or goes partial binds nothing: cofid stays
        // P9_NOFID.
        u16 nwqid = 0;
        struct p9_qid qids[P9_MAX_WALK];
        int rc = p9_client_walkgetattr(client, src_priv->fid, &cofid,
                                       P9_GETATTR_BASIC | P9_GETATTR_GEN, (u16)nname,
                                       (const u8 *const *)names, name_lens,
                                       &nwqid, qids, attrs);
        if (rc == -T_E_NOSYS || rc == -T_E_OPNOTSUPP) {
            // The same per-session latch dev9p_walk_attrs maintains (a server
            // that does not speak the extension never reaches the hint anyway
            // -- it is never latched cacheable -- but keep the latch coherent).
            // Both spellings of "I cannot do that" latch here for the reason
            // given at the other site: coherence between the two is what stops
            // one path deciding the server speaks POUNCE while the other has
            // already decided it does not.
            client->wga_unsupported = true;
            kfree(attrs);
            return NULL;
        }
        if (rc != 0 || nwqid != (u16)nname) {
            // The fresh tree disagrees with the cached hint (a concurrent
            // unlink/rename). Nothing bound; the normal path's own walk
            // produces the observable outcome with its own fail ordering.
            kfree(attrs);
            return NULL;
        }

        // Fill the caller's sts (the post-scan input) and re-populate the
        // caches from the fresh records -- the dev9p_walk_attrs populate
        // discipline (gen-guarded; a concurrent own-write that invalidated
        // during the RPC skips the install).
        u64 prev_path = c->qid.path;
        for (int i = 0; i < nname; i++) {
            t_stat_from_p9_attr(&sts[i], &attrs[i], client);
            larder_attr_install(l, seq0, attrs[i].qid.path, attrs[i].qid.version,
                                &sts[i], attr_gen_of(&attrs[i]));
            larder_dentry_install(l, seq0, prev_path, names[i], name_lens[i],
                                  attrs[i].qid.path, /*negative=*/false);
            prev_path = attrs[i].qid.path;
        }
        if (attrs[nname - 1].valid & P9_GETATTR_GEN) {
            cogen   = attrs[nname - 1].gen;
            coident = DEV9P_IDENT_GEN;
        } else {
            coident = DEV9P_IDENT_NONE;
        }
        kfree(attrs);
    }

    // 3. Fresh-leaf gates (authoritative on the strict path -- the hint may
    //    be stale vs the wire refill; on the loose path they re-run over the
    //    hint records, redundant with step 1 but kept as one shared gate).
    const struct t_stat *leaf = &sts[nname - 1];
    if (leaf->qid_type != 0) { return co_abandon(src_priv, cofid); }
    if (leaf->size > (u64)DEV9P_CO_MAX_SIZE)
        { return co_abandon(src_priv, cofid); }

    // 4. Budget + the snapshot at the leaf cvers (wire-fresh on strict;
    //    cached on loose -- the B1 contract), under ONE Larder lock hold
    //    (atomic vs a concurrent own-write invalidate -- it precedes, failing
    //    the coverage, or follows the whole copy). Any failure falls back with
    //    everything released; size == 0 (the empty file) snapshots trivially.
    //    A loose open also keeps what its first lock or wstat will need to bind
    //    a fid: its run's names, and the generation that says the walk reached
    //    the same file. A file whose generation the Larder does not know takes
    //    the normal path. seq0 covers the read against every mutation made
    //    through this session's ops: it invalidates the number and fails the
    //    snapshot below. A writer the Larder cannot see (Loom, another session)
    //    can pair the old snapshot with a new generation. That bind can then
    //    reach only the new file, and a take moves the reads there too.
    u32 conames_len = 0;
    if (client->loose) {
        if (!larder_attr_gen(l, leaf->qid_path, &cogen)) return NULL;
        coident = DEV9P_IDENT_GEN;
        for (int i = 0; i < nname; i++) {
            if (name_lens[i] > 0xffffu) return NULL;
            conames_len += 2u + (u32)name_lens[i];
        }
    }
    u64 size   = leaf->size;
    u64 charge = size + conames_len;
    if (!co_budget_charge(charge)) { return co_abandon(src_priv, cofid); }
    u8 *buf = NULL;
    if (size > 0) {
        buf = kmalloc((size_t)size, KP_NOWAIT);     // else an ordinary open
        if (!buf) return co_mint_fail(src_priv, cofid, NULL, NULL, charge);
    }
    u8 *conames = NULL;
    if (conames_len > 0) {
        conames = kmalloc(conames_len, KP_NOWAIT);
        if (!conames) return co_mint_fail(src_priv, cofid, buf, NULL, charge);
        u8 *w = conames;
        for (int i = 0; i < nname; i++) {
            size_t n = name_lens[i];
            *w++ = (u8)n;
            *w++ = (u8)(n >> 8);
            for (size_t b = 0; b < n; b++) *w++ = (u8)names[i][b];
        }
    }
    // The snapshot is the would-be open's: its name decides the own pages.
    struct larder_who cowho = coident == DEV9P_IDENT_GEN
        ? (struct larder_who){ .kind = LARDER_WHO_GEN, .gen = cogen }
        : coident == DEV9P_IDENT_NONE ? (struct larder_who){ .kind = LARDER_WHO_NUMBER }
        : (struct larder_who){ .kind = LARDER_WHO_UNNAMED };
    if (!larder_pages_snapshot_who(l, leaf->qid_path, leaf->qid_vers, size, buf,
                                   seq0, &cowho)) {
        return co_mint_fail(src_priv, cofid, buf, conames, charge);
    }

    // 5. Mint the opened Spoor. The clone inherits dc/devno/path from the run's
    //    base (the walked-child pattern); a fresh priv replaces the clone's
    //    shared aux. A strict client's priv owns the kept fid, which dev9p_close
    //    clunks as it does any walked fid; a loose client's owns none until it
    //    needs one (co_bind), holds the run's base, and closes wire-free if it
    //    never did. Either way the cached_open arm frees what the mint took.
    struct Spoor *co = spoor_clone(c);
    if (!co) return co_mint_fail(src_priv, cofid, buf, conames, charge);
    struct dev9p_priv *np = priv_alloc(client, cofid,
                                       /*fid_owned=*/cofid != P9_NOFID,
                                       src_priv->attached_owner);
    if (!np) {
        co->aux = NULL;                 // still shares c's aux; detach first
        spoor_unref(co);
        return co_mint_fail(src_priv, cofid, buf, conames, charge);
    }
    np->cached_open  = true;
    np->co_buf       = buf;
    np->co_size      = size;
    np->co_stat      = *leaf;
    np->co_rfid      = P9_NOFID;
    np->co_kfid      = P9_NOFID;
    np->co_names     = conames;
    np->co_names_len = conames_len;
    np->co_nname     = (u8)nname;
    np->co_start     = NULL;
    if (conames) {
        // A lent base goes back when the resolver is done: what the open keeps is its lender,
        // whose fid it is.
        np->co_start = c->lender ? c->lender : c;
        spoor_ref(np->co_start);
    }
    np->lock_gen     = cogen;
    np->lock_ident   = coident;
    np->wb_gen       = coident == DEV9P_IDENT_GEN ? cogen : 0;
    np->wb_name      = coident == DEV9P_IDENT_GEN  ? (u8)DEV9P_WB_GEN
                     : coident == DEV9P_IDENT_NONE ? (u8)DEV9P_WB_NONE : (u8)DEV9P_WB_UNASKED;
    np->wb_errseq    = wb_open_sample(np, leaf->qid_path);   // M27, M31, M33
    co->aux      = np;
    co->qid.path = leaf->qid_path;
    co->qid.vers = leaf->qid_vers;
    co->qid.type = leaf->qid_type;
    co->flag    |= COPEN;
    co->mode     = 0;                   // OREAD (the stalk gate admits omode 0 only)
    co->offset   = 0;
    // #66: the walked components join the namespace name (non-load-bearing,
    // I-33 -- an OOM leaves the name short; the open still succeeds).
    for (int i = 0; i < nname; i++)
        spoor_path_extend(co, names[i], name_lens[i]);
    return co;
}

static struct Spoor *dev9p_open(struct Spoor *c, int omode) {
    struct dev9p_priv *p = priv_of(c);
    if (!p) return NULL;
    p->open_errno = 0;
    // A cached open is already open; a kept fid stays unopened.
    if (p->fid == P9_NOFID || p->cached_open) return NULL;
    // Map Plan 9 omode → Linux O_* flags. Plan 9: OREAD=0, OWRITE=1,
    // ORDWR=2, OEXEC=3, OTRUNC=0x10, OCEXEC=0x20, ORCLOSE=0x40,
    // OEXCL=0x1000. Linux: O_RDONLY=0, O_WRONLY=1, O_RDWR=2,
    // O_TRUNC=01000, O_CLOEXEC=02000000, O_EXCL=0200.
    // At v1.0 we forward the low 2 bits (rdonly/wronly/rdwr) directly
    // since they match; richer flag translation lands when Plan 9 +
    // Linux callers diverge.
    u32 flags = (u32)(omode & 0x3);
    // OEXEC (Plan 9 access mode 3) -> O_RDONLY (#58 exec-from-namespace). 9P2000.L
    // has no exec-open, and `flags & O_ACCMODE == 3` is the INVALID Linux access
    // mode (a conformant server rejects it -EINVAL; Stratum only works today by a
    // permissive read-gate). The kernel just READS the file to exec it -- the
    // X-permission was enforced identity-side at stalk's perm_check(PERM_R|PERM_X)
    // BEFORE this open -- so a dev9p OEXEC-open reads the bytes as O_RDONLY.
    if (flags == 3) flags = 0;
    if (omode & 0x10) flags |= 01000;       // OTRUNC → O_TRUNC
    // O_APPEND (the git 6.27 arm): forward the bit to the Tlopen. Stratum stores
    // it per-fid and, on every Twrite to this fid, ignores the client offset and
    // writes at the file's current EOF (server.c h_write) -- so the kernel needs
    // NO append mode of its own. c->offset stays advisory below (the server does
    // not consult it for an append fd); this is correct for a write-only append
    // (git's reflog), and a mixed read+append on the SAME fd sees the tracked
    // cursor, best-effort. Value 02000 == Linux O_APPEND == Stratum STM_9P_O_APPEND.
    if (omode & SYS_WALK_OPEN_OAPPEND) flags |= 02000;   // O_APPEND
    // LARDER-DESIGN 12.6: another open's held bytes of this file land first, and
    // a truncating open stops that holder staging and pins the file until its
    // truncate has landed and its drops are done (its registration takes the pin
    // over).
    struct wb_pin pin = { .linked = false };
    if (c->qid.type == 0) {
        int lr = wb_holder_flush(p->client, wb_key_of(p, c->qid.path), p,
                                 (omode & 0x10) ? &pin : NULL, NULL);
        if (lr < 0) { p->open_errno = lr; return NULL; }
    }
    struct p9_qid qid;
    u32 iounit;
    struct room_try room = room_try_begin(p);
    int rc;
    do rc = p9_client_lopen(p->client, p->fid, flags, &qid, &iounit);
    while (room_try_again(&room, &rc));
    if (rc != 0) {
        // A failed truncating Tlopen may have truncated: drop as one that
        // answered does, under the pin.
        if (omode & 0x10) {
            larder_attr_invalidate(&p->client->larder, c->qid.path);
            larder_page_invalidate(&p->client->larder, c->qid.path);
        }
        wb_unpin(&pin);
        p->open_errno = rc;
        return NULL;
    }
    // Update the cached qid with the server's response.
    c->qid.path = qid.path;
    c->qid.vers = qid.version;
    c->qid.type = qid_type_p9_to_kernel(qid.type);
    // OTRUNC is an own-write (the server truncated the file): drop the file's
    // cached attr + pages like dev9p_write does, so a stale size/content can
    // never serve regardless of whether the server bumped qid.version on the
    // truncate (the D44-audit F3 close -- the write-through discipline must
    // not rest on an unverified cross-project version-bump guarantee). Keyed
    // on the POST-open qid (the server-confirmed identity of what truncated).
    if (omode & 0x10) {
        larder_attr_invalidate(&p->client->larder, c->qid.path);
        larder_page_invalidate(&p->client->larder, c->qid.path);
        // F1 write-behind eligibility: an OTRUNC-opened fd's end is KNOWN
        // (0) -- the append anchor (the create twin; same gate). EXCLUDE an
        // O_APPEND fd (git 6.27 R1-F1): its Twrites are RELOCATED to EOF by
        // Stratum, so the kernel's wb_base anchor and the server's EOF are two
        // independent "write at end" mechanisms. Under concurrent append they
        // diverge, and the flush's larder_page_install_own would then install
        // this fd's bytes at wb_base offsets the server filled with ANOTHER
        // writer's bytes -- a fabricated own-page serve (I-38). Pure
        // write-through is coherent for an append fd (per-write attr
        // invalidate; append only extends, so the extension range was never
        // cached and the range-invalidate is conservative). One holder per
        // client and file (12.6): with another open holding it, or a change's
        // pin on it, or no name for its file (vote M33), write through.
        if (p->client->loose &&
            __atomic_load_n(&p->client->cacheable, __ATOMIC_RELAXED) &&
            c->qid.type == 0 && wb_named(p) &&
            !(omode & SYS_WALK_OPEN_OAPPEND))
            (void)wb_register(p, c, &pin);
    }
    wb_unpin(&pin);                  // a no-op once the registration took it
    // The lost runs of the file this open has not been told of (votes M27, M30a).
    p->wb_errseq = wb_open_sample(p, c->qid.path);
    c->flag |= COPEN;
    c->mode  = omode;
    c->offset = 0;
    return c;
}

// Create `name` in the directory c (c's fid is a private clone the caller
// already walked to the parent dir) and OPEN it; on success c refers to the
// new opened object. perm's low 9 bits = POSIX mode; the DMDIR bit selects a
// directory (Tmkdir) over a file (Tlcreate). gid is carried into the 9P gid
// field. Returns c on success, NULL on failure (the caller spoor_clunks c,
// whose dev9p_close clunks the walked fid).
static struct Spoor *dev9p_create(struct Spoor *c, const char *name,
                                    int omode, u32 perm, u32 gid) {
    struct dev9p_priv *p = priv_of(c);
    if (!p) return NULL;
    if (p->fid == P9_NOFID || p->cached_open) return NULL;   // a cached open
    if (!name) return NULL;
    // Capture the PARENT's qid.path before Tlcreate/Tmkdir transitions c->qid to
    // the new child -- the L1c invalidate below drops the parent's cached attr.
    u64 parent_path = c->qid.path;

    // Name length: the handler NUL-terminates within SYS_WALK_OPEN_NAME_MAX,
    // so this scan is bounded. p9_client_* take an explicit length.
    size_t name_len = 0;
    while (name[name_len] != '\0') name_len++;
    if (name_len == 0) return NULL;

    u32 mode = perm & 0777u;
    struct p9_qid qid;
    u32 iounit = 0;
    // IDENTITY-DESIGN 3.2: a caped session's group is the cape's; the server is
    // told to leave its own alone.
    if (p->client->cape) gid = P9_NOGID;

    if (perm & SYS_WALK_CREATE_DMDIR) {
        // Directory: Tmkdir leaves p->fid at the PARENT, so after creating
        // the dir we walk parent->name into a fresh fid, swap it in, and
        // lopen it OREAD (you readdir a directory, never write it).
        // That walk's slot is taken first: at the caller's share, or with the
        // table full, the directory would be made and its open refused.
        struct p9_walk_hold hold;
        int rc = p9_client_walk_hold(p->client, &hold);
        if (rc != 0) { p->create_errno = rc; return NULL; }   // nothing made
        struct room_try room = room_try_begin(p);
        do rc = p9_client_mkdir(p->client, p->fid, (const u8 *)name, name_len,
                                mode, gid, &qid);
        while (room_try_again(&room, &rc));
        if (rc != 0) {                            // p->fid still parent; caller clunks
            p9_client_walk_unhold(p->client, &hold);
            p->create_errno = rc;                 // #99: record the real Rlerror errno (e.g. -EEXIST)
            p->fid_suspect = true;                // #99 F2: G2-symmetric with the lcreate arm
            if (rc == -T_E_EXIST)                 // #99: drop the stale NEG (see the file arm)
                larder_dentry_invalidate_name(&p->client->larder, parent_path,
                                              name, name_len);
            return NULL;
        }

        u32 dir_fid = P9_NOFID;
        const u8 *names[1] = { (const u8 *)name };
        size_t   lens[1]  = { name_len };
        u16 nwqid = 0;
        struct p9_qid wq[1];
        rc = p9_client_walk_held(p->client, &hold, p->fid, &dir_fid, 1,
                                  (const u8 *const *)names, lens, &nwqid, wq);
        if (rc != 0 || nwqid != 1) {
            p->create_errno = (rc != 0) ? rc : -T_E_IO;  // #99 F3: dir created; walk-to-child failed
            p->fid_suspect = true;
            if (dir_fid != P9_NOFID)
                dev9p_clunk_fid(p->client, p->attached_owner, dir_fid);
            return NULL;                          // p->fid still parent; caller clunks
        }
        // Swap: clunk the parent clone, adopt the new-dir fid. From here a
        // failure leaves p->fid == dir_fid so dev9p_close clunks the right one.
        dev9p_clunk_fid(p->client, p->attached_owner, p->fid);
        p->fid = dir_fid;

        rc = p9_client_lopen(p->client, dir_fid, 0u /* OREAD */, &qid, &iounit);
        if (rc != 0) { p->create_errno = rc; p->fid_suspect = true; return NULL; }  // #99 F3
        c->mode = 0;                              // OREAD
    } else {
        // File: Tlcreate creates AND opens; afterward p->fid refers to the
        // new file. Map Plan 9 omode -> Linux O_* (same shape as dev9p_open).
        u32 flags = (u32)(omode & 0x3);
        if (omode & 0x10) flags |= 01000u;        // OTRUNC -> O_TRUNC
        // O_APPEND on the create-open (git 6.27): a fresh reflog is
        // O_CREAT|O_APPEND, so this Tlcreate carries the append bit exactly like
        // dev9p_open's Tlopen. Stratum enforces the append server-side; no kernel
        // append mode. 02000 == Linux O_APPEND == Stratum STM_9P_O_APPEND.
        if (omode & SYS_WALK_OPEN_OAPPEND) flags |= 02000u;   // O_APPEND
        // Exclusive always: both create paths (an exclusive create, and
        // open-or-create's create after its open missed) count on EEXIST for a
        // name that exists, which a server honouring the flags would otherwise
        // open. 0200 == Linux O_EXCL.
        flags |= 0200u;
        struct room_try room = room_try_begin(p);
        int rc;
        do rc = p9_client_lcreate(p->client, p->fid, (const u8 *)name, name_len,
                                  flags, mode, gid, &qid, &iounit);
        while (room_try_again(&room, &rc));
        if (rc != 0) {                            // p->fid still parent; caller clunks
            p->create_errno = rc;                 // #99: record the real Rlerror errno (e.g. -EEXIST)
            if (rc == -T_E_EXIST)                 // #99: EEXIST PROVES the file exists,
                larder_dentry_invalidate_name(&p->client->larder, parent_path,
                                              name, name_len);  // so any cached NEG is stale -> drop it,
                                              // else a concurrent racer's Open->ENOENT->Create->EEXIST
                                              // retry-Open would re-serve the stale NEG and spuriously fail.
            p->fid_suspect = true;                // G2: never re-park an erroring fid
            return NULL;
        }
        c->mode = omode;
    }

    c->qid.path = qid.path;
    c->qid.vers = qid.version;
    c->qid.type = qid_type_p9_to_kernel(qid.type);
    c->flag    |= COPEN;
    // The fid now names the new file, not the directory the walk named: its
    // generation is learned below or asked later (vote M31, the file locks).
    __atomic_store_n(&p->lock_ident, (u8)DEV9P_IDENT_UNKNOWN, __ATOMIC_RELEASE);
    p->wb_gen   = 0;
    p->wb_name  = DEV9P_WB_UNASKED;
    c->offset   = 0;
    // L1c invalidate (fs_cache.tla OwnWrite): a create changes TWO qid.paths.
    //  - the PARENT dir (nlink/mtime/cvers) -- G3 DOWNGRADE, not drop: a child
    //    create cannot edit the parent's mode/uid/gid, so the perm-servable
    //    core keeps the resolver's intermediate-hop X-check RPC-free while
    //    fstat/leaf consumers (which read the staled times/size) still refetch.
    //  - the CHILD itself: Stratum may reuse a just-freed ino, so the new file's
    //    qid.path can carry a STALE prior-occupant attr in the Larder (a deleted
    //    dir/file's mode -- perm bits INCLUDED, so a downgrade is NOT sound
    //    here). Unlike a walk, the create path never runs walk_attrs (no
    //    revalidate-by-overwrite), so the stale entry would be served by the
    //    next stat -- the stalk-2-e2e delete+recreate+create-in-it failure. Drop
    //    it; the next stat refetches fresh (create returns only the qid, not a
    //    full attr to populate).
    struct larder *l = &p->client->larder;
    larder_attr_downgrade(l, parent_path);
    larder_attr_invalidate(l, c->qid.path);
    // G2 reuse-hazard: a parked dir fid keyed by this (possibly reused)
    // qid.path now references a DEAD inode -- drop + clunk it (the fid twin
    // of the child attr/page drops around it).
    {
        s64 g2df = p9_client_dirfid_drop(p->client, c->qid.path);
        if (g2df >= 0) dev9p_clunk_fid(p->client, p->attached_owner, (u32)g2df);
    }
    // L1e invalidate (L1f audit F1): the reused-ino hazard applies to the
    // child's PAGES exactly as to its attr. A create at a freed+reused qid.path
    // can carry a STALE prior-occupant page whose cvers collides with the fresh
    // file's qid.version -- a collision the Thylacine tree cannot rule out (it
    // depends on Stratum's fresh-inode si_cvers assignment). Drop the child's
    // pages too, mirroring the attr defense above: data integrity must NOT rest
    // on an unstated cross-project version-uniqueness guarantee. (Usually a
    // no-op -- a genuinely-new qid.path has no cached pages.)
    larder_page_invalidate(l, c->qid.path);
    // L1d invalidate (fs_cache.tla OwnWrite): the create added `name` to the
    // parent's dirent set -- drop the (parent_path, name) binding so a stale
    // NEGATIVE entry cannot serve ENOENT for the new file. Siblings preserved.
    larder_dentry_invalidate_name(l, parent_path, name, name_len);
    // F1 write-behind eligibility: a create-born fd's end is KNOWN (0) --
    // the append anchor (LARDER-DESIGN section 12; the measured mix is
    // entirely create-then-write). Gate: loose (the B1 I-38 opt-in) +
    // cacheable + plain file. Pre-share (no handle exists yet), so plain
    // stores; the dir arm never reaches (DMDIR-gated).
    // EXCLUDE an O_APPEND create (git 6.27 R1-F1): a fresh reflog is
    // O_CREAT|O_WRONLY|O_APPEND, and Stratum RELOCATES every Twrite on the fid
    // to EOF -- so wb staging + the server's EOF override are two independent
    // "write at end" mechanisms that diverge under concurrent append, at which
    // point the flush's larder_page_install_own fabricates own-pages at wb_base
    // offsets the server filled with another writer's bytes (I-38). Pure
    // write-through is coherent for an append fd. (Single-writer git is correct
    // either way -- cursor==EOF on a fresh file -- but the anchor makes the
    // concurrent case, the canonical O_APPEND workload, unsound.)
    // A new file may take a deleted file's inode number, and with it that file's
    // holder, pins and lost runs; its generation names it apart (vote M31), so a
    // plain file's create on a loose cacheable session asks for it, once. One
    // that cannot learn it writes through.
    bool named = false;
    if ((perm & SYS_WALK_CREATE_DMDIR) == 0 && wb_session_names(p->client) &&
        c->qid.type == 0) {
        (void)wb_name_learn(p, c->qid.path, /*fill=*/false);
        named = wb_named(p);
    }
    // One holder per client and file (LARDER-DESIGN 12.6): a new file has none,
    // unless a change through an open that reached it by name has pinned it.
    if (named && !(omode & SYS_WALK_OPEN_OAPPEND))
        (void)wb_register(p, c, NULL);
    p->wb_errseq = wb_open_sample(p, c->qid.path);   // M27, M31, M33
    return c;
}

// The rest of a last close that may not wait for its server (ARCH 7.9.1 part
// C): a closer writes the staged run, then clunks the fid. The job owns the
// run's buffer and its budget charge until released, and holds the open's
// place in the holder registry until then (LARDER-DESIGN 12.6).
struct dev9p_close_job {
    struct p9_close_job job;     // first: the closer hands back this pointer
    u8                 *buf;
    u32                 cap;
    u32                 len;
    u64                 off;
    u64                 qid_path;
    struct p9_client   *cl;
    int                 err;     // the last run's answer
    struct dev9p_wb_reg reg;
};

static int dev9p_close_job_run(struct p9_close_job *job, struct p9_client *c,
                               u32 fid) {
    struct dev9p_close_job *j = (struct dev9p_close_job *)job;
    int err = wb_write_run(c, fid, j->off, j->len, j->buf);
    // Dropped, never installed as the flush installs them: this write lands
    // after the close returned, unordered with the file's later writers.
    larder_attr_invalidate(&c->larder, j->qid_path);
    larder_page_invalidate(&c->larder, j->qid_path);
    j->err = err;
    return err;
}

static void dev9p_close_job_release(struct p9_close_job *job) {
    struct dev9p_close_job *j = (struct dev9p_close_job *)job;
    // A run the closer's last try lost reached no program: the file's other
    // opens hear it at their next fsync (vote M27), recorded before they stop
    // waiting for it.
    if (j->err)
        wb_loss_record(j->cl, (struct dev9p_fkey){ .path = j->qid_path, .gen = j->reg.gen,
                                                   .has_gen = j->reg.has_gen },
                       j->err);
    // The run has landed, or is lost and was reported: the client's other opens
    // stop waiting for it (12.6).
    wb_reg_leave(&j->reg);
    kfree(j->buf);
    wb_budget_uncharge((u64)j->cap);
    kfree(j);
}

// May a close wait for its server? Not on a thread a death has reached: its
// sends are refused. A last reference never waits for one, whatever this answers;
// it asks whether an unlock can have been sent before it.
static bool close_may_wait(void) {
    struct Thread *t = current_thread();
    return t && !thread_die_pending(t);
}

// The run moves from p to j, and j takes p's entry in the holder registry, in
// one step under the bucket lock, where a leg reads p (12.6). Before j is
// queued: the closer's release of j unlinks it.
static void wb_close_swap(struct dev9p_priv *p, struct dev9p_close_job *j,
                          u64 qid_path) {
    j->reg = (struct dev9p_wb_reg){ .cl = p->client, .holder = NULL, .job = &j->job,
                                    .path = qid_path, .gen = p->wb_reg.gen,
                                    .seq = p->wb_reg.seq, .has_gen = p->wb_reg.has_gen };
    bool linked = __atomic_load_n(&p->wb_reg.linked, __ATOMIC_ACQUIRE);
    struct wb_reg_bucket *b = linked ? wb_reg_bucket_of(p->client, p->wb_reg.path)
                                     : NULL;
    if (b) spin_lock(&b->lock);
    spin_lock(&p->wb_lock);
    j->buf    = p->wb_buf;
    j->cap    = p->wb_cap;
    j->len    = p->wb_len;
    j->off    = p->wb_off;
    p->wb_buf = NULL;
    p->wb_len = 0;
    wb_unlock(p);
    if (b) {
        j->reg.path = p->wb_reg.path;
        struct dev9p_wb_reg **pp = wb_reg_link_locked(b, &p->wb_reg);
        j->reg.next     = p->wb_reg.next;
        *pp             = &j->reg;
        p->wb_reg.next  = NULL;
        __atomic_store_n(&p->wb_reg.linked, false, __ATOMIC_RELEASE);
        __atomic_store_n(&j->reg.linked, true, __ATOMIC_RELEASE);
        spin_unlock(&b->lock);
    }
}

// Hand the staged run, and with it the fid's clunk, to a closer: 0, or a
// negative errno when it cannot -- the priv owns no fid or no session
// reference (a test's bare client), or no memory. Either way p has left the
// holder registry, a run it could not hand on recorded as lost first (vote
// M27); on success the job stands in its place.
// A close job's buffer, or none when a test has asked for an allocation failure.
#ifdef KERNEL_TESTS
static u32 g_wb_fail_close_jobs;

u32 dev9p_wb_fail_close_jobs_for_test(u32 n) {
    return __atomic_exchange_n(&g_wb_fail_close_jobs, n, __ATOMIC_RELAXED);
}

// An assert returns from its test, past the line that would have disarmed a
// knob: the runner clears what was left, and names it.
u32 dev9p_wb_test_release_knobs(void) {
    u32 left = 0;
    if (__atomic_exchange_n(&g_wb_fail_close_jobs, 0u, __ATOMIC_RELAXED) != 0)
        left |= DEV9P_TEST_KNOB_CLOSE_JOB;
    if (__atomic_exchange_n(&g_wb_fail_buffers, 0u, __ATOMIC_RELAXED) != 0)
        left |= DEV9P_TEST_KNOB_BUFFER;
    for (u32 w = 0; w < DEV9P_WINDOWS; w++)
        if (__atomic_exchange_n(&g_wb_windows[w].open, NULL, __ATOMIC_ACQ_REL))
            left |= DEV9P_TEST_KNOB_WINDOW << w;
    s64 bias = __atomic_exchange_n(&g_wb_test_budget_bias, 0, __ATOMIC_RELAXED);
    if (bias != 0) {
        __atomic_fetch_sub(&g_wb_budget_used, (u64)bias, __ATOMIC_RELAXED);
        left |= DEV9P_TEST_KNOB_BUDGET;
    }
    return left;
}
#endif // KERNEL_TESTS

static struct dev9p_close_job *wb_close_job_alloc(void) {
#ifdef KERNEL_TESTS
    u32 n = __atomic_load_n(&g_wb_fail_close_jobs, __ATOMIC_RELAXED);
    while (n > 0)
        if (__atomic_compare_exchange_n(&g_wb_fail_close_jobs, &n, n - 1, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return NULL;
#endif // KERNEL_TESTS
    return kmalloc(sizeof(struct dev9p_close_job), 0);
}

static int wb_close_hand_off(struct dev9p_priv *p, u64 qid_path) {
    struct dev9p_fkey k = wb_holder_key(p, qid_path);
    if (!p->fid_owned || !p->attached_owner) {
        wb_loss_record(p->client, k, -T_E_IO);
        wb_unregister(p);
        return -T_E_IO;
    }
    struct dev9p_close_job *j = wb_close_job_alloc();
    if (!j) {
        wb_loss_record(p->client, k, -T_E_NOMEM);
        wb_unregister(p);
        return -T_E_NOMEM;
    }
    j->job.run     = dev9p_close_job_run;
    j->job.release = dev9p_close_job_release;
    j->job.queued  = false;
    j->qid_path    = qid_path;
    j->cl          = p->client;
    j->err         = 0;
    wb_test_window(DEV9P_WINDOW_LAST_REF);
    wb_close_swap(p, j, qid_path);
    wb_test_window(DEV9P_WINDOW_HAND_OFF);
    if (p9_attached_defer_close(p->attached_owner, p->fid, &j->job) != 0) {
        // Lost, and reported by the caller: the buffer goes back to p, whose
        // close frees it.
        wb_loss_record(p->client, k, -T_E_NOMEM);
        wb_reg_leave(&j->reg);
        p->wb_buf = j->buf;
        p->wb_len = j->len;
        kfree(j);
        return -T_E_NOMEM;
    }
    return 0;
}

static int dev9p_close(struct Spoor *c) {
    struct dev9p_priv *p = priv_of(c);
    if (!p) return 0;

    // LARDER-DESIGN 12.6: with nothing staged, leave the holder registry before
    // anything of the priv goes. A run keeps the entry until its closer job takes
    // it (wb_close_hand_off, below), and a leg that finds it meanwhile waits:
    // spoor_tryref refuses it. Nothing stages or flushes past the last
    // reference, so wb_len is settled.
    if (!p->wb_len) wb_unregister(p);

    // A clunk gives up what locks the fid still holds.
    if (__atomic_load_n(&p->lock_granted, __ATOMIC_ACQUIRE) && !close_may_wait())
        wb_holders_queue(p, c->qid.path);

    // net-6b-2b + #294: release the readiness poll-state (if this was a netd
    // `ready` file). A registered poller holds the Spoor obj-ref, so poll_list is
    // empty here, but an outstanding readiness op may be live (it pins the
    // refcounted poll-state + the session, NOT the Spoor). priv_release cancels
    // that op at the client (Tflush) BEFORE the fid_owned Tclunk below delivers the
    // `ready`-fd clunk -- so the clunk frees the netd slot deterministically at
    // fd-close (the cancel-at-close leak fix) without orphaning the held Tread.
    dev9p_poll_priv_release(p);

    // Weft-6a-2: release the per-flow ring binding (if this data fd went
    // zero-copy). Drops the I-30 registration pin -> the #847 dual count frees
    // the ring Burrow once the guest's mapping also drops (below, or with the
    // guest's space). LAST-ref runs here, so no concurrent reader can race the clear:
    // EVERY reader of p->weft holds a Spoor ref while it reads -- the sync
    // paths (dev9p_weft_try_{write,read}) via sys_lookup_rw_handle's handle ref,
    // AND the Loom async path (loom_submit_payload) via the reg-handle table's
    // spoor_ref (op->pinned, held submit..reap) -- and a held ref excludes this
    // last-ref close. Weft-7 F3: the clear is a RELEASE store paired with those
    // readers' ACQUIRE loads (symmetry + defense-in-depth: the ref-exclusion
    // makes it non-racy today; the pairing keeps it sound if a future reader
    // ever reads priv->weft without first taking the Spoor ref the invariant
    // above requires). NULL the slot BEFORE freeing so it never names a freed
    // binding.
    struct weft_binding *wb = __atomic_load_n(&p->weft, __ATOMIC_ACQUIRE);
    if (wb) {
        __atomic_store_n(&p->weft, NULL, __ATOMIC_RELEASE);
        // G-3 (R2-F3): leave the reaper's registry FIRST -- returning from
        // the unregister guarantees no sweep still holds wb, so the reads
        // below see either the intact binding or the one the reaper left:
        // disarmed (burrow NULLed under g_weft_reap_lock; clunk_unmap's
        // identity guard then never matches and release's unref NULL-guards)
        // or, for a GPU buffer or a host-visible range, armed on the client's
        // zero pages (vote M102: the clunk unmaps them as it would the buffer).
        weft_reap_unregister(wb);
        // G-2 (TAPESTRY.md §18.1 "the weave fid's clunk drops the client
        // mapping"; a flow's ring as well): the close unmaps the client's mapping
        // at fid-clunk WHEN the closer is the mapping Proc AND the VMA at the
        // recorded VA is still THIS binding's (the audit-F1 stale-VA guard --
        // after an explicit detach, an unrelated fresh mapping at the same VA
        // must survive the close). Drops the mapping_count ref + uncharges the
        // shared-in budget (the SHARED_IN pairing inside burrow_unmap), so a
        // surface's retire is not hostage to the client's exit. An
        // inherited-fd closer in a DIFFERENT Proc leaves the mapping to the
        // mapper's own vma_drain -- and the #926/#68 exit-close runs in the
        // dying Proc itself (RUNNING+ALIVE window, pid matches), so the
        // common paths all unmap here. A Loom ring that has the file registered
        // keeps it open: its owner's close of that ring is the last then, or its
        // SQPOLL kthread's, which leaves the mapping to the space.
        {
            struct Thread *ct = current_thread();
            struct AddrSpace *as = ct && ct->proc ? ct->proc->as : NULL;
            if (as) {
                // The zero pages are ordinary memory, which a sibling's fork may be copying.
                addrspace_hold_copies(as);
                (void)weft_binding_clunk_unmap(wb, ct->proc);
                addrspace_let_copies(as);
            }
        }
        weft_binding_release(wb);
    }

    // FID-LIFECYCLE cached-open: free the snapshot + release the global
    // budget, and clunk the read fid a lock or a Loom registration installed.
    // A strict open's kept fid goes in the clunk branch below (fid_owned). A
    // loose open owns no fid: it clunks the one co_bind bound, if it bound one,
    // and otherwise its whole close is wire-free.
    if (p->cached_open) {
        if (p->co_buf) kfree(p->co_buf);
        co_budget_uncharge(p->co_size + p->co_names_len);
        p->co_buf = NULL;
        if (p->co_rfid != P9_NOFID)
            dev9p_close_clunk(p->client, p->attached_owner, p->co_rfid);
        if (p->co_kfid != P9_NOFID)
            dev9p_close_clunk(p->client, p->attached_owner, p->co_kfid);
        if (p->co_names) kfree(p->co_names);
        p->co_names = NULL;
        if (p->co_start_kept) spoor_unkeep(p->co_start);
        else                  spoor_clunk(p->co_start);     // NULL-safe
        p->co_start = NULL;
    }

    // F1 write-behind: the last close (dev9p_fd_close) landed the run if its
    // thread could wait. One still staged here -- a death ended that flush, or
    // the Spoor never had a descriptor -- goes to a closer with the fid's clunk
    // (ARCH 7.9.1 part C), since this thread may not wait for the server, and is
    // no loss yet. Its job keeps the run findable in the holder registry until
    // it lands (12.6). LAST-ref runs here (the cached-open/weft invariant), so no
    // concurrent op exists on this priv: the plain wb_len reads are sound and
    // wb_flushers is 0. Then release the buffer + the global budget
    // (unconditional on wb_buf: a priv that stopped staging may still own its
    // buffer).
    int  crc    = 0;
    bool handed = false;
    if (p->wb_len) {
        crc    = wb_close_hand_off(p, c->qid.path);
        handed = crc == 0;
        if (!handed) p9_close_flush_failed(p->fid, crc);
    }
    if (p->wb_buf) {
        kfree(p->wb_buf);
        wb_budget_uncharge((u64)p->wb_cap);
        p->wb_buf = NULL;
    }

    // F2 (F236 close) discipline — order matters:
    //
    //   1. fid_owned: clunk the walked-fid via the client BEFORE the
    //      attached_owner unref. The unref might be the last drop and
    //      trigger p9_client_destroy; we need the client alive for the
    //      wire round-trip. (Test paths with attached_owner==NULL still
    //      hit this branch; their client lifecycle is externally
    //      managed and stays valid.)
    //
    //   2. attached_owner unref: drops this priv's hold on the
    //      session-resource holder. On the LAST drop (when the root +
    //      every walked Spoor have closed) attached_destroy_inner
    //      runs the full teardown (clunk root_fid + p9_client_close +
    //      p9_client_destroy + free buffers + spoor_clunk transports +
    //      kfree adapter + kfree(attached)).
    //
    //   3. magic clobber + kfree priv as today.
    //
    // Pre-fix the root branch ran p9_attached_destroy IMMEDIATELY and
    // tore down the adapter — walked privs closing afterward UAF'd via
    // their stale client pointer (R15 F236).
    if (p->fid_owned && !handed) {
        // Walk-derived Spoor: clunk the fid. FID-LIFECYCLE async-clunk -- the
        // Tclunk goes fire-and-forget (no thread is parked for the clunk RTT; the
        // fid unbinds at send + its number is not reused before the Rclunk is
        // read, and the ownerless
        // Rclunk drains via a later op's reader, the #845 discipline). The clunk
        // also releases what locks the fid still holds, for a close that could
        // not wait for its unlock. This thread may be anyone's, so where the
        // send would wait for a tag or for ring space the fid goes to the
        // closer threads instead (dev9p_close_clunk; FID-LIFECYCLE section 9),
        // and a dying thread cannot send at all -- client_await_frame_locked refuses
        // it before the build, pool full or not -- which is what
        // gopls's kill of a child still in its spawn thunk reaches. The refusal
        // line prints only for a fid the live session still holds.
        // G2 donate (docs/FID-LIFECYCLE-DESIGN.md section 4): an UNOPENED
        // DIRECTORY fid on a cacheable client parks in the dir-fid cache
        // instead of clunking -- the next bind-form resolve of this dir
        // re-issues it with zero wire ops. Gates: never-opened (COPEN would
        // make the fid mode-bound; a cached open's kept fid names a plain file,
        // and the dir gate refuses it), a dir (files are opened to be used -- no
        // repeat-bind win), cacheable (the Larder-backed class), NOT suspect
        // (a by-name op errored through this fid -- the stale-fid backstop),
        // and NOT staled (no invalidation event named this qid since the
        // fid's mint/take -- a dir rmdir'd/replaced while its fid was checked
        // out must die here, never re-park; fail-safe stale on ring overflow
        // and on the never-stamped fid_gen=0 default). The dedup/evict victim
        // (if any) is clunked OUTSIDE the table lock.
        bool parked = false;
        if ((c->flag & COPEN) == 0 && (c->qid.type & QTDIR) &&
            !p->fid_suspect && !p->fid_locks &&
            __atomic_load_n(&p->client->cacheable, __ATOMIC_RELAXED)) {
            // The epoch first: a forget after the check leaves an old stamp.
            u64 epoch = larder_epoch(&p->client->larder);
            if (!larder_qid_staled_since(&p->client->larder, p->fid_gen,
                                         c->qid.path)) {
                s64 vic = p9_client_dirfid_put(p->client, c->qid.path, p->fid, epoch);
                parked = true;                       // or p->fid is the one to clunk
                if (vic >= 0)
                    dev9p_close_clunk(p->client, p->attached_owner, (u32)vic);
            }
        }
        if (!parked)
            dev9p_close_clunk(p->client, p->attached_owner, p->fid);
    }

    if (p->attached_owner) {
        if (p->unheld) p9_attached_unref_unheld(p->attached_owner);
        else           p9_attached_unref(p->attached_owner);
        p->attached_owner = NULL;
    }
    path_unref(p->origin);   // NULL-safe
    p->origin = NULL;

    // Release the priv allocation. SLUB's freelist write clobbers
    // offset 0 (magic) on free; subsequent priv_of will see the
    // wrong magic and return NULL (UAF defense).
    p->magic = 0;
    kfree(p);
    c->aux = NULL;
    return crc;
}

// O_NONBLOCK is the open file's, and the wait is the server's: say it in the
// request. Only a server that marked the file reads it there (P9_QTPOLL). A cursor
// means nothing to such a file and must not stand beside a mark.
static u64 dev9p_conv_offset(struct Spoor *c, u64 offset) {
    if (!(c->qid.type & QTPOLL) || !(spoor_flag_get(c) & CNONBLOCK)) return offset;
    return (offset < P9_DATA_ASK ? 0 : offset) | P9_DATA_NOWAIT;
}

// A read of the terminal that controls the caller's session (PTY-DESIGN 4.2,
// specs/pty_read.tla). It is made only while the caller's group is in the
// foreground, and it never waits at the server, where a stopped job's read would
// take the shell's next line: the wait is for readiness, which takes nothing, and
// everything is asked again after it. A stopped thread does not ask, and one that is
// stopped before its request has left takes it back: whoever continues the job may
// have the terminal by then.
static long dev9p_read_tty(struct Spoor *c, struct dev9p_priv *p, void *buf, u32 count,
                           u64 offset) {
    struct Thread *t = current_thread();
    const u64 now = (offset < P9_DATA_ASK ? 0 : offset) | P9_DATA_NOWAIT;
    for (;;) {
        if (proc_stop_requested(t->proc)) (void)proc_stop_sleeper_park(t);
        if (thread_die_pending(t)) return -T_E_INTR;
        // The mark goes before the question: a continue between the two ends the
        // next wait, and one before both has been seen by the question.
        __atomic_store_n(&t->job_continued, false, __ATOMIC_RELEASE);
        if (pts_reader_of(t->proc, c) == PTS_READ_BEHIND) {
            // A handler goes first: the next stop would put it off until somebody continues
            // the job, and whoever sent its note may have continued it for that already.
            if (thread_caught_note_unwinds(t)) return -T_E_INTR;
            int rc = proc_job_read_behind(t, c);
            if (rc != 0) return rc;
            continue;
        }
        u32 got = 0;
        int rc = p9_client_read_unless_stopped(p->client, p->fid, now, count, (u8 *)buf, &got);
        if (rc == P9_CLIENT_STOPPED) continue;
        if (rc != -T_E_AGAIN || (offset & P9_DATA_NOWAIT)) return rc != 0 ? (long)rc : (long)got;
        s64 w = poll_readable(c);
        if (w < 0) return (long)w;
    }
}

static long dev9p_read(struct Spoor *c, void *buf, long n, s64 off) {
    struct dev9p_priv *p = priv_of(c);
    if (!p) return -1;
    // A marked read of no bytes asks a conversation for the error that stands.
    if (n < 0 || (n == 0 && (off < 0 || (u64)off < P9_DATA_ASK))) return 0;
    // u32 cap on the read count + s64-to-u64 cast on offset.
    u32 count = (n > 0x7fffffffL) ? 0x7fffffffu : (u32)n;
    u64 offset = dev9p_conv_offset(c, (off < 0) ? 0 : (u64)off);
    // A readiness request takes nothing, whoever makes it.
    if ((c->qid.type & QTPOLL) && !(offset >= P9_DATA_ASK && (offset & P9_DATA_READY)) &&
        pts_reader_of(current_thread()->proc, c) != PTS_READ_FREE)
        return dev9p_read_tty(c, p, buf, count, offset);
    // FID-LIFECYCLE cached-open serve: the immutable open-time snapshot
    // (section 3.3) -- every read of this open sees the open-time content
    // (close-to-open). No lock, no RPC: the buffer never mutates post-mint.
    // Once a read fid is installed, reads go through it as any open's do.
    u32 rfid = p->fid;
    if (p->cached_open) rfid = __atomic_load_n(&p->co_rfid, __ATOMIC_ACQUIRE);
    if (p->cached_open && rfid == P9_NOFID) {
        if (offset >= p->co_size) return 0;             // EOF
        u64 rem  = p->co_size - offset;
        u64 take = (count > rem) ? rem : (u64)count;
        co_copy((u8 *)buf, p->co_buf + offset, take);
        return (long)take;
    }
    // LARDER-DESIGN 12.6: a read through an open that is not the file's holder
    // lands what the holder holds first.
    if (c->qid.type == 0) {
        int lr = wb_holder_flush(p->client, wb_key_of(p, c->qid.path), p, NULL, NULL);
        if (lr < 0) return (long)lr;
    }
    // F1 write-behind overlay (LARDER-DESIGN section 12): a read WITHIN the
    // staged run serves from the buffer -- the guest's newest bytes, a short
    // read up to the run's end (POSIX short-read composition carries a
    // spanning caller across the boundary). BELOW the run the server/cache
    // is complete (the append-anchor discipline: the server holds every
    // byte under wb_off), so fall through. AT/PAST the run's end also fall
    // through -- the normal path answers EOF honestly from the server/attr
    // (never a synthesized 0, so a racing write-through extension past the
    // run stays visible). The run is visible during its own flush, so a
    // mid-flush read still overlays.
    if (p->wb_eligible) {
        spin_lock(&p->wb_lock);
        if (p->wb_len) {
            u64 rs = p->wb_off, re = rs + (u64)p->wb_len;
            if (offset >= rs && offset < re) {
                u64 take = re - offset;
                if (take > (u64)count) take = (u64)count;
                co_copy((u8 *)buf, p->wb_buf + (offset - rs), take);
                wb_unlock(p);
                return (long)take;
            }
        }
        wb_unlock(p);
    }
    struct larder *l = &p->client->larder;
    bool cacheable = __atomic_load_n(&p->client->cacheable, __ATOMIC_RELAXED);
    // L1e page serve (fs_cache.tla Read): the ONE cached page containing `offset`,
    // fresh (cvers == this fid's qid.vers) + in range, is served RPC-free. One page
    // per call bounds the <= 4 KiB copy under the Larder lock; a short serve is a
    // legal short read the caller loops on. Gated on `cacheable` -- a stream server
    // (netd /net: consuming reads, qid.version 0) is never page-cached, so an offset
    // re-read can never serve stale stream bytes. `buf` is a kernel bounce buffer
    // (SYS_READ scratch), so the copy is kernel-to-kernel (no uaccess).
    u64 seq0 = 0;
    if (cacheable) {
        // Task-#44 attr-served EOF: a FRESH cached attr (cvers == this fid's
        // open-time qid.vers -- the page-serve freshness rule) answers the
        // sequential reader's final read-returns-0 probe RPC-free. Sound under
        // I-38 close-to-open + own-write invalidation: the fresh size IS the
        // open-time size, so the wire would answer 0 identically. PLAIN FILES
        // only (qid.type 0): a dir's cached size must not convert the server's
        // read-on-directory ERROR into a silent 0.
        u64 fsz;
        struct larder_who who = wb_who_of(p, c);
        if (c->qid.type == 0 &&
            larder_attr_fresh_size_who(l, c->qid.path, c->qid.vers, &who, &fsz) &&
            offset >= fsz)
            return 0;
        u64 page_index = offset / LARDER_PAGE_SIZE;
        u32 page_off   = (u32)(offset % LARDER_PAGE_SIZE);
        u32 served = larder_page_serve_who(l, c->qid.path, page_index, page_off,
                                           count, c->qid.vers, &who, (u8 *)buf, &seq0);
        if (served > 0)
            return (long)served;
    }
    // Task-#44 aligned wire read: a big unaligned read on a cacheable client is
    // issued at the containing page's ALIGNED start instead (a legal short read
    // -- the caller loops). Why: the msize payload (131049 B) is not a page
    // multiple, so a sequential stream's chunks each end in a PARTIAL page; the
    // populate below cannot fill a partial-front page, so the hole persisted
    // forever and every re-read of the stream pv-missed at the hole and re-paid
    // the wire for the whole tail (the measured 82%-of-misses class: the go
    // tools' multi-MB rodata segments eagerly re-read per exec). Fetching from
    // the aligned start fully REWRITES the prior chunk's partial tail page, so
    // holes heal and the second pass serves from pages. Cost: <= 4095 duplicate
    // bytes per chunk (~3%). Small reads (<= one page) keep the exact path --
    // they never populate, so they cannot create holes.
    u64 wire_off = offset;
    u32 lead = 0;
    if (cacheable && count > LARDER_PAGE_SIZE) {
        u32 mis = (u32)(offset % LARDER_PAGE_SIZE);
        if (mis) { wire_off = offset - mis; lead = mis; }
        // What one message cannot carry ends on a page boundary, for the caller asks for
        // the rest at once (spoor_rw_user). A rest of a few bytes behind a partial page
        // would take a wire read by itself, on the exact path, which fills no page; and
        // the next call starts past it, so that hole would never heal.
        u32 most = p9_client_read_most(p->client);
        if (count > most && most > LARDER_PAGE_SIZE) count = most - most % LARDER_PAGE_SIZE;
    }
    u32 got = 0;
    int rc = p9_client_read(p->client, rfid, wire_off, count, (u8 *)buf, &got);
    // #3 (Area F errno-rollout): propagate the real ecode, not -1. See dev9p_write.
    if (rc != 0) return (long)rc;
    // L1e page populate (fs_cache.tla Refetch): cache each page the read covered
    // FROM ITS ALIGNED START -- a page whose start is within [wire_off, end)
    // holds bytes [0, valid_len) with no hole. On the aligned path wire_off IS
    // page-aligned, so the front page installs FULL (the hole heal); on the
    // exact path an unaligned front page is skipped as before. cvers = this
    // fid's qid.vers; the seq0 gen guard (captured at the serve miss above)
    // skips a fill that raced an own-write.
    if (cacheable && got > 0) {
        u64 end = wire_off + (u64)got;
        // First page whose aligned start is >= wire_off.
        u64 ps = (wire_off + (LARDER_PAGE_SIZE - 1)) / LARDER_PAGE_SIZE * LARDER_PAGE_SIZE;
        for (; ps < end; ps += LARDER_PAGE_SIZE) {
            u64 rem  = end - ps;
            u32 plen = (rem >= LARDER_PAGE_SIZE) ? LARDER_PAGE_SIZE : (u32)rem;
            larder_page_install(l, seq0, c->qid.path, ps / LARDER_PAGE_SIZE,
                                c->qid.vers, (const u8 *)buf + (ps - wire_off), plen);
        }
    }
    if (lead) {
        if (got > lead) {
            // The caller's bytes start `lead` into the fetched window; the
            // shift is a forward copy with dst < src (overlap-safe).
            u32 cgot = got - lead;
            co_copy((u8 *)buf, (const u8 *)buf + lead, cgot);
            return (long)cgot;
        }
        // got == 0: the Tread at wire_off returned nothing, so the file ends
        // at/before wire_off <= offset -- a TRUE EOF for the caller.
        if (got == 0) return 0;
        // 0 < got <= lead: the server short-returned BEFORE reaching the
        // caller's offset. A single Rread may legitimately short-return
        // mid-file (the REVENANT R-5 SA-F1 ground truth), so this is NOT an
        // EOF determination -- returning 0 here manufactured a false mid-file
        // EOF that a looping consumer (the REVENANT cluster fill, exec's
        // eager segment read, a userspace stream) treats as end-of-file: the
        // D44-audit F1 [P1] (zero-filled resident text pages / spurious exec
        // failure / truncated reads). Retry UNSHIFTED at the caller's offset
        // and return that verbatim (0 iff genuinely EOF). The shifted fetch's
        // front-page heal is already installed above; the extra RPC exists
        // only on this rare arm.
        got = 0;
        rc = p9_client_read(p->client, rfid, offset, count, (u8 *)buf, &got);
        if (rc != 0) return (long)rc;
        // Populate the retry's coverage with the pre-D44 discipline (aligned
        // starts only -- the unaligned front page is skipped); same seq0 gen
        // guard.
        if (cacheable && got > 0) {
            u64 end = offset + (u64)got;
            u64 ps = (offset + (LARDER_PAGE_SIZE - 1)) / LARDER_PAGE_SIZE * LARDER_PAGE_SIZE;
            for (; ps < end; ps += LARDER_PAGE_SIZE) {
                u64 rem  = end - ps;
                u32 plen = (rem >= LARDER_PAGE_SIZE) ? LARDER_PAGE_SIZE : (u32)rem;
                larder_page_install(l, seq0, c->qid.path, ps / LARDER_PAGE_SIZE,
                                    c->qid.vers, (const u8 *)buf + (ps - offset), plen);
            }
        }
        return (long)got;
    }
    return (long)got;
}

static struct Block *dev9p_bread(struct Spoor *c, long n, s64 off) {
    // Block I/O is a Plan 9-ism that isn't strictly necessary on top
    // of byte-stream read/write. We don't implement it at v1.0 —
    // callers use the byte-stream path.
    (void)c; (void)n; (void)off;
    return NULL;
}

static long dev9p_write_on(struct dev9p_priv *p, struct Spoor *c, const void *buf,
                           u32 count, u64 offset);

static long dev9p_write(struct Spoor *c, const void *buf, long n, s64 off) {
    struct dev9p_priv *p = priv_of(c);
    if (!p) return -1;
    if (p->cached_open) return -1;   // read-only fidless open (defense-in-depth;
                                     // the omode-derived handle rights already deny)
    if (n <= 0) return 0;
    u32 count = (n > 0x7fffffffL) ? 0x7fffffffu : (u32)n;
    u64 offset = dev9p_conv_offset(c, (off < 0) ? 0 : (u64)off);
    // LARDER-DESIGN 12.6: a write through an open that is not the file's holder
    // lands the holder's older bytes first and stops it staging. Every write
    // pins the file until it has landed and its drops are done, the holder's own
    // included (vote M26); one the holder stages holds the pin only while it
    // stages.
    struct wb_pin pin = { .linked = false };
    if (c->qid.type == 0) {
        int lr = wb_holder_flush(p->client, wb_key_of(p, c->qid.path), p, &pin, NULL);
        if (lr < 0) return (long)lr;
    }
    long r = dev9p_write_on(p, c, buf, count, offset);
    // A stream takes what it has room for, and one message carries only so much. A
    // write that may wait goes on until all is taken, as send(2) does; a datagram
    // goes whole or not at all.
    if ((c->qid.type & QTPOLL) && !(offset & P9_DATA_NOWAIT)) {
        u64 rest = (offset < P9_DATA_ASK ? 0 : offset) | P9_DATA_ASK | P9_DATA_REST;
        while (r > 0 && (u32)r < count) {
            long k = dev9p_write_on(p, c, (const u8 *)buf + r, count - (u32)r, rest);
            if (k <= 0) break;
            r += k;
        }
    }
    wb_unpin(&pin);
    return r;
}

static long dev9p_write_on(struct dev9p_priv *p, struct Spoor *c, const void *buf,
                           u32 count, u64 offset) {
    // F1 write-behind (LARDER-DESIGN section 12): stage a small pure-append
    // write on an eligible priv instead of paying a wire RPC per bufio
    // chunk. wb_eligible is a fast-path hint (set pre-share at create/
    // OTRUNC, never cleared; staging stops by dropping the anchor) -- every
    // real decision re-runs under wb_lock inside.
    if (p->wb_eligible) {
        long staged = wb_write_prepare(p, c, count, offset, (const u8 *)buf);
        if (staged != 0) return staged;
    }
    u32 accepted = 0;
    struct room_try room = room_try_begin(p);
    int rc;
    do rc = p9_client_write(p->client, p->fid, offset, count,
                            (const u8 *)buf, &accepted);
    while (room_try_again(&room, &rc));
    // #3 (Area F errno-rollout): propagate the real Stratum ecode instead of
    // collapsing to -1. p9_client_write returns -(T_E_*) on an Rlerror (e.g.
    // -T_E_NOSPC, -T_E_IO) or -P9_E_IO on transport death, with P9_E_* ==
    // T_E_* == POSIX, so rc is already a valid -errno in [-4095,-1] --
    // sys_write_for_proc propagates it and userspace sees the precise errno
    // (ENOSPC/EACCES/...) instead of the pre-#3 generic -1, which the
    // pouch/native boundary decodes to EIO (NOT EPERM -- errno.h forbids a
    // handler returning -T_E_PERM=1). One residual: a server EPERM (Rlerror
    // ecode==1) collides with the -1 generic sentinel -> EIO; conveying it
    // needs a wider channel (the ER-rollout's job).
    //
    // A failed write may have landed: a reply this thread never read (a death),
    // or a count past the request. As a failed flush does, drop what the file's
    // entries said; the range is unknown, so all its pages go.
    if (rc != 0) {
        larder_attr_invalidate(&p->client->larder, c->qid.path);
        larder_page_invalidate(&p->client->larder, c->qid.path);
        return (long)rc;
    }
    // L1c/L1e invalidate (fs_cache.tla OwnWrite): the file's attrs (size/mtime/
    // cvers) AND its content changed. Drop its cached attr entry AND the pages
    // the write actually TOUCHED (G1b range-scoped: [offset, offset+accepted)).
    // Pages outside the range keep serving -- an own page's untouched bytes are
    // still the file's current content (single-writer), and a cvers page misses
    // at the next revalidation exactly as if dropped. The buildid-pwrite class
    // (a ~100-byte in-place patch on a just-flushed archive) must not nuke the
    // whole file's freshly-populated pages. A zero-accepted write keeps the
    // conservative whole-file drop (nothing is known about what landed).
    larder_attr_invalidate(&p->client->larder, c->qid.path);
    if (accepted > 0) {
        larder_page_invalidate_range(&p->client->larder, c->qid.path,
                                     offset / LARDER_PAGE_SIZE,
                                     (offset + (u64)accepted - 1u) /
                                         LARDER_PAGE_SIZE);
    } else {
        larder_page_invalidate(&p->client->larder, c->qid.path);
    }
    // F1 write-behind: a completed write-through advances the append anchor
    // so a subsequent cursor write can stage again.
    if (p->wb_eligible) wb_note_through(p, offset, accepted);
    return (long)accepted;
}

// Weft-6b-2 data drive: a large SYS_WRITE whose buffer points INTO a weft-bound
// /net data fd's shared ring moves zero-copy -- the kernel validates the
// descriptor against the flow's private ring view (the I-30 validator-once) and
// issues Tweftio(WRITE); netd reads the ring IN PLACE + replies the moved-byte
// count. Returns 1 if handled (the weft path was taken; *accepted set), 0 if NOT
// a weft write (the caller falls back to the byte-copy path -- small payload,
// not weft-bound, or a buffer outside the ring), or the negative errno: the
// server's own, as for a Twrite (netd answers EPIPE on a connection that sends no
// more), or -T_E_IO for a dead session or a count past the request.
// NOT the byte-copy path: the payload is already in the shared ring (the native
// client wrote it there), so nothing is copied through the 9P body.
int dev9p_weft_try_write(struct Spoor *spoor, u64 ubuf_va, u32 len, u32 *accepted) {
    struct dev9p_priv *p = priv_of(spoor);
    if (!p) return 0;                                   // not dev9p -> byte-copy
    struct weft_binding *b = __atomic_load_n(&p->weft, __ATOMIC_ACQUIRE);
    if (!b) return 0;                                   // not weft-bound -> byte-copy
    if (!weft_should_ring(len)) return 0;               // below the hybrid threshold
    u32 off = 0;
    if (weft_binding_validate_rw(b, ubuf_va, len, &off) != 0)
        return 0;                                       // buffer not in the ring -> byte-copy
    u32 got = 0;
    int e = p9_client_weftio(p->client, p->fid, off, len, WEFT_DIR_WRITE, &got);
    if (e != 0) return dev9p_wire_errno(e);
    if (accepted) *accepted = got;
    return 1;                                           // handled zero-copy
}

// Weft-6b-3 data drive (RX): a large SYS_READ whose buffer points INTO a
// weft-bound /net data fd's shared ring recvs zero-copy -- the kernel validates
// the destination descriptor against the flow's private ring view (the I-30
// validator-once) and issues Tweftio(READ); netd recvs from the socket IN PLACE
// into the ring + replies the recv'd byte count. Returns 1 if handled (*got set),
// 0 if NOT a weft read (the caller falls back to the byte-copy path -- small
// payload, not weft-bound, or a buffer outside the ring), or the negative errno,
// as dev9p_weft_try_write. NOT the byte-copy path: netd writes the bytes directly into the guest's
// shared ring, so nothing is copied back through the 9P body OR the SYS_READ
// scratch -- the SYS_READ handler does NO uaccess_store on this path.
int dev9p_weft_try_read(struct Spoor *spoor, u64 ubuf_va, u32 len, u32 *got) {
    struct dev9p_priv *p = priv_of(spoor);
    if (!p) return 0;                                   // not dev9p -> byte-copy
    struct weft_binding *b = __atomic_load_n(&p->weft, __ATOMIC_ACQUIRE);
    if (!b) return 0;                                   // not weft-bound -> byte-copy
    if (!weft_should_ring(len)) return 0;               // below the hybrid threshold
    u32 off = 0;
    if (weft_binding_validate_rw(b, ubuf_va, len, &off) != 0)
        return 0;                                       // buffer not in the ring -> byte-copy
    u32 n = 0;
    int e = p9_client_weftio(p->client, p->fid, off, len, WEFT_DIR_READ, &n);
    if (e != 0) return dev9p_wire_errno(e);
    if (got) *got = n;
    return 1;                                           // handled zero-copy
}

static long dev9p_bwrite(struct Spoor *c, struct Block *bp, s64 off) {
    (void)c; (void)bp; (void)off;
    return -1;
}

static int fsync_fid(const struct dev9p_priv *p, u32 fid, u32 datasync) {
    struct room_try room = room_try_begin(p);
    int rc;
    do rc = p9_client_fsync(p->client, fid, datasync);
    while (room_try_again(&room, &rc));
    return rc;
}

// Durability barrier -> Stratum Tsync (FS-mutation foundation; section 9.2).
static int dev9p_fsync(struct Spoor *c, u32 datasync) {
    struct dev9p_priv *p = priv_of(c);
    if (!p) return -1;
    // LARDER-DESIGN 12.6: fsync through any open writes back what the file's
    // holder holds, as fsync on any descriptor writes the file's dirty pages, and
    // a refusal of that writeback is this fsync's answer too (vote M25); the
    // holder keeps its latch for its own report.
    int refused = 0;
    if (c->qid.type == 0) {
        int lr = wb_holder_flush(p->client, wb_key_of(p, c->qid.path), p, NULL, &refused);
        if (lr < 0) return lr;
        wb_test_window(DEV9P_WINDOW_REPORT);
    }
    // F1 write-behind: flush the staged run FIRST -- fsync is the reliable
    // error channel (the voted NFS model), so a latched flush error
    // surfaces here even when the run itself is already gone; a live run
    // flushes synchronously (a concurrent duplicate flusher is idempotent).
    // It is written back before any loss is told, as Linux writes back before
    // it reports (12.6); a told loss skips only the Tfsync.
    int fe = 0;
    if (p->wb_eligible) {
        spin_lock(&p->wb_lock);
        if (p->wb_err)
            fe = -(p->wb_err);
        else if (p->wb_len || p->wb_flushers)
            // A live run flushes; a run-less in-flight flush (another
            // party's, not yet retired) is WAITED for inside -- fsync's
            // contract needs those bytes durable before the Tfsync.
            fe = wb_flush_locked(p, c->qid.path);
        wb_unlock(p);
        // A flush a caught note cancelled or a death cut short lost nothing:
        // the run stays held, and nothing is told.
        if (fe != 0 && (wb_note_cancelled(fe) || thread_die_pending(current_thread())))
            return fe;
    }
    if (c->qid.type == 0) {
        // Every run of the file lost since this open was last told, once (votes
        // M27, M30a): a refusal the leg or this open's own flush met was
        // recorded before either saw it, so the report catches this open up past
        // it too, the holder's own included. The leg's refusal is the answer
        // even when its record has been evicted meanwhile.
        int lost = wb_loss_report(p, wb_key_of(p, c->qid.path));
        if (refused != 0) return refused;
        if (lost != 0) return lost;
    }
    if (fe != 0) return fe;
    // FID-LIFECYCLE cached-open: a read-only open reaches here (fsync takes
    // either right, vote M22). Nothing is staged and no fid is opened, but the
    // server may hold the file's content uncommitted, so the Tfsync goes on the
    // fid its fstat and wstat address: a strict open's kept fid, or the one a
    // loose open binds now. A cached open exists only on a server that walks
    // with Twalkgetattr (Stratum), whose Tfsync takes an unopened fid and
    // commits the whole pool whichever fid carries it. So a loose open whose
    // name no longer reaches the file (renamed or unlinked since) still syncs,
    // as POSIX fsync on such a descriptor does: through the start it kept.
    if (p->cached_open) {
        int br = co_bind(p);
        struct dev9p_priv *sp = p->co_start ? priv_of(p->co_start) : NULL;
        if (br == -T_E_STALE && sp) return fsync_fid(p, sp->fid, datasync);
        if (br != 0) return br;
        return fsync_fid(p, lock_fid(p), datasync);
    }
    // Area-F errno rollout (the slot the #3 pass missed): propagate the real
    // ecode -- p9_client_fsync returns 0 or -(T_E_*)/-P9_E_IO, already a valid
    // -errno in [-4095,-1]. Collapsing to -1 masked the underlying failure
    // (the post-go-build fsync cascade read as a meaningless EPERM).
    return fsync_fid(p, p->fid, datasync);
}

// What a Loom FSYNC whose Tfsync succeeded is told (LARDER-DESIGN 12.6, vote
// M32): the file's lost runs since this open was last told, once. The ring
// lands nothing first. Under the client's lock: the report's lock is a leaf.
static int dev9p_fsync_report(struct Spoor *c) {
    struct dev9p_priv *p = priv_of(c);
    if (!p || c->qid.type != 0) return 0;
    return wb_loss_report(p, wb_key_of(p, c->qid.path));
}

// Directory enumeration -> Stratum Treaddir. Returns the raw 9P2000.L dirent
// byte stream into buf at the Spoor's offset; the caller advances `off` (the
// SYS_READDIR handler passes c->offset and bumps it). Mirrors dev9p_read's
// count/offset clamping.
// =============================================================================
// B-3h file locks (ARCH 9.6.11). The server's table holds every lock; these
// forward to it as Tlock / Tgetlock and keep the client's caches honest around
// them (lock-to-unlock consistency).
// =============================================================================

_Static_assert(SYS_FILE_LOCK_RD == P9_LOCK_TYPE_RDLCK &&
               SYS_FILE_LOCK_WR == P9_LOCK_TYPE_WRLCK &&
               SYS_FILE_LOCK_UN == P9_LOCK_TYPE_UNLCK,
               "the SYS_FILE_LOCK types cross the wire unchanged");

// A server that does not serve Tlock answers ENOSYS or EOPNOTSUPP: it has no
// lock for us, which is ENOLCK (as NFS without its lock daemon).
static int lock_wire_errno(int rc) {
    rc = dev9p_wire_errno(rc);
    if (rc == -T_E_NOSYS || rc == -T_E_OPNOTSUPP) return -T_E_NOLCK;
    return rc;
}

// Tlock's client_id (operator vote 38). A take names the taking Proc's principal,
// in decimal, and the server counts the take's records against it; the kernel
// composes it, so a Proc cannot spend another identity's share. Every other
// request on the fid names what its latest take named, so a server keying owners
// by proc_id and client_id sees one owner, whichever thread sends the unlock. A
// caped server's ids are not ours and it learns none (IDENTITY-DESIGN 3.2).
#define LOCK_CLIENT_ID_MAX 10   // UINT32_MAX in decimal

static u32 lock_taker(const struct dev9p_priv *p) {
    struct Thread *t = current_thread();
    if (p->client->cape || !t || !t->proc) return PRINCIPAL_INVALID;
    return t->proc->principal_id;
}

static u32 lock_named(const struct dev9p_priv *p) {
    return __atomic_load_n(&p->lock_principal, __ATOMIC_RELAXED);
}

// A lock may stand: the name goes first, for the close that exchanges the flag.
static void lock_note_granted(struct dev9p_priv *p, u32 who) {
    __atomic_store_n(&p->lock_principal, who, __ATOMIC_RELAXED);
    __atomic_store_n(&p->lock_granted, true, __ATOMIC_SEQ_CST);
}

static u16 lock_client_id(u32 who, char out[LOCK_CLIENT_ID_MAX]) {
    if (who == PRINCIPAL_INVALID) return 0;
    u32 v = who;
    u16 n = 0;
    do {
        n++;
    } while ((v /= 10) != 0);
    v = who;
    for (u16 i = n; i > 0; i--) {
        out[i - 1] = (char)('0' + v % 10);
        v /= 10;
    }
    return n;
}

// Give up every lock the open's fid holds, naming what its latest take named.
static int lock_release_all(struct dev9p_priv *p) {
    u8   status = P9_LOCK_ERROR;
    char cid[LOCK_CLIENT_ID_MAX];
    u16  cid_len = lock_client_id(lock_named(p), cid);
    return p9_client_lock(p->client, lock_fid(p), P9_LOCK_TYPE_UNLCK, 0, 0, 0,
                          (const u8 *)cid, cid_len, &status);
}

// The flush a release owes when its thread may not wait, queued alone on the
// session's closer, and for a last close that leaves c alive the unlock after
// it. The job holds c, so c's fid stays bound until it has run.
struct dev9p_lock_flush_job {
    struct p9_close_job job;     // first: the closer hands back this pointer
    struct Spoor       *c;
    bool                release_locks;
    bool                staged;  // a run or a flush stood when this was queued
};

static int dev9p_lock_flush_job_run(struct p9_close_job *job,
                                    struct p9_client *cl, u32 fid) {
    (void)cl;
    (void)fid;
    struct dev9p_lock_flush_job *j = (struct dev9p_lock_flush_job *)job;
    struct Spoor *c = j->c;
    struct dev9p_priv *p = priv_of(c);
    if (!p) return 0;
    int rc = 0;
    spin_lock(&p->wb_lock);
    // What stood when this was queued, not what stands now: a flush can retire
    // before the closer gets here, and that flush installed its pages and left any
    // failure on the latch, which wb_flush_locked answers with. Whoever lost the run
    // past the open's last close has told it (wb_unlock).
    if (j->staged)
        rc = wb_flush_locked(p, c->qid.path);
    wb_release_dead_locked(p);       // a no-op while the anchor stands
    bool gone = p->wb_len == 0 && p->wb_flushers == 0;
    // The run that stood has landed or is lost: a closer takes no note, does not die, and
    // waits for no room (p9_attached_closes_owed). One begun since was passed over by the
    // ager for the mark, so it hears of it here.
    p->wb_aging = false;
    bool later = p->wb_len != 0;
    wb_unlock(p);
    if (later) wb_ager_arm();
    if (!j->release_locks) return rc;
    // Past the last close nothing stages again, so with its run gone the open
    // leaves the registry now, not at its last reference (12.6): another open
    // may hold the file meanwhile. This job's reference keeps p alive.
    if (gone) wb_unregister(p);

    // Past the last close. A flush that stood at that close installed its pages as the
    // open's: they go too, as the hand-off's do (dev9p_close_job_run). One that starts
    // later finds the anchor gone and installs nothing.
    if (j->staged) {
        larder_attr_invalidate(&p->client->larder, c->qid.path);
        larder_page_invalidate(&p->client->larder, c->qid.path);
    }
    // A closer never dies, so its unlock is sent. A refusal is the server's answer,
    // as at the close: Stratum's ESTALE for a file unlinked under the lock holds
    // nothing.
    if (__atomic_exchange_n(&p->lock_granted, false, __ATOMIC_SEQ_CST))
        (void)lock_release_all(p);
    return rc;
}

static void dev9p_lock_flush_job_release(struct p9_close_job *job) {
    struct dev9p_lock_flush_job *j = (struct dev9p_lock_flush_job *)job;
    spoor_clunk(j->c);
    kfree(j);
}

// Queue that job, with a reference of the caller's to c. 0, or a negative errno with
// nothing queued and the reference still the caller's.
static int lock_flush_give(struct dev9p_priv *p, struct Spoor *c,
                           bool release_locks, bool staged) {
    if (!p->attached_owner) return -T_E_IO;     // a test's bare client
    struct dev9p_lock_flush_job *j = kmalloc(sizeof(*j), 0);
    if (!j) return -T_E_NOMEM;
    j->job.run       = dev9p_lock_flush_job_run;
    j->job.release   = dev9p_lock_flush_job_release;
    j->job.queued    = false;
    j->c             = c;
    j->release_locks = release_locks;
    j->staged        = staged;
    if (p9_attached_defer_close(p->attached_owner, P9_NOFID, &j->job) != 0) {
        kfree(j);
        return -T_E_NOMEM;
    }
    return 0;
}

// The flush, if one is owed, and the unlock, for a caller that keeps its reference.
static int dev9p_unlock_queue(struct dev9p_priv *p, struct Spoor *c, bool staged) {
    spoor_ref(c);
    int rc = lock_flush_give(p, c, /*release_locks=*/true, staged);
    if (rc != 0) spoor_clunk(c);       // never the last
    return rc;
}

#ifdef KERNEL_TESTS
// A flush of c's run by a closer, as the ager and a dying thread's close queue one.
int dev9p_wb_queue_for_test(struct Spoor *c) {
    spoor_ref(c);
    int rc = lock_flush_give(priv_of(c), c, /*release_locks=*/false, /*staged=*/true);
    if (rc != 0) spoor_clunk(c);
    return rc;
}
#endif // KERNEL_TESTS

static u64 g_wb_queue_waits;           // looks again for a run on its way to a closer

#ifdef KERNEL_TESTS
u64 dev9p_wb_queue_waits(void) {
    return __atomic_load_n(&g_wb_queue_waits, __ATOMIC_RELAXED);
}
#endif // KERNEL_TESTS

// The newest of the file's other holders registered before *lim whose run no closer has,
// with a reference for the caller, and *lim behind it. NULL at the end; or with *soon, at
// a run on its way to the queue, where the next look begins.
static __attribute__((noinline)) struct Spoor *
wb_holder_due(struct dev9p_priv *self, u64 path, u64 *lim, bool *soon) {
    struct p9_client *cl = self->client;
    struct dev9p_fkey k = wb_key_of(self, path);
    struct wb_reg_bucket *b = wb_reg_bucket_of(cl, path);
    struct Spoor *due = NULL;
    *soon = false;
    spin_lock(&b->lock);
    for (struct dev9p_wb_reg *e = b->head; e; e = e->next) {
        if (e->seq >= *lim || e->cl != cl || !wb_same(k, e->path, e->has_gen, e->gen))
            continue;
        struct dev9p_priv *h = e->holder;
        if (h == self) continue;
        if (h) {
            spin_lock(&h->wb_lock);
            bool held = h->wb_len || h->wb_flushers;
            wb_unlock(h);
            if (!held) continue;
            if (spoor_tryref(h->wb_spoor)) {
                due  = h->wb_spoor;
                *lim = e->seq;
                break;
            }
        } else if (!e->job || wb_job_queued(e)) {
            continue;
        }
        *soon = true;
        *lim  = e->seq + 1u;
        break;
    }
    spin_unlock(&b->lock);
    return due;
}

// c's held run goes to the session's closer, and the caller's reference with it. False
// where there is no memory for that: the run is lost and told, and the reference is still
// the caller's.
static __attribute__((noinline)) bool wb_holder_give(struct Spoor *c, u64 path) {
    struct dev9p_priv *h = priv_of(c);
    if (lock_flush_give(h, c, /*release_locks=*/false, /*staged=*/true) == 0) return true;
    spin_lock(&h->wb_lock);
    if (h->wb_len && !h->wb_flushers) wb_run_lost_locked(h, path, -T_E_IO);
    wb_unlock(h);
    return false;
}

// For a thread that a death has reached and that is about to leave a closer the release
// of a lock on self's file: the closer lands the file's held runs first, whichever open
// has them, since it serves a session in order (FID-LIFECYCLE section 9). It has self's
// own run with self's close, and what stands in the session's queue is ahead.
//
// An open past its last reference hands its run on itself, on another thread, and may not
// have got so far: this looks again until that job stands in the queue. It is a matter of
// that thread's few steps in dev9p_close, which wait for nobody, this thread included: an
// open with a run shares its file's name with no other holder, so it never waits here.
//
// A run there is no memory to queue is lost and told, as one the server refuses: a release
// cannot be refused, and must not pass it. (The ager may have queued a flush of it already,
// or be about to: its mark does not say which.) One in the air is out of reach: this thread
// may not wait for it, and what its flusher has not sent yet can land behind the release.
// The reference may be the last by now, whose close ends there for the same reason.
//
// One holder at a time, and nothing of the look or of the queueing on the stack when its
// reference goes: that close is a second one below the caller's.
static __attribute__((noinline)) void wb_holders_queue(struct dev9p_priv *self, u64 path) {
    if (!self->client->loose) return;
    u64  lim  = ~0ull;      // the entries not yet passed registered before this
    bool soon = false;      // a run on its way to the queue
    for (;;) {
        struct Spoor *c = wb_holder_due(self, path, &lim, &soon);
        if (c) {
            if (!wb_holder_give(c, path)) spoor_clunk(c);
        } else if (soon) {
            __atomic_fetch_add(&g_wb_queue_waits, 1u, __ATOMIC_RELAXED);
            if (!sched_yield_hint()) __asm__ __volatile__("yield" ::: "memory");
        } else {
            return;
        }
    }
}

// =============================================================================
// The ager (LARDER-DESIGN 12.7): a held run is flushed DEV9P_WB_AGE_NS after its
// first byte came, whether or not anybody looks at the file.
// =============================================================================

// Set by whoever begins a run, once that run is visible; cleared by the ager
// before it looks. A look takes the bucket's lock and each holder's wb_lock, so of
// a run and a look one sees the other: the look finds the run, or the run began
// behind the look's locks and finds the flag clear.
static bool          g_wb_armed;
static struct Rendez g_wb_ager;        // starts zeroed, as rendez_init leaves it

static void wb_ager_arm(void) {
    if (__atomic_load_n(&g_wb_armed, __ATOMIC_ACQUIRE)) return;
    if (!__atomic_exchange_n(&g_wb_armed, true, __ATOMIC_ACQ_REL))
        (void)wakeup(&g_wb_ager);
}

static int wb_ager_armed_cond(void *arg) {
    (void)arg;
    return __atomic_load_n(&g_wb_armed, __ATOMIC_ACQUIRE) ? 1 : 0;
}

// Have each run that is old enough at `now` flushed by its session's closer, so
// this never waits for a server. When to look again, or 0 with nothing held that
// is not on its way.
static u64 wb_sweep(u64 now) {
    u64 next = 0;
    for (u32 i = 0; i < WB_REG_BUCKETS; i++) {
        struct wb_reg_bucket *b = &g_wb_reg[i];
        for (bool more = true; more;) {
            struct Spoor *due[WB_LEG_VISIT_MAX];
            u32 n = 0;
            more = false;
            spin_lock(&b->lock);
            for (struct dev9p_wb_reg *e = b->head; e; e = e->next) {
                struct dev9p_priv *h = e->holder;
                if (!h) continue;                        // a closer has the run already
                if (n == WB_LEG_VISIT_MAX) { more = true; break; }
                spin_lock(&h->wb_lock);
                u64  at  = h->wb_since + DEV9P_WB_AGE_NS;
                bool any = h->wb_len != 0 && !h->wb_aging;
                // On its way with somebody's flush. A caught note may yet end that one, so
                // the run is looked at again.
                if (h->wb_flushers != 0) at = now + DEV9P_WB_AGE_NS;
                bool old = any && at <= now;
                // A Spoor past its last reference is closing, and its close hands
                // the run on.
                if (old && !spoor_tryref(h->wb_spoor)) any = old = false;
                if (old) h->wb_aging = true;
                wb_unlock(h);
                if (old)                              due[n++] = h->wb_spoor;
                else if (any && (!next || at < next)) next = at;
            }
            spin_unlock(&b->lock);
            for (u32 k = 0; k < n; k++) {
                // The job takes the reference, so what may be the open's last clunk is
                // counted with the job (p9_attached_closes_wait).
                struct dev9p_priv *h = priv_of(due[k]);
                if (lock_flush_give(h, due[k], /*release_locks=*/false,
                                    /*staged=*/true) == 0) {
                    wb_test_window(DEV9P_WINDOW_GIVEN);
                    continue;
                }
                // No memory, or a test's bare client: a second later again.
                spin_lock(&h->wb_lock);
                h->wb_aging = false;
                wb_unlock(h);
                if (!next || now + DEV9P_WB_AGE_NS < next) next = now + DEV9P_WB_AGE_NS;
                more = false;                            // it would be found again now
                spoor_clunk(due[k]);   // may be the last reference: dev9p_close, which never waits
            }
        }
    }
    wb_test_window(DEV9P_WINDOW_SWEEP);
    return next;
}

// The flag, then the look: a run that begins behind the look's locks arms it again.
static u64 wb_ager_look(u64 now) {
    __atomic_store_n(&g_wb_armed, false, __ATOMIC_RELEASE);
    return wb_sweep(now);
}

// Sleep until something is held, then see it off: over when nothing is held that
// is not on its way.
static void wb_ager_turn(void) {
    (void)sleep(&g_wb_ager, wb_ager_armed_cond, NULL);
    for (;;) {
        u64 next = wb_ager_look(timer_now_ns());
        if (!next) return;
        (void)tsleep(&g_wb_ager, wb_never_cond, NULL, next);
    }
}

void dev9p_wb_ager_main(void) {
    for (;;) wb_ager_turn();
}

#ifdef KERNEL_TESTS
// The suite runs before the ager is made: a test's thread takes one turn in its place.
void dev9p_wb_ager_turn_for_test(void) { wb_ager_turn(); }

u64 dev9p_wb_sweep_for_test(u64 now) {
    return wb_ager_look(now);
}

u64 dev9p_wb_since_for_test(struct Spoor *c) {
    struct dev9p_priv *p = priv_of(c);
    if (!p) return 0;
    spin_lock(&p->wb_lock);
    u64 since = p->wb_len ? p->wb_since : 0;
    wb_unlock(p);
    return since;
}

bool dev9p_wb_ager_armed_for_test(void) { return wb_ager_armed_cond(NULL) != 0; }

void dev9p_wb_test_flight(struct Spoor *c, enum dev9p_flight what) {
    struct dev9p_priv *p = priv_of(c);
    if (!p) return;
    spin_lock(&p->wb_lock);
    if (what == DEV9P_FLIGHT_BEGINS) {
        p->wb_flushers++;
    } else {
        if (what != DEV9P_FLIGHT_GIVEN_UP) p->wb_base = p->wb_off + p->wb_len;
        if (what == DEV9P_FLIGHT_LANDS)    p->wb_len = 0;
        if (what == DEV9P_FLIGHT_NEXT) {
            p->wb_off   = p->wb_base;
            p->wb_since = timer_now_ns();
            p->wb_run++;
        } else {
            p->wb_flushers--;
        }
        p->wb_ended = true;
    }
    wb_unlock(p);
}
#endif // KERNEL_TESTS

// A loose cached open binds a fid on its first need, by walking the run that
// minted it again from the start it kept. It accepts only the same file: the
// same qid.path and generation, so a name that now means another file binds
// nothing, even at a reused inode number. A file renamed, unlinked or replaced
// since the open answers ESTALE, and the open keeps serving its snapshot. The
// names are a hint, checked and never trusted (I-33); the walk adds no authority
// the open did not have, since it can only reach the file already open.
// Installed once: a peer that installs one first wins, and the loser clunks its
// own.
static int co_bind(struct dev9p_priv *p) {
    if (lock_fid(p) != P9_NOFID) return 0;
    struct dev9p_priv *sp = p->co_start ? priv_of(p->co_start) : NULL;
    if (!sp || !p->co_names) return -T_E_STALE;
    int nname = p->co_nname;
    const u8 *names[P9_MAX_WALK];
    size_t lens[P9_MAX_WALK];
    const u8 *cur = p->co_names;
    for (int i = 0; i < nname; i++) {
        lens[i]  = (size_t)cur[0] | ((size_t)cur[1] << 8);
        names[i] = cur + 2;
        cur     += 2 + lens[i];
    }
    struct p9_attr *attrs = kmalloc(sizeof(struct p9_attr) * (size_t)nname, 0);
    if (!attrs) return -T_E_NOMEM;
    u32 nf = P9_NOFID;
    struct larder *l = &p->client->larder;
    u64 seq0 = larder_gen_snapshot(l);
    u16 nwqid = 0;
    struct p9_qid qids[P9_MAX_WALK];
    int rc = p9_client_walkgetattr(p->client, sp->fid, &nf,
                                   P9_GETATTR_BASIC | P9_GETATTR_GEN, (u16)nname,
                                   (const u8 *const *)names, lens, &nwqid, qids, attrs);
    if (rc != 0 || nwqid != (u16)nname) {   // nothing bound
        kfree(attrs);
        // ESTALE says the file moved, and a peer's ESTALE lets a take stand
        // while that peer keeps its snapshot. A wire that failed says nothing
        // about the file.
        if (rc == 0 || rc == -T_E_NOENT || rc == -T_E_NOTDIR || rc == -T_E_STALE)
            return -T_E_STALE;
        return dev9p_wire_errno(rc);
    }
    const struct p9_attr *leaf = &attrs[nname - 1];
    bool same = leaf->qid.path == p->co_stat.qid_path &&
                (leaf->valid & P9_GETATTR_GEN) && leaf->gen == p->lock_gen;
    // The stat a wstat judges next: the Larder may hold what another session has
    // since changed.
    if (same) {
        struct t_stat st;
        t_stat_from_p9_attr(&st, leaf, p->client);
        larder_attr_install(l, seq0, leaf->qid.path, leaf->qid.version, &st,
                            attr_gen_of(leaf));
    }
    kfree(attrs);
    if (!same) {
        dev9p_clunk_fid(p->client, p->attached_owner, nf);
        return -T_E_STALE;
    }
    u32 none = P9_NOFID;
    if (!__atomic_compare_exchange_n(&p->co_kfid, &none, nf, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        dev9p_clunk_fid(p->client, p->attached_owner, nf);
    return 0;
}

// A lock call answers what it can: ESTALE and EINTR as they are, and any other
// failure to reach the file as ENOLCK.
static int co_bind_lock_errno(int rc) {
    return (rc == -T_E_STALE || rc == -T_E_INTR) ? rc : -T_E_NOLCK;
}

// A cached open's reads leave the snapshot, which is the file as it was at
// open, for a zero-name clone of its fid opened for reading. Installed once: a
// peer that installs one first wins, and the loser clunks its own.
static int co_read_live(struct dev9p_priv *p) {
    if (!p->cached_open) return 0;    // its reads already go to the server
    if (__atomic_load_n(&p->co_rfid, __ATOMIC_ACQUIRE) != P9_NOFID) return 0;
    int br = co_bind(p);
    if (br != 0) return br;
    u32 nf = P9_NOFID;
    u16 nwqid = 0;
    struct p9_qid qids[P9_MAX_WALK];
    int rc = p9_client_walk(p->client, lock_fid(p), &nf, 0, NULL, NULL, &nwqid, qids);
    if (rc != 0) return lock_wire_errno(rc);    // nothing bound
    struct p9_qid qid;
    u32 iounit = 0;
    rc = p9_client_lopen(p->client, nf, 0u /* O_RDONLY */, &qid, &iounit);
    if (rc != 0) {
        dev9p_clunk_fid(p->client, p->attached_owner, nf);
        return lock_wire_errno(rc);
    }
    u32 none = P9_NOFID;
    if (!__atomic_compare_exchange_n(&p->co_rfid, &none, nf, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        dev9p_clunk_fid(p->client, p->attached_owner, nf);
    return 0;
}

// Before a take, on each open of the file its Proc has: from now on c reads what the server
// holds. The take it refuses answers what a lock call can: a refusal of the server's is
// ENOLCK.
static int dev9p_lock_sync(struct Spoor *c) {
    struct dev9p_priv *p = priv_of(c);
    if (!p) return 0;
    int rc = co_read_live(p);
    if (rc == 0 || rc == -T_E_STALE || rc == -T_E_INTR) return rc;
    return -T_E_NOLCK;
}

// c's last descriptor has closed, on the closing thread, which may wait for its
// server (ARCH 7.9.1, 9.6.11). The close returns with c's run landed and the
// lock c holds released, though a map or a mount may keep c alive for much
// longer. A clunk releases a fid's locks too, but it never waits and a server's
// workers need not serve it before the request that follows, so the unlock is
// sent after the flush returns, and waited on. It follows what the file's other
// opens hold as well (dev9p_lock). Nothing stages after this: a write through
// what keeps c alive goes straight through.
//
// Where the session's closer has a run of the file already, the unlock is queued behind
// it, and the close waits for the closer to have sent both. That wait gives up where the
// queue stands behind closers that all wait on silent servers and there is no memory for
// another (p9_attached_closes_wait): the lock is given up later then, behind the run, and
// an exit goes on to give its memory back.
//
// A thread that may not wait (a death reached it, or reaches it here) cannot
// send. With nothing else holding c, its last reference follows at once and
// hands the run to a closer with the clunk, which releases the locks. With a
// holder that might never let go (a map's reference, the image cache's keep), a
// closer does the flush and the unlock now. Either way the closer has the runs of
// the file's other opens first (wb_holders_queue), and c's own stays in the
// holder registry until it lands (LARDER-DESIGN 12.6): c stays registered while
// staged, and the clunk's job takes c's place. So does the run of an open with no
// lock that the server has no room for: a closer can still land it.
//
// Reads the grant after spoor_fd_drop, as a lock call reads spoor_fd_open after
// storing it: a grant this close misses, that call sees it missed.
static int dev9p_fd_close(struct Spoor *c, bool heard) {
    struct dev9p_priv *p = priv_of(c);
    if (!p) return 0;
    int  rc     = 0;
    bool staged = false;
    if (p->wb_eligible) {
        spin_lock(&p->wb_lock);
        if (close_may_wait())
            (void)wb_flush_run_locked(p, c->qid.path, WB_ANY_RUN,
                                      /*keep=*/!__atomic_load_n(&p->lock_granted, __ATOMIC_SEQ_CST));
        p->wb_known  = false;
        staged       = p->wb_len || p->wb_flushers;
        // A loss is what the latch says, not what ended this thread's wait: a kill may, with
        // the run landed by somebody else's flush meanwhile. While one stands there is none
        // yet, and whoever loses it reports (wb_unlock).
        if (!staged) rc = -(p->wb_err);
        p->wb_closed = true;
        wb_release_dead_locked(p);
        wb_unlock(p);
        // Nothing is held and nothing stages after this: another open may hold
        // the file now (12.6).
        if (!staged) wb_unregister(p);
    }
    // The run has gone, write() said those bytes were written, and this answer
    // reaches no program: an exit's close, or a thread that never returns to EL0.
    // The file's other opens hear it at their next fsync: it was recorded at its
    // refusal (vote M30a). A latch a write or an fsync already returned prints
    // again, which costs a line.
    if (rc != 0 && (!heard || !close_may_wait()) &&
        p9_client_fid_held(p->client, p->fid))
        p9_close_job_lost(p->fid, rc);

    // The server never applied an unlock that a caught note's flush cancelled (the
    // mark, not the value: a server may answer Rlerror(EINTR) itself). On a fid the
    // session still holds it stays owed, as does one a death cut short, sent or not,
    // for the clunk or a closer. Any other answer, a refusal among them, is the
    // server's.
    bool granted = __atomic_exchange_n(&p->lock_granted, false, __ATOMIC_SEQ_CST);
    int  wr      = -T_E_IO;
    u64  nap     = WB_LEG_WAIT_NS_MIN;
    while (granted && close_may_wait()) {
        wr = wb_holders_land(p->client, wb_key_of(p, c->qid.path), p, NULL, NULL, WB_LAND_CLOSE);
        if (wr != -T_E_AGAIN) break;
        __atomic_store_n(&p->lock_granted, true, __ATOMIC_SEQ_CST);
        if (dev9p_unlock_queue(p, c, staged) == 0) {
            struct p9_attached *a = p->attached_owner;
            (void)p9_attached_closes_wait(a, p9_attached_closes_owed(a));
            return rc;
        }
        (void)__atomic_exchange_n(&p->lock_granted, false, __ATOMIC_SEQ_CST);
        // No memory for that job, and c's clunk must not pass the run: look again.
        (void)wb_leg_wait(&nap);
        wr = -T_E_IO;
    }
    if (wr >= 0) {
        int lr = lock_release_all(p);
        granted = (wb_note_cancelled(lr) && p9_client_fid_held(p->client, lock_fid(p))) ||
                  !close_may_wait();
    }
    if (!staged && !granted) return rc;

    if (granted) __atomic_store_n(&p->lock_granted, true, __ATOMIC_SEQ_CST);
    // An attach root's clunk never comes: the session owns its fid. A job that
    // cannot be had for memory leaves the locks until the last reference.
    if (spoor_others_hold(c) || (!p->fid_owned && !p->cached_open)) {
        if (granted && !close_may_wait()) wb_holders_queue(p, c->qid.path);
        int qr = dev9p_unlock_queue(p, c, staged);
        if (qr == -T_E_NOMEM && granted &&
            p9_client_fid_held(p->client, lock_fid(p)))
            p9_close_unlock_lost(lock_fid(p), qr);
    }
    return rc;
}

static int dev9p_lock(struct Spoor *c, u32 type, u64 start, u64 len,
                      struct t_file_lock *test) {
    struct dev9p_priv *p = priv_of(c);
    if (!p) return -T_E_NOLCK;
    // A strict cached open locks on its kept fid, which names the file as the
    // open's own owner. A loose one binds that fid now; if it bound none, it
    // holds no lock to release.
    if (p->cached_open) {
        if (type == SYS_FILE_LOCK_UN && !test && lock_fid(p) == P9_NOFID) return 0;
        int br = co_bind(p);
        if (br != 0) return co_bind_lock_errno(br);
    }
    u32 fid = lock_fid(p);
    if (fid == P9_NOFID) return -T_E_NOLCK;

    if (test) {
        struct p9_getlock gl;
        char cid[LOCK_CLIENT_ID_MAX];
        u16  cid_len = lock_client_id(lock_named(p), cid);
        int rc = p9_client_getlock(p->client, fid, (u8)type, start, len,
                                   (const u8 *)cid, cid_len, &gl);
        if (rc != 0) return lock_wire_errno(rc);
        if (gl.type == P9_LOCK_TYPE_UNLCK) {
            test->type  = SYS_FILE_LOCK_UN;
            test->start = start;
            test->len   = len;
        } else if (gl.type == P9_LOCK_TYPE_RDLCK || gl.type == P9_LOCK_TYPE_WRLCK) {
            test->type  = gl.type;
            test->start = gl.start;
            test->len   = gl.length;
        } else {
            return -T_E_IO;    // no such lock type: the server is not speaking 9P2000.L
        }
        test->pid = -1;
        return 0;
    }

    // Every set-lock lands the file's held writes first, whichever open of the session
    // has them: an unlock gives its range up, and a write lock converted to a read lock
    // admits readers. Linux's NFS client syncs the file's whole mapping before any setlk,
    // for the same reason. The bytes a Proc wrote under its lock need not be with a
    // descriptor of its own any more: a child may have the writer's, or its last close may
    // be under way on a sibling, or have left them to a closer. A caught note that
    // cancelled the flush cancels the call before the server is asked anything; the run
    // stays staged, and under SA_RESTART the call runs again. A take for whose run the
    // server has no room is refused. An unlock is not, and that run is lost to it; but an
    // unlock whose owner took no lock gives nothing up, needs no right on the file, and
    // costs nobody a byte: it goes ahead of a run that stays held. Any other failure is
    // latched on its open, and the lock goes ahead.
    const bool take  = type != SYS_FILE_LOCK_UN;
    const bool gives = !take && __atomic_load_n(&p->lock_granted, __ATOMIC_SEQ_CST);
    int wr = wb_holders_land(p->client, wb_key_of(p, c->qid.path), NULL, NULL, NULL,
                             gives ? WB_LAND_LAST_TRY : WB_LAND_KEEP);
    if (wr == -T_E_NOSPC && take) return -T_E_NOLCK;
    if (wr < 0 && wr != -T_E_NOSPC) return wr;

    u32  who = type == SYS_FILE_LOCK_UN ? lock_named(p) : lock_taker(p);
    char cid[LOCK_CLIENT_ID_MAX];
    u16  cid_len = lock_client_id(who, cid);
    u8 status = P9_LOCK_ERROR;
    int rc = p9_client_lock(p->client, fid, (u8)type, 0, start, len,
                            (const u8 *)cid, cid_len, &status);
    if (rc != 0) {
        // A death abandons the take with its outcome unknown, and the server may
        // have granted it. An extra unlock costs a round trip. EINTR is flush(5)'s
        // answer: never applied.
        if (rc == -P9_E_IO && type != SYS_FILE_LOCK_UN)
            lock_note_granted(p, who);
        return lock_wire_errno(rc);
    }
    if (status == P9_LOCK_BLOCKED && type != SYS_FILE_LOCK_UN) return -T_E_AGAIN;
    if (status != P9_LOCK_SUCCESS) return -T_E_NOLCK;   // ERROR, GRACE, or no status 9P defines

    if (type != SYS_FILE_LOCK_UN) {
        lock_note_granted(p, who);
        // The last holder's writes are on the server: read them from there.
        // The invalidates log this qid, so a fill already in flight from before
        // the grant is dropped rather than installed after it.
        larder_attr_invalidate(&p->client->larder, c->qid.path);
        larder_page_invalidate(&p->client->larder, c->qid.path);
    }
    return 0;
}

// A second owner on c's file: a zero-name clone of c's fid (the server admits
// the clone of an open fid; ARCH 9.6.11; a cached open's kept fid is
// unopened). Unopened, never published.
static struct Spoor *dev9p_lock_owner(struct Spoor *c, int *err) {
    *err = -T_E_NOLCK;
    struct dev9p_priv *p = priv_of(c);
    if (!p) return NULL;
    if (p->cached_open) {
        int br = co_bind(p);
        if (br != 0) { *err = co_bind_lock_errno(br); return NULL; }
    }
    u32 fid = lock_fid(p);
    if (fid == P9_NOFID) return NULL;

    struct Spoor *nc = spoor_clone(c);
    if (!nc) return NULL;
    struct dev9p_priv *np = NULL;
    u32 nf = P9_NOFID;
    u16 nwqid = 0;
    struct p9_qid qids[P9_MAX_WALK];
    int rc = p9_client_walk(p->client, fid, &nf, 0, NULL, NULL, &nwqid, qids);
    if (rc == 0) {
        np = priv_alloc(p->client, nf, /*fid_owned=*/true, p->attached_owner);
        if (!np) dev9p_clunk_fid(p->client, p->attached_owner, nf);
    } else {
        *err = co_bind_lock_errno(lock_wire_errno(rc));
    }
    if (!np) {
        nc->aux = NULL;    // still c's shallow copy: never close through it
        spoor_unref(nc);
        return NULL;
    }
    np->fid_locks = true;
    // A clone names its source's file: the identity carries over, read before its
    // generation (the acquire orders the gen load after it).
    u8 ident = __atomic_load_n(&p->lock_ident, __ATOMIC_ACQUIRE);
    __atomic_store_n(&np->lock_gen, __atomic_load_n(&p->lock_gen, __ATOMIC_RELAXED),
                     __ATOMIC_RELAXED);
    __atomic_store_n(&np->lock_ident, ident, __ATOMIC_RELEASE);
    np->wb_gen  = p->wb_gen;
    np->wb_name = p->wb_name;
    nc->aux = np;
    return nc;
}

// One file of one server: the same session, qid.path and, when both fids have
// learned it, inode generation. Stratum keeps an unlinked file for a fid that has
// it open, and for nothing else: a fid that only walked there, or serves a cached
// open, answers ESTALE when the file dies, and the next file created can
// take its inode number. Two live fids with one qid.path name one file, but a
// dead file's fid shares the number with its successor, and only the
// generation tells them apart. A fid that has not learned it matches by number
// (dev9p_lock_ident says when the generation must be learned first).
static bool dev9p_lock_same_file(struct Spoor *a, struct Spoor *b) {
    struct dev9p_priv *pa = priv_of(a);
    struct dev9p_priv *pb = priv_of(b);
    if (!pa || !pb || pa->client != pb->client || a->qid.path != b->qid.path)
        return false;
    if (__atomic_load_n(&pa->lock_ident, __ATOMIC_ACQUIRE) != DEV9P_IDENT_GEN ||
        __atomic_load_n(&pb->lock_ident, __ATOMIC_ACQUIRE) != DEV9P_IDENT_GEN)
        return true;
    return __atomic_load_n(&pa->lock_gen, __ATOMIC_RELAXED) ==
           __atomic_load_n(&pb->lock_gen, __ATOMIC_RELAXED);
}

// Learn the generation of the file c's fid names, once; a file keeps it for
// life. Two threads may both ask, and both store what the server said.
static int dev9p_lock_ident(struct Spoor *c) {
    struct dev9p_priv *p = priv_of(c);
    if (!p) return -T_E_NOLCK;
    // A cached open learned its generation at mint: from the walk that minted
    // it (strict), or from the Larder (loose).
    if (__atomic_load_n(&p->lock_ident, __ATOMIC_ACQUIRE) != DEV9P_IDENT_UNKNOWN)
        return 0;
    if (p->fid == P9_NOFID) return 0;
    struct p9_attr a;
    int rc = p9_client_getattr(p->client, p->fid, P9_GETATTR_GEN, &a);
    if (rc != 0) return lock_wire_errno(rc);
    if (a.valid & P9_GETATTR_GEN) {
        __atomic_store_n(&p->lock_gen, a.gen, __ATOMIC_RELAXED);
        __atomic_store_n(&p->lock_ident, (u8)DEV9P_IDENT_GEN, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&p->lock_ident, (u8)DEV9P_IDENT_NONE, __ATOMIC_RELEASE);
    }
    return 0;
}

static long dev9p_readdir(struct Spoor *c, void *buf, long n, s64 off) {
    struct dev9p_priv *p = priv_of(c);
    if (!p) return -1;
    if (p->cached_open) return -1;   // plain files only (type-gated at mint)
    if (n <= 0) return 0;
    u32 count = (n > 0x7fffffffL) ? 0x7fffffffu : (u32)n;
    // The Treaddir `offset` is an OPAQUE resume cookie, not a byte position:
    // Stratum derives it from an entry hash, so real dirents routinely exceed
    // INT64_MAX (bit 63 set). The Spoor's s64 `offset` carries the cookie
    // through the sign bit; reinterpret the bits straight back to u64. Do NOT
    // clamp a "negative" cookie to 0 -- that restarts enumeration and a
    // paginating reader (ls) re-fetches the first batch forever (#955). Byte
    // Devs (dev9p_read/write) keep their non-negative clamp; a dir cursor is
    // not a byte offset.
    u64 offset = (u64)off;
    u32 got = 0;
    int rc = p9_client_readdir(p->client, p->fid, offset, count, (u8 *)buf, &got);
    // Errno rollout (getdents64 chunk): the bare -1 crossed the viv boundary as
    // a fabricated EPERM -- and, worse, flattened a caught-note EINTR (the ^C-
    // during-ls path this chunk adds an E2E leg for) into a non-retryable error.
    // Surface the real code exactly as dev9p_readlink/dev9p_fsync do: -P9_E_INTR
    // -> EINTR (retryable), a transport drop -> EIO, a server Rlerror passed
    // through. NOT fid_suspect: an interrupt/transport error does not indict the
    // fid (the rename/fsync arms mark it because a mid-op failure there can
    // desync the fid; a readdir cursor is re-read from c->offset, unchanged).
    if (rc != 0) return dev9p_wire_errno(rc);
    return (long)got;
}

// DISTRO D-1: Dev.readlink -- Treadlink on the walked link fid. `c` is the
// resolver's transient walked-link clone: never opened, never donated to the
// G2 dir-fid cache (donation gates on QTDIR, and a link's qid never carries
// it), clunked by the resolver right after this returns. No Larder surface
// touches the target (the per-crossing RPC is the honest v1.0 cost --
// DISTRO.md section 4.4; the link-target sub-cache is a recorded seam).
static long dev9p_readlink(struct Spoor *c, char *buf, long n) {
    struct dev9p_priv *p = priv_of(c);
    if (!p || !buf || n <= 0) return -T_E_INVAL;
    if (p->fid == P9_NOFID || p->cached_open) return -T_E_INVAL;   // a cached open
    u16 cap = (n < 0xFFFF) ? (u16)n : 0xFFFFu;
    u16 len = cap;
    int rc = p9_client_readlink(p->client, p->fid, (u8 *)buf, &len);
    // A truncated target comes back as the client's -P9_E_INVAL (the reply
    // exceeded our cap); dev9p_wire_errno passes it through as -T_E_INVAL --
    // the resolver treats it as the over-long-splice bound (fail clean, the
    // #83 ENAMETOOLONG-class note).
    if (rc != 0) { p->fid_suspect = true; return dev9p_wire_errno(rc); }
    if (len == 0) return -T_E_NOENT;             // degenerate empty target
    return (long)len;
}

// The images of a file whose name an op has taken away, or may have: a caller that dies
// takes no answer, and what it sent the server does all the same. An image that goes for
// nothing is a cached text lost.
static void name_gone(struct p9_client *cl, u64 victim, int rc) {
    if (rc == 0 || thread_death_reaches(current_thread()))
        image_cache_name_gone(dev9p.dc, cl->spoor_devno, victim);
}

// Rename -> Stratum Trenameat (FS-mutation foundation FS-gamma; section 9.3).
// olddir / newdir are the caller's looked-up directory Spoors (not clone-walked:
// Trenameat names the dirfids without transitioning them, like Tsync / Treaddir).
// SYS_RENAME already required one device (the same Dev and devno, so one
// session); the same-SESSION guard below holds for any other caller of the slot
// (two dev9p mounts are distinct p9_clients, and a 9P renameat is within one
// session). Names are NUL-terminated by the handler.
static int dev9p_rename(struct Spoor *olddir, const char *oldname,
                        struct Spoor *newdir, const char *newname) {
    struct dev9p_priv *od = priv_of(olddir);
    struct dev9p_priv *nd = priv_of(newdir);
    // #80: the local rejects below are "these arguments cannot name a
    // renameat" -> EINVAL, except two sessions: two servers, EXDEV (vote M15),
    // which `mv` reads as "copy, then remove". They are distinct from the wire
    // verdicts, which pass through dev9p_wire_errno at the tail.
    if (!od || !nd) return -T_E_INVAL;
    if (od->fid == P9_NOFID || nd->fid == P9_NOFID ||
        od->cached_open || nd->cached_open) return -T_E_INVAL;   // a cached open
    if (od->client != nd->client) return -T_E_XDEV;   // renameat is within one session: two servers
    if (!oldname || !newname) return -T_E_INVAL;
    size_t ol = 0; while (oldname[ol] != '\0') ol++;
    size_t nl = 0; while (newname[nl] != '\0') nl++;
    if (ol == 0 || nl == 0) return -T_E_INVAL;
    // G2 reuse-hazard: a rename that REPLACES an existing dir deletes the
    // DEST inode -- resolve its qid from the (newdir, newname) binding before
    // the wire op. The SOURCE keeps its inode across a rename (fids track
    // inodes, not names), so its parked fid stays correct and is left alone.
    u64 g2victim = 0;
    bool g2have  = larder_dentry_lookup(&od->client->larder, newdir->qid.path,
                                        newname, nl, &g2victim);
    struct room_try room = room_try_begin(od);
    int rc;
    do rc = p9_client_renameat(od->client, od->fid, (const u8 *)oldname, ol,
                               nd->fid, (const u8 *)newname, nl);
    while (room_try_again(&room, &rc));
    if (g2have) name_gone(od->client, g2victim, rc);
    // #80: propagate the server's verdict instead of flattening it. A rename
    // onto a non-empty directory (ENOTEMPTY), across devices (EXDEV), or onto a
    // directory from a file (EISDIR) each reaches the caller as itself.
    if (rc != 0) {
        od->fid_suspect = true;
        nd->fid_suspect = true;
        return dev9p_wire_errno(rc);
    }
    if (g2have) {
        s64 g2df = p9_client_dirfid_drop(od->client, g2victim);
        if (g2df >= 0) dev9p_clunk_fid(od->client, od->attached_owner, (u32)g2df);
        larder_attr_invalidate(&od->client->larder, g2victim);
    }
    // L1c OwnWrite: both dirs' attrs (nlink/mtime/cvers) changed -- G3
    // DOWNGRADE (a rename edits the dirs' child sets + times, never their
    // mode/uid/gid; the perm-servable core keeps mid-hop X-checks RPC-free).
    // od->client == nd->client (checked above) -- one Larder.
    struct larder *l = &od->client->larder;
    larder_attr_downgrade(l, olddir->qid.path);
    larder_attr_downgrade(l, newdir->qid.path);
    // L1d invalidate: the rename removed oldname from olddir + added newname to
    // newdir -- drop each endpoint's (dir, name) binding (the src goes negative,
    // the dst positive; siblings under both dirs preserved). A same-dir rename to
    // an unrelated name drops two distinct bindings; renaming onto itself drops
    // the same binding twice (a benign second no-op).
    larder_dentry_invalidate_name(l, olddir->qid.path, oldname, ol);
    larder_dentry_invalidate_name(l, newdir->qid.path, newname, nl);
    return 0;
}

// Unlink -> Stratum Tunlinkat (FS-gamma; section 9.3). parent is the caller's
// looked-up directory Spoor. flags 0 = unlink a non-directory;
// P9_UNLINK_AT_REMOVEDIR (== SYS_UNLINK_REMOVEDIR, validated by the handler) =
// rmdir an empty directory. The flags arg is passed straight to the wire.
static int dev9p_unlink(struct Spoor *parent, const char *name, u32 flags) {
    struct dev9p_priv *p = priv_of(parent);
    // #80: local argument rejects -> EINVAL; the wire verdict passes through
    // dev9p_wire_errno at the tail.
    if (!p) return -T_E_INVAL;
    if (p->fid == P9_NOFID || p->cached_open) return -T_E_INVAL;   // a cached open
    if (!name) return -T_E_INVAL;
    size_t nl = 0; while (name[nl] != '\0') nl++;
    if (nl == 0) return -T_E_INVAL;
    // G2 reuse-hazard (BEFORE the wire op mutates the dentry set): resolve
    // the victim's qid from the cached (parent, name) binding while it still
    // exists -- the parked dir fid the drop below must kill is keyed by it.
    u64 g2victim = 0;
    bool g2have  = larder_dentry_lookup(&p->client->larder, parent->qid.path,
                                        name, nl, &g2victim);
    struct room_try room = room_try_begin(p);
    int rc;
    do rc = p9_client_unlinkat(p->client, p->fid, (const u8 *)name, nl, flags);
    while (room_try_again(&room, &rc));
    if (g2have) name_gone(p->client, g2victim, rc);
    // #80: propagate the server's verdict instead of flattening it to -1
    // (== T_E_PERM, which the pouch boundary-line renders as the generic EIO).
    // This is the motivating case: unlink-on-a-directory answers EISDIR (or
    // EPERM->EACCES) and rmdir-on-a-non-empty-directory answers ENOTEMPTY,
    // where both previously collapsed into one indistinguishable failure.
    if (rc != 0) { p->fid_suspect = true; return dev9p_wire_errno(rc); }
    if (g2have) {
        // Drop + clunk the victim's parked fid (a fresh walk of a REUSED
        // qid.path must never be served a fid for the dead object), and
        // invalidate the deleted object's own attr -- it names a dead inode,
        // and the invalidation EVENT is what makes a checked-out fid for this
        // qid unparkable at its close (the donate gate's ring scan).
        s64 g2df = p9_client_dirfid_drop(p->client, g2victim);
        if (g2df >= 0) dev9p_clunk_fid(p->client, p->attached_owner, (u32)g2df);
        larder_attr_invalidate(&p->client->larder, g2victim);
    }
    // L1c OwnWrite: unlink changed the parent dir's attrs (nlink/mtime/cvers)
    // -- G3 DOWNGRADE (an unlink cannot edit the parent's mode/uid/gid). The
    // unlinked child's own attr: dropped ABOVE when the (parent, name) binding
    // resolved it (G2 -- the victim names a dead inode, and the event arms the
    // donate gate); left as the documented L1f-F3 metadata-only seam when the
    // binding was not cached (the ino-reuse serve is then caught by the gen
    // guard + walk-overwrite; mode is unchanged by unlink).
    larder_attr_downgrade(&p->client->larder, parent->qid.path);
    // L1d invalidate: unlink removed `name` from the parent's dirent set -- drop
    // the (parent, name) binding so a stale POSITIVE entry -> the now-removed
    // child cannot be served. Siblings under the parent are preserved.
    larder_dentry_invalidate_name(&p->client->larder, parent->qid.path, name, nl);
    return 0;
}

// SYS_UNLINK passes its flags arg straight through dev9p_unlink to the wire, so
// the syscall ABI's REMOVEDIR bit MUST equal the wire's. Pinned here (the only
// TU that sees both).
_Static_assert(SYS_UNLINK_REMOVEDIR == P9_UNLINK_AT_REMOVEDIR,
               "SYS_UNLINK_REMOVEDIR must equal the 9P Tunlinkat flag");

static void dev9p_remove(struct Spoor *c) {
    (void)c;
    // The Plan 9 .remove slot (target-by-Spoor, void return) is the wrong shape
    // for SYS_UNLINK (parent + name, error-returning) -- SYS_UNLINK uses the new
    // .unlink slot (dev9p_unlink) instead. Left as a no-op stub.
}

// A loose cached open's fstat answers from the open-time stat, whose owner may
// be a former one. Its fid makes the stat SYS_WSTAT judges the file's own.
static int dev9p_wstat_bind(struct Spoor *c) {
    struct dev9p_priv *p = priv_of(c);
    if (!p || !p->cached_open) return 0;
    return co_bind(p);
}

static int dev9p_wstat(struct Spoor *c, u8 *dp, int n) {
    (void)c; (void)dp; (void)n;
    // The Plan 9 wire-stat .wstat slot is deferred; SYS_WSTAT (chmod/chown)
    // uses the native .wstat_native slot below (dev9p_wstat_native -> Tsetattr).
    return -1;
}

// Native chmod/chown/truncate/utimens surface (A-2a + G12; IDENTITY-DESIGN.md
// §9.5) -> Stratum Tsetattr. The SYS_WSTAT handler has already validated the
// mask (>=1 T_WSTAT_* bit, no reserved bit, no _SET bit without its time) +
// value bounds (mode in 0777, uid/gid != INVALID, times in range); this maps
// the T_WSTAT_* mask onto P9_SETATTR_* (identical bit values, pinned below) and
// forwards. A time without its _SET bit goes out with zeroed fields: the
// server stamps its own clock. Like dev9p_rename / dev9p_unlink it borrows the
// caller's fid and allocates no transient fid, so the create-path fid-leak
// class cannot arise. Every refusal is a -errno (the .wstat_native contract).
static int dev9p_wstat_on(struct dev9p_priv *p, struct Spoor *c, u32 valid, u32 mode,
                          u32 uid, u32 gid, u64 size, const struct t_timespec *times);

static int dev9p_wstat_native(struct Spoor *c, u32 valid, u32 mode,
                              u32 uid, u32 gid, u64 size,
                              const struct t_timespec *times) {
    struct dev9p_priv *p = priv_of(c);
    if (!p) return -T_E_IO;
    if ((valid & (T_WSTAT_ATIME_SET | T_WSTAT_MTIME_SET)) && !times)
        return -T_E_INVAL;
    // IDENTITY-DESIGN 3.2: a caped session imposes its ownership, so chown and
    // chgrp are refused before anything else happens (a write-behind flush
    // included). chmod, truncate and the times pass: they are the server's own.
    if (p->client->cape && (valid & (T_WSTAT_UID | T_WSTAT_GID))) return -T_E_ACCES;
    // FID-LIFECYCLE cached-open (section 3.3): Tsetattr is fid-addressed, so a
    // strict cached open sends it on its kept fid (vote 20) and a loose one
    // binds one first, answering ESTALE if the file moved since its open.
    if (p->cached_open) {
        int br = co_bind(p);
        if (br != 0) return br;
    }
    // LARDER-DESIGN 12.6: a wstat through an open that is not the file's holder
    // (a truncate or a chmod by name among them) lands the holder's older bytes
    // first and stops it staging. Every wstat pins the file until its Tsetattr
    // has answered and its drops are done, the holder's own included (vote M26).
    struct wb_pin pin = { .linked = false };
    if (c->qid.type == 0) {
        int lr = wb_holder_flush(p->client, wb_key_of(p, c->qid.path), p, &pin, NULL);
        if (lr < 0) return lr;
    }
    int ret = dev9p_wstat_on(p, c, valid, mode, uid, gid, size, times);
    wb_unpin(&pin);
    return ret;
}

// The changes a server makes one after another for one Tsetattr.
static u32 setattr_things(u32 valid) {
    return ((valid & T_WSTAT_SIZE) != 0) + ((valid & T_WSTAT_MODE) != 0) +
           ((valid & (T_WSTAT_UID | T_WSTAT_GID)) != 0) +
           ((valid & T_WSTAT_TIMES) != 0);
}

static int dev9p_wstat_on(struct dev9p_priv *p, struct Spoor *c, u32 valid, u32 mode,
                          u32 uid, u32 gid, u64 size, const struct t_timespec *times) {
    // F1 write-behind: a metadata write is a non-append op -- flush the
    // staged run FIRST (the staged bytes are older; a truncate must land
    // after them), then STOP staging on this priv (a size change moves the
    // file end, so the append anchor is no longer known: wb_known). The
    // eligibility hint stays set: it gates the read overlay, fsync's flush
    // and the write ordering of a run a death kept, and the latch's report
    // on every write and fsync -- for another Proc sharing the fd, too.
    if (p->wb_eligible) {
        int fe = 0;
        spin_lock(&p->wb_lock);
        // wb_len || wb_flushers: fsync-parity (the F1-audit F2 [P3]). The
        // second disjunct is unreachable today (retire zeroes wb_len and
        // drops the count under ONE lock hold), but a future retire-protocol
        // change must not let a Tsetattr (a truncate) race ahead of an
        // in-flight flush's Twrites -- the wait inside wb_flush_all_locked
        // covers it either way.
        if (p->wb_len || p->wb_flushers) fe = wb_flush_all_locked(p, c->qid.path);
        p->wb_known = false;
        wb_release_dead_locked(p);
        wb_unlock(p);
        if (fe != 0) return dev9p_wire_errno(fe);
    }
    struct p9_setattr sa;
    for (size_t i = 0; i < sizeof(sa); i++) ((u8 *)&sa)[i] = 0;
    sa.valid = valid;        // T_WSTAT_* == P9_SETATTR_* (pinned below)
    sa.mode  = mode;
    sa.uid   = uid;
    sa.gid   = gid;
    sa.size  = size;         // applied only when T_WSTAT_SIZE is in valid
    // The handler bounded each _SET time to sec >= 0, nsec in [0, 1e9).
    if (valid & T_WSTAT_ATIME_SET) {
        sa.atime_sec  = (u64)times[0].tv_sec;
        sa.atime_nsec = (u64)times[0].tv_nsec;
    }
    if (valid & T_WSTAT_MTIME_SET) {
        sa.mtime_sec  = (u64)times[1].tv_sec;
        sa.mtime_nsec = (u64)times[1].tv_nsec;
    }
    // Refused, a Tsetattr of several things may have set the first of them, and a
    // second one be refused for that: it waits before its one try.
    struct room_try room = room_try_begin(p);
    if (room.owed != 0 && setattr_things(valid) > 1u) {
        int wr = p9_attached_closes_wait(room.owner, room.owed);
        if (wr != 0 && wr != -T_E_NOSPC) return wr;    // given up: it has its try all the same
        room.owed = 0;
    }
    int rc;
    do rc = p9_client_setattr(p->client, lock_fid(p), &sa);
    while (room_try_again(&room, &rc));
    if (rc != 0) {
        // A failed Tsetattr may have applied (a reply this thread never read),
        // as a failed write may have landed: drop what it would have staled.
        p->fid_suspect = true;
        larder_attr_invalidate(&p->client->larder, c->qid.path);
        if (valid & T_WSTAT_SIZE)
            larder_page_invalidate(&p->client->larder, c->qid.path);
        return dev9p_wire_errno(rc);
    }
    // L1c invalidate (fs_cache.tla OwnWrite): chmod/chown changed
    // mode/uid/gid; a time change the times; a T_WSTAT_SIZE truncate changed
    // CONTENT + size. The attr drop covers every axis. CRITICAL -- the base
    // X-check perm_checks the cached mode, so a stale mode after a tighten
    // would be a bounded I-28 window; the invalidate keeps the window at zero
    // for the guest's own chmod.
    larder_attr_invalidate(&p->client->larder, c->qid.path);
    // A size change makes every cached page stale (bytes at/past the new
    // end are gone; an extend zero-fills) -- whole-file drop, the same
    // discipline as the OTRUNC-open truncate path (L1f F1: data integrity
    // never rests on a cvers collision being impossible).
    if (valid & T_WSTAT_SIZE)
        larder_page_invalidate(&p->client->larder, c->qid.path);
    return 0;
}

// SYS_WSTAT passes its valid mask straight through dev9p_wstat_native to the
// Tsetattr wire, so the syscall ABI's T_WSTAT_* bits MUST equal the wire's
// P9_SETATTR_* bits. Pinned here (the only TU that sees both).
_Static_assert(T_WSTAT_MODE == P9_SETATTR_MODE,
               "T_WSTAT_MODE must equal the 9P Tsetattr MODE bit");
_Static_assert(T_WSTAT_UID == P9_SETATTR_UID,
               "T_WSTAT_UID must equal the 9P Tsetattr UID bit");
_Static_assert(T_WSTAT_GID == P9_SETATTR_GID,
               "T_WSTAT_GID must equal the 9P Tsetattr GID bit");
_Static_assert(T_WSTAT_SIZE == P9_SETATTR_SIZE,
               "T_WSTAT_SIZE must equal the 9P Tsetattr SIZE bit");
_Static_assert(T_WSTAT_ATIME == P9_SETATTR_ATIME,
               "T_WSTAT_ATIME must equal the 9P Tsetattr ATIME bit");
_Static_assert(T_WSTAT_MTIME == P9_SETATTR_MTIME,
               "T_WSTAT_MTIME must equal the 9P Tsetattr MTIME bit");
_Static_assert(T_WSTAT_ATIME_SET == P9_SETATTR_ATIME_SET,
               "T_WSTAT_ATIME_SET must equal the 9P Tsetattr ATIME_SET bit");
_Static_assert(T_WSTAT_MTIME_SET == P9_SETATTR_MTIME_SET,
               "T_WSTAT_MTIME_SET must equal the 9P Tsetattr MTIME_SET bit");
// The wire's CTIME bit is the server's; SYS_WSTAT keeps it reserved.
_Static_assert((T_WSTAT_VALID & P9_SETATTR_CTIME) == 0,
               "SYS_WSTAT must not pass the 9P Tsetattr CTIME bit");

static struct Spoor *dev9p_power(struct Spoor *c, int on) {
    (void)c; (void)on;
    return NULL;
}

// =============================================================================
// Initialization.
// =============================================================================

static bool g_dev9p_initialized = false;

void dev9p_init(void) {
    if (g_dev9p_initialized) return;
    dev_register(&dev9p);
    g_dev9p_initialized = true;
}

// =============================================================================
// Dev struct.
// =============================================================================

VISIBLE_IF_KERNEL_TESTS struct Dev dev9p = {
    // #217 F1: serves real file content -- may back executable pages.
    .may_back_exec = true,
    .may_back_mapping = true,
    .dc       = DEV9P_DC,
    .name     = "9p",
    // A-3b: rwx enforcement ACTIVE. The reconciliation A-2d deferred is in place
    // (IDENTITY-DESIGN.md 3.7.1 + 9.7): the host-bake stamps the pool
    // PRINCIPAL_SYSTEM-owned (Stratum --bake-owner-uid) and SO_PEERCRED carries
    // the connecting principal (the pouch shim), so dev9p_stat_native's
    // server-reported uid/gid is a Thylacine principal and perm_check is coherent
    // -- the boot chain (PRINCIPAL_SYSTEM = owner) is not denied. The A-2d audit
    // F1 (sys_walk_open_handler now derives handle rights from omode via
    // rights_for_omode) + F2 (sys_rename_handler / sys_unlink_handler now
    // perm_check(parent, PERM_W|PERM_X)) were closed in lockstep with this flip.
    .perm_enforced = true,

    .reset    = dev9p_reset,
    .init     = dev9p_init_noop,             // registration is via dev9p_init (outside the bestiary walk)
    .shutdown = dev9p_shutdown,

    .attach   = dev9p_attach_spec,
    .walk     = dev9p_walk,
    .lends    = dev9p_lends,
    .again    = dev9p_again,
    .family   = dev9p_family,
    .newest   = dev9p_newest,
    .walk_attrs = dev9p_walk_attrs,   // POUNCE: Twalkgetattr (the stalk fast path)
    .open_cached = dev9p_open_cached, // FID-LIFECYCLE: the fidless cached open
    .stat     = dev9p_stat,
    .stat_native = dev9p_stat_native,
    .stat_landed = dev9p_stat_landed,
    .seekable = true,   // file content: read/write honor the byte offset (RW-4 R2-F2)
    .stored   = dev9p_stored,

    .open     = dev9p_open,
    .create   = dev9p_create,
    .close    = dev9p_close,
    .fd_close = dev9p_fd_close,

    .read     = dev9p_read,
    .bread    = dev9p_bread,
    .write    = dev9p_write,
    .bwrite   = dev9p_bwrite,
    // net-6b-2b + #98: remote readiness, sampled and armed separately (a QTPOLL
    // file asks its server; any other file answers always-ready itself).
    .poll_snapshot         = dev9p_poll_snapshot,
    .poll_snapshot_release = dev9p_poll_snapshot_release,
    .poll_arm              = dev9p_poll_arm,
    .fsync    = dev9p_fsync,
    .fsync_report = dev9p_fsync_report,
    .readdir  = dev9p_readdir,
    .rename   = dev9p_rename,
    .unlink   = dev9p_unlink,
    .readlink = dev9p_readlink,   // D-1: Treadlink (the resolver's expansion RPC)
    .lock           = dev9p_lock,             // B-3h: Tlock / Tgetlock
    .lock_owner     = dev9p_lock_owner,
    .lock_same_file = dev9p_lock_same_file,
    .lock_sync      = dev9p_lock_sync,
    .lock_ident     = dev9p_lock_ident,
    .remote   = dev9p_spoor_remote,   // DISTRO 4.6: served-link containment
    .content_versioned = dev9p_content_versioned,
    .handover = dev9p_handover,
    .unheld = dev9p_unheld,

    .remove   = dev9p_remove,
    .wstat    = dev9p_wstat,
    .wstat_bind   = dev9p_wstat_bind,
    .wstat_native = dev9p_wstat_native,
    .power    = dev9p_power,
};

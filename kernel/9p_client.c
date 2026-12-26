// 9P client high-level API — P5-client.
//
// Per `kernel/include/thylacine/9p_client.h`. Each public op composes:
//   session.send_*  →  transport.exchange  →  result extraction  →
//   error mapping.

#include <thylacine/9p_client.h>
#include <thylacine/cons.h>
#include <thylacine/errno.h>    // T_E_BADF: map_error folds a server's EBADF
#include <thylacine/extinction.h>
#include <thylacine/9p_session.h>
#include <thylacine/9p_transport.h>
#include <thylacine/9p_wire.h>
#include <thylacine/notes.h>    // LS-5c: thread_die_pending (the widened #811 predicate)
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/spinlock.h>
#include <thylacine/thread.h>

#include "../arch/arm64/timer.h"  // timer_now_ns: a resend's backoff
#include "../arch/arm64/uart.h"   // #210: the bounded ownerless-frame log
#include <thylacine/types.h>

#include "../mm/slub.h"

_Static_assert(P9_CLIENT_MAGIC == 0x50394354u, "client magic drift");
_Static_assert(P9_CLIENT_OUT_BUF_MAX >= 256u,  "client out buf too small");
_Static_assert(sizeof(struct p9_client) <= 64u * 1024u,
               "the client's own tag chunks are in the 64 KiB block that it takes without them");

// c->lock defers hook walks (specs/poll_defer.tla): a walk reached while it
// is held is owed, and the release that leaves the thread in no deferring
// lock runs it, holding nothing. Every acquire and release goes through these.
static void client_lock(struct p9_client *c) {
    spin_lock(&c->lock);
    poll_defer_enter();
}

static void client_unlock(struct p9_client *c) {
    spin_unlock(&c->lock);
    poll_defer_exit();
}

// R15-c F230: per-client lock acquired around every public op for the
// full build + transport-exchange + dispatch + bookkeeping window.
// Helpers keep the lock-release boilerplate out of every early-return
// path.
#define CLIENT_UNLOCK_RET(c, rc) do { client_unlock(c); return (rc); } while (0)

// =============================================================================
// Internal: explicit struct copies. The kernel doesn't link libc, so
// struct assignments that the compiler would otherwise lower to memcpy
// fail at link time. Field-by-field copies sidestep the issue.
// =============================================================================

static void copy_qid(struct p9_qid *dst, const struct p9_qid *src) {
    dst->type    = src->type;
    dst->version = src->version;
    dst->path    = src->path;
}

static void copy_attr(struct p9_attr *dst, const struct p9_attr *src) {
    dst->valid       = src->valid;
    copy_qid(&dst->qid, &src->qid);
    dst->mode        = src->mode;
    dst->uid         = src->uid;
    dst->gid         = src->gid;
    dst->nlink       = src->nlink;
    dst->rdev        = src->rdev;
    dst->size        = src->size;
    dst->blksize     = src->blksize;
    dst->blocks      = src->blocks;
    dst->atime_sec   = src->atime_sec;
    dst->atime_nsec  = src->atime_nsec;
    dst->mtime_sec   = src->mtime_sec;
    dst->mtime_nsec  = src->mtime_nsec;
    dst->ctime_sec   = src->ctime_sec;
    dst->ctime_nsec  = src->ctime_nsec;
    dst->btime_sec   = src->btime_sec;
    dst->btime_nsec  = src->btime_nsec;
    dst->gen         = src->gen;
    dst->data_version = src->data_version;
}

#ifdef KERNEL_TESTS
static void copy_statfs(struct p9_statfs *dst, const struct p9_statfs *src) {
    dst->type    = src->type;
    dst->bsize   = src->bsize;
    dst->blocks  = src->blocks;
    dst->bfree   = src->bfree;
    dst->bavail  = src->bavail;
    dst->files   = src->files;
    dst->ffree   = src->ffree;
    dst->fsid    = src->fsid;
    dst->namelen = src->namelen;
}
#endif // KERNEL_TESTS

// =============================================================================
// Internal: error mapping.
//
// `send_rc` and `recv_rc` carry layer-specific failure codes. The
// client surface maps them onto the errno convention documented in
// 9p_client.h.
// =============================================================================

static int map_error(int session_send_rc, int exchange_rc,
                      const struct p9_dispatch_result *r) {
    if (session_send_rc < 0) return -P9_E_IO;
    if (exchange_rc < 0) return -P9_E_IO;
    if (r->is_error) {
        // Rlerror surfaced an errno; map it to the client's signed-errno
        // convention. The wire ecode is an unvalidated u32 a (hostile or
        // buggy) server controls, so bound it before negating: 0 (an error
        // reply MUST carry a nonzero errno) and any value past the Linux
        // MAX_ERRNO collapse to -EIO. Without the bound, -(int)0x80000000 is
        // signed-overflow UB -- it traps under -fsanitize=undefined (a kernel
        // halt reachable by any Rlerror on any op), and an out-of-range ecode
        // would surface a nonsense errno. 4095 is the top of the pouch
        // boundary-line's [-4095,-2] errno passthrough window.
        //
        // NOTE THE ONE-VALUE MISMATCH, because it has already misled a reader.
        // This clamp accepts ecode in [1,4095] and so yields [-4095,-1] -- one
        // value WIDER at the bottom than the [-4095,-2] window named above.
        // Ecode 1 (EPERM) therefore returns -1, which collides with the generic
        // sentinel. That collision is DELIBERATE-BY-INHERITANCE rather than
        // accidental: `stalk`'s `err_code` names the value and folds it to
        // T_E_IO, and `dev9p_read` documents the same collision. It is not
        // narrowed here because doing so would change what userspace observes
        // for a server EPERM -- an ABI question, not a cleanup.
        //
        // Do not read the window text as a bound this code enforces. A comment
        // stating a range one value off from the code beside it was read back
        // as a fact by a second author, who then asserted in `dev9p_stat_native`
        // that -1 could never arrive here.
        if (r->ecode == 0 || r->ecode > 4095u) return -P9_E_IO;
        // Only the kernel's handle gate answers EBADF (docs/ERRORS.md). A
        // server's EBADF is a verdict on its own fid; passed through, it would
        // tell the caller that a live fd names nothing.
        if (r->ecode == T_E_BADF) return -P9_E_IO;
        return -(int)r->ecode;
    }
    return 0;
}

// =============================================================================
// #841 elected-reader pipeline (ARCH §21.10).
//
// Restores committed ARCH §21 pipelining from the R15-c F230 serial regression
// (one spinlock held across the blocking recv + a per-op deadline that
// desynced the shared byte stream -- the stalk-3c soundness bug). Each
// steady-state op submits a p9_rpc + runs the Plan 9 `mountio` elected-reader
// loop: a submitter with no reply yet becomes THE reader (one at a time,
// c->lock DROPPED across the blocking recv), demuxes frames by tag to their
// owning rpc, wakes the owner, and hands the reader role off on departure. The
// handshake stays serial (the NOTAG branch of client_run): it runs single-
// threaded on a fresh, unshared client, so it has neither the busy-spin nor
// the shared-desync hazard, and it sidesteps Tversion's NOTAG (which is in
// no tag table entry, so no rpc can be registered on it).
//
// Invariants: I-10 (tag uniqueness -- the session allocator), I-11 (fid
// lifecycle -- dispatch_rmsg unchanged), I-9 (no wakeup lost between an rpc's
// flag-check and its sleep -- register-then-observe under c->lock; the per-rpc
// flags are read by rpc_wait_cond under rpc->rendez.lock and every mutation is
// followed by wakeup(&rpc->rendez)), flow control (bounded outstanding).
// =============================================================================

#define CLIENT_WAIT_DONE  0     // rpc->done; reply applied into rpc->out
#define CLIENT_WAIT_DEAD  1     // session torn down; -P9_E_IO
#define CLIENT_WAIT_DIED  2     // caller's Proc group-terminating; unwind
#define CLIENT_WAIT_NOTEINTR 3  // 11b-9p: a caught note interrupted the wait; the
                                // thread LIVES -> client_flush_wait (flush(5))
#define CLIENT_WAIT_FLUSHED  4  // flush(5): my Rflush came first; the server
                                // cancelled the op -> -P9_E_INTR

// Is the calling Thread dying (#811, widened by LS-5c per ARCH 8.8.2)? A
// group-terminating Proc OR a pending terminate-disposition `interrupt` (a
// Ctrl-C'd coreutil blocked in a 9P RPC takes the same unwind). A blocking
// recv / sleep returning the death-interrupt is THIS thread dying -- the
// reader must UNWIND (hand off the reader role + abandon its rpc, the #845
// Tflush), NOT mark the shared session dead: the client is shared across
// Procs (corvus + joey on the Stratum root), so one Proc dying must not
// strand the survivors' in-flight ops (ARCH §21.10).
static bool client_self_dying(void) {
    return thread_die_pending(current_thread());
}

// rpc sleep predicate (evaluated under rpc->rendez.lock inside sleep()). Reads
// ONLY rpc-local flags; each is set under c->lock and followed by
// wakeup(&rpc->rendez), so no wakeup is lost between a flag write and the sleep
// transition (I-9; scheduler.tla NoMissedWakeup).
static int rpc_wait_cond(void *arg) {
    struct p9_rpc *rpc = (struct p9_rpc *)arg;
    return rpc->done || rpc->dead || rpc->be_reader || rpc->flushed;
}

// Byte copy (the kernel links no libc; matches the file's field-by-field
// idiom). dst and src are distinct.
static void client_copy(u8 *dst, const u8 *src, size_t n) {
    for (size_t i = 0; i < n; i++) dst[i] = src[i];
}

// The rpc registered for `tag`'s reply, or NULL. The registration lives in
// the tag's session entry (ARCH 21.11), so freeing the tag drops it.
static struct p9_rpc *client_owner(struct p9_client *c, u32 tag) {
    return (struct p9_rpc *)p9_session_owner(&c->session, tag);
}

// Every caller registers right after its build marked the tag, under the same
// lock hold; a registration that did not take would leave the op waiting for a
// reply that drains ownerless.
static void client_register(struct p9_client *c, u32 tag, struct p9_rpc *rpc) {
    ASSERT_OR_DIE(p9_session_set_owner(&c->session, tag, rpc),
                  "9p: an rpc registered on a tag with no op");
}

// Drop `rpc`'s registration on `tag` if it is still there: a tag freed and
// reused meanwhile belongs to another op.
static void client_unregister(struct p9_client *c, u32 tag, struct p9_rpc *rpc) {
    if (client_owner(c, tag) == rpc) p9_session_set_owner(&c->session, tag, NULL);
}

// What the session's death answers its async ops with.
static int client_death_status_locked(const struct p9_client *c) {
    return c->devgone ? -P9_E_NODEV : -P9_E_IO;
}

bool p9_client_is_gone(struct p9_client *c) {
    if (!c || c->magic != P9_CLIENT_MAGIC) return true;
    client_lock(c);
    bool gone = c->dead || p9_transport_gone(&c->transport);
    client_unlock(c);
    return gone;
}

// Mark the whole session dead: latch c->dead, fail every in-flight rpc, wake
// its waiter. Transport EOF / recv error / send failure. c->lock HELD.
//
// `devgone` is the death REASON (MENAGERIE.md section 10): true when the death
// is a clean peer-gone EOF -- the server/driver endpoint vanished (recv 0 = the
// device/service gone) -- so an in-flight ASYNC (Loom) op completes with the
// device-gone -P9_E_NODEV terminal CQE, distinct from a generic transport -EIO.
// Only the async (POST_CQE) path carries the reason: the sync (WAKE_RENDEZ)
// front-end keeps its audited -P9_E_IO return (client_run's CLIENT_WAIT_DEAD),
// so this change does not touch the #841 synchronous surface or the boot path.
//
// The peer's going reaches a client two ways, and which comes first is a race:
// the reader's EOF, and a send the torn stream refuses (P9_TRANSPORT_HUNGUP).
// Both are device-gone. The first death's reason stands for the session's life.
static void client_mark_dead_locked(struct p9_client *c, bool devgone) {
    bool was_dead = c->dead;
    c->dead = true;
    if (!was_dead) c->devgone = devgone;
    int async_status = client_death_status_locked(c);
    // No Tclunk is built on a dead session, so its fids' charges end here.
    p9_session_drop_charges(&c->session);
    // ARCH 21.10, "A death hangs up": tell the server now, not at the mount's
    // last close. Once, on the edge -- every later call finds the session
    // already dead. The op is spinlocks and wakes whose locks nest under
    // c->lock, and no caller here holds a pipe or srvconn lock: those locks
    // are private to pipe.c and srvconn.c, neither of which calls the client.
    if (!was_dead) p9_transport_hangup(&c->transport);
    if (c->progress) {
        // Completion may free an RPC. Drop the TX pointer before callbacks;
        // terminal teardown never waits for a frame, Tflush or Tclunk.
        struct p9_rpc *sending = c->progress->sending;
        c->progress->sending = NULL;
        p9_handshake_progress_abort(&c->progress->handshake);
        p9_transport_progress_abort(&c->progress->io);
        // The progress cursor no longer borrows its frame. End the RPC's TX
        // hold before callbacks can settle/free it, including an early-replied
        // RPC already removed from inflight[]. Legacy blocking senders retain
        // their existing ownership; this edge is progress-mode only.
        if (sending) sending->sending = false;
    }
    struct p9_outstanding *e;
    for (u32 tag = 0; (e = p9_session_next_active(&c->session, &tag)) != NULL; tag++) {
        struct p9_rpc *r = e->owner;
        if (!r) continue;
        r->dead = true;
        if (r->on_complete) {
            // Async (POST_CQE, Loom): there is no submitter to wake. Clear the
            // slot + complete the op with an error CQE carrying the reason. The
            // callback runs under c->lock and MUST NOT sleep (seam contract).
            p9_session_set_owner(&c->session, tag, NULL);
            r->on_complete(r, async_status, NULL);
        } else {
            wakeup(&r->rendez);
        }
    }
    // #349 SA-1: also wake every sender parked on c2s back-pressure
    // (client_send_flow). They sleep on their OWN rendez, NOT their rpc->rendez,
    // so the per-rpc wake above does not reach them; their cond reads c->dead (now
    // true) -> each returns -EIO. A death from a path with no subsequent
    // reader-clear signal (e.g. the c2s send-break in client_run) would otherwise
    // leave them parked indefinitely. (mark_dead is the SOLE c->dead setter.)
    if (c->send_waiters) poll_wake_deferred(&c->send_owed);
    // And every role waiter: a dead session has no role to take (its
    // re-register returns -P9_E_IO).
    if (c->role_waiters) poll_wake_deferred(&c->role_owed);
}

// Hand the reader role to one still-pending op so a survivor keeps reading
// after the current reader departs (LOAD-BEARING when the departing reader's
// Proc dies). The walk visits only sync-owned entries (the session's per-chunk
// count), so thousands of async ops in flight cost it nothing. Picks the first
// sync rpc that is not the departing one, not
// yet done/dead/flagged, not still sending and not parked for a stop, flags it
// be_reader + wakes it. If none, no sync op can take the role now: those still
// sending self-elect, a stop-parked one re-elects on resume, and a role waiter
// (a Loom ENTER whose async reply is unread) is woken to take it. c->lock HELD.
static void client_handoff_reader_locked(struct p9_client *c,
                                         struct p9_rpc *departing) {
    struct p9_outstanding *e;
    for (u32 tag = 0; (e = p9_session_next_sync_owned(&c->session, &tag)) != NULL; tag++) {
        struct p9_rpc *r = e->owner;
        if (r && r != departing && !r->done && !r->dead && !r->be_reader &&
            !r->on_complete &&
            // A thread still getting its frame onto the wire (the #349 send
            // park, a flush's staging) sleeps on the send list, where neither
            // this wake nor its be_reader check reaches it -- and a stop or a
            // death there would take the role with it. It needs no designation:
            // every departure signals the send list first, and it self-elects.
            !r->sending &&
            // 8c-3 (#89): a thread parked for a stop (debug or job, PTY-1f)
            // cannot run the reader loop, and the wake below would land on a
            // rendez it is not asleep on, so designating it strands every
            // survivor (DEBUG-FS-DESIGN 5c.6). stop_parked is the thread's own
            // record, set for exactly the park's span; the Proc's stop flags
            // are not -- a resume and a re-stop flip them while the thread
            // never runs. A stopped thread not yet parked may be designated:
            // client_wait's stop arm hands the role on before it parks, as
            // its F6 bounce does for a dying designee.
            !r->stop_parked) {
            // Skip async (POST_CQE) ops: they have no submitter thread to run
            // the reader loop. An async op's reply is demuxed by the role
            // holder or a fan-in waiter's pump, never by becoming the elected
            // reader (Loom §8.4, §8.6).
            r->be_reader = true;
            wakeup(&r->rendez);
            return;
        }
    }
    if (!c->reader_active && c->role_waiters)
        poll_wake_deferred(&c->role_owed);
}

// #349 send flow control. Signal senders parked on c2s back-pressure that a
// reader made progress (a frame was demuxed -> the server drained a c2s slot,
// or the reader departed -> a sender may itself self-pump). Bump the progress
// generation the parked senders' conds compare against, and wake EVERY parked
// sender iff any is waiting (gating the list-walk off the hot demux path).
// c->lock HELD; the walk is owed past it (client_unlock).
static void client_send_progress_signal(struct p9_client *c) {
    c->send_progress++;
    if (c->send_waiters) poll_wake_deferred(&c->send_owed);
}

// Read ONE complete 9P frame into c->transport.recv_buf, mirroring
// 9p_transport.c::do_recv's framing (header -> peek size -> body) but calling
// ops.recv DIRECTLY: it must NOT latch transport.state=ERROR (a death-interrupt
// has to leave the transport reusable by the next reader). Returns:
//   > 0  the frame length;
//   0    a clean PEER-GONE EOF -- the transport recv returned 0: the server /
//        driver endpoint torn down (the device/service vanished). The caller
//        maps this to the device-gone death reason (MENAGERIE.md section 10);
//   -1   a transport error / malformed-or-oversize frame -- the generic
//        transport death (the caller checks client_self_dying() for a
//        death-interrupt unwind).
// The EOF-vs-error split is exactly the transport recv contract (0 = peer
// closed, < 0 = error) -- before, both collapsed to -1; preserving it is what
// lets a device-gone session post -ENODEV instead of a generic -EIO. c->lock
// NOT held (this blocks); the single-reader election guarantees only one thread
// is here at a time, so the shared recv_buf is safe.
//
// The frame's bytes are the CLIENT's, not the reader's (Plan 9's devmnt keeps
// them in the mount's queue, Linux's trans_fd in the connection): a reader
// resumes at c->rx_got and leaves what it has read there when it returns
// without the whole frame. No exit loses a byte, so a death, a stop or a caught
// note may unwind a blocking reader at any byte (ARCH 8.8.1.1): the next reader
// resumes the frame. `now` reads only what is waiting (recv_now) and returns
// P9_FRAME_PARTIAL instead of waiting for more.
#define P9_FRAME_PARTIAL (-2)

// One recv into the frame: the bytes taken, 0 at EOF, -1 on an error, or
// P9_FRAME_PARTIAL when `now` finds nothing waiting.
static int reader_recv_some(struct p9_transport *t, bool now, u8 *dst, size_t want) {
    int n = now ? t->ops.recv_now(t->ops.ctx, dst, want)
                : t->ops.recv(t->ops.ctx, dst, want);
    if (now && n == P9_TRANSPORT_EAGAIN) return P9_FRAME_PARTIAL;
    if (n < 0) return -1;
    if ((size_t)n > want) return -1;
    return n;
}

static int do_reader_recv_frame(struct p9_client *c, bool now) {
    struct p9_transport *t = &c->transport;
    u8 *buf = t->recv_buf;
    size_t cap = t->recv_cap;
    size_t got = c->rx_got;
    int n = 0;
    u32 size; u8 type; u16 tag;
    while (got < P9_HDR_LEN) {
        // A clean EOF (0) is a peer-gone close -> the device/service is gone.
        n = reader_recv_some(t, now, buf + got, P9_HDR_LEN - got);
        if (n <= 0) goto incomplete;
        got += (size_t)n;
    }
    n = -1;
    if (p9_peek_header(buf, got, &size, &type, &tag) < 0) goto incomplete;
    if (size < P9_HDR_LEN) goto incomplete;
    if ((size_t)size > cap) goto incomplete;
    while (got < (size_t)size) {
        // An EOF here: the peer vanished mid-reply (device-gone).
        n = reader_recv_some(t, now, buf + got, (size_t)size - got);
        if (n <= 0) goto incomplete;
        got += (size_t)n;
    }
    c->rx_got = 0;
    return (int)got;
incomplete:
    c->rx_got = (u32)got;
    return n;
}

// 8c-3 (#89): the blocking reader recv. stop_unwinds is held for the WHOLE recv,
// so a stop unwinds it at any byte instead of parking it in place, where it
// would hold reader_active and freeze every survivor; a death or a caught note
// unwinds it at any byte too (ARCH 8.8.1.1). stop_no_park marks the recv as the
// reader's (the caught arm latches note_unwound for it; the pipe read reads its
// opt-in). Both are cleared on exit so a following client_debug_stop_park
// PARKS. The two blocking reads holding reader_active go through here: the
// client_wait election and the client_pump_or_park_locked self-pump, once a
// reply is there. The self-pump's wait for a reply or room
// (client_room_or_reply_locked) sleeps holding the role too, and sets
// stop_unwinds for that sleep itself; the waiters' pump
// (p9_client_reader_pump_ready) never sleeps and never sets them.
// `self` may be a kproc thread (a Loom SQPOLL reap's clunk): kproc is neither
// stoppable nor killable, so the latches are inert there.
static int reader_recv_frame(struct p9_client *c, bool caught_ok) {
    struct Thread *self = current_thread();
    // Reset stop_unwound + note_unwound at ENTRY (per-recv). The detour /
    // caught branch SET them if this recv unwinds; the client
    // classifier READS+clears them after we return (F1 re-audit -- a STABLE
    // signal vs a racy re-read). Deliberately NOT cleared at exit (they must
    // survive to the classifier).
    //
    // 11b-9p: caught_ok scopes the caught-note recv interrupt to the WAIT-path
    // election (client_wait passes true). The send-path self-pump / drain and
    // the Loom and poll-pump waiters pass false: a caught-unwind there drains nothing, so
    // the send retry would spin (the survey's livelock). recv_caught_ok routes
    // it into srvconn_client_recv's tsleep_noteintr vs tsleep choice.
    if (self) { self->stop_no_park = true; self->stop_unwinds = true;
                self->stop_unwound = false; self->note_unwound = false;
                self->recv_caught_ok = caught_ok; }
    int r = do_reader_recv_frame(c, /*now=*/false);
    if (self) { self->stop_no_park = false; self->stop_unwinds = false;
                self->recv_caught_ok = false; }
    return r;
}

// A fid the server holds and nobody owns -- bound by an ownerless dispatch of a
// walk's late reply -- goes to the orphan sink (the attach layer's closer,
// FID-LIFECYCLE section 9). With no sink, or a sink that cannot take it, the
// fid stays bound: it dies with the session instead of being clunked. c->lock
// HELD; the sink does not sleep.
static void client_orphan_fid_locked(struct p9_client *c, u32 fid, bool exempt) {
    if (fid == P9_NOFID) return;
    if (c->orphan_sink && c->orphan_sink(c->orphan_sink_arg, fid, exempt) == 0) {
        (void)p9_session_fid_handover(&c->session, fid, P9_HANDOVER_QUEUE, exempt);
        c->orphan_handed++;
    }
    else
        c->orphan_kept++;
}

// Demux one received frame (in c->transport.recv_buf, `len` bytes) to its owner.
// c->lock HELD. An OWNED frame is applied HERE (ARCH 21.11 part 4): a sync
// owner's is applied into its `out` and `into`, an async
// owner's dispatched and handed to on_complete. An OWNERLESS frame is
// dispatched-and-discarded HERE. For an abandoned op (the
// owning Proc died + unwound, #845) this is either the late original reply --
// p9_session_dispatch_rmsg consumes it WITHOUT freeing the tag, which stays
// reserved (awaiting_flush) until its Rflush -- or the Rflush itself, which
// frees both the flush tag and the abandoned oldtag. dispatch_rmsg routes both
// cases. An op whose owner still waits on its flush (a caught note, flush(5))
// keeps its registration: its original reply is applied on arrival, and an Rflush
// that comes first is handed to it. A malformed header, out-of-range tag,
// oversize frame, or a reply on a tag whose frame has not reached the wire is a
// protocol violation -> mark dead.
// The dispatch of a reply nobody owns, to a tag in flight. One that fails left
// the tag and its slot held, so the session fails closed, as it does for an
// owned reply.
static int ownerless_dispatch_locked(struct p9_client *c, size_t len,
                                     struct p9_dispatch_result *out) {
    int rc = p9_session_dispatch_rmsg(&c->session, c->transport.recv_buf,
                                      len, out);
    if (rc < 0) client_mark_dead_locked(c, false);
    return rc;
}

// The variable part of an applied reply, from the transport's buffer to where the op wants it.
// The aliases into that buffer end here: the next frame lands on them. A server that sends more
// than was asked for fills what there is, and the op refuses its count. c->lock HELD.
static void client_fill_into_locked(struct p9_rpc *rpc) {
    struct p9_dispatch_result *r = rpc->out;
    const u8 *from = NULL;
    u32 n = 0;
    switch (r->kind) {
    case P9_TREAD:     from = r->read_data;       n = r->read_count;          break;
    case P9_TREADDIR:  from = r->readdir_data;    n = r->readdir_count;       break;
    case P9_TREADLINK: from = r->readlink_target; n = r->readlink_target_len; break;
    case P9_TWALKGETATTR: {
        struct p9_attr *attrs = rpc->into.to;
        for (u32 i = 0; r->wga_data && i < r->nwqid && i < rpc->into.cap; i++) {
            if (p9_parse_getattr_body(r->wga_data + (size_t)i * P9_WGA_BODY_LEN,
                                      P9_WGA_BODY_LEN, &attrs[i]) < 0) {
                rpc->apply_rc = -1;
                break;
            }
        }
        break;
    }
    }
    if (n > rpc->into.cap) n = rpc->into.cap;
    if (from) client_copy(rpc->into.to, from, n);
    r->read_data = NULL;
    r->readdir_data = NULL;
    r->readlink_target = NULL;
    r->wga_data = NULL;
}

// The thread that reads a sync op's reply applies it into the op's result at
// once, in wire order, as the async arm does (ARCH 21.11 part 4): the tag is
// free when the reply is read, not when the waiter next runs, so no tag waits
// on a stopped thread. The registration goes first: a duplicate reply drains
// ownerless, and the tag may serve another op as soon as this returns.
//
// flush(5): "If a response to the flushed request is received before the
// Rflush, the client must honor the response as if it had not been flushed."
// With the op's Tflush on the wire the reply is honoured and the tag stays
// reserved until that Rflush (the I-10 guard). A Tflush still being staged
// never reaches the wire once the reply is here, so it is taken back first and
// the op completes as an ordinary one. A reply that fits no op fails closed:
// the dispatch returns before it frees the tag, which a live session would
// leak. `len` bytes in the transport's recv_buf. c->lock HELD.
static void client_apply_reply_locked(struct p9_client *c, struct p9_rpc *rpc, size_t len) {
    client_unregister(c, rpc->tag, rpc);
    if (rpc->flushing) {
        rpc->apply_rc = p9_session_dispatch_flushed_rmsg(&c->session, c->transport.recv_buf,
                                                         len, rpc->out);
        c->flush_honoured++;
    } else {
        if (rpc->noted) p9_session_flush_retract(&c->session, rpc->tag);
        rpc->apply_rc = p9_session_dispatch_rmsg(&c->session, c->transport.recv_buf,
                                                 len, rpc->out);
        client_send_progress_signal(c);   // the tag is free (and a staged flush's)
    }
    if (rpc->apply_rc == 0) client_fill_into_locked(rpc);
    if (rpc->apply_rc < 0) client_mark_dead_locked(c, false);
}

static void demux_frame_locked(struct p9_client *c, size_t len) {
    u32 size; u8 type; u16 tag;
    c->frames_rx++;                // #210: every frame that reached the demux
    if (p9_peek_header(c->transport.recv_buf, len, &size, &type, &tag) < 0) {
        client_mark_dead_locked(c, false);
        return;
    }
    struct p9_outstanding *te = p9_session_entry(&c->session, tag);
    if (!te) {
        // Steady-state replies carry tags the table holds; NOTAG (Tversion) is
        // only on the serial handshake path, never demuxed here.
        client_mark_dead_locked(c, false);
        return;
    }
    if (te->active && !te->sent) {
        // A tag is taken before its frame is sent, and a back-pressured frame
        // waits in its spill with c->lock dropped -- a sync op's, an async
        // clunk's, a flush(5) Tflush's -- as a private client's frame waits
        // for the cursor's last byte. A reply on that tag answers a request
        // the server never received. Fail closed: applied, it would free the
        // tag with the frame still to go out (I-10), and a handshake's early
        // Rattach would make the session OPEN.
        client_mark_dead_locked(c, false);
        return;
    }
    struct p9_rpc *owner = client_owner(c, tag);
    if (c->progress && (!owner || owner->sending)) {
        // A private session has no ownerless flush/clunk flows, so a reply
        // with no owner is a stray. An owner still sending is refused by the
        // sent check above first; the test stays as defence, since retiring
        // that RPC would free the TX buffer the cursor borrows.
        client_mark_dead_locked(c, false);
        return;
    }
    if (owner) {
        c->demux_owned++;          // #210
        if (owner->on_complete) {
            // Async (POST_CQE, Loom): there is no submitter to dispatch +
            // extract the reply, so the engine does it HERE, under c->lock,
            // and hands the mapped result to on_complete. dispatch_rmsg clears
            // the tag + applies fid state -- exactly what
            // client_run does for a sync op after CLIENT_WAIT_DONE. `dr` aliases
            // the recv buffer and is valid only for the callback's duration. The
            // callback runs under c->lock and MUST NOT sleep (seam contract).
            client_unregister(c, tag, owner);
            struct p9_dispatch_result dr;
            int drc = p9_session_dispatch_rmsg(&c->session, c->transport.recv_buf,
                                               len, &dr);
            int result = map_error(0, drc, &dr);
            owner->done = true;                       // set before the callback;
            owner->on_complete(owner, result, &dr);   // may free owner -> last use
            // Same fail-closed posture as the sync DONE path: a negative drc is
            // an unrecoverable protocol violation that left the tag
            // uncleared. This owner already got its error CQE (result < 0); latch
            // the session dead so the leaked slot cannot wedge the pool and every
            // remaining in-flight op fails closed. owner may be freed by the
            // callback above; mark_dead touches only the OTHER registrations
            // (this one was dropped before dispatch).
            if (drc < 0) client_mark_dead_locked(c, false);
            return;
        }
        // Applied now, before a later frame can reuse the tag or be the Rflush
        // that frees it.
        client_apply_reply_locked(c, owner, len);
        owner->done = true;
        c->demux_wakes++;          // #210: sync-owner wake actually issued
        wakeup(&owner->rendez);
    } else if ((type == P9_RCLUNK || type == P9_RLERROR) &&
               te->active && te->kind == P9_TCLUNK) {
        // #210: a LEGITIMATE ownerless flow — p9_client_clunk_async never
        // registers an owner, so every async Rclunk lands here by
        // design (FID-LIFECYCLE), as does a Tclunk whose owner died or
        // abandoned it (a Tclunk is never flushed). Keyed on the tag's op, not
        // the reply alone: an Rlerror answers a clunk too, and an Rclunk on any
        // other tag is a stray. Counted apart so the loss counter below
        // stays cold on a healthy system (the #214-F1 conflation lesson).
        c->demux_orphan_clunk++;
        struct p9_dispatch_result discard;
        (void)ownerless_dispatch_locked(c, len, &discard);
    } else if (type == P9_RFLUSH && te->active && te->kind == P9_TFLUSH) {
        // #210: the other legitimate ownerless flow — the #845 abandon
        // path sends its Tflush with no owner registered, so the Rflush
        // arrives ownerless by design (death-driven). Keyed on the tag's op:
        // an Rflush on any other tag is a stray, for the residue below.
        c->demux_orphan_flush++;
        // Read before the dispatch, which frees oldtag and its registration.
        struct p9_rpc *victim = client_owner(c, te->flush_oldtag);
        struct p9_outstanding *old = p9_session_entry(&c->session, te->flush_oldtag);
        bool forget = !victim && old && old->active && old->mutates;
        struct p9_dispatch_result discard;
        if (victim && (victim->on_complete || !victim->flushing)) {
            // Every flusher but flush(5) drops its registration BEFORE its
            // Tflush (the death abandon, p9_client_abandon_async), so a
            // registered victim that is async, or whose Tflush is not yet on
            // the wire, means the server answered a flush it never received:
            // fail closed, with the victim still registered for mark_dead. The
            // sent check refuses such an Rflush first (an unsent Tflush's tag
            // is not sent; flush(5) sets flushing in its push's lock hold), so
            // this test is defence behind it.
            client_mark_dead_locked(c, false);
        } else if (ownerless_dispatch_locked(c, len, &discard) == 0 && victim) {
            // flush(5): no reply beat this Rflush, so the op its owner still
            // waits on was cancelled. The dispatch freed oldtag and dropped
            // the registration with it, in this critical section, before the
            // tag can be reused.
            victim->flushed = true;
            c->flush_cancelled++;
            wakeup(&victim->rendez);
        }
        // The last word on an op whose owner left: a fill since the abandon may
        // have read the file before the op ran.
        if (forget) larder_forget_all(&c->larder);
    } else if (te->active && (te->awaiting_flush || te->abandoned)) {
        // #210: the third legitimate ownerless flow — an abandoned op's
        // LATE ORIGINAL reply (#845): the owner died and unwound, the tag
        // sits awaiting_flush until its Rflush, and the original reply
        // arrives first. A duplicate of a reply that a living owner already
        // honoured under flush(5) lands here too. The #53 flush-less abandon
        // (`abandoned`: no Tflush could be staged or sent) is the same flow,
        // and its late reply is what frees the tag. Session state read under c->lock (every session
        // mutation on this client runs lock-held). A late walk reply binds its
        // new fid (flush(5)), which goes to the closer. An awaiting_flush tag
        // absorbs any reply; only an abandoned op's can fail, and one that
        // fails bound nothing and may not have filled in the result.
        c->demux_orphan_late++;
        struct p9_dispatch_result discard;
        // The op has run, with nobody left to invalidate for it. Its Rflush, if
        // one is coming, finds nothing more to do.
        bool forget = te->mutates;
        te->mutates = false;
        if (ownerless_dispatch_locked(c, len, &discard) == 0)
            client_orphan_fid_locked(c, discard.bound_new_fid, discard.bound_exempt);
        if (forget) larder_forget_all(&c->larder);
    } else {
        // #210: the ownerless discard is no longer silent. With all three
        // by-design flows split out above, a frame landing here is one NO
        // living mechanism accounts for — a misroute, tag corruption, or a
        // genuine loss surfacing. Zero on every healthy boot (the full
        // suite, death flows included, is the witness). Bounded to the
        // first few per client so a storm cannot flood the console (uart
        // TX is lockless-bounded and cons never re-enters c->lock, so
        // printing lock-held is safe).
        c->demux_orphan++;
        if (c->demux_orphan <= 4) {
            uart_puts("9p: ownerless frame tag=");
            uart_putdec(tag);
            uart_puts(" type=");
            uart_putdec(type);
            uart_puts(" orphans=");
            uart_putdec(c->demux_orphan);
            uart_puts("\n");
        }
        struct p9_dispatch_result discard;
        (void)p9_session_dispatch_rmsg(&c->session, c->transport.recv_buf,
                                       len, &discard);
    }
}

// 8c-3 (#89): is a stop pending on the calling thread's Proc -- a debugger
// stop OR (PTY-1f) a job-control stop? Mirror of client_self_dying(). A
// stopped thread must not hold or assume the elected-reader role -- it parks
// (8c-2), and a parked reader freezes every survivor sharing this client; the
// job axis is round-2 R2-F2's exact re-opening of #89 (an everyday Ctrl-Z of
// a fg child blocked as the elected reader on the shared SYSTEM-Stratum
// client would freeze /bin,/lib for every survivor until fg), so the gate is
// proc_stop_requested's disjunction. ACQUIRE pairs with each deliver's
// RELEASE set; a racy miss at the client layer is caught by the sleep/tsleep
// detour's register-then-observe under wait_lock (the I-9-critical path). A
// kproc thread has t->proc == kproc() (non-NULL), but kproc is neither
// debuggable nor job-stoppable (both delivers reject it), so both flags are
// always 0 -> this returns false for a kthread. A dying Proc never reads as
// stopped either, so a closer in its exit close keeps the reader role and its
// flush gets its reply.
static bool client_stop_pending(struct Thread *t) {
    return t && t->proc && proc_stop_requested(t->proc);
}

// Must a request that a stop ends be taken back? The stop may be over: it parked the
// thread in the wait for a tag, or came and went while the thread was still waking.
// The mark of the continue says so (thread.h job_continued). The resume sets it before
// it lifts the stop, so read in this order one of the two is seen.
static bool client_stop_ends(const struct p9_rpc *rpc, struct Thread *t) {
    return rpc->stop_ends && t &&
           (client_stop_pending(t) || __atomic_load_n(&t->job_continued, __ATOMIC_ACQUIRE));
}

// Whether a stop ends this thread's handshake instead of parking it there
// (Thread.stop_gives_up); if so, says that it did. Others wait for what such a
// caller opens, and a parked one would keep them for as long as it is stopped.
// Its client is private until the handshake is done: no op of anybody else's
// ends with it.
static bool client_stop_gives_up(struct Thread *t) {
    if (t->stop_gives_up == STOP_PARKS) return false;
    t->stop_gives_up = STOP_GAVE_UP;
    return true;
}

// 8c-3 (#89): park the calling thread on its debug_rendez for a pending stop
// (either owner), with the reader role ALREADY released. Drops c->lock across
// the blocking park (proc_stop_sleeper_park sleeps on debug_rendez until BOTH
// stop owners clear) then re-acquires it. rpc->stop_parked spans the park, so
// the handoff does not designate me while I cannot run (on a never-inflight
// token rpc the flag is inert); a reply read meanwhile is applied without me.
// Neither stop latch matters here: the stop detour skips a sleep on
// debug_rendez, and the park takes no caught note. Returns
// SLEEP_OK on resume, or SLEEP_INTR if the Proc's group started dying while
// stopped (the park sleeps death-only: a terminate latch waits for the
// resume) -> the caller re-loops and client_self_dying() unwinds (DEATH WINS).
// A caller that may not park (client_stop_gives_up) gives its session up
// instead, and its re-loop finds it dead.
// c->lock HELD on entry + exit.
static int client_debug_stop_park(struct p9_client *c, struct p9_rpc *rpc) {
    struct Thread *t = current_thread();
    if (client_stop_gives_up(t)) {
        client_mark_dead_locked(c, false);
        return SLEEP_INTR;
    }
    rpc->stop_parked = true;
    client_unlock(c);
    int drc = proc_stop_sleeper_park(t);
    client_lock(c);
    rpc->stop_parked = false;
    return drc;
}

// Block until rpc->done, the session dies, or my Proc dies (the elected-reader
// loop). c->lock HELD on entry + exit.
static int client_wait(struct p9_client *c, struct p9_rpc *rpc) {
    struct Thread *t = current_thread();
    rpc->sending = false;        // from here a designation reaches me
    for (;;) {
        if (rpc->done)            return CLIENT_WAIT_DONE;
        if (rpc->flushed)         return CLIENT_WAIT_FLUSHED;
        if (rpc->dead)            return CLIENT_WAIT_DEAD;
        if (client_self_dying()) {
            // F6 (round-2): if I was the designated-next reader (a departing
            // reader handed me the role via be_reader + a wake) but my Proc is
            // dying before I reach the election below, the role would be LOST --
            // a surviving Proc's pending op would have no reader to demux/wake
            // it and no future handoff would fire (the dying-reader handoff at
            // line ~282 only runs for a thread that ACTUALLY assumed the role).
            // Re-hand-off before unwinding. Gated on be_reader so the
            // active-reader-dies case (already handed off; be_reader cleared
            // when it assumed the role) and the plain-sleeper case (an active
            // reader still exists) do NOT spuriously double-hand-off.
            if (rpc->be_reader) {
                rpc->be_reader = false;
                client_handoff_reader_locked(c, rpc);
            }
            return CLIENT_WAIT_DIED;
        }
        if (client_stop_pending(t)) {
            // 8c-3 (#89): a stop is pending on my Proc (a debugger stop or, per
            // PTY-1f, a job-control stop -- client_stop_pending reads the
            // disjunction, so an everyday Ctrl-Z gets the SAME role release).
            // I must NOT hold or assume the elected-reader role -- a stopped
            // thread parks (8c-2), and a parked reader freezes every survivor
            // sharing this client until the resume. Release the role
            // (re-hand-off if I was designated the next reader, mirroring the
            // F6 death case) + park role-free + re-loop on resume to
            // re-elect. The handoff skips a stop-parked op, so the role lands
            // on a survivor (or is dropped -> a future survivor op or a role
            // waiter takes it). Every wait below unwinds on a stop and comes
            // back here -- the reader's recv at any byte, the
            // non-reader sleep -- so no waiter parks in place, where it would
            // re-sleep on resume without re-electing. DEBUG-FS-DESIGN 5c.6.
            if (rpc->be_reader) {
                rpc->be_reader = false;
                client_handoff_reader_locked(c, rpc);
            }
            (void)client_debug_stop_park(c, rpc);   // drop c->lock, park, re-acquire
            continue;                          // resumed (or dying): re-check
        }
        if (!c->reader_active) {
            // Become THE reader: read frames (c->lock dropped) until MY reply
            // lands, the session dies, or I'm dying.
            c->reader_active = true;
            rpc->be_reader   = false;
            // 8c-3 (#89): reader_recv_frame manages stop_no_park/stop_unwinds,
            // so a stop unwinds the recv at any byte (the client keeps the
            // partial frame, ARCH 8.8.1.1): the recv returns <= 0 with
            // stop_unwound latched -> `stopped` -> release + hand off the role +
            // park role-free below (the wrapper cleared both flags, so the park
            // PARKS), then re-elect on resume.
            bool stopped     = false;
            bool noteintr    = false;
            for (;;) {
                if (rpc->done || rpc->dead || rpc->flushed) break;
                if (client_self_dying())    break;
                client_unlock(c);
                // A caught note that already interrupted this op is still
                // pending: a later wait for it (the flush wait) is killable only.
                int rr = reader_recv_frame(c, /*caught_ok=*/!rpc->noted);
                client_lock(c);
                if (rr > 0) {
                    demux_frame_locked(c, (size_t)rr);
                    client_send_progress_signal(c);     // #349: a c2s slot freed
                } else if (client_self_dying()) {
                    // death-interrupt: unwind. Clear a possibly-set stop_unwound
                    // (a stop+death in the same sleep sets it) so no branch
                    // leaves the latch set -- symmetric with the arms below (the
                    // reader_recv_frame entry reset already guards a later read;
                    // this is defense-in-depth on the dying path).
                    if (t) { t->stop_unwound = false; t->note_unwound = false; }
                    break;
                } else if (t && t->stop_unwound) {
                    // 8c-3 (#89): my recv was stop-unwound, wherever it was in the
                    // frame (the detour's stop_unwinds branch). F1 re-audit: read the STABLE
                    // stop_unwound latch, NOT client_stop_pending (which re-reads
                    // the stop flags -- each cleared asynchronously by ITS resume:
                    // debug_stop_req by proc_debug_resume on a debugger
                    // detach/death, job_stop_req by the PTY-1f tty:cont fan --
                    // so a resume in this window would misclassify a benign
                    // stop-unwind as a real break -> mark the SHARED session
                    // dead). Not a death, not a real error: release + hand off +
                    // park role-free below. Read+clear (owner-only).
                    t->stop_unwound = false;
                    stopped = true;
                    break;
                } else if (t && t->note_unwound) {
                    // 11b-9p: a CAUGHT note unwound my recv, wherever it was in
                    // the frame (the sched caught branch). Unlike a stop (which re-blocks
                    // on resume), a caught note must UNWIND to the EL0-return tail
                    // so the handler runs: hand off the reader role + return
                    // CLIENT_WAIT_NOTEINTR (NOT re-loop). Survivors never freeze --
                    // the handoff below elects a runnable survivor. Read+clear
                    // (owner-only), a STABLE latch (the F1 re-audit shape).
                    t->note_unwound = false;
                    noteintr = true;
                    break;
                } else {
                    // rr == 0 (clean EOF = peer/server endpoint gone) -> device-
                    // gone; rr < 0 (recv error / malformed) -> transport.
                    client_mark_dead_locked(c, rr == 0);
                }
            }
            c->reader_active = false;
            client_send_progress_signal(c);             // #349: I departed -- a
                                                        // parked sender may self-pump
            client_handoff_reader_locked(c, rpc);
            if (noteintr) {
                // 11b-9p: the reader role is handed to a survivor. client_run
                // then flushes the op and waits for its answer (flush(5),
                // client_flush_wait) before unwinding to my EL0-return tail,
                // where the caught note delivers.
                //
                // F1: re-check rpc->dead FIRST (the else-branch's guard analog).
                // A peer's client_mark_dead_locked in the recv window sets
                // rpc->dead but wakes rpc->rendez, NOT the ch->rendez this reader
                // parked on -- and the sched caught branch's cond
                // (chan_cond_readable) never observes rpc->dead -- so the
                // loop-top rpc->dead check was bypassed (the note arm returns
                // directly, unlike the stop arm which re-loops). A dead session
                // returns DEAD (-EIO), not a futile Tflush + EINTR on a session
                // client_run would wrongly believe OPEN. rpc->done cannot be set
                // here (this thread WAS the parked reader; a prior demux of its
                // own reply would have broken the inner loop at its top check).
                if (rpc->dead) return CLIENT_WAIT_DEAD;
                return CLIENT_WAIT_NOTEINTR;
            }
            if (stopped) {
                // Role released + handed to a survivor; park role-free, then
                // re-loop to re-elect on resume. My reply may have been demuxed by
                // the survivor reader while I was stopped -> the re-loop's
                // rpc->done check returns CLIENT_WAIT_DONE.
                (void)client_debug_stop_park(c, rpc);
            }
            // re-loop: done / dead / dying / stop now decides the return.
        } else {
            // Another thread is the reader. Sleep on MY rpc (c->lock dropped)
            // until my reply lands, the session dies, or I'm handed the reader
            // role. A death-interrupt returns SLEEP_INTR -> the loop-top
            // client_self_dying() returns CLIENT_WAIT_DIED.
            //
            // F7 (round-2): clear a stale be_reader FIRST. If I was handed the
            // role (be_reader set + woken) but lost the election race to a
            // thread that grabbed reader_active before I re-checked, reaching
            // here with be_reader still set makes rpc_wait_cond TRUE -> sleep
            // returns immediately -> I busy-spin (re-lock, re-check, re-sleep)
            // until that reader departs, burning a CPU + contending c->lock
            // (the exact pathology the elected reader removes). Dropping it lets
            // me sleep; the active reader's departure handoff re-wakes me. No
            // lost wakeup: a handoff re-setting be_reader + waking me after this
            // clear is observed by sleep's register-then-observe cond-check.
            rpc->be_reader = false;
            client_unlock(c);
            // 11b-9p: a non-reader waiter (another thread holds the reader role)
            // is caught-note-interruptible. sleep_noteintr returns SLEEP_NOTEINTR
            // only when a caught note is deliverable AND cond was false (the sched
            // !cond guard: data/role/death win over the note). Re-check under
            // c->lock -- a reply may have demuxed, or the role been handed to me,
            // in the unwind->relock window: rpc->done/dead -> fall through so the
            // loop-top returns DONE/DEAD (the reply is preserved); be_reader ->
            // re-hand-off so the role is not lost (the F6 death case), then unwind
            // CLIENT_WAIT_NOTEINTR (client_run flushes the op, flush(5)). Once a
            // note has interrupted this op it stays pending, so the flush wait
            // sleeps killable only.
            //
            // 8c-3 (#89): a stop unwinds this sleep (SLEEP_INTR) instead of
            // parking me in place, so the loop top parks me in
            // client_debug_stop_park and re-runs the election on resume. Parked
            // in place, I would re-sleep on my unchanged cond after the resume
            // and never elect, while a departing reader skipped me as stopped.
            if (t) t->stop_unwinds = true;
            int sr = rpc->noted ? sleep(&rpc->rendez, rpc_wait_cond, rpc)
                                : sleep_noteintr(&rpc->rendez, rpc_wait_cond, rpc);
            if (t) { t->stop_unwinds = false; t->stop_unwound = false; }
            client_lock(c);
            if (sr == SLEEP_NOTEINTR && !rpc->done && !rpc->dead) {
                if (rpc->be_reader) {
                    rpc->be_reader = false;
                    client_handoff_reader_locked(c, rpc);
                }
                return CLIENT_WAIT_NOTEINTR;
            }
        }
    }
}

// #349 send-flow-control park condition. The parked sender retries its send on
// ANY reader progress (send_progress bumped past the snapshot), session death,
// or -- a frame's sender only -- a walk of the transport's room list, which
// every drain of the client->server direction makes: a server that reads
// requests and holds their replies frees room that no reply announces (Plan 9's
// mountio sleeps in the channel's write; Linux's trans_fd writes on POLLOUT).
struct send_wait_ctx { struct p9_client *c; u64 gen; struct poll_waiter *room; };
static int send_wait_cond(void *arg) {
    struct send_wait_ctx *w = (struct send_wait_ctx *)arg;
    return w->c->dead || w->c->send_progress != w->gen ||
           (w->room && w->room->ready);
}

// Park until send_progress moves or the session dies. MULTI-WAITER (R2-F1): N
// senders can be back-pressured on the shared client at once, so each parks on
// its OWN stack Rendez via a poll_waiter on c->send_waiters_list -- a single
// Rendez extincts on the 2nd sleeper (rendez.h). register-then-observe: register
// the hook + snapshot send_progress under c->lock, so a concurrent bump-then-wake
// is either captured by the snapshot (cond true at sleep's re-check) or delivered
// to the now-registered hook -- no lost wake (I-9; the poll.tla
// register-then-observe). The stack Rendez/hook outlive the sleep (unregistered
// under c->lock before this frame pops). c->lock HELD on entry + exit.
//
// A stop unwinds the sleep instead of parking in place; every caller's loop
// then parks me in client_debug_stop_park, where stop_parked keeps a drainer
// from waiting on a reply I cannot dispatch until the resume.
//
// `room` > 0 is a back-pressured frame's size: the transport's room list takes
// a second hook on the same Rendez, filed with its sample, so room freed after
// the failed send wakes the sender, and room there already skips the park. On
// srvconn the skipped park's retry, in the same c->lock hold, fits: only this
// client writes c2s (devsrv refuses EL0 I/O on a kernel-attached conn, the
// attach ended any EL0 write already in flight, and a second attach is
// refused). A
// pipe-backed mount's EL0 attacher keeps its own descriptor for the tx write
// end and may write between the sample and the retry; that costs only its own
// mount a retry, whose stream such a write already breaks. A woken sender's
// retry may find the room taken by another sender first, and parks again. Only
// a drain or a close walks a room list (vote M66), so each wake is room that
// appeared, never a spin.
//
// `again` is when to ask again whatever happens (0: never), for what gives no
// sign of its own: memory for the tag table.
static void client_park_for_progress_locked(struct p9_client *c, size_t room, u64 again) {
    struct Thread     *t = current_thread();
    struct Rendez      pr;
    struct poll_waiter pw, rw;
    rendez_init(&pr);
    poll_waiter_init(&pw, &pr);
    poll_waiter_init(&rw, &pr);
    if (room && p9_transport_send_ready(&c->transport, room, &rw)) {
        poll_waiter_list_unregister(&rw);
        return;
    }
    struct send_wait_ctx w = { c, c->send_progress, room ? &rw : NULL };
    poll_waiter_list_register(&c->send_waiters_list, &pw);
    c->send_waiters++;
    c->send_parks++;
    client_unlock(c);
    if (t) t->stop_unwinds = true;
    (void)tsleep(&pr, send_wait_cond, &w, again);
    if (t) { t->stop_unwinds = false; t->stop_unwound = false; }
    client_lock(c);
    c->send_waiters--;
    poll_waiter_list_unregister(&pw);
    poll_waiter_list_unregister(&rw);
}

// A back-pressured frame's self-pump waits for whichever comes first: a reply's
// bytes (read one, as before) or room for the frame (retry without reading). A
// server that reads requests and holds their replies -- a relay to a stopped
// peer, a server that answers one request only once another arrives -- frees
// room no reply announces, and a pump blocked in recv never sees it. Both hooks
// share one Rendez: the reply hook rides the transport's readiness list, the
// room hook its room list (vote M66). A wake samples both again instead of
// trusting a flag: a reply hook's walk may be bytes short of a frame, and room
// may go to another sender first. A backend that cannot sample room files no
// hook: read, as before. c->lock HELD on entry + exit (dropped across the
// sleep); the reader role HELD.
// Until the session is OPEN the wait also ends at the transport's deadline
// (vote M70). A server that answers Tversion before it reads c2s -- holding
// bytes an EL0 client wrote before the attach took the conn -- and then goes
// quiet would otherwise hold the Tattach here, and the attaching syscall, for
// ever, while the recv beside it is bounded. The client is private until the
// handshake ends, so the lapse latches it dead as the recv's does, and the send
// fails as a slow Rversion fails the attach. An OPEN session takes no deadline:
// a lapse would abandon a shared session's in-flight ops (#841). The session
// cannot turn OPEN under this wait: an Rattach that comes before the Tattach is
// on the wire is a reply to an unsent op, which the demux fails closed.
// With `again` the caller wants no room (0) but memory, which gives no sign of
// its own: a lapse is its time to ask, and the reply it reads meanwhile may do.
enum { ROOM_READ, ROOM_RETRY, ROOM_UNWIND };
struct room_wait_ctx { struct poll_waiter *reply, *room; };
static int room_wait_cond(void *arg) {
    struct room_wait_ctx *w = (struct room_wait_ctx *)arg;
    return w->reply->ready || w->room->ready;
}
static int client_room_or_reply_locked(struct p9_client *c, size_t room, u64 again) {
    struct Thread *t = current_thread();
    u64 deadline = again ? again : p9_session_is_open(&c->session)
                       ? 0 : p9_transport_deadline(&c->transport);
    for (;;) {
        struct Rendez      r;
        struct poll_waiter rh, sh;
        rendez_init(&r);
        poll_waiter_init(&rh, &r);
        poll_waiter_init(&sh, &r);
        bool reply = p9_transport_recv_ready(&c->transport, &rh);
        bool fits  = !reply && room && p9_transport_send_ready(&c->transport, room, &sh);
        int  out   = -1;
        if (reply)                                     out = ROOM_READ;
        else if (fits)                                 out = ROOM_RETRY;
        else if (room && !sh.list)                     out = ROOM_READ;
        else if (c->dead || client_self_dying() ||
                 client_stop_pending(t))               out = ROOM_UNWIND;
        if (out >= 0) {
            poll_waiter_list_unregister(&rh);
            poll_waiter_list_unregister(&sh);
            return out;
        }
        struct room_wait_ctx w = { &rh, &sh };
        client_unlock(c);
        if (t) t->stop_unwinds = true;
        int ts = tsleep(&r, room_wait_cond, &w, deadline);
        if (t) { t->stop_unwinds = false; t->stop_unwound = false; }
        client_lock(c);
        poll_waiter_list_unregister(&rh);
        poll_waiter_list_unregister(&sh);
        if (ts == TSLEEP_TIMEDOUT) {
            if (again) return ROOM_RETRY;
            client_mark_dead_locked(c, false);
            return ROOM_UNWIND;
        }
        if (ts != TSLEEP_AWOKEN) return ROOM_UNWIND;
    }
}

// Send the framed Tmsg in c->out_buf with #349 flow control. c->lock HELD on
// entry + exit. A transiently-FULL c2s ring (P9_TRANSPORT_EAGAIN -- back-pressure
// under #841 pipelining + concurrent large frames) is NOT a session death: the
// sender waits for a reply or for room for its frame, whichever comes first, then
// retries.
// Returns 0 = the whole frame is on the wire; -P9_E_IO = a genuine transport
// break or self-death (the caller cleans up + decides whether to latch dead).
//
// Deadlock-freedom: a back-pressured sender MUST drop c->lock (else it blocks the
// active reader's demux -> the server can't drain s2c -> can't drain c2s -> wedge).
// If no reader is active it takes the role and waits for a reply's bytes (then
// pumps one s2c frame, the reader-election body) or room for its frame (then
// retries unread); else it parks until a reader makes progress or the frame
// fits (register-then-observe on send_progress and on the transport's room
// list). A reply is NOT what frees c2s: the server's read of the request is, and
// a server may read requests and hold their replies (a relay to a stopped peer;
// a server answering one request only once another arrives), so a sender that
// waited for a reply alone could wait for ever over an empty ring (vote M65;
// Plan 9's mountio sleeps in the channel write, Linux's trans_fd writes on
// POLLOUT). A dead server surfaces as a reader EOF/error -> c->dead -> the
// park/loop exits -EIO. The op's
// own frame is NOT on the wire (this send is failing), so no correct server has
// answered it: a reply on its tag that a self-pump reads kills the session at
// the demux, and the pump never applies its own op's reply (no reentrancy on
// rpc). The exception is
// client_flush_wait, whose op IS on the wire: a pump there may demux its own
// reply, which the demux applies as an ordinary reply (flushing is not yet set;
// a staged Tflush is taken back), and rpc->done is re-checked after each unit --
// by the staging loop, and by client_send_flow's loop top while the Tflush
// waits for ring space.
// Wait for ONE unit of progress while back-pressured, then return so the caller
// re-tests its retry condition. With no reader active, take the role: with
// `room` 0, pump one s2c frame (a reply frees its tag and fid slot); with `room`
// > 0, a back-pressured frame's size (client_send_flow), wait for a reply's
// bytes or room for the frame, whichever comes first, and pump the reply or
// leave unread (client_room_or_reply_locked). With a reader active, park until
// it signals progress, or (`room` > 0) until the frame fits. The tag, fid-slot
// and flush-tag waits pass 0: only a reply frees what they need, or, for a tag,
// memory: `again` is when to ask for that once more (0: never). c->lock HELD
// on entry + exit (dropped only across the blocking recv/sleep). Extracted from
// client_send_flow so the FID-LIFECYCLE async-clunk's tag-pool drain reuses the
// IDENTICAL, audited wait/wake body (F1/F2 share this root).
static void client_pump_or_park_locked(struct p9_client *c, struct p9_rpc *rpc,
                                       size_t room, u64 again) {
    if (!c->reader_active) {
        // No reader: take the role and pump one s2c frame myself -- for a
        // back-pressured frame, only once a reply is there -- then retry.
        // Mirrors client_wait's elected-reader body.
        // R2-F3: a recv error/EOF here latches the SHARED session dead via
        // client_mark_dead_locked, identically to the elected reader -- a real
        // peer-gone/transport break is a death for everyone; the fail-close
        // semantics are unchanged from #841 (just now reachable from the send
        // path too, not only the read path).
        c->reader_active = true;
        rpc->be_reader   = false;
        if ((room || again) && client_room_or_reply_locked(c, room, again) != ROOM_READ) {
            // Room came first, or the time to ask again, or a death or a stop: leave
            // the role unread, and the caller's loop retries or unwinds.
            c->reader_active = false;
            client_send_progress_signal(c);
            client_handoff_reader_locked(c, rpc);
            return;
        }
        client_unlock(c);
        // 11b-9p: caught_ok=false -- the send-path self-pump must NOT caught-unwind
        // (it drains OTHER ops' replies to free a c2s slot for MY send; a caught
        // unwind here drains nothing -> the send retry spins). A caught note on a
        // back-pressured sender delivers at its EL0-return tail, as pre-item-11.
        int rr = reader_recv_frame(c, /*caught_ok=*/false);
        client_lock(c);
        struct Thread *self = current_thread();
        if (rr > 0) {
            demux_frame_locked(c, (size_t)rr);
        } else {
            bool unwound = self && self->stop_unwound;   // F1 re-audit: stable latch
            if (unwound) self->stop_unwound = false;     // read+clear (owner-only)
            if (!client_self_dying() && !unwound) {
                // rr <= 0, not self-dying, not a stop-unwind -> a real
                // transport break; latch the shared session dead (#841 fail-close).
                // A stop-unwind (8c-3 F2) skips this -- the role is released below,
                // and client_send_flow / client_drain_until_free_tag parks me at
                // its loop top (else I would spin re-electing without draining).
                // Reading the STABLE stop_unwound latch (not client_stop_pending)
                // closes the F1 async-resume race that would spuriously mark the
                // SHARED session dead on a debugger detach/death mid-stop.
                client_mark_dead_locked(c, rr == 0);
            }
        }
        c->reader_active = false;
        client_send_progress_signal(c);          // a c2s slot / tag may have freed
        client_handoff_reader_locked(c, rpc);
    } else {
        // Another thread is the reader (draining s2c): park until it makes
        // progress, the frame fits, or the session dies, then retry.
        client_park_for_progress_locked(c, room, again);
    }
}

// A frame is on the wire: from now on a reply may answer its tag, and a fid
// slot it holds is owed a reply, so a slot waiter that parked while every
// reservation was off the wire wakes and may read (ARCH 21.12). Every blocking
// push of a tagged frame comes here, in the push's own lock hold. c->lock HELD.
static void client_frame_pushed_locked(struct p9_client *c, const u8 *frame, size_t len) {
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(frame, len, &size, &type, &tag) < 0) return;
    if (p9_session_mark_sent(&c->session, tag)) client_send_progress_signal(c);
}

// client_send_flow return contract (#52): 0 = the whole frame is on the wire;
// CLIENT_SEND_NEVER = the frame NEVER reached the wire and the byte stream is
// INTACT (a self-dying sender refusing to park, the session observed already
// dead, a spill-OOM under back-pressure, or a Tflush whose op's own reply landed
// first -- in every case the transport's all-or-nothing contract means zero
// bytes were pushed), so the caller must reclaim the never-sent tag
// (p9_session_abort_unsent, or flush_retract for a Tflush) and must NOT latch
// the shared session dead; any other negative = a genuine transport break (the
// stream may hold a partial frame), the caller latches dead as before.
#define CLIENT_SEND_NEVER  (-1000)

#ifdef KERNEL_TESTS
// A test's hook, run between a back-pressured frame's failed push and its
// wait's room sample with c->lock DROPPED: c->lock defers a walk to its
// release, which would run a drain's walk after the wait's hook is filed. Held
// apart, a server drain in this window walks before the hook exists, as one on
// another CPU does, and only the room sample can see what it freed.
static void (*g_backpressure_hook)(struct p9_client *c);
static struct p9_client *g_backpressure_hook_client;

void p9_client_test_set_backpressure_hook(struct p9_client *c,
                                          void (*fn)(struct p9_client *c)) {
    __atomic_store_n(&g_backpressure_hook_client, fn ? c : NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_backpressure_hook, fn, __ATOMIC_RELEASE);
}

// A client whose every send ends as a spill that found no memory does.
static struct p9_client *g_unsent_client;

void p9_client_test_set_unsent(struct p9_client *c) {
    __atomic_store_n(&g_unsent_client, c, __ATOMIC_RELEASE);
}

bool p9_client_test_backpressure_hook_release(void) {
    bool left = __atomic_load_n(&g_backpressure_hook, __ATOMIC_ACQUIRE) != NULL ||
                __atomic_load_n(&g_unsent_client, __ATOMIC_ACQUIRE) != NULL;
    p9_client_test_set_backpressure_hook(NULL, NULL);
    p9_client_test_set_unsent(NULL);
    return left;
}

static void client_backpressure_test_window(struct p9_client *c) {
    void (*fn)(struct p9_client *) = __atomic_load_n(&g_backpressure_hook,
                                                     __ATOMIC_ACQUIRE);
    if (!fn || __atomic_load_n(&g_backpressure_hook_client, __ATOMIC_RELAXED) != c)
        return;
    client_unlock(c);
    fn(c);
    client_lock(c);
}
#endif // KERNEL_TESTS

static int client_send_flow(struct p9_client *c, size_t built_len,
                            struct p9_rpc *rpc) {
    // #375: the frame is built in the SHARED c->out_buf, but the pump/park
    // above DROPS c->lock -- and a peer may then legally build ITS frame into
    // out_buf. Pre-spill, the retry pushed built_len bytes of whatever out_buf
    // then held: an equal-length peer frame (two msize-clamped F1 flush
    // Twrites -- the dominant concurrent cold-build shape) went out as a clean
    // DUPLICATE with this frame LOST; the duplicate's second reply landed on
    // the freed-then-reused tag as a WRONG reply (an Rlerror parses cleanly
    // for ANY op -- 9P has no per-tag wire generation), so a stray
    // Rlerror(ENOENT) poisoned a live Twalkgetattr into a persistent negative
    // dentry (the task-#50 S3 ENOENT cluster) and injected stray errors (the
    // write EIO). An unequal-length peer frame fails p9_transport_send's
    // size==len validation -> session death. So: at the FIRST back-pressure,
    // BEFORE the window can open, spill the frame to a private buffer and
    // retry from the spill -- out_buf is never re-read after the lock has
    // dropped, closing the whole class (including the DIED-path Tflush +
    // async-clunk writers, which reuse out_buf assuming the prior frame is
    // fully on the wire). kmalloc under c->lock is non-blocking. The
    // transport's all-or-nothing EAGAIN
    // contract (zero bytes pushed) is what makes the retry-from-spill exact:
    // there is never a partial prefix on the ring -- and it is also what
    // makes the CLIENT_SEND_NEVER exits (self-dying / dead-observed /
    // spill-OOM / a caller that may not wait) safely reclaimable: the server
    // never saw the frame.
    u8 *spill = NULL;
    const u8 *frame = c->out_buf;
    int rc;
    struct Thread *self = current_thread();
    for (;;) {
        if (client_self_dying()) { rc = CLIENT_SEND_NEVER; break; }
        if (c->dead)             { rc = CLIENT_SEND_NEVER; break; }
#ifdef KERNEL_TESTS
        if (__atomic_load_n(&g_unsent_client, __ATOMIC_ACQUIRE) == c) { rpc->no_mem = true; rc = CLIENT_SEND_NEVER; break; }
#endif
        // A noted op's Tflush is owed only while its reply is outstanding. A
        // reply read while the Tflush waited for ring space answers the op: the
        // demux took the Tflush back, and the reply completes the call.
        if (rpc->noted && rpc->done) { rc = CLIENT_SEND_NEVER; break; }
        if (client_stop_ends(rpc, self)) {
            rpc->stopped = true;
            rc = CLIENT_SEND_NEVER;
            break;
        }

        // The push comes before a pending stop parks me: it is all-or-nothing
        // and never sleeps, and a frame left off the wire across a stop holds
        // its tag and any fid slot with no reply owed for as long as the stop
        // lasts (ARCH 21.12: a walk on a full table waits for that slot).
        int src = p9_transport_send(&c->transport, frame, built_len);
        if (src == 0) {                                             // whole frame sent
            client_frame_pushed_locked(c, frame, built_len);
            rc = 0;
            break;
        }
        if (src != P9_TRANSPORT_EAGAIN) {                           // genuine break
            rc = src == P9_TRANSPORT_HUNGUP ? -P9_E_NODEV : -P9_E_IO;
            break;
        }
        if (rpc->no_wait)               { rc = CLIENT_SEND_NEVER; break; }  // never sent

        // Both waits below drop c->lock, opening the #375 out_buf-clobber
        // window: spill FIRST, so the retry pushes the spill, never a peer's
        // overwritten frame.
        if (!spill) {
            spill = kmalloc(built_len, 0);
            if (!spill) { rpc->no_mem = true; rc = CLIENT_SEND_NEVER; break; }   // zero pushed
            client_copy(spill, c->out_buf, built_len);
            frame = spill;
        }
        // 8c-3 (#89, F2): a debugger stop is pending -- park role-free instead
        // of retrying/self-pumping. A stop-unwound self-pump drains nothing (it
        // unwinds before a whole frame), so retrying would SPIN: c2s never
        // frees -> every send EAGAINs -> the Proc never fully-stops -> the
        // debugger's stop HANGS.
        if (client_stop_pending(self)) {
            (void)client_debug_stop_park(c, rpc);
            continue;
        }
#ifdef KERNEL_TESTS
        client_backpressure_test_window(c);
#endif
        client_pump_or_park_locked(c, rpc, built_len, 0);   // a reply or room, then retry
    }
    if (spill) kfree(spill);
    return rc;
}

// A table's next piece, for a payer with a limit (p9_session_tag_lack). c->lock is HELD, let
// go meanwhile and taken again, so the caller looks at everything anew whatever the answer:
// false when the limit or the pool refused, and it asks again only after a wait.
static bool client_grow_asking(struct p9_client *c, enum p9_lack lack, enum p9_grow how) {
    client_unlock(c);
    void *piece = p9_session_piece_alloc(&c->session, lack, how);
    client_lock(c);
    if (!piece) return false;
    if (!p9_session_give(&c->session, lack, piece)) {
        client_unlock(c);                       // a peer has grown the table
        p9_session_piece_free(lack, piece);
        client_lock(c);
    }
    return true;
}

// Drain replies until the op share has a tag: every sync op's wait for a tag
// (ARCH 21.11 part 3, client_await_tag_locked) and the clunks'. FID-LIFECYCLE
// async-clunk F1 is where it began: a clunk that found no tag would leak its
// fid BOUND (send_clunk returns before its fid_unbind), and enough of those
// fill the fid table every Proc on the shared mount uses.
// Draining ANY reply frees its tag, and a reader parked here wakes on every
// freed one. The wait ends because the share's holders are ops the server owes
// a reply and the async share of ops that may park (ARCH 21.11, "Why the wait
// ends"). Where the table may not grow for want of memory, or of room under its
// payer's limit, ops hold no more than half of it, and the wait asks again every
// P9_MEMORY_ASK_NS too: nothing announces that there is some, as in Plan 9's
// resrcwait. `how` is whose memory: the caller's op may be the TCB's, a clunk is
// never (closers send them for everybody). Uses the SAME pump/park body as the send
// flow. c->lock HELD; returns 0 (a tag is free), -P9_E_IO (the session died) or
// -P9_E_AGAIN (the caller is dying on a live session, or may not wait and no tag is
// free; nothing was built, so the fid is still bound and goes to the closer).
#define P9_MEMORY_ASK_NS  100000000ull
static int client_drain_until_free_tag(struct p9_client *c, struct p9_rpc *rpc, enum p9_grow how) {
    struct Thread *self = current_thread();
    for (bool refused = false;;) {
        // Death before the free tag (FID-LIFECYCLE section 9). Round-2 F1 put
        // the free tag first "so the fid unbinds cleanly", but an unbind that
        // is never sent is the leak: a dying caller's build unbinds the fid and
        // its send is then refused at client_send_flow's loop top. Refusing
        // here, before any build, leaves the fid bound for the closer.
        if (c->dead)             return -P9_E_IO;
        if (client_self_dying()) return -P9_E_AGAIN;
        if (p9_session_tag_room(&c->session, how)) return 0;
        const enum p9_lack lack = refused ? P9_LACK_NONE : p9_session_tag_lack(&c->session, false);
        if (lack != P9_LACK_NONE) { refused = !client_grow_asking(c, lack, how); continue; }
        if (rpc->no_wait)        return -P9_E_AGAIN;
        refused = false;
        // 8c-3 (#89, F2): a debugger stop -- park role-free (no frame built, so
        // no spill). Else a stop-unwound self-pump would spin (drains nothing).
        // Resume re-checks has_free_tag.
        if (client_stop_pending(self)) { (void)client_debug_stop_park(c, rpc); continue; }
        client_pump_or_park_locked(c, rpc, 0, p9_session_wants_memory(&c->session)
                                                  ? timer_now_ns() + P9_MEMORY_ASK_NS : 0);
    }
}

// Whose memory a sync op's tag is. The reserve is for the TCB's own requests; a thread of
// the kernel's asks for somebody else (a closer writes what a user's Proc left behind).
static enum p9_grow client_grow_class(void) {
    struct Thread *t = current_thread();
    return t && t->proc != kproc() && p9_client_caller_exempt() ? P9_GROW_EXEMPT : P9_GROW_RECLAIM;
}

// ARCH 21.11 part 3: a sync op that finds no free tag waits for one before its
// build, as a clunk does, instead of failing -P9_E_IO on a full pool -- nothing
// above the client retries, so a write-behind flush that met a full pool lost
// its data. The wait is client_drain_until_free_tag's: killable, and a stop
// parks it holding nothing. A tag found free stays free through the build,
// which runs under this same lock hold. Returns 0, or -P9_E_IO when the session
// died or the caller is dying (nothing built, nothing sent). c->lock HELD.
static int client_await_tag_locked(struct p9_client *c) {
    enum p9_grow how = client_grow_class();
    if (p9_session_tag_room(&c->session, how)) return 0;
    struct p9_rpc token;
    for (size_t i = 0; i < sizeof(token); i++) ((u8 *)&token)[i] = 0;
    return client_drain_until_free_tag(c, &token, how) == 0 ? 0 : -P9_E_IO;
}

// ARCH 21.12: a sync walk naming a new fid that finds no slot below its limit
// grows the table, and failing that waits while a request it may wait for holds
// a slot -- that request's reply, read here or by the elected reader, frees
// the slot or binds its fid -- reading a reply itself when no reader is
// elected or parking until the reader makes progress, as the tag wait does.
// Closes leave their slots reserved and nobody waits on them, so a walk
// refused without reading could find the table full forever. While every such
// request's frame is still off the wire (its sender stopped or back-pressured
// after the build) no reply is owed, so the walk parks instead of reading: the
// push, or a take-back that frees the slot with no frame, signals progress, and
// a reader blocked in the transport would see neither. At the reserve boundary
// a walk for a Proc that is not exempt waits only for requests of such Procs
// (part 6). A fid queued to the closer is waited for as a staged reservation is.
// Before any wait or refusal the kernel's fids on the session are given back
// (part 7): the reclaim's Tclunks are then owed, and the wait reads the Rclunks
// that free their slots. A session runs one such pass at a time. What it has let
// go is for a moment in no count, so while another walk's pass runs a walk is not
// refused before a pass begun since it asked has ended: it takes a slot that comes
// free and reads a reply that is owed as ever, and with neither parks for progress,
// which the pass's end signals. With nothing to wait for: -P9_E_NFILE at the limit,
// -P9_E_NOMEM for want of a chunk. Killable, and a stop parks it holding
// nothing. Returns 0 (a slot is free), -P9_E_NFILE, -P9_E_NOMEM, or -P9_E_IO
// (the session died or the caller is dying; nothing built, nothing sent).
// c->lock HELD.
static int client_await_slot_locked(struct p9_client *c, bool exempt) {
    struct p9_rpc token;
    bool zeroed = false;
    struct Thread *self = current_thread();
    // At the reserve boundary one pass that gave a fid back is enough, another
    // walk's included, if it was begun since the walk asked: insisting on its own
    // after each wait, the walk could lose that race forever (part 6).
    const u64 asked0 = c->reclaims;
    // The passes begun before the walk asked, or before it last waited for a slot.
    // One begun since, whoever began it, looked at all the walk could have found:
    // once it has ended a refusal is true, and a pass that gave back nothing is not
    // repeated in a loop. One begun earlier may have looked too soon. While a reply is
    // owed nobody is refused, and one pass since the walk asked will do, or since the
    // last park: were each wait to earn another, the end of one walk's pass would wake
    // the next walk into its own, and two would go on so until the reply came.
    u64 asked = asked0;
    for (bool refused = false;;) {
        if (c->dead) return -P9_E_IO;
        if (client_self_dying()) return -P9_E_IO;
        enum p9_slot_room room = p9_session_fid_room(&c->session, exempt);
        if (room == P9_SLOT_FREE) return 0;
        const enum p9_lack lack = refused ? P9_LACK_NONE : p9_session_fid_lack(&c->session, exempt);
        if (lack != P9_LACK_NONE) {
            refused = !client_grow_asking(c, lack, exempt ? P9_GROW_EXEMPT : P9_GROW_RECLAIM);
            continue;
        }
        if (!zeroed) {
            for (size_t i = 0; i < sizeof(token); i++) ((u8 *)&token)[i] = 0;
            zeroed = true;
        }
        const bool none  = room == P9_SLOT_FULL || room == P9_SLOT_NOMEM;
        const u64  ended = c->reclaims - (c->reclaiming ? 1u : 0u);
        const bool swept =
            !c->reclaim ||
            (ended > (none ? asked : asked0) &&
             p9_session_park_events(&c->session) == c->reclaim_parks) ||
            (p9_session_at_reserve(&c->session, exempt) && c->reclaim_gave > asked0);
        if (!swept && !c->reclaiming) {
            p9_reclaim_fn fn    = c->reclaim;
            void         *arg   = c->reclaim_arg;
            const u64     parks = p9_session_park_events(&c->session);
            c->reclaims++;
            c->reclaiming = true;
            client_unlock(c);
            int n = fn(arg, exempt);
            client_lock(c);
            c->reclaiming    = false;
            c->reclaim_parks = parks;
            if (n > 0) c->reclaim_gave = c->reclaims;
            client_send_progress_signal(c);
            continue;
        }
        if (none && swept) return room == P9_SLOT_FULL ? -P9_E_NFILE : -P9_E_NOMEM;
        // Below the limit only memory is wanting: as for a tag, ask for it again.
        const u64 again = p9_session_slot_room(&c->session, exempt) == P9_SLOT_GROW
                              ? timer_now_ns() + P9_MEMORY_ASK_NS : 0;
        if (client_stop_pending(self))              (void)client_debug_stop_park(c, &token);
        else if (none || room == P9_SLOT_STAGED)    client_park_for_progress_locked(c, 0, again);
        else                                        client_pump_or_park_locked(c, &token, 0, again);
        refused = false;
        // A wait for a pass alone earns no pass past the one it waits for: a walk
        // racing others' passes would otherwise never be refused.
        if (!none) asked = c->reclaims;
    }
}

// A walk naming a new fid needs a tag and a slot under one lock hold. Either
// wait may drop the lock, so each is asked again after the other's wait.
static int client_await_walk_locked(struct p9_client *c, bool exempt) {
    for (;;) {
        int e = client_await_tag_locked(c);
        if (e != 0) return e;
        e = client_await_slot_locked(c, exempt);
        if (e != 0) return e;
        if (p9_session_has_free_tag(&c->session) &&
            p9_session_slot_room(&c->session, exempt) == P9_SLOT_FREE)
            return 0;
    }
}

bool p9_client_caller_exempt(void) {
    struct Thread *t = current_thread();
    return proc_resource_exempt(t ? t->proc : NULL);
}

// The calling thread's Proc's fid payer in *out, or NULL with no Proc (the slot
// is then charged to nobody). -P9_E_NOMEM when the record cannot be made.
static int client_caller_payer(struct FidPayer **out) {
    struct Thread *t = current_thread();
    *out = NULL;
    if (!t || !t->proc) return 0;
    *out = proc_fid_payer(t->proc);
    return *out ? 0 : -P9_E_NOMEM;
}

// The slot `fid` a walk's build just reserved takes the charge made for it, or
// the charge is undone when the build failed (fid P9_NOFID). Under c->lock.
static void client_charge_settle_locked(struct p9_client *c, u32 fid,
                                        struct FidPayer *payer, bool share) {
    if (!payer) return;
    if (fid == P9_NOFID || p9_session_charge_slot(&c->session, fid, payer, share) != 0)
        fid_payer_uncharge(payer, share);
}

// flush(5) for a Thread that LIVES: a caught note interrupted my wait, but the
// op is in flight on the server, so I may not walk away from its reply. Send a
// Tflush and wait again for the first answer. An original reply is honoured and
// the call completes with it; an Rflush means the server cancelled the op
// (CLIENT_WAIT_FLUSHED -> -P9_E_INTR). Plan 9's mountio and Linux's
// p9_client_rpc do the same. The wait is killable only: the note stays pending
// until my EL0-return tail, and its claim is mine to re-take
// (thread_caught_note_claim), so a note-interruptible wait would return at
// once, every time. With `noted` set, client_wait cannot return NOTEINTR again.
// Returns DONE, FLUSHED, DEAD or DIED; DONE means the demux applied the reply
// into rpc->out, as for any op. c->lock HELD on entry + exit.
static int client_flush_wait(struct p9_client *c, struct p9_rpc *rpc) {
    rpc->noted     = true;
    rpc->stop_ends = false;      // the op is at the server: its Tflush goes, stop or not
    rpc->sending   = true;       // until client_wait: see the handoff
    int flen;
    for (;;) {
        // Each lock drop below lets my reply land first; then no flush is owed.
        if (rpc->done)           return CLIENT_WAIT_DONE;
        if (rpc->dead)           return CLIENT_WAIT_DEAD;
        if (client_self_dying()) return CLIENT_WAIT_DIED;
        flen = p9_session_send_flush(&c->session, c->out_buf, c->out_buf_cap,
                                     rpc->tag);
        if (flen > 0) break;
        // With a flush tag free, no flush can be built for this op: wait for
        // its reply instead, and the note rides the call out.
        if (p9_session_has_flush_tag(&c->session)) return client_wait(c, rpc);
        // No flush tag (a reserved table, full): make one unit of progress,
        // as client_drain_until_free_tag does, but re-check my own reply after
        // each -- a drain loop that waited only for a free tag would keep
        // reading after my answer had come.
        if (client_stop_pending(current_thread())) {
            (void)client_debug_stop_park(c, rpc);
            continue;
        }
        client_pump_or_park_locked(c, rpc, 0, 0);
    }
    // Staged: while my owner waits, the op may still act on its fid.
    p9_session_flush_owner_waits(&c->session, rpc->tag, true);
    int sfr = client_send_flow(c, (size_t)flen, rpc);
    if (sfr == CLIENT_SEND_NEVER) {
        // The Tflush never reached the wire -- my reply came first, or I could
        // not wait -- so the op is an ordinary one again: its reply completes
        // it, or death abandons it (#845). A reply that came first was applied
        // and its tag may already be another op's: the demux took the Tflush
        // back then, and a second take-back here could unstage that op's.
        if (!rpc->done) {
            p9_session_flush_retract(&c->session, rpc->tag);
            client_send_progress_signal(c);   // the flush's tag is free again
        }
        return client_wait(c, rpc);
    }
    if (sfr < 0) client_mark_dead_locked(c, sfr == -P9_E_NODEV);  // part of it may be on the wire
    else         rpc->flushing = true;
    // No reply of mine is stored: the send loop re-checked under this lock hold.
    // From here the demux applies my reply on arrival.
    return client_wait(c, rpc);
}

// #52: take back a tag whose frame never reached the wire -- a Tclunk whole,
// with its fid re-bound for the closer, on a live session -- and wake every
// sender parked for progress: a tag drain parks for exactly this, and a freed
// tag signals nothing else (client_pump_or_park_locked). c->lock HELD.
static int client_take_back_unsent_locked(struct p9_client *c, u16 tag, u8 type) {
    // It mutates the session's tag and fid tables and signals the send list,
    // all of which peers touch under c->lock. The lock word names no owner, so
    // this catches a caller running with the lock free, not one racing a holder.
    ASSERT_OR_DIE(__atomic_load_n(&c->lock.value, __ATOMIC_RELAXED) != 0u,
                  "9p: a tag take-back without the client lock");
    int rc = -P9_E_IO;
    if (type == P9_TCLUNK && !c->dead &&
        p9_session_retract_unsent(&c->session, tag) == 0)
        rc = -P9_E_AGAIN;
    else
        p9_session_abort_unsent(&c->session, tag);
    client_send_progress_signal(c);
    return rc;
}

// What an op never sent for want of memory answers. One that only looks says ENOMEM:
// its reason decides whether a union passes its member by (stalk_shortage), and a
// resolver whether a name is broken. Any other keeps -P9_E_IO, by which the closer
// knows a write it may send again and a lock's caller one that may have been granted.
static int client_no_memory_rc(u8 type, int rc) {
    bool looks = type == P9_TWALK || type == P9_TWALKGETATTR || type == P9_TGETATTR ||
                 type == P9_TLOPEN || type == P9_TREADDIR;
    return looks && rc == -P9_E_IO ? -P9_E_NOMEM : rc;
}

// A dying thread is leaving an op that mutates. The server may have run it, or
// may yet: nobody will invalidate for it, and the client cannot name what it
// touched. Its late reply or Rflush forgets again, for a fill read in between.
static void client_abandon_forgets_locked(struct p9_client *c, u16 tag) {
    struct p9_outstanding *e = p9_session_entry(&c->session, tag);
    if (e && e->active && e->mutates) larder_forget_all(&c->larder);
}

// Submit the Tmsg already built into c->out_buf (built_len bytes; the caller's
// session_send_* allocated the tag and marked it outstanding), run the
// elected-reader wait, dispatch the reply, surface the result in *out. c->lock
// HELD on entry + exit. Returns 0 / -P9_E_IO / -<server errno>. On a death-
// interrupt the Thread is unwinding to its EL0-return die-check; the return is
// immaterial (it never re-enters EL0). *unsent, when asked, is set when the
// frame never reached the wire and its tag was taken back: the server never saw
// the op, and the session may still be live. With `stop_ends` a stop of the
// caller's Proc before the send is one such end, and answers P9_CLIENT_STOPPED.
static int client_run_ex(struct p9_client *c, size_t built_len,
                         struct p9_dispatch_result *out,
                         const struct p9_reply_into *into, bool *unsent, bool stop_ends) {
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(c->out_buf, built_len, &size, &type, &tag) < 0) {
        // Unreachable by construction (session_send_* built the frame), but a
        // future builder bug would otherwise leak the just-marked tag on a
        // LIVE session with no way to identify it -- mirror submit_async's
        // fail-closed posture (the orphaned tag is moot on a dead session).
        client_mark_dead_locked(c, false);
        return -P9_E_IO;
    }

    if (tag == P9_NOTAG) {
        // Tversion (the only NOTAG message; serial handshake path -- single-
        // threaded on a fresh client, so send + recv-one + dispatch is safe).
        //
        // #360: drop c->lock across the exchange -- its recv BLOCKS (the
        // srvconn/spoor transports tsleep), and a plain spinlock may never be
        // held across sched() (the lock-across-sleep class; sched() asserts).
        // The drop is data-race-free by the same argument that made the old
        // held-across-recv shape deadlock-free: Tversion exists only inside
        // p9_client_handshake on a client that is PRIVATE by construction
        // (p9_attached_create has not yet published it -- no spoor, no handle,
        // no peer thread can reach c->lock / out_buf / session). The elected-
        // reader steady state already follows this exact drop discipline
        // (client_wait line ~384).
        //
        // A stop parks the exchange where it sleeps, but for a caller that may not
        // park (client_stop_gives_up): its sleep unwinds, which fails the exchange.
        struct Thread *self = current_thread();
        const bool unwinds = self && self->stop_gives_up != STOP_PARKS;
        if (unwinds) { self->stop_unwinds = true; self->stop_unwound = false; }
        client_unlock(c);
        int rc = p9_transport_exchange(&c->transport, &c->session,
                                       c->out_buf, built_len, out);
        client_lock(c);
        if (unwinds) {
            self->stop_unwinds = false;
            if (rc != 0 && self->stop_unwound) (void)client_stop_gives_up(self);
            self->stop_unwound = false;
        }
        return map_error(0, rc, out);
    }
    if (!p9_session_entry(&c->session, tag)) {
        client_mark_dead_locked(c, false);   // as above: fail closed, not leak
        return -P9_E_IO;                 // the session never allocates such a tag
    }

    struct p9_rpc rpc;
    rpc.tag         = (u16)tag;
    rpc.done        = false;
    rpc.dead        = false;
    rpc.be_reader   = false;
    rpc.sending     = false;
    rpc.on_complete = NULL;          // sync (WAKE_RENDEZ): the submitter waits
    rpc.noted       = false;
    rpc.flushing    = false;
    rpc.flushed     = false;
    rpc.apply_rc    = 0;
    rpc.out         = out;           // the reader applies my reply into these
    rpc.into        = into ? *into : (struct p9_reply_into){ 0 };
    rpc.stop_parked = false;
    rpc.no_wait     = false;
    rpc.no_mem      = false;
    rpc.stop_ends   = stop_ends;
    rpc.stopped     = false;
    rendez_init(&rpc.rendez);

    client_register(c, tag, &rpc);
    rpc.sending      = true;         // until client_wait: see the handoff

    // Send the framed Tmsg with #349 flow control. c->lock HELD: holding it
    // serializes senders so two frames never interleave; a transiently-full c2s
    // ring (back-pressure under #841 pipelining) is drained + retried inside
    // client_send_flow, NOT a death (the pre-#349 path marked the whole session
    // dead here, killing every other op including in-flight text page-ins).
    int sfr = client_send_flow(c, built_len, &rpc);
    if (sfr == CLIENT_SEND_NEVER) {
        // #52: the frame never reached the wire and the stream is intact (a
        // self-dying sender, a dead-observed session, or a spill-OOM -- all
        // zero-bytes-pushed by the all-or-nothing contract). Reclaim the tag
        // (never-sent => I-10-safe) and leave the session LIVE for peers --
        // pre-#52 the self-dying path leaked the slot and the spill-OOM
        // latched the whole shared session dead. A Tclunk on a live session
        // is taken back whole instead (FID-LIFECYCLE section 9): the server
        // still holds its fid, so the fid is re-bound and the caller hands it
        // to the closer. Every other op keeps -P9_E_IO: P9_E_AGAIN is EAGAIN,
        // which a read must never surface for a spill-OOM.
        client_unregister(c, tag, &rpc);
        if (unsent) *unsent = true;
        int trc = client_take_back_unsent_locked(c, (u16)tag, type);
        if (rpc.stopped) return P9_CLIENT_STOPPED;
        return rpc.no_mem ? client_no_memory_rc(type, trc) : trc;
    }
    if (sfr < 0) {
        client_unregister(c, tag, &rpc);
        // A genuine transport break: the stream may hold a partial frame, so
        // latch the session dead (every op then fails closed). The tag slot is
        // moot on a dead session (teardown reclaims).
        if (!c->dead)
            client_mark_dead_locked(c, sfr == -P9_E_NODEV);
        return -P9_E_IO;
    }

    int wr = client_wait(c, &rpc);
    if (wr == CLIENT_WAIT_NOTEINTR && type != P9_TCLUNK) {
        wr = client_flush_wait(c, &rpc);
        // The op ended on its own answer, so the unwind cancelled nothing: a server's
        // Rlerror(EINTR) that beat the flush is an error to report, not a call to
        // re-issue. A later op of this call that unwinds marks it again.
        if (wr == CLIENT_WAIT_DONE) current_thread()->note_call_unwound = false;
    }
    if ((wr == CLIENT_WAIT_DIED || wr == CLIENT_WAIT_NOTEINTR) &&
        type == P9_TCLUNK) {
        // A Tclunk is never flushed (FID-LIFECYCLE section 9, flush(5)): a
        // flush the server honours cancels the clunk, and the fid -- unbound
        // at the build -- would then stay live on the server with nobody left
        // to clunk it. The Tclunk is on the wire, so leave it in flight
        // without an owner, exactly like p9_client_clunk_async's: its Rclunk
        // drains ownerless and frees the tag and the slot. The clunk will
        // happen, so the caller is told it did.
        client_unregister(c, tag, &rpc);
        return 0;
    }
    if (wr == CLIENT_WAIT_FLUSHED) {
        // flush(5): the Rflush came first, so the server cancelled the op and
        // it counts as never sent. The demux freed both tags and dropped my
        // registration; the note delivers at my EL0-return tail.
        return -P9_E_INTR;
    }
    if (wr == CLIENT_WAIT_DIED && rpc.flushing) {
        // Death in the flush wait. My Tflush is on the wire, and neither answer
        // has come (either would have ended the wait first), so I still hold
        // the registration. Drop it; the Rflush and any late original reply
        // drain ownerless, as the abandon below leaves them, and the op's fid
        // is the closer's to clunk.
        client_unregister(c, tag, &rpc);
        p9_session_flush_owner_waits(&c->session, (u16)tag, false);
        client_abandon_forgets_locked(c, (u16)tag);
        struct cons_diag_line dl;
        cons_diag_line_init(&dl);
        cons_diag_line_puts(&dl, "9p: op abandoned (tag ");
        cons_diag_line_putdec(&dl, (u64)tag);
        cons_diag_line_puts(&dl, ", death, in its flush wait)\n");
        cons_diag_line_emit(&dl);
        return -P9_E_IO;
    }
    if (wr == CLIENT_WAIT_DIED) {
        // My Proc is dying: nobody will read the result, so abandon the op
        // (#845) rather than wait for its answer: drop the inflight
        // registration (the reader must not touch my memory once I return),
        // then send a Tflush(oldtag=tag) so the server promptly
        // releases the request and the tag is reclaimed when the Rflush arrives
        // -- drained ownerless by a survivor's reader via demux_frame_locked.
        // send_flush leaves the tag ACTIVE + awaiting_flush:
        // per 9P the tag is reusable only after the Rflush, so a stray late
        // original reply can never be mis-attributed to a reused tag (I-10).
        // The Tflush send is a non-blocking ring write under c->lock (reusing
        // out_buf, whose prior frame was already pushed to the ring). Reaching
        // DIED means rpc->dead was false (DEAD is checked first in
        // client_wait), so c->dead is false and the session is OPEN here. If
        // the flush cannot be built/sent (no tag: a reserved table, full /
        // send fail), fall back to the pre-#845 reclaim path -- the tag stays
        // active, reclaimed by the
        // eventual late reply or session teardown (no regression); a failed
        // transport write means the byte stream is broken, so latch dead.
        client_unregister(c, tag, &rpc);
        client_abandon_forgets_locked(c, (u16)tag);
        int flen = p9_session_send_flush(&c->session, c->out_buf,
                                         c->out_buf_cap, (u16)tag);
        const char *flush_note = ", no flush staged)\n";
        if (flen <= 0) {
            // R2-F1: no flush could be staged (no tag at the abandon instant:
            // a reserved table, full) -- the owner is still gone; mark
            // abandoned so the
            // #294 cancel-then-close clunk is not refused (see rollback).
            p9_session_mark_abandoned(&c->session, (u16)tag);
        }
        if (flen > 0) {
            int fsr = p9_transport_send(&c->transport, c->out_buf, (size_t)flen);
            flush_note = ", flush sent)\n";
            if (fsr == P9_TRANSPORT_EAGAIN) {
                flush_note = ", flush rolled back)\n";
                // #53: a transiently-full c2s ring is BACK-PRESSURE, not a
                // break. A dying thread must not park (it is unwinding), and
                // latching the SHARED session dead here is the #349 collapse
                // on a different send path. Roll the flush back (the flush
                // frame never left -> its tag is I-10-safe to free) and fall
                // to the pre-#845 ownerless reclaim: the tag stays
                // ACTIVE until the late original reply is drained by a
                // survivor's reader, or session teardown reclaims it.
                p9_session_flush_rollback(&c->session, (u16)tag);
                client_send_progress_signal(c);   // the flush's tag is free again
            } else if (fsr < 0) {
                flush_note = ", flush send failed)\n";
                client_mark_dead_locked(c, fsr == P9_TRANSPORT_HUNGUP);
            } else {
                client_frame_pushed_locked(c, c->out_buf, (size_t)flen);
            }
        }
        {
            struct cons_diag_line dl;
            cons_diag_line_init(&dl);
            cons_diag_line_puts(&dl, "9p: op abandoned (tag ");
            cons_diag_line_putdec(&dl, (u64)tag);
            cons_diag_line_puts(&dl, ", death");
            cons_diag_line_puts(&dl, flush_note);
            cons_diag_line_emit(&dl);
        }
        return -P9_E_IO;
    }
    if (wr == CLIENT_WAIT_DONE) {
        // The reader applied my reply into *out when it read it and dropped my
        // registration then; my tag may already serve another op (or, under a
        // flush, waits for its Rflush), so the registration is not mine to touch.
        return map_error(0, rpc.apply_rc, out);
    }
    // CLIENT_WAIT_DEAD: the session died under me.
    client_unregister(c, tag, &rpc);
    return -P9_E_IO;
}

static int client_run(struct p9_client *c, size_t built_len,
                      struct p9_dispatch_result *out) {
    return client_run_ex(c, built_len, out, NULL, NULL, false);
}

// For an op whose reply has a variable part.
static int client_run_into(struct p9_client *c, size_t built_len,
                           struct p9_dispatch_result *out, struct p9_reply_into into) {
    return client_run_ex(c, built_len, out, &into, NULL, false);
}

// =============================================================================
// Asynchronous (Loom) front-end -- the pluggable-completion seam (Loom-2b).
//
// submit_async sends an op + registers it WITHOUT blocking; the reply is
// demuxed later by the role holder or a fan-in waiter's reader_pump_ready (the
// ENTER, the SQPOLL kthread, the dev9p poll kthread), which invokes
// rpc->on_complete (the POST_CQE front-end). The
// elected-reader / demux machinery is unchanged; only the completion ACTION is
// pluggable (one engine, two front-ends -- LOOM.md §8.4).
// =============================================================================

int p9_client_async_error(struct p9_client *c, int rc) {
    if (!c || c->magic != P9_CLIENT_MAGIC) return rc;
    client_lock(c);
    if (c->dead) rc = client_death_status_locked(c);
    client_unlock(c);
    return rc;
}

void p9_client_async_prepare(struct p9_client *c) {
    if (!c || c->magic != P9_CLIENT_MAGIC) return;
    client_lock(c);
    while (!c->dead && p9_session_is_open(&c->session) &&
           !(p9_session_async_room(&c->session, P9_GROW_RECLAIM) &&
             p9_session_tag_room(&c->session, P9_GROW_RECLAIM))) {
        const enum p9_lack lack = p9_session_tag_lack(&c->session, true);
        if (lack == P9_LACK_NONE || !client_grow_asking(c, lack, P9_GROW_RECLAIM)) break;
    }
    client_unlock(c);
}

int p9_client_submit_async(struct p9_client *c, struct p9_rpc *rpc,
                           p9_session_build_fn build, void *build_ctx) {
    // Reject WITHOUT firing on_complete: nothing was taken over yet, and an
    // absent on_complete is precisely what we'd need to complete the op.
    if (!c || c->magic != P9_CLIENT_MAGIC)     return -P9_E_INVAL;
    if (!rpc || !rpc->on_complete || !build)   return -P9_E_INVAL;

    client_lock(c);
    // Whose memory: the snapshot of a poll is sent by the thread that waits for it.
    const enum p9_grow how = rpc->no_wait ? P9_GROW_SPARE
                           : rpc->awaited ? client_grow_class() : P9_GROW_RECLAIM;
    bool refused = rpc->no_wait;        // its caller holds a lock, and has asked before
    for (u32 reads = 0;; client_lock(c)) {
        if (c->dead || !p9_session_is_open(&c->session)) {
            // A dead session answers with the reason it died, as it answered the
            // ops in flight: a ring with none learns it from its next one.
            int e = c->dead ? client_death_status_locked(c) : -P9_E_IO;
            client_unlock(c);
            rpc->on_complete(rpc, e, NULL);   // own it: complete + bail
            return e;
        }
        if (c->progress && c->progress->io.tx) {
            // The shared out_buf is immutable until the partial frame is sent.
            client_unlock(c);
            rpc->on_complete(rpc, -P9_E_AGAIN, NULL);
            return -P9_E_AGAIN;
        }
        // A full share is a shortage, not a failure of this op: a sync op waits
        // for a tag (client_await_tag_locked), but an async submitter must not
        // block, so the op completes with the retryable -P9_E_AGAIN before
        // anything is built -- a build failure would read as -EIO. Async ops hold
        // at most the async share (ARCH 21.11 part 2), so a server that defers
        // them cannot take the tags the ops a thread waits on need.
        // One that is `awaited` is answered at once, as a sync op is, and is counted as one.
        if ((rpc->awaited || p9_session_async_room(&c->session, how)) &&
            p9_session_tag_room(&c->session, how)) break;
        const enum p9_lack lack = refused ? P9_LACK_NONE : p9_session_tag_lack(&c->session, !rpc->awaited);
        if (lack != P9_LACK_NONE) refused = !client_grow_asking(c, lack, how);
        client_unlock(c);
        if (lack != P9_LACK_NONE) continue;
        // The replies that give tags back may have come with nobody to read them:
        // whoever sends a clunk does not wait for it, and a ring with nothing in
        // flight reads for no session. So read what is there, a chunk's worth at most.
        if (rpc->no_wait || reads++ == P9_TAG_CHUNK ||
            p9_client_reader_pump_ready(c) != P9_PUMP_PROGRESS) {
            int e = p9_client_async_error(c, -P9_E_AGAIN);
            rpc->on_complete(rpc, e, NULL);
            return e;
        }
    }
    // Build the Tmsg into the shared out_buf under the lock (allocating the tag
    // + marking it outstanding); a >0 return is a well-formed frame.
    int built = build(&c->session, c->out_buf, c->out_buf_cap, build_ctx);
    if (built <= 0) {
        // A walk with no free fid slot is a shortage too (ARCH 21.12): the
        // retryable -P9_E_AGAIN while a reply owed will free one, -P9_E_NFILE
        // at its limit with nothing owed, -P9_E_NOMEM when the table could
        // not grow and nothing is owed, -P9_E_MFILE past its Proc's share.
        // Nothing was built.
        int e = (built == -P9_E_AGAIN || built == -P9_E_NFILE ||
                 built == -P9_E_NOMEM || built == -P9_E_MFILE) ? built : -P9_E_IO;
        client_unlock(c);
        rpc->on_complete(rpc, e, NULL);
        return e;
    }
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(c->out_buf, (size_t)built, &size, &type, &tag) < 0 ||
        tag == P9_NOTAG || !p9_session_entry(&c->session, tag)) {
        // Unreachable for a conforming builder (a session_send_* writes a valid
        // tagged frame). If it ever fires, `build` already marked an outstanding
        // tag we cannot track (the header is unparseable / NOTAG / out of range),
        // so latch the session dead -- fail closed; the orphaned outstanding tag
        // is then moot (the session is unusable) -- and complete this op. `rpc`
        // is not yet registered, so mark_dead does not double-fire it.
        client_mark_dead_locked(c, false);
        client_unlock(c);
        rpc->on_complete(rpc, -P9_E_IO, NULL);
        return -P9_E_IO;
    }
    rpc->tag       = (u16)tag;
    rpc->done      = false;
    rpc->dead      = false;
    rpc->be_reader = false;
    rpc->stop_parked = false;       // sync-only: kept inert, as below
    rpc->noted     = false;         // flush(5) state is sync-only: kept inert
    rpc->flushing  = false;
    rpc->flushed   = false;
    rpc->apply_rc  = 0;
    rpc->out       = NULL;          // async: the result goes to on_complete
    rpc->into      = (struct p9_reply_into){ 0 };
    rpc->sending   = false;
    rendez_init(&rpc->rendez);      // unused for async, but kept inert
    p9_session_mark_async(&c->session, tag, !rpc->awaited);
    client_register(c, tag, rpc);

    if (c->progress) {
        rpc->sending = true;
        c->progress->sending = rpc;
        if (p9_transport_progress_queue(&c->progress->io, c->out_buf,
                                        (size_t)built) < 0) {
            client_mark_dead_locked(c, false);
            client_unlock(c);
            return -P9_E_IO;
        }
        c->total_ops++;
        client_unlock(c);
        return 0;
    }

    int src = p9_transport_send(&c->transport, c->out_buf, (size_t)built);
    if (src == P9_TRANSPORT_EAGAIN) {
        // A full send ring is back-pressure, not a break, as on the sync path
        // (client_send_flow) and the abandon Tflush. The transport pushed zero
        // bytes, so the server never saw this op: take it back whole -- the
        // tag (never-sent, so I-10-safe) and a Tclunk's fid -- and leave the
        // SHARED session live. The submitter cannot wait the ring out, so the
        // op completes with the retryable -P9_E_AGAIN.
        client_unregister(c, tag, rpc);
        p9_session_retract_unsent(&c->session, tag);
        client_send_progress_signal(c);   // a tag drain parks for a freed tag
        client_unlock(c);
        rpc->on_complete(rpc, -P9_E_AGAIN, NULL);
        return -P9_E_AGAIN;
    }
    if (src < 0) {
        // The byte stream is broken: latch dead + complete every in-flight op.
        // `rpc` is registered, so mark_dead fires its on_complete (error CQE).
        client_mark_dead_locked(c, src == P9_TRANSPORT_HUNGUP);
        client_unlock(c);
        return -P9_E_IO;
    }
    client_frame_pushed_locked(c, c->out_buf, (size_t)built);
    c->total_ops++;
    client_unlock(c);
    return 0;
}

// Private clients reuse the same builders, tag table and demux. The progress
// cursor only changes byte delivery: no blocking path may touch its out_buf.
int p9_client_progress_bind(struct p9_client *c, struct p9_client_progress *p,
                            struct p9_transport_try_ops ops, u32 principal,
                            u64 deadline_ns) {
    if (!c || c->magic != P9_CLIENT_MAGIC || !p) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress || c->dead || c->reader_active ||
        c->session.state != P9_SESS_INIT || c->session.total_sent ||
        p9_session_inflight(&c->session)) {
        client_unlock(c); return -P9_E_INVAL;
    }
    *p = (struct p9_client_progress){0};
    if (p9_transport_progress_init(&p->io, &c->transport, ops,
                                   c->session.msize) < 0) {
        client_unlock(c); return -P9_E_INVAL;
    }
    p->sending = NULL;
    p->rx_next = false;
    c->progress = p;
    int rc = p9_handshake_progress_init(&p->handshake, &c->session, &p->io,
                                        c->out_buf, c->out_buf_cap, principal,
                                        deadline_ns);
    if (rc < 0) client_mark_dead_locked(c, false);
    client_unlock(c);
    return rc;
}

void p9_client_progress_abort(struct p9_client *c) {
    if (!c || c->magic != P9_CLIENT_MAGIC) return;
    client_lock(c);
    if (c->progress) client_mark_dead_locked(c, false);
    client_unlock(c);
}

int p9_client_progress_step(struct p9_client *c, u64 now_ns) {
    if (!c || c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    struct p9_client_progress *p = c->progress;
    if (!p) { client_unlock(c); return -P9_E_INVAL; }
    if (c->dead) { int rc = client_death_status_locked(c); client_unlock(c); return rc; }
    if (p->handshake.phase != P9_HS_READY) {
        int rc = p9_handshake_progress_step(&p->handshake, now_ns);
        if (rc < 0) client_mark_dead_locked(c, p->io.hungup);
        client_unlock(c);
        return rc;
    }
    int rc;
    if (p->io.tx && !p->rx_next && !p->io.peer_gone) {
        p->rx_next = true;
        rc = p9_transport_progress_send(&p->io);
        // The reader gives the reason, after the replies that came before the end:
        // which of the two meets it first is a race, and both must answer the same.
        if (rc == P9_TRANSPORT_HUNGUP) rc = 1;
        else if (rc > 0) {
            if (p9_session_mark_sent(&c->session, p->sending->tag)) client_send_progress_signal(c);
            p->sending->sending = false;
            p->sending = NULL;
        }
    } else {
        p->rx_next = false;
        rc = p9_transport_progress_recv(&p->io);
        if (rc > 0) { demux_frame_locked(c, (size_t)rc); rc = 1; }
    }
    if (rc < 0) client_mark_dead_locked(c, p->io.hungup);
    if (c->dead) rc = client_death_status_locked(c);
    client_unlock(c);
    return rc;
}

// A closed transport samples as ready (a recv on it fails at once), but a
// backend that does not own its ends still reads the live stream, where
// recv_now finds nothing: a pumper would loop between the two forever.
static bool client_unreadable_locked(const struct p9_client *c) {
    return c->dead || c->transport.state == P9_TRANS_CLOSED;
}

int p9_client_reader_pump_ready(struct p9_client *c) {
    if (!c || c->magic != P9_CLIENT_MAGIC) return P9_PUMP_DEAD;
    client_lock(c);
    if (c->progress) { client_unlock(c); return -P9_E_INVAL; }
    if (client_unreadable_locked(c)) { client_unlock(c); return P9_PUMP_DEAD; }
    if (c->reader_active)            { client_unlock(c); return P9_PUMP_BUSY; }
    if (!p9_transport_recv_ready(&c->transport, NULL)) {
        client_unlock(c);
        return P9_PUMP_IDLE;
    }
    c->reader_active = true;
    client_unlock(c);

    // Reads only what is waiting, so it never sleeps: a server that stops
    // inside a frame, or another reader of the backend that took the bytes
    // sampled above, leaves the frame's bytes with the client for the next
    // reader (LOOM.md 8.6). c->lock dropped (single reader).
    int rr = do_reader_recv_frame(c, /*now=*/true);

    client_lock(c);
    int ret;
    if (rr > 0) {
        demux_frame_locked(c, (size_t)rr);
        ret = P9_PUMP_PROGRESS;
    } else if (rr == P9_FRAME_PARTIAL) {
        ret = P9_PUMP_IDLE;
    } else {
        // rr == 0 (clean EOF = peer/server endpoint gone) -> device-gone
        // (-P9_E_NODEV CQEs); rr < 0 (recv error) -> transport (-P9_E_IO).
        client_mark_dead_locked(c, rr == 0);
        ret = P9_PUMP_DEAD;
    }
    c->reader_active = false;
    // As client_wait's reader does on departure: a sender parked for progress
    // (back-pressure, or a full tag pool) wakes, and may now self-pump. Without
    // it, a sender that parked because a pump held the role slept on after the
    // pump left: the handoff below never designates a sender.
    client_send_progress_signal(c);
    client_handoff_reader_locked(c, NULL);
    client_unlock(c);
    return ret;
}

#ifdef KERNEL_TESTS
void p9_client_handoff_reader(struct p9_client *c) {
    if (!c || c->magic != P9_CLIENT_MAGIC) return;
    client_lock(c);
    client_handoff_reader_locked(c, NULL);
    client_unlock(c);
}
#endif // KERNEL_TESTS

int p9_client_reader_hook(struct p9_client *c, struct p9_reader_hook *h) {
    if (!c || c->magic != P9_CLIENT_MAGIC || !h) return -P9_E_INVAL;
    h->pw.ready = false;   // off every list: only its owner touches it
    h->place    = P9_HOOK_NONE;
    client_lock(c);
    int rc = 1;
    if (client_unreadable_locked(c)) {
        rc = -P9_E_IO;
    } else if (c->reader_active) {
        // Hooked under c->lock, which every release of the role holds: a
        // release before this point was seen above, one after it finds the
        // hook (register-then-observe, I-9). The holder reads whatever arrives
        // meanwhile, so the readiness list is not needed -- and would be wrong
        // alone: a holder that leaves over a frame already arrived walks no
        // readiness list (loom_role.tla BUGGY_READY_HOOK_WHEN_HELD).
        poll_waiter_list_register(&c->role_waiters_list, &h->pw);
        c->role_waiters++;
        h->place = P9_HOOK_ROLE;
    } else if (p9_transport_recv_ready(&c->transport, &h->pw)) {
        // A frame waits on a free role: nothing to sleep for. The backend may
        // have filed the hook with its sample; take it back off.
        poll_waiter_list_unregister(&h->pw);
        rc = 0;
    } else {
        // The backend filed the hook with its sample, so an arrival after the
        // sample walks the list and finds it. A sync op that takes the role
        // meanwhile reads what arrives, and the arrival still wakes us.
        h->place = P9_HOOK_READY;
    }
    client_unlock(c);
    return rc;
}

void p9_client_reader_unhook(struct p9_client *c, struct p9_reader_hook *h) {
    if (!c || !h) return;
    if (h->place == P9_HOOK_ROLE) {
        client_lock(c);
        // pw->list is written only by its owner's register and unregister.
        if (h->pw.list == &c->role_waiters_list) {
            poll_waiter_list_unregister(&h->pw);
            c->role_waiters--;
        }
        client_unlock(c);
    } else if (h->place == P9_HOOK_READY) {
        // The backend's own list and lock; the caller's pin keeps the backend.
        poll_waiter_list_unregister(&h->pw);
    }
    h->place = P9_HOOK_NONE;
}

void p9_client_abandon_async(struct p9_client *c, struct p9_rpc *rpc) {
    // Quiesce ONE in-flight async op (Loom teardown / #898). This is the async
    // analog of client_run's CLIENT_WAIT_DIED path (#845): the Loom is being
    // destroyed with `rpc` possibly still in flight, so the engine must drop the
    // registration -- after which NO future demux / mark_dead can fire
    // rpc->on_complete -- and Tflush the op so the server releases the request
    // and the tag is reclaimed by the Rflush (a late original reply is then
    // discarded ownerless by demux_frame_locked, never mis-attributed to a
    // reused tag: 9P forbids reusing oldtag until the Rflush -- the I-10
    // reuse-race guard).
    //
    // Crucially this runs UNDER c->lock, so it is mutually exclusive with the
    // demux / mark_dead that also touch the registration. The check
    // `client_owner(c, tag) == rpc` is the authoritative state:
    //   - STILL ours: the reply has not been demuxed; we clear + Tflush, and the
    //     caller (loom_free) then tears down the container with NO on_complete
    //     having fired (the op is "abandoned", no CQE -- the spec's Teardown).
    //   - NOT ours (NULL or a reused tag): the reply was already demuxed (or the
    //     session died), so on_complete ALREADY fired (terminal); this is a
    //     no-op and the caller just reclaims the container.
    // Either way, after this returns rpc is registered nowhere -> the
    // caller owns the container's teardown with no concurrent completer.
    if (!c || c->magic != P9_CLIENT_MAGIC || !rpc) return;
    client_lock(c);
    if (c->progress) {
        // Preserve abandon's no-callback promise for this RPC, then abort the
        // exclusive stream instead of waiting for peer flush acknowledgement.
        client_unregister(c, rpc->tag, rpc);
        client_mark_dead_locked(c, false);
        client_unlock(c);
        return;
    }

    u16 tag = rpc->tag;
    if (client_owner(c, tag) == rpc) {
        client_unregister(c, tag, rpc);
        // Reaching here, the reply never arrived (inflight still ours), so the
        // op never completed: c->dead would have fired mark_dead (clearing the
        // slot). Send the Tflush only on a live, open session. send_flush leaves
        // the tag reserved (awaiting_flush). A failed
        // build/send means the byte stream is broken -> latch dead (no
        // regression vs the pre-#845 reclaim; the tag is then moot). The send is
        // a non-blocking ring write reusing out_buf under c->lock. A Tclunk is
        // never flushed (FID-LIFECYCLE section 9): it stays in flight without
        // an owner, like p9_client_clunk_async's, and its Rclunk drains
        // ownerless.
        if (p9_session_entry(&c->session, tag)->kind != P9_TCLUNK &&
            !c->dead && p9_session_is_open(&c->session)) {
            int flen = p9_session_send_flush(&c->session, c->out_buf,
                                             c->out_buf_cap, tag);
            if (flen <= 0) {
                // R2-F1: flush-less abandon (see the DIED-path twin).
                p9_session_mark_abandoned(&c->session, tag);
            }
            if (flen > 0) {
                int fsr = p9_transport_send(&c->transport, c->out_buf,
                                            (size_t)flen);
                if (fsr == P9_TRANSPORT_EAGAIN) {
                    // #53: back-pressure, not a break (see the DIED-path
                    // twin). Roll the flush back; the abandoned op's tag
                    // stays reserved until its late reply drains ownerlessly
                    // or teardown reclaims -- never latch the shared session.
                    p9_session_flush_rollback(&c->session, tag);
                    client_send_progress_signal(c);   // the flush's tag is free again
                } else if (fsr < 0) {
                    client_mark_dead_locked(c, fsr == P9_TRANSPORT_HUNGUP);
                } else {
                    client_frame_pushed_locked(c, c->out_buf, (size_t)flen);
                }
            }
        }
    }
    client_unlock(c);
}

#ifdef KERNEL_TESTS
// Mark the session DEVICE-GONE (MENAGERIE.md section 10): the explicit entry
// point for a holder of the client (a device-teardown / warden-removal hook)
// to proactively fail every in-flight ASYNC (Loom) op with a -P9_E_NODEV
// terminal CQE. Idempotent: on an already-dead session the in-flight slots are
// cleared, so the mark_dead loop is a no-op (the FIRST death's reason stands).
// The AUTOMATIC path -- a peer-gone EOF the reader classifies device-gone --
// needs no caller, so a driver group-terminated by a DeviceRemoved already
// yields device-gone CQEs without this.
void p9_client_mark_devgone(struct p9_client *c) {
    if (!c || c->magic != P9_CLIENT_MAGIC) return;
    client_lock(c);
    client_mark_dead_locked(c, true);
    client_unlock(c);
}
#endif // KERNEL_TESTS

// =============================================================================
// Lifecycle.
// =============================================================================

static int p9_client_init_storage(struct p9_client *c,
                    u32 root_fid, u32 msize,
                    struct p9_transport_ops transport_ops,
                    u8 *recv_buf, size_t recv_cap,
                    u8 *send_buf, u32 send_cap, bool provided) {
    if (!c) return -P9_E_INVAL;
    if (!recv_buf) return -P9_E_INVAL;
    if (recv_cap < P9_HDR_LEN) return -P9_E_INVAL;
    if (provided && (!send_buf || send_cap < msize || recv_cap < msize))
        return -P9_E_INVAL;
    int rc = p9_session_init(&c->session, root_fid, msize);
    if (rc < 0) return -P9_E_INVAL;
    c->session.fid_uncharge = fid_payer_uncharge_slot;
    rc = p9_transport_init(&c->transport, transport_ops, recv_buf, recv_cap);
    if (rc < 0) {
        p9_session_destroy(&c->session);
        return -P9_E_INVAL;
    }
    // CF-3 B two-tier outbound buffer: a default-msize session builds frames
    // in the inline array (no allocation -- every static test client + every
    // small-frame service); a bulk session (msize > the inline cap) takes a
    // heap buffer sized to its msize so the frame-build bound matches the
    // proposal. OOM DEGRADES to the inline tier: writes then clamp at the
    // smaller cap (a short op, never a failed init -- reads are unaffected,
    // their payload rides the recv buffer). No KP_ZERO: every send writes a
    // built frame of exact length, so uninitialized bytes never leave.
    // B1-audit F3: the cache-mode flags are contract-bearing ("set ONLY from
    // the validated attach flag") -- initialize them explicitly rather than
    // relying on allocation zeroing, so an in-place re-init of a recycled
    // client (destroy -> init, no re-alloc -- the test scaffolding's shape)
    // can never carry a stale loose/cacheable/wga latch across lives.
    c->progress        = NULL;
    c->loose           = false;
    c->cape            = false;
    c->cape_uid        = 0;
    c->cape_gid        = 0;
    c->remote          = false;
    c->client_end      = PRINCIPAL_INVALID;
    c->server_end      = PRINCIPAL_INVALID;
    c->server_stripes  = 0;
    c->cacheable       = false;
    c->wga_unsupported = false;
    c->orphan_sink     = NULL;
    c->reclaim         = NULL;
    c->reclaim_arg     = NULL;
    c->reclaim_gave    = 0;
    c->reclaiming      = false;
    c->reclaims        = 0;
    c->reclaim_parks   = 0;
    c->orphan_sink_arg = NULL;
    c->orphan_handed   = 0;
    c->orphan_kept     = 0;
    c->out_buf     = c->out_buf_inline;
    c->out_buf_cap = P9_CLIENT_OUT_BUF_MAX;
    c->out_buf_owned = false;
    if (provided) {
        c->out_buf = send_buf;
        c->out_buf_cap = send_cap;
    } else if (msize > P9_CLIENT_OUT_BUF_MAX) {
        u8 *big = kmalloc(msize, 0);
        if (big) {
            c->out_buf     = big;
            c->out_buf_cap = msize;
            c->out_buf_owned = true;
        }
    }
    c->magic        = P9_CLIENT_MAGIC;
    spin_lock_init(&c->lock);
    // #841 elected-reader pipeline state. No rpc is registered; the session is
    // live (dead latches only on transport EOF/error).
    c->reader_active  = false;
    c->dead           = false;
    c->devgone        = false;
    c->rx_got         = 0;
    c->frames_rx          = 0;     // #210 demux counters (explicit for the
    c->demux_owned        = 0;     // destroy->init recycled-client shape,
    c->demux_orphan       = 0;     // same reason as the cache-mode flags)
    c->demux_orphan_clunk = 0;
    c->demux_orphan_flush = 0;
    c->demux_orphan_late  = 0;
    c->demux_wakes        = 0;
    c->flush_honoured     = 0;
    c->flush_cancelled    = 0;
    poll_waiter_list_init(&c->send_waiters_list);   // #349 send-flow-control park (multi-waiter)
    c->send_progress  = 0;
    c->send_waiters   = 0;
    poll_waiter_list_init(&c->role_waiters_list);
    c->role_waiters   = 0;
    poll_deferred_init(&c->send_owed, &c->send_waiters_list, NULL, NULL);
    poll_deferred_init(&c->role_owed, &c->role_waiters_list, NULL, NULL);
    c->poll_next       = NULL;   // the dev9p poll kthread's entry (it inits the hook)
    c->poll_pin        = NULL;
    c->poll_listed     = false;
    c->poll_hook.place = P9_HOOK_NONE;
    c->wga_unsupported = false;   // POUNCE: Twalkgetattr capability unknown
    c->cacheable       = false;   // L1e: not a proven content-versioned FS yet
    larder_init(&c->larder);      // L1c: the guest FS cache (its own leaf lock)
    // G2: the dir-fid table starts empty; arm its leaf lock and zero it (init
    // may run on non-zeroed storage -- the loopback tests stack/reuse clients).
    // Parked fids die with the session, so destroy has no wire teardown for it.
    for (size_t di = 0; di < sizeof(c->dirfid); di++) ((u8 *)&c->dirfid)[di] = 0;
    // No loss recorded yet (dev9p, vote M27); the same non-zeroed-storage rule.
    for (size_t li = 0; li < sizeof(c->wb_loss); li++) ((u8 *)&c->wb_loss)[li] = 0;
    spin_lock_init(&c->wb_loss.lock);
    c->total_ops    = 0;
    c->total_errors = 0;
    return 0;
}

int p9_client_init(struct p9_client *c, u32 root_fid, u32 msize,
                   struct p9_transport_ops transport_ops,
                   u8 *recv_buf, size_t recv_cap) {
    return p9_client_init_storage(c, root_fid, msize, transport_ops,
                                  recv_buf, recv_cap, NULL, 0, false);
}

int p9_client_init_preallocated(struct p9_client *c, u32 root_fid, u32 msize,
                                struct p9_transport_ops transport_ops,
                                u8 *recv_buf, size_t recv_cap,
                                u8 *send_buf, u32 send_cap) {
    return p9_client_init_storage(c, root_fid, msize, transport_ops,
                                  recv_buf, recv_cap, send_buf, send_cap, true);
}

void p9_client_destroy(struct p9_client *c) {
    if (!c) return;
    if (c->magic != P9_CLIENT_MAGIC) return;
    if (c->progress) p9_client_progress_abort(c);
    c->magic = 0;
    // A walk owed on either list by an op's last release may still be running.
    poll_deferred_await(&c->send_owed);
    poll_deferred_await(&c->role_owed);
    // CF-3 B: release a heap out_buf (bulk-msize tier). The inline tier is
    // storage inside *c -- nothing to free. Preallocated private storage belongs
    // to its enclosing charged owner, which releases it after destroy. No op is
    // in flight (the last attached ref dropped), so no builder is mid-frame.
    if (c->out_buf_owned) kfree(c->out_buf);
    c->out_buf_owned = false;
    c->out_buf     = NULL;
    c->out_buf_cap = 0;
    // L1e: free the Larder's lazily-allocated page buffers (the attr/dentry
    // sub-caches are inline in *c -- nothing to free there). No op is in flight
    // (last attached ref dropped), so the Larder lock is uncontended.
    larder_destroy(&c->larder);
    p9_transport_destroy(&c->transport);
    p9_session_destroy(&c->session);
}

bool p9_client_server_starved(const struct p9_client *c) {
    return c && c->magic == P9_CLIENT_MAGIC && p9_transport_server_starved(&c->transport);
}

// #210: consistent counter + in-flight snapshot for /ctl/9p-sessions.
void p9_client_ctl_snapshot(struct p9_client *c, struct p9_client_ctl *out) {
    if (!c || !out) return;
    for (size_t i = 0; i < sizeof(*out); i++) ((u8 *)out)[i] = 0;
    if (c->magic != P9_CLIENT_MAGIC) return;
    client_lock(c);
    out->frames_rx          = c->frames_rx;
    out->demux_owned        = c->demux_owned;
    out->demux_orphan       = c->demux_orphan;
    out->demux_orphan_clunk = c->demux_orphan_clunk;
    out->demux_orphan_flush = c->demux_orphan_flush;
    out->demux_orphan_late  = c->demux_orphan_late;
    out->demux_wakes        = c->demux_wakes;
    out->total_ops     = c->total_ops;
    out->total_errors  = c->total_errors;
    out->reader_active = c->reader_active;
    out->dead          = c->dead;
    out->msize         = c->session.negotiated_msize;
    out->send_waiters  = c->send_waiters;
    struct p9_outstanding *e;
    for (u32 t = 0; (e = p9_session_next_active(&c->session, &t)) != NULL; t++) {
        struct p9_rpc *r = e->owner;
        if (!r) continue;
        if (out->n_inflight < P9_CTL_INFLIGHT_MAX) {
            out->tags[out->n_inflight].tag   = (u16)t;
            out->tags[out->n_inflight].done  = r->done;
            out->tags[out->n_inflight].async = (r->on_complete != NULL);
            // The sent T-type + target fid from the session table — what a
            // parked op is WAITING ON (fence read vs present write vs event
            // read), the wedge run 2 gap.
            out->tags[out->n_inflight].kind  = e->kind;
            out->tags[out->n_inflight].fid   = e->fid;
        }
        out->n_inflight++;
    }
    client_unlock(c);
}

int p9_client_close(struct p9_client *c) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    int rc = p9_transport_close(&c->transport);
    int rc2 = p9_session_close(&c->session);
    client_unlock(c);
    if (rc < 0) return -P9_E_IO;
    if (rc2 < 0) return -P9_E_IO;
    return 0;
}

// =============================================================================
// Handshake.
// =============================================================================

int p9_client_handshake(struct p9_client *c,
                         const u8 *uname, size_t uname_len,
                         const u8 *aname, size_t aname_len,
                         u32 n_uname) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);

    // Phase 1: Tversion → Rversion (drives INIT → VERSIONED). Tversion is the
    // only NOTAG message; client_run's NOTAG branch keeps it serial.
    int len = p9_session_send_version(&c->session, c->out_buf,
                                       c->out_buf_cap, NULL, 0);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run(c, (size_t)len, &r);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }

    // Phase 2: Tattach → Rattach (drives VERSIONED → OPEN). A real tag -> the
    // elected-reader path; the fresh client is unshared, so the single thread
    // simply becomes the reader for its own Rattach (no contention).
    len = p9_session_send_attach(&c->session, c->out_buf,
                                  c->out_buf_cap,
                                  uname, uname_len, aname, aname_len,
                                  n_uname);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    e = client_run(c, (size_t)len, &r);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    client_unlock(c);
    return 0;
}

// =============================================================================
// Path operations.
// =============================================================================

int p9_client_walk_hold(struct p9_client *c, struct p9_walk_hold *h) {
    h->fid = P9_NOFID;
    if (!c || c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    const bool exempt = h->exempt = p9_client_caller_exempt();
    struct FidPayer *payer;
    int pe = client_caller_payer(&payer);
    if (pe != 0) return pe;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    if (payer && fid_payer_at_share(payer, !exempt)) CLIENT_UNLOCK_RET(c, -P9_E_MFILE);
    int e = client_await_walk_locked(c, exempt);
    if (e != 0) CLIENT_UNLOCK_RET(c, e);
    if (payer && fid_payer_charge(payer, !exempt) != 0) CLIENT_UNLOCK_RET(c, -P9_E_MFILE);
    h->fid = p9_session_hold_slot(&c->session, exempt);
    client_charge_settle_locked(c, h->fid, payer, !exempt);
    e = h->fid == P9_NOFID ? -P9_E_IO : 0;
    client_unlock(c);
    return e;
}

void p9_client_walk_unhold(struct p9_client *c, struct p9_walk_hold *h) {
    if (!c || c->magic != P9_CLIENT_MAGIC || h->fid == P9_NOFID) return;
    client_lock(c);
    if (p9_session_drop_held(&c->session, h->fid) == 0)
        client_send_progress_signal(c);      // a walk waiting for another may take it
    client_unlock(c);
    h->fid = P9_NOFID;
}

// A walk, into the slot `h` holds when there is one: that slot was waited for and
// charged when it was taken.
static int client_walk(struct p9_client *c, struct p9_walk_hold *h,
                       u32 src_fid, u32 *new_fid,
                       u16 nwname,
                       const u8 *const *names, const size_t *name_lens,
                       u16 *out_nwqid, struct p9_qid *out_qids) {
    if (!c || !new_fid) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    *new_fid = P9_NOFID;
    bool exempt = h ? h->exempt : p9_client_caller_exempt();
    struct FidPayer *payer = NULL;
    int pe = h ? 0 : client_caller_payer(&payer);
    if (pe != 0) return pe;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    // The share first, before the table is read: it never waits (part 5).
    if (payer && fid_payer_at_share(payer, !exempt)) CLIENT_UNLOCK_RET(c, -P9_E_MFILE);
    int te = h ? client_await_tag_locked(c) : client_await_walk_locked(c, exempt);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    if (payer && fid_payer_charge(payer, !exempt) != 0) CLIENT_UNLOCK_RET(c, -P9_E_MFILE);
    u32 nf = P9_NOFID;
    int len = h ? p9_session_send_walk_held(&c->session, c->out_buf, c->out_buf_cap,
                                            src_fid, exempt, h->fid,
                                            nwname, names, name_lens)
                : p9_session_send_walk(&c->session, c->out_buf, c->out_buf_cap,
                                       src_fid, exempt, &nf,
                                       nwname, names, name_lens);
    client_charge_settle_locked(c, len < 0 ? P9_NOFID : nf, payer, !exempt);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (h) h->fid = P9_NOFID;       // the walk's slot from here on
    struct p9_dispatch_result r;
    int e = client_run(c, (size_t)len, &r);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    *new_fid = r.bound_new_fid;
    // The session refused a reply naming more than nwname, which sizes out_qids.
    if (out_nwqid) *out_nwqid = r.nwqid;
    if (out_qids) {
        for (u16 i = 0; i < r.nwqid; i++) {
            copy_qid(&out_qids[i], &r.body.qids[i]);
        }
    }
    client_unlock(c);
    return 0;
}

int p9_client_walk(struct p9_client *c,
                    u32 src_fid, u32 *new_fid,
                    u16 nwname,
                    const u8 *const *names, const size_t *name_lens,
                    u16 *out_nwqid, struct p9_qid *out_qids) {
    return client_walk(c, NULL, src_fid, new_fid, nwname, names, name_lens,
                       out_nwqid, out_qids);
}

int p9_client_walk_held(struct p9_client *c, struct p9_walk_hold *h,
                         u32 src_fid, u32 *new_fid,
                         u16 nwname,
                         const u8 *const *names, const size_t *name_lens,
                         u16 *out_nwqid, struct p9_qid *out_qids) {
    int e = client_walk(c, h, src_fid, new_fid, nwname, names, name_lens,
                        out_nwqid, out_qids);
    p9_client_walk_unhold(c, h);        // of a walk that was never built
    return e;
}

#ifdef KERNEL_TESTS
int p9_client_walk_one(struct p9_client *c,
                        u32 src_fid, u32 *new_fid,
                        const u8 *name, size_t name_len,
                        struct p9_qid *out_qid) {
    const u8 *names[1] = { name };
    const size_t name_lens[1] = { name_len };
    u16 nwqid;
    struct p9_qid qids[P9_MAX_WALK];
    int e = p9_client_walk(c, src_fid, new_fid, 1, names, name_lens, &nwqid, qids);
    if (e != 0) return e;
    if (nwqid != 1) return -P9_E_IO;       // partial walk; we asked for 1
    if (out_qid) copy_qid(out_qid, &qids[0]);
    return 0;
}
#endif // KERNEL_TESTS

int p9_client_walkgetattr(struct p9_client *c,
                          u32 src_fid, u32 *new_fid,
                          u64 request_mask,
                          u16 nwname,
                          const u8 *const *names, const size_t *name_lens,
                          u16 *out_nwqid, struct p9_qid *out_qids,
                          struct p9_attr *out_attrs) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    if (new_fid) *new_fid = P9_NOFID;
    bool exempt = p9_client_caller_exempt();
    struct FidPayer *payer = NULL;
    if (new_fid) {
        int pe = client_caller_payer(&payer);
        if (pe != 0) return pe;
    }
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    if (payer && fid_payer_at_share(payer, !exempt)) CLIENT_UNLOCK_RET(c, -P9_E_MFILE);
    int te = new_fid ? client_await_walk_locked(c, exempt) : client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    if (payer && fid_payer_charge(payer, !exempt) != 0) CLIENT_UNLOCK_RET(c, -P9_E_MFILE);
    u32 nf = P9_NOFID;
    int len = p9_session_send_walkgetattr(&c->session, c->out_buf,
                                          c->out_buf_cap,
                                          src_fid, exempt, new_fid ? &nf : NULL,
                                          request_mask,
                                          nwname, names, name_lens);
    client_charge_settle_locked(c, len < 0 ? P9_NOFID : nf, payer, !exempt);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run_into(c, (size_t)len, &r,
                            (struct p9_reply_into){ out_attrs, out_attrs ? nwname : 0u });
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    if (new_fid) *new_fid = r.bound_new_fid;
    // The session refused a reply naming more than nwname, which sizes both
    // out arrays; the reader filled out_attrs.
    if (out_nwqid) *out_nwqid = r.nwqid;
    if (out_qids) {
        for (u16 i = 0; i < r.nwqid; i++)
            copy_qid(&out_qids[i], &r.body.qids[i]);
    }
    client_unlock(c);
    return 0;
}

#ifdef KERNEL_TESTS
int p9_client_clunk(struct p9_client *c, u32 fid) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    // A dying caller cannot send (client_send_flow refuses it), so refuse it
    // before the build: the fid stays bound and goes to the closer.
    if (client_self_dying()) CLIENT_UNLOCK_RET(c, -P9_E_AGAIN);
    // A free tag before the build, as p9_client_clunk_async: on a full pool
    // the build fails with the fid still bound, and -P9_E_IO would strand it.
    struct p9_rpc token;
    for (size_t i = 0; i < sizeof(token); i++) ((u8 *)&token)[i] = 0;
    int de = client_drain_until_free_tag(c, &token, P9_GROW_RECLAIM);
    if (de != 0) CLIENT_UNLOCK_RET(c, de);
    int len = p9_session_send_clunk(&c->session, c->out_buf,
                                     c->out_buf_cap, fid,
                                     p9_client_caller_exempt());
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run(c, (size_t)len, &r);
    if (e == -P9_E_AGAIN) CLIENT_UNLOCK_RET(c, e);   // taken back, never sent
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    client_unlock(c);
    return 0;
}
#endif // KERNEL_TESTS

// Fire-and-forget clunk (FID-LIFECYCLE async-clunk; docs/FID-LIFECYCLE-DESIGN.md
// section 3.1): send the Tclunk and return WITHOUT blocking on Rclunk, so the
// submitter's thread is not parked for the clunk RTT (the go-build close path was
// 21% of the warm-floor RTs). Correctness rests on the #845 Tflush ownerless-drain
// discipline, and the verified fid-lifecycle facts make it hazard-light:
//   - I-11 (fid): p9_session_send_clunk unbinds the fid at SEND (already
//     reply-independent) and keeps its slot reserved until the Rclunk is read,
//     so its NUMBER is not handed to a walk while the server may hold the fid,
//     and the clunk-pending fid can never be re-referenced.
//   - I-10 (tag): the Tclunk marks its tag outstanding but we register NO
//     owner on it, so the Rclunk is OWNERLESS. A later op's elected
//     reader drains it via demux_frame_locked's else-branch -> dispatch_rmsg
//     (the P9_TCLUNK arm, "send-time already unbound; no further action") ->
//     clear_outstanding frees the tag.
// Two contention cases the fire-and-forget must compose with (the arc-audit
// F1/F2), both via the SAME audited pump/park machinery the sync send uses:
//   - F1 op share full: with the op share held (undrained ownerless Rclunks
//     among the holders), alloc_tag fails and, without a drain, the fid leaks
//     BOUND (send_clunk returns before fid_unbind), and enough of those fill
//     the shared mount's fid table. FIX: client_drain_until_free_tag pumps a
//     reply (freeing a tag) before send_clunk.
//   - F2 c2s back-pressure: a transiently-full c2s ring returns EAGAIN; the send
//     goes through client_send_flow (self-pump s2c + retry), NEVER a session
//     death (the pre-fix raw send treated EAGAIN as fatal -- the #349 collapse).
// A GENUINE transport break marks the session dead (mirror client_run). A
// send_clunk failure now means only fid unbound / root / a live op on the fid --
// all cases where the fid should not be clunked here.
//
// A Tclunk that cannot be sent on a live session returns -P9_E_AGAIN with its
// fid still bound (FID-LIFECYCLE section 9): a caller dying before the build is
// refused there; one that dies, or meets a spill-OOM, after the build has its
// Tclunk taken back whole. The caller hands the fid to the closer.
// With `no_wait` (p9_client_clunk_nowait) the same answer comes where the F1
// drain or the F2 send would wait.
static int client_clunk_async(struct p9_client *c, u32 fid, bool no_wait,
                              bool exempt) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    if (client_self_dying()) CLIENT_UNLOCK_RET(c, -P9_E_AGAIN);

    // The async clunk composes with the #841 tag pool + the #349 c2s back-
    // pressure via a SYNTHETIC (never-inflight) rpc token: the pump/park body
    // uses it only for `be_reader` + the handoff "not-me" pointer compare (it is
    // never registered on a tag, so a stack rpc is safe). on_complete = NULL,
    // be_reader = false.
    struct p9_rpc rpc;
    for (size_t i = 0; i < sizeof(rpc); i++) ((u8 *)&rpc)[i] = 0;
    rpc.no_wait = no_wait;

    // F1: ensure a free tag BEFORE send_clunk (else alloc_tag fails and the fid
    // leaks bound). Drains ownerless Rclunks on a full pool (the close-burst).
    int de = client_drain_until_free_tag(c, &rpc, P9_GROW_RECLAIM);
    if (de != 0) CLIENT_UNLOCK_RET(c, de);

    int len = p9_session_send_clunk(&c->session, c->out_buf,
                                     c->out_buf_cap, fid, exempt);
    // send_clunk fails only for a non-tag reason now (fid unbound / root / a live
    // op targets the fid) -- all cases where the fid should NOT be clunked here;
    // the caller ignores the error exactly as it ignored a sync-clunk error.
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    // #52: capture the clunk's tag NOW -- out_buf is reusable by a peer once
    // send_flow's pump/park drops c->lock (the #375 lesson: a post-send peek
    // could read a PEER's frame and abort the peer's LIVE tag).
    u32 csz; u8 cty; u16 ctag = P9_NOTAG;
    (void)p9_peek_header(c->out_buf, (size_t)len, &csz, &cty, &ctag);

    // F2: send via the #349 flow-control discipline -- a transiently-full c2s
    // ring is back-pressure (self-pump s2c + retry), NEVER a session death (the
    // pre-fix raw send treated EAGAIN as fatal, re-opening the #349 shared-mount
    // collapse). No owner is registered, so the Rclunk is OWNERLESS
    // (drained by a later op's reader or this function's own F1 drain in a
    // burst). On a GENUINE break, mirror client_run: mark dead only if the
    // ring actually broke (a self-death leaves the session live for peers).
    int sfr = client_send_flow(c, (size_t)len, &rpc);
    if (sfr == CLIENT_SEND_NEVER) {
        // #52: never-sent (see client_run). The clunk's tag was captured
        // BEFORE the send -- out_buf is not re-readable here -- and the frame
        // never left, so I-10 holds on immediate reuse. On a live session the
        // server still holds the fid: take the Tclunk back whole (the fid is
        // re-bound into the slot it kept) for the closer. On a dead session
        // the fid died with it, so only the tag is reclaimed.
        if (ctag != P9_NOTAG) {
            // Taken back before the unlock: CLIENT_UNLOCK_RET evaluates its
            // value after dropping c->lock.
            int trc = client_take_back_unsent_locked(c, ctag, P9_TCLUNK);
            CLIENT_UNLOCK_RET(c, trc);
        }
        CLIENT_UNLOCK_RET(c, -P9_E_IO);
    }
    if (sfr < 0) {
        if (!c->dead)
            client_mark_dead_locked(c, sfr == -P9_E_NODEV);
        CLIENT_UNLOCK_RET(c, -P9_E_IO);
    }
    c->total_ops++;
    client_unlock(c);
    return 0;
}

int p9_client_clunk_async(struct p9_client *c, u32 fid) {
    return client_clunk_async(c, fid, false, p9_client_caller_exempt());
}

int p9_client_clunk_async_for(struct p9_client *c, u32 fid, bool exempt) {
    return client_clunk_async(c, fid, false, exempt);
}

int p9_client_clunk_nowait(struct p9_client *c, u32 fid) {
    return client_clunk_async(c, fid, true, p9_client_caller_exempt());
}

// =============================================================================
// IO operations.
// =============================================================================

int p9_client_lopen(struct p9_client *c, u32 fid, u32 flags,
                     struct p9_qid *out_qid, u32 *out_iounit) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    int te = client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    int len = p9_session_send_lopen(&c->session, c->out_buf,
                                     c->out_buf_cap, fid, flags);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run(c, (size_t)len, &r);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    if (out_qid) copy_qid(out_qid, &r.open_qid);
    if (out_iounit) *out_iounit = r.open_iounit;
    client_unlock(c);
    return 0;
}

int p9_client_lcreate(struct p9_client *c, u32 fid,
                       const u8 *name, size_t name_len,
                       u32 flags, u32 mode, u32 gid,
                       struct p9_qid *out_qid, u32 *out_iounit) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    int te = client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    int len = p9_session_send_lcreate(&c->session, c->out_buf,
                                       c->out_buf_cap, fid,
                                       name, name_len, flags, mode, gid);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run(c, (size_t)len, &r);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    if (out_qid) copy_qid(out_qid, &r.open_qid);
    if (out_iounit) *out_iounit = r.open_iounit;
    client_unlock(c);
    return 0;
}

// CF-3 A: a single op's payload is bounded by the negotiated msize (and, for
// Twrite, additionally by this client's out_buf -- the frame-build bound).
// Pre-lift no syscall caller could exceed either (SYS_RW_MAX was 4096); the
// lift made bulk counts reachable, and an unclamped Twrite FAILED the frame
// build (-P9_E_IO on every over-payload write -- the CF-3 bench cascade:
// EIO'd object writes -> no cache puts -> the warm build ran cold). The
// client clamps and returns the SHORT count -- the protocol's own contract
// (a 9P client never emits an op exceeding the negotiated msize); callers
// loop per the POSIX short-read/short-write discipline.
u32 p9_client_read_most(const struct p9_client *c) {
    u32 ms = c->session.negotiated_msize ? c->session.negotiated_msize
                                         : c->session.msize;
    // Rread reply framing: hdr(7) + count(4).
    return (ms > P9_HDR_LEN + 4u) ? ms - (P9_HDR_LEN + 4u) : 0;
}

static u32 client_max_write_payload(const struct p9_client *c) {
    u32 ms = c->session.negotiated_msize ? c->session.negotiated_msize
                                         : c->session.msize;
    if (ms > (u32)c->out_buf_cap) ms = (u32)c->out_buf_cap;
    // Twrite framing: hdr(7) + fid(4) + offset(8) + count(4).
    return (ms > P9_HDR_LEN + 16u) ? ms - (P9_HDR_LEN + 16u) : 0;
}

static int client_read(struct p9_client *c, u32 fid, u64 offset, u32 count,
                       u8 *out_data, u32 *out_count, bool stop_ends) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    if (count > 0 && !out_data) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    u32 rmax = p9_client_read_most(c);
    // Audit F2: a degenerate negotiated msize (<= the framing overhead)
    // would clamp every op to 0 -- a spurious EOF a looping reader spins
    // on. Unreachable from any v1.0 mount (all >= 4096); fail closed.
    if (rmax == 0 && count > 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (count > rmax) count = rmax;      // short read; the caller loops
    int te = client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    int len = p9_session_send_read(&c->session, c->out_buf,
                                    c->out_buf_cap,
                                    fid, offset, count);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    struct p9_reply_into into = { out_data, count };
    int e = client_run_ex(c, (size_t)len, &r, &into, NULL, stop_ends);
    if (e == P9_CLIENT_STOPPED) CLIENT_UNLOCK_RET(c, e);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    if (r.read_count > count) CLIENT_UNLOCK_RET(c, -P9_E_IO);     // more than was asked for
    if (out_count) *out_count = r.read_count;
    client_unlock(c);
    return 0;
}

int p9_client_read(struct p9_client *c, u32 fid, u64 offset,
                    u32 count, u8 *out_data, u32 *out_count) {
    return client_read(c, fid, offset, count, out_data, out_count, false);
}

int p9_client_read_unless_stopped(struct p9_client *c, u32 fid, u64 offset,
                                  u32 count, u8 *out_data, u32 *out_count) {
    return client_read(c, fid, offset, count, out_data, out_count, true);
}

int p9_client_write(struct p9_client *c, u32 fid, u64 offset,
                     u32 count, const u8 *data, u32 *out_accepted) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    if (count > 0 && !data) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    u32 wmax = client_max_write_payload(c);
    // Audit F2: the write-side twin of the degenerate-msize guard above --
    // a 0-clamp would return accepted=0 forever to a looping writer.
    if (wmax == 0 && count > 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (count > wmax) count = wmax;      // short write; the caller loops
    int te = client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    int len = p9_session_send_write(&c->session, c->out_buf,
                                     c->out_buf_cap,
                                     fid, offset, count, data);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run(c, (size_t)len, &r);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    // A caller subtracts this from what it has left, and so does the program
    // behind write(2): more than the Twrite carried must never reach them.
    if (r.write_count > count) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (out_accepted) *out_accepted = r.write_count;
    client_unlock(c);
    return 0;
}

// =============================================================================
// Sending again a frame that never left.
// =============================================================================

// The wait between sends: 1 ms, doubling to 64 ms (P9_RESEND_CLOSER counts it).
#define CLIENT_RESEND_BACKOFF_MIN_NS   1000000ull
#define CLIENT_RESEND_BACKOFF_MAX_NS  64000000ull

static int client_resend_never(void *arg) { (void)arg; return 0; }

// Under c->lock, which this drops. client_run_ex failed with `e`. A frame that
// never left told the server nothing, so it may be built and sent again: on a
// thread no death has reached, while *sends is under `bound`, after a wait.
// 0: send it again. Otherwise the op's answer: e if the frame left (an Rlerror
// among them), -P9_E_UNSENT if it never did, -P9_E_INTR if a caught note ended
// the wait (`noteintr`, and only where the thread opted in).
static int client_resend_wait(struct p9_client *c, int e, bool unsent,
                              u32 *sends, u32 bound, bool noteintr,
                              u64 *backoff) {
    if (!unsent) CLIENT_UNLOCK_RET(c, e);
    if (client_self_dying() || (bound != P9_RESEND_UNBOUNDED && *sends >= bound))
        CLIENT_UNLOCK_RET(c, -P9_E_UNSENT);
    (*sends)++;
    c->unsent_resends++;
    client_unlock(c);

    struct Rendez rz;
    rendez_init(&rz);
    u64 now = timer_now_ns();
    u64 dl  = now + *backoff;
    if (dl < now) dl = (u64)-1ll;
    if (dl == 0)  dl = 1;              // 0 is tsleep's "no deadline"
    int ts = noteintr ? tsleep_noteintr(&rz, client_resend_never, NULL, dl)
                      : tsleep(&rz, client_resend_never, NULL, dl);
    if (ts == TSLEEP_INTR)     return -P9_E_UNSENT;
    if (ts == TSLEEP_NOTEINTR) return -P9_E_INTR;
    if (*backoff < CLIENT_RESEND_BACKOFF_MAX_NS) *backoff *= 2;
    return 0;
}

// =============================================================================
// Metadata operations.
// =============================================================================

// A dead or closed session and an unbound fid end a resend's next pass, at the
// checks at its top or at the build.
static int client_getattr(struct p9_client *c, u32 fid, u64 request_mask,
                          struct p9_attr *out_attr, bool patient) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    u32 sends   = 0;
    u64 backoff = CLIENT_RESEND_BACKOFF_MIN_NS;
    for (;;) {
        client_lock(c);
        if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
        if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
        if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
        int te = client_await_tag_locked(c);
        if (te != 0) CLIENT_UNLOCK_RET(c, te);
        int len = p9_session_send_getattr(&c->session, c->out_buf,
                                           c->out_buf_cap,
                                           fid, request_mask);
        if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
        struct p9_dispatch_result r;
        bool unsent = false;
        int e = client_run_ex(c, (size_t)len, &r, NULL, &unsent, false);
        c->total_ops++;
        if (e == 0) {
            if (out_attr) copy_attr(out_attr, &r.body.attr);
            client_unlock(c);
            return 0;
        }
        c->total_errors++;
        if (!patient) CLIENT_UNLOCK_RET(c, e);
        int w = client_resend_wait(c, e, unsent, &sends, P9_RESEND_UNBOUNDED,
                                   /*noteintr=*/true, &backoff);
        if (w != 0) return w;
    }
}

int p9_client_getattr(struct p9_client *c, u32 fid,
                       u64 request_mask, struct p9_attr *out_attr) {
    return client_getattr(c, fid, request_mask, out_attr, /*patient=*/false);
}

int p9_client_getattr_patient(struct p9_client *c, u32 fid,
                              u64 request_mask, struct p9_attr *out_attr) {
    return client_getattr(c, fid, request_mask, out_attr, /*patient=*/true);
}

int p9_client_setattr(struct p9_client *c, u32 fid,
                       const struct p9_setattr *attr) {
    if (!c || !attr) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    int te = client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    int len = p9_session_send_setattr(&c->session, c->out_buf,
                                       c->out_buf_cap, fid, attr);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run(c, (size_t)len, &r);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    client_unlock(c);
    return 0;
}

int p9_client_readdir(struct p9_client *c, u32 fid, u64 offset,
                       u32 count, u8 *out_data, u32 *out_count) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    if (count > 0 && !out_data) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    int te = client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    int len = p9_session_send_readdir(&c->session, c->out_buf,
                                       c->out_buf_cap,
                                       fid, offset, count);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run_into(c, (size_t)len, &r, (struct p9_reply_into){ out_data, count });
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    if (r.readdir_count > count) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (out_count) *out_count = r.readdir_count;
    client_unlock(c);
    return 0;
}

#ifdef KERNEL_TESTS
int p9_client_statfs(struct p9_client *c, u32 fid,
                      struct p9_statfs *out_statfs) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    int te = client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    int len = p9_session_send_statfs(&c->session, c->out_buf,
                                      c->out_buf_cap, fid);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run(c, (size_t)len, &r);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    if (out_statfs) copy_statfs(out_statfs, &r.body.statfs);
    client_unlock(c);
    return 0;
}
#endif // KERNEL_TESTS

int p9_client_fsync(struct p9_client *c, u32 fid, u32 datasync) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    int te = client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    int len = p9_session_send_fsync(&c->session, c->out_buf,
                                     c->out_buf_cap, fid, datasync);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run(c, (size_t)len, &r);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    client_unlock(c);
    return 0;
}

// Tlock: a byte-range lock on `fid` (B-3h). *status gets the server's
// P9_LOCK_* answer; a conflict is a status (BLOCKED), not an error. Returns 0
// or a negative errno (an Rlerror, or the transport's).
int p9_client_lock(struct p9_client *c, u32 fid, u8 type, u32 flags,
                   u64 start, u64 length, const u8 *client, u16 client_len,
                   u8 *status) {
    if (!c || !status) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    int te = client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    int len = p9_session_send_lock(&c->session, c->out_buf, c->out_buf_cap,
                                   fid, type, flags, start, length,
                                   client, client_len);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run(c, (size_t)len, &r);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    *status = r.lock_status;
    client_unlock(c);
    return 0;
}

// A death stops the sends: the dying Proc's exit clunks the fid, which drops
// its locks. Any answer, an Rlerror among them, returns as p9_client_lock's
// does.
int p9_client_unlock(struct p9_client *c, u32 fid, u64 start, u64 length,
                     const u8 *client, u16 client_len, u32 max_resends,
                     u8 *status) {
    if (!c || !status) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    u32 sends   = 0;
    u64 backoff = CLIENT_RESEND_BACKOFF_MIN_NS;
    for (;;) {
        client_lock(c);
        if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
        if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
        if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
        int te = client_await_tag_locked(c);
        if (te != 0) CLIENT_UNLOCK_RET(c, te);
        int len = p9_session_send_lock(&c->session, c->out_buf, c->out_buf_cap,
                                       fid, P9_LOCK_TYPE_UNLCK, 0, start, length,
                                       client, client_len);
        if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
        struct p9_dispatch_result r;
        bool unsent = false;
        int e = client_run_ex(c, (size_t)len, &r, NULL, &unsent, false);
        c->total_ops++;
        if (e == 0) {
            *status = r.lock_status;
            client_unlock(c);
            return 0;
        }
        c->total_errors++;
        int w = client_resend_wait(c, e, unsent, &sends, max_resends,
                                   /*noteintr=*/false, &backoff);
        if (w != 0) return w;
    }
}

// Tgetlock: would a lock on `fid` be granted? *out is the server's answer.
int p9_client_getlock(struct p9_client *c, u32 fid, u8 type,
                      u64 start, u64 length, const u8 *client, u16 client_len,
                      struct p9_getlock *out) {
    if (!c || !out) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    int te = client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    int len = p9_session_send_getlock(&c->session, c->out_buf,
                                      c->out_buf_cap, fid, type, start, length,
                                      client, client_len);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run(c, (size_t)len, &r);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    *out = r.getlock;
    client_unlock(c);
    return 0;
}

// =============================================================================
// Weft operations (Weft-6).
// =============================================================================

// Tweft: request the per-flow zero-copy ring for the flow bound to `fid`.
// On success `*out` carries the netd-minted share_id + ring geometry (plain
// scalars -- no alias into the recv buffer, so they survive the call). The
// dev9p layer joins the share_id to the pinned ring Burrow (SYS_WEFT_MAP).
int p9_client_weft(struct p9_client *c, u32 fid,
                   struct p9_weft_geom *out) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    int te = client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    int len = p9_session_send_weft(&c->session, c->out_buf,
                                    c->out_buf_cap, fid);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run(c, (size_t)len, &r);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    if (out) *out = r.weft_geom;
    client_unlock(c);
    return 0;
}

// Tweftio: drive a validated payload descriptor through the flow's shared ring.
// On success `*out_count` carries the count of bytes netd moved (TX: queued to
// smoltcp; RX: copied into the ring). Mirrors p9_client_weft -- the lock is
// never held across the blocking recv (the #841 elected reader; client_run).
int p9_client_weftio(struct p9_client *c, u32 fid,
                     u32 off, u32 len, u32 dir, u32 *out_count) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    int te = client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    int slen = p9_session_send_weftio(&c->session, c->out_buf,
                                       c->out_buf_cap, fid, off, len, dir);
    if (slen < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run(c, (size_t)slen, &r);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    if (r.weftio_count > len) CLIENT_UNLOCK_RET(c, -P9_E_IO);   // as a Twrite's
    if (out_count) *out_count = r.weftio_count;
    client_unlock(c);
    return 0;
}

// =============================================================================
// Mutation operations.
// =============================================================================

int p9_client_readlink(struct p9_client *c, u32 fid,
                        u8 *out_target, u16 *out_target_len) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    if (!out_target || !out_target_len) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    int te = client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    int len = p9_session_send_readlink(&c->session, c->out_buf,
                                        c->out_buf_cap, fid);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    // Caller's `out_target` is assumed to be sized for P9_NAME_MAX
    // (255 bytes) by convention; *out_target_len on entry admits smaller
    // caller buffers, which get what fits.
    u16 cap = *out_target_len;
    struct p9_dispatch_result r;
    int e = client_run_into(c, (size_t)len, &r, (struct p9_reply_into){ out_target, cap });
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    *out_target_len = r.readlink_target_len;
    if (r.readlink_target_len > cap) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    client_unlock(c);
    return 0;
}

int p9_client_mkdir(struct p9_client *c, u32 dfid,
                     const u8 *name, size_t name_len,
                     u32 mode, u32 gid, struct p9_qid *out_qid) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    int te = client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    int len = p9_session_send_mkdir(&c->session, c->out_buf,
                                     c->out_buf_cap,
                                     dfid, name, name_len, mode, gid);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run(c, (size_t)len, &r);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    if (out_qid) copy_qid(out_qid, &r.created_qid);
    client_unlock(c);
    return 0;
}

int p9_client_renameat(struct p9_client *c, u32 olddirfid,
                        const u8 *oldname, size_t oldname_len,
                        u32 newdirfid,
                        const u8 *newname, size_t newname_len) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    int te = client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    int len = p9_session_send_renameat(&c->session, c->out_buf,
                                        c->out_buf_cap,
                                        olddirfid, oldname, oldname_len,
                                        newdirfid, newname, newname_len);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run(c, (size_t)len, &r);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    client_unlock(c);
    return 0;
}

int p9_client_unlinkat(struct p9_client *c, u32 dfid,
                        const u8 *name, size_t name_len, u32 flags) {
    if (!c) return -P9_E_INVAL;
    if (c->magic != P9_CLIENT_MAGIC) return -P9_E_INVAL;
    client_lock(c);
    if (c->progress) CLIENT_UNLOCK_RET(c, -P9_E_INVAL);
    if (c->dead) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    if (!p9_session_is_open(&c->session)) CLIENT_UNLOCK_RET(c, -P9_E_BUSY);
    int te = client_await_tag_locked(c);
    if (te != 0) CLIENT_UNLOCK_RET(c, te);
    int len = p9_session_send_unlinkat(&c->session, c->out_buf,
                                        c->out_buf_cap,
                                        dfid, name, name_len, flags);
    if (len < 0) CLIENT_UNLOCK_RET(c, -P9_E_IO);
    struct p9_dispatch_result r;
    int e = client_run(c, (size_t)len, &r);
    c->total_ops++;
    if (e != 0) { c->total_errors++; CLIENT_UNLOCK_RET(c, e); }
    client_unlock(c);
    return 0;
}

// =============================================================================
// Query helpers.
// =============================================================================

bool p9_client_is_open(const struct p9_client *c) {
    if (!c) return false;
    if (c->magic != P9_CLIENT_MAGIC) return false;
    // const-cast for the lock: spin_lock requires non-const; the read
    // through the lock is logically const at the caller's level.
    client_lock((struct p9_client *)c);
    bool open = p9_session_is_open(&c->session);
    client_unlock((struct p9_client *)c);
    return open;
}

bool p9_client_fid_held(struct p9_client *c, u32 fid) {
    if (!c) return false;
    if (c->magic != P9_CLIENT_MAGIC) return false;
    client_lock(c);
    bool held = !c->dead && p9_session_is_open(&c->session) &&
                p9_session_fid_bound(&c->session, fid);
    client_unlock(c);
    return held;
}

void p9_client_set_reclaim(struct p9_client *c, p9_reclaim_fn fn, void *arg) {
    if (!c || c->magic != P9_CLIENT_MAGIC) return;
    client_lock(c);
    c->reclaim     = fn;
    c->reclaim_arg = arg;
    client_unlock(c);
}

static int client_fid_handover(struct p9_client *c, u32 fid, enum p9_handover how,
                               bool exempt) {
    if (!c || c->magic != P9_CLIENT_MAGIC) return -1;
    client_lock(c);
    int r = p9_session_fid_handover(&c->session, fid, how, exempt);
    client_unlock(c);
    return r;
}

int p9_client_fid_keep(struct p9_client *c, u32 fid) {
    return client_fid_handover(c, fid, P9_HANDOVER_KEEP, false);
}

int p9_client_fid_queue(struct p9_client *c, u32 fid, bool exempt) {
    return client_fid_handover(c, fid, P9_HANDOVER_QUEUE, exempt);
}

void p9_client_fid_unqueue(struct p9_client *c, u32 fid) {
    if (!c || c->magic != P9_CLIENT_MAGIC) return;
    client_lock(c);
    if (p9_session_fid_unqueue(&c->session, fid) == 0) client_send_progress_signal(c);
    client_unlock(c);
}

// The parked directory fids (9p_client.h). P9_DIRFID_ENTRIES: no entry.
static u32 dirfid_find_locked(const struct p9_client *c, u64 qid_path) {
    u32 i = 0;
    while (i < P9_DIRFID_ENTRIES &&
           !(c->dirfid.e[i].valid && c->dirfid.e[i].qid_path == qid_path)) i++;
    return i;
}

// Entry `i` leaves for its Tclunk, which a walk at its limit waits for from now.
static u32 dirfid_out_locked(struct p9_client *c, u32 i, bool exempt) {
    struct p9_dirfid_ent *e = &c->dirfid.e[i];
    e->valid = false;
    (void)p9_session_fid_handover(&c->session, e->fid, P9_HANDOVER_QUEUE, exempt);
    return e->fid;
}

s64 p9_client_dirfid_take(struct p9_client *c, u64 qid_path, u64 epoch, s64 *clunk) {
    *clunk = -1;
    if (!c || c->magic != P9_CLIENT_MAGIC) return -1;
    struct FidPayer *payer = NULL;
    int pe = client_caller_payer(&payer);
    bool exempt = p9_client_caller_exempt();
    s64 fid = -1;
    client_lock(c);
    u32 i = dirfid_find_locked(c, qid_path);
    if (i == P9_DIRFID_ENTRIES) CLIENT_UNLOCK_RET(c, -1);
    struct p9_dirfid_ent *e = &c->dirfid.e[i];
    if (e->epoch != epoch) {
        c->dirfid.drops++;
        *clunk = (s64)dirfid_out_locked(c, i, exempt);
    } else if (c->dead || pe != 0 || (payer && fid_payer_charge(payer, !exempt) != 0)) {
        *clunk = (s64)dirfid_out_locked(c, i, exempt);
    } else {
        e->valid = false;
        c->dirfid.takes++;
        fid = (s64)e->fid;
        (void)p9_session_fid_unpark(&c->session, e->fid);
        if (payer && p9_session_charge_bound(&c->session, e->fid, payer, !exempt) != 0)
            fid_payer_uncharge(payer, !exempt);
    }
    client_unlock(c);
    return fid;
}

s64 p9_client_dirfid_put(struct p9_client *c, u64 qid_path, u32 fid, u64 epoch) {
    if (!c || c->magic != P9_CLIENT_MAGIC) return (s64)fid;
    bool exempt = p9_client_caller_exempt();
    s64 clunk = -1;
    client_lock(c);
    struct p9_dirfid_cache *dc = &c->dirfid;
    u32 i = dirfid_find_locked(c, qid_path);
    if (i < P9_DIRFID_ENTRIES && dc->e[i].epoch == epoch) {
        // Keep the resident (fids do not age), clunk the incoming.
        dc->dedup_clunks++;
        (void)p9_session_fid_handover(&c->session, fid, P9_HANDOVER_QUEUE, exempt);
        CLIENT_UNLOCK_RET(c, (s64)fid);
    }
    if (p9_session_fid_handover(&c->session, fid, P9_HANDOVER_PARK, false) != 0)
        CLIENT_UNLOCK_RET(c, (s64)fid);      // no bound fid of this session's
    if (i < P9_DIRFID_ENTRIES) {
        dc->drops++;                         // from before a forget: it gives way
        clunk = (s64)dirfid_out_locked(c, i, exempt);
    } else {
        i = 0;
        while (i < P9_DIRFID_ENTRIES && dc->e[i].valid) i++;
        if (i == P9_DIRFID_ENTRIES) {
            i = dc->hand;
            dc->hand = (i + 1u) % P9_DIRFID_ENTRIES;
            dc->evict_clunks++;
            clunk = (s64)dirfid_out_locked(c, i, exempt);
        }
    }
    dc->e[i] = (struct p9_dirfid_ent){
        .qid_path = qid_path, .epoch = epoch, .fid = fid, .valid = true };
    dc->donates++;
    client_unlock(c);
    return clunk;
}

s64 p9_client_dirfid_drop(struct p9_client *c, u64 qid_path) {
    if (!c || c->magic != P9_CLIENT_MAGIC) return -1;
    bool exempt = p9_client_caller_exempt();
    s64 fid = -1;
    client_lock(c);
    u32 i = dirfid_find_locked(c, qid_path);
    if (i < P9_DIRFID_ENTRIES) {
        c->dirfid.drops++;
        fid = (s64)dirfid_out_locked(c, i, exempt);
    }
    client_unlock(c);
    return fid;
}

u32 p9_client_dirfid_drain(struct p9_client *c, u32 *fids, bool exempt) {
    if (!c || c->magic != P9_CLIENT_MAGIC) return 0;
    u32 n = 0;
    client_lock(c);
    for (u32 i = 0; i < P9_DIRFID_ENTRIES; i++)
        if (c->dirfid.e[i].valid) fids[n++] = dirfid_out_locked(c, i, exempt);
    c->dirfid.reclaims += n;
    client_unlock(c);
    return n;
}

void p9_client_set_orphan_sink(struct p9_client *c, p9_orphan_sink_fn fn,
                               void *arg) {
    if (!c) return;
    if (c->magic != P9_CLIENT_MAGIC) return;
    client_lock(c);
    c->orphan_sink     = fn;
    c->orphan_sink_arg = arg;
    client_unlock(c);
}

#ifdef KERNEL_TESTS
size_t p9_client_inflight(const struct p9_client *c) {
    if (!c) return 0;
    if (c->magic != P9_CLIENT_MAGIC) return 0;
    client_lock((struct p9_client *)c);
    size_t n = p9_session_inflight(&c->session);
    client_unlock((struct p9_client *)c);
    return n;
}
#endif // KERNEL_TESTS

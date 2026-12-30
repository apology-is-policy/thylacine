// The closer pool (docs/FID-LIFECYCLE-DESIGN.md section 9;
// dec-2026-09-28-tclunk-closer): a Tclunk that a dying thread could not send
// is sent by a closer thread; a server that never answers holds only its own
// session's closer; a session that died first drops its entries; the closer
// that takes work spawns a spare, and retired closers are reaped.
//
// The pool is the boot's and outlives every test, so each test here leaves it
// as it found it: one closer, idle and asleep, nothing queued. A later test
// that counts kproc's threads or the runnable threads would otherwise see a
// closer come or go.

#include "test.h"
#include "test_ear.h"

#include <thylacine/9p_attach.h>
#include <thylacine/9p_client.h>
#include <thylacine/9p_session.h>
#include <thylacine/9p_transport.h>
#include <thylacine/9p_transport_mq.h>
#include <thylacine/9p_wire.h>
#include <thylacine/burrow.h>
#include <thylacine/dev.h>
#include <thylacine/dev9p.h>
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/image.h>
#include <thylacine/larder.h>
#include <thylacine/loom.h>
#include <thylacine/notes.h>
#include <thylacine/power.h>
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>
#include <thylacine/srvconn.h>
#include <thylacine/syscall.h>     // SYS_FILE_LOCK_*
#include <thylacine/thread.h>

#include "../../arch/arm64/uart.h"
#include <thylacine/types.h>
#include <thylacine/vma.h>
#include <thylacine/weft.h>

#include "../../mm/phys.h"           // the user pool, full

static struct p9_closer_stats closer_now(void) {
    struct p9_closer_stats st;
    p9_closer_stats(&st);
    return st;
}

static bool closer_quiet(void) {
    struct p9_closer_stats st = closer_now();
    return st.threads == 1 && st.idle == 1 && st.idle_parked == 1 &&
           st.retired == 0 && st.runq == 0 && st.pending == 0;
}

// What one server saw. Written by whichever thread sends -- a closer, often
// on another CPU -- under the transport's lock, so the counts are RELEASEd.
#define SRV_FIDS  8u
struct srv_rec {
    u32 nclunk;
    u32 clunk_fid[SRV_FIDS];
    u32 nwalk;
    u32 walk_newfid; // the last Twalk's new fid, stored before nwalk moves
    u32 nflush;
    u32 nmsg;        // every request, in arrival order
    u32 nwrite;
    u64 write_off;   // the last Twrite's
    u32 write_len;
    u32 write_sum;   // its payload's byte sum
    u32 write_at;    // nmsg at the last Twrite
    u32 clunk_at;    // nmsg at the last Tclunk
    u32 fail_writes; // answer this many Twrites with Rlerror(EIO)
    u32 nfsync;
    u32 fsync_at;    // nmsg at the last Tfsync
    u32 nwrite_refused;
    u32 nlock;
    u32 lock_at;     // nmsg at the last Tlock
    u32 ngetattr;
    u32 fail_unlocks;      // answer this many Tlock UNLCKs with Rlerror(fail_unlock_ecode)
    u32 fail_unlock_ecode;
    u8  lock_type;
    u16 lock_cid_len;
    // A server with no room: a request of `room_type` is answered ENOSPC until
    // `room_after` Tclunks have come.
    u8  room_type;
    u32 room_after;
    u32 room_refusals;  // or until that many were refused, whatever closes have come (0: no such end)
    u32 nroom;       // requests of that type, the refused ones included
    u32 nroom_refused;
    bool gens;       // each Rgetattr names another generation: files of one number
    struct p9_attached *owes;    // at the last Tclunk, what this session's closers owed
    u64 owed;
};

// Every request on the session wbc_open builds, in arrival order, with the
// thread that sent it: the responder runs inside the sender's send, under the
// ring's lock. xw_diag prints it, so a second Twrite names its sender.
#define WIRE_LOG 16u
struct wire_ent {
    u8  type;
    u16 tag;
    int tid, pid;
    u64 off;
    u32 len;
};
static struct srv_rec *g_wire_rec;
static u32             g_wire_n;
static struct wire_ent g_wire[WIRE_LOG];

static void wire_log(u8 type, u16 tag, const u8 *req, size_t req_len) {
    u32 n = g_wire_n;
    if (n >= WIRE_LOG) return;
    struct wire_ent *e = &g_wire[n];
    struct Thread *t = current_thread();
    e->type = type;
    e->tag  = tag;
    e->tid  = t ? t->tid : -1;
    e->pid  = t && t->proc ? t->proc->pid : -1;
    e->off  = 0;
    e->len  = 0;
    if (type == P9_TWRITE && req_len >= P9_HDR_LEN + 16) {
        const u8 *b = req + P9_HDR_LEN + 4;
        for (u32 i = 0; i < 8; i++) e->off |= (u64)b[i] << (8 * i);
        e->len = (u32)b[8] | (u32)b[9] << 8 | (u32)b[10] << 16 | (u32)b[11] << 24;
    }
    g_wire_n = n + 1;
}

static int rec_responder(void *ctx, const u8 *req, size_t req_len,
                         u8 *resp, size_t resp_cap) {
    struct srv_rec *r = (struct srv_rec *)ctx;
    u32 size; u8 type; u16 tag;
    if (r && p9_peek_header(req, req_len, &size, &type, &tag) == 0) {
        r->nmsg++;
        if (r == g_wire_rec) wire_log(type, tag, req, req_len);
        if (r->room_type && type == r->room_type) {
            bool full = r->nclunk < r->room_after &&
                        (r->room_refusals == 0 || r->nroom_refused < r->room_refusals);
            if (full) r->nroom_refused++;
            __atomic_store_n(&r->nroom, r->nroom + 1, __ATOMIC_RELEASE);
            if (full) {
                if (resp_cap < 11) return -1;
                resp[0] = 11; resp[1] = resp[2] = resp[3] = 0;
                resp[4] = P9_RLERROR;
                resp[5] = (u8)tag; resp[6] = (u8)(tag >> 8);
                resp[7] = (u8)T_E_NOSPC; resp[8] = resp[9] = resp[10] = 0;
                return 11;
            }
        }
        if (type == P9_TWRITE && req_len >= P9_HDR_LEN + 16 && r->fail_writes) {
            r->fail_writes--;
            __atomic_store_n(&r->nwrite_refused, r->nwrite_refused + 1,
                             __ATOMIC_RELEASE);
            if (resp_cap < 11) return -1;
            resp[0] = 11; resp[1] = resp[2] = resp[3] = 0;
            resp[4] = P9_RLERROR;
            resp[5] = (u8)tag; resp[6] = (u8)(tag >> 8);
            resp[7] = (u8)T_E_IO; resp[8] = resp[9] = resp[10] = 0;
            return 11;
        } else if (type == P9_TWRITE && req_len >= P9_HDR_LEN + 16) {
            const u8 *b = req + P9_HDR_LEN + 4;           // past the fid
            u64 off = 0;
            for (u32 i = 0; i < 8; i++) off |= (u64)b[i] << (8 * i);
            u32 cnt = (u32)b[8] | (u32)b[9] << 8 | (u32)b[10] << 16 |
                      (u32)b[11] << 24;
            u32 sum = 0;
            for (u32 i = 0; i < cnt && P9_HDR_LEN + 16 + i < req_len; i++)
                sum += b[12 + i];
            r->write_off = off;
            r->write_len = cnt;
            r->write_sum = sum;
            r->write_at  = r->nmsg;
            __atomic_store_n(&r->nwrite, r->nwrite + 1, __ATOMIC_RELEASE);
        } else if (type == P9_TCLUNK && req_len >= P9_HDR_LEN + 4) {
            r->clunk_at = r->nmsg;
            if (r->owes)
                r->owed = __atomic_load_n(&r->owes->closes_queued, __ATOMIC_ACQUIRE) -
                          __atomic_load_n(&r->owes->closes_done, __ATOMIC_ACQUIRE);
            u32 n = r->nclunk;
            if (n < SRV_FIDS)
                r->clunk_fid[n] = (u32)req[7] | (u32)req[8] << 8 |
                                  (u32)req[9] << 16 | (u32)req[10] << 24;
            __atomic_store_n(&r->nclunk, n + 1, __ATOMIC_RELEASE);
        } else if (type == P9_TLOCK && req_len >= P9_HDR_LEN + 5) {
            r->lock_at   = r->nmsg;
            r->lock_type = req[11];
            if (req_len >= 38) r->lock_cid_len = (u16)req[36] | (u16)req[37] << 8;
            __atomic_store_n(&r->nlock, r->nlock + 1, __ATOMIC_RELEASE);
            if (req[11] == P9_LOCK_TYPE_UNLCK && r->fail_unlocks) {
                r->fail_unlocks--;
                u32 ec = r->fail_unlock_ecode;
                if (resp_cap < 11) return -1;
                resp[0] = 11; resp[1] = resp[2] = resp[3] = 0;
                resp[4] = P9_RLERROR;
                resp[5] = (u8)tag; resp[6] = (u8)(tag >> 8);
                resp[7] = (u8)ec; resp[8] = (u8)(ec >> 8);
                resp[9] = (u8)(ec >> 16); resp[10] = (u8)(ec >> 24);
                return 11;
            }
            if (resp_cap < P9_HDR_LEN + 1) return -1;
            resp[0] = 8; resp[1] = resp[2] = resp[3] = 0;
            resp[4] = P9_RLOCK;
            resp[5] = (u8)tag; resp[6] = (u8)(tag >> 8);
            resp[7] = P9_LOCK_SUCCESS;
            return 8;
        } else if (type == P9_TGETATTR) {
            __atomic_store_n(&r->ngetattr, r->ngetattr + 1, __ATOMIC_RELEASE);
            if (r->gens) {
                int n = canonical_responder(ctx, req, req_len, resp, resp_cap);
                if (n < 152) return -1;
                resp[P9_HDR_LEN + 1] |= (u8)(P9_GETATTR_GEN >> 8);
                resp[144] = (u8)r->ngetattr;              // gen, before data_version
                return n;
            }
        } else if (type == P9_TFSYNC) {
            r->fsync_at = r->nmsg;
            __atomic_store_n(&r->nfsync, r->nfsync + 1, __ATOMIC_RELEASE);
        } else if (type == P9_TWALK) {
            if (req_len >= P9_HDR_LEN + 8)
                r->walk_newfid = (u32)req[11] | (u32)req[12] << 8 |
                                 (u32)req[13] << 16 | (u32)req[14] << 24;
            __atomic_store_n(&r->nwalk, r->nwalk + 1, __ATOMIC_RELEASE);
        } else if (type == P9_TFLUSH) {
            __atomic_store_n(&r->nflush, r->nflush + 1, __ATOMIC_RELEASE);
        }
    }
    return canonical_responder(ctx, req, req_len, resp, resp_cap);
}

static bool srv_clunked(struct srv_rec *r, u32 fid) {
    u32 n = __atomic_load_n(&r->nclunk, __ATOMIC_ACQUIRE);
    for (u32 i = 0; i < n && i < SRV_FIDS; i++)
        if (r->clunk_fid[i] == fid) return true;
    return false;
}

static struct p9_attached *closer_session(struct p9_transport_ops ops) {
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    return p9_attached_create(ops, /*recv_cap=*/4096, /*root_fid=*/0,
                              /*msize=*/8192, uname, sizeof(uname),
                              aname, sizeof(aname), 0, NULL);
}

static void hold_reader(struct p9_client *c, bool held) {
    spin_lock(&c->lock);
    c->reader_active = held;
    spin_unlock(&c->lock);
}

// The tests' two servers. A closer thread may still be in one after its test.
static struct p9_mq_loopback *fx_mq_a(void) {
    static void *slot;
    return test_fixture(&slot, sizeof(struct p9_mq_loopback));
}
static struct p9_mq_loopback *fx_mq_b(void) {
    static void *slot;
    return test_fixture(&slot, sizeof(struct p9_mq_loopback));
}
static struct srv_rec        g_rec_a;
static struct srv_rec        g_rec_b;

// The record as it stands. Not by assignment: past 256 bytes the compiler makes a call
// to memcpy of a struct's copy where it cannot drop it (the UBSan build), and the kernel
// has none.
static void rec_take(struct srv_rec *out) {
    const u8 *from = (const u8 *)&g_rec_a;
    u8 *to = (u8 *)out;
    for (size_t i = 0; i < sizeof *out; i++) to[i] = from[i];
}

// =============================================================================
// A thread whose Proc is dying drops the last reference to a walked Spoor.
// dev9p_close's Tclunk cannot be sent from it, so it goes to a closer, which
// sends it. Before the closer the server kept the fid until the session
// ended: gopls's kill of a `go` child still in its spawn thunk did this three
// times a boot.
// =============================================================================

static struct Spoor      *g_t1_spoor;
static struct test_dying  g_t1_dying;
static struct test_ear    g_t1_ear;      // where an op waits for the closes before it

static void t1_drop(void *arg) {
    (void)arg;
    spoor_clunk(g_t1_spoor);
}

void test_p9_closer_dying_close_delivers_tclunk(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    g_rec_a = (struct srv_rec){0};
    TEST_EXPECT_EQ(p9_mq_loopback_init(fx_mq_a(), rec_responder, &g_rec_a), 0, "mq");
    struct p9_attached *a = closer_session(p9_mq_loopback_ops_for(fx_mq_a()));
    TEST_ASSERT(a != NULL, "session");
    struct Spoor *root = p9_attached_root_spoor(a);
    TEST_ASSERT(root != NULL, "root Spoor");
    // The attach syscall's stamp: the root, and every Spoor walked from it,
    // holds a session reference.
    struct dev9p_priv *rp = (struct dev9p_priv *)root->aux;
    rp->attached_owner = a;
    p9_attached_ref(a);

    struct Spoor *walked = spoor_clone(root);
    TEST_ASSERT(walked != NULL, "spoor_clone");
    const char *name = "victim";
    struct Walkqid *w = dev9p.walk(root, walked, &name, 1);
    TEST_ASSERT(w != NULL, "walk");
    walkqid_free(w);
    u32 fid = ((struct dev9p_priv *)walked->aux)->fid;
    TEST_ASSERT(p9_session_fid_bound(&a->client->session, fid), "the walk bound its fid");

    g_t1_spoor = walked;
    test_ear_on(&g_t1_ear, &a->closes_waiters);
    TEST_ASSERT(test_dying_start(&g_t1_dying, t1_drop, NULL, /*dead_now=*/true),
                "a dying thread");
    TEST_YIELD_UNTIL(test_dying_done(&g_t1_dying));
    test_dying_reap(&g_t1_dying);

    TEST_YIELD_UNTIL(srv_clunked(&g_rec_a, fid));
    // Such an op naps for a while at most, so a wake that is lost costs it only time.
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_t1_ear.pw.ready, __ATOMIC_ACQUIRE));
    const bool told = test_ear_off(&g_t1_ear);
    TEST_YIELD_UNTIL(closer_quiet());
    TEST_ASSERT(told, "the closer told those that wait for the close");
    struct p9_closer_stats st = closer_now();
    TEST_EXPECT_EQ(st.sent, base.sent + 1, "a closer sent the Tclunk");
    TEST_EXPECT_EQ(st.live_refusals, base.live_refusals, "no refusal line");
    TEST_EXPECT_EQ(st.spawned - base.spawned, st.reaped - base.reaped,
                   "every spare was reaped");
    TEST_ASSERT(!p9_session_fid_bound(&a->client->session, fid), "the fid is clunked");

    spoor_clunk(root);
    p9_attached_unref(a);                        // the construction reference, last
    p9_mq_loopback_destroy(fx_mq_a());
}

// =============================================================================
// An exit close (exit_close_active), which no death reaches, never waits for
// its server to clunk a fid (dec-2026-10-07-exit-close, part A). Its Tclunk
// meets a full request ring with the reader held, where a clunk that may wait
// would park for progress; this one hands the fid to a closer and returns,
// and the closer sends it.
// =============================================================================

// Nothing sent on `c` finds room and no waiter can read: the state in which a
// sender waits, with nothing of its own on the wire.
static void closer_stall(struct p9_client *c) {
    hold_reader(c, true);
    p9_mq_loopback_set_eagain_budget(fx_mq_a(), 0xffffffffu);
}

// The server answers again: the ring takes frames, the reader is free, and a
// walk's reader departure wakes whoever parked for progress meanwhile.
static void closer_unstall(struct p9_client *c) {
    p9_mq_loopback_set_eagain_budget(fx_mq_a(), 0);
    hold_reader(c, false);
    u32 nudge;
    (void)p9_client_walk_one(c, 0, &nudge, (const u8 *)"u", 1, NULL);
}

// A sender parked for a tag or for room.
static bool closer_send_waits(struct p9_client *c) {
    return __atomic_load_n(&c->send_waiters, __ATOMIC_ACQUIRE) == 1u;
}

static struct test_dying g_ec_thread;

static void ec_drop(void *arg) {
    (void)arg;
    struct Thread *self = current_thread();
    self->exit_close_active = true;
    spoor_clunk(g_t1_spoor);
    self->exit_close_active = false;
}

void test_p9_closer_exit_close_hands_off_tclunk(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    g_rec_a = (struct srv_rec){0};
    TEST_EXPECT_EQ(p9_mq_loopback_init(fx_mq_a(), rec_responder, &g_rec_a), 0, "mq");
    struct p9_attached *a = closer_session(p9_mq_loopback_ops_for(fx_mq_a()));
    TEST_ASSERT(a != NULL, "session");
    struct Spoor *root = p9_attached_root_spoor(a);
    TEST_ASSERT(root != NULL, "root Spoor");
    struct dev9p_priv *rp = (struct dev9p_priv *)root->aux;
    rp->attached_owner = a;
    p9_attached_ref(a);

    struct Spoor *walked = spoor_clone(root);
    TEST_ASSERT(walked != NULL, "spoor_clone");
    const char *name = "victim";
    struct Walkqid *w = dev9p.walk(root, walked, &name, 1);
    TEST_ASSERT(w != NULL, "walk");
    walkqid_free(w);
    u32 fid = ((struct dev9p_priv *)walked->aux)->fid;
    TEST_ASSERT(p9_session_fid_bound(&a->client->session, fid), "the walk bound its fid");

    // No death reaches the closing thread, so a clunk that waited (the RED
    // case) is released by progress, and so is the closer that has the fid: the
    // ring has room, the reader is freed, then a walk's reader departure signals
    // it. All before any assert below.
    g_t1_spoor = walked;
    hold_reader(a->client, true);
    p9_mq_loopback_set_eagain_budget(fx_mq_a(), 0xffffffffu);  // the Tclunk meets a full ring
    bool started = test_dying_start(&g_ec_thread, ec_drop, NULL, /*dead_now=*/false);
    TEST_YIELD_UNTIL_SOFT(!started || test_dying_done(&g_ec_thread));
    bool returned = started && test_dying_done(&g_ec_thread);
    u64  refusals = fx_mq_a()->refusals;
    closer_unstall(a->client);
    if (started) TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_ec_thread));
    if (started && test_dying_done(&g_ec_thread)) test_dying_reap(&g_ec_thread);
    TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, fid));
    TEST_YIELD_UNTIL_SOFT(closer_quiet());
    struct p9_closer_stats st = closer_now();
    bool clunked = srv_clunked(&g_rec_a, fid);
    bool unbound = !p9_session_fid_bound(&a->client->session, fid);

    if (!g_ec_thread.proc) {                     // a dropper still running keeps it all
        spoor_clunk(root);
        p9_attached_unref(a);                    // the construction reference, last
        p9_mq_loopback_destroy(fx_mq_a());
    }

    TEST_ASSERT(started, "a closing thread");
    TEST_ASSERT(returned, "the exit close returned without waiting");
    TEST_ASSERT(refusals > 0, "its Tclunk met the full ring");
    TEST_ASSERT(clunked, "the server saw the Tclunk");
    TEST_EXPECT_EQ(st.sent, base.sent + 1, "a closer sent it");
    TEST_EXPECT_EQ(st.live_refusals, base.live_refusals, "no refusal line");
    TEST_EXPECT_EQ(st.spawned - base.spawned, st.reaped - base.reaped,
                   "every spare was reaped");
    TEST_ASSERT(unbound, "the fid is clunked");
}

// =============================================================================
// The rest of a last close that may not wait for its server -- the staged
// write-behind run and the fid's clunk -- goes to a closer, which writes the run
// and then clunks (dec-2026-10-07-exit-close, part C). The fixture: a closer
// session whose client stages writes, and a file created under its root with
// WBC_LEN patterned bytes staged at offset 0, nothing on the wire yet.
// =============================================================================

#define WBC_LEN 256u

struct wbc {
    struct p9_attached *a;
    struct Spoor       *root;
    struct Spoor       *f;
    u32                 fid;
    u64                 budget0;
};

static u8 wbc_pat(u32 i) { return (u8)(i * 7u + 3u); }

static u32 wbc_sum(void) {
    u32 s = 0;
    for (u32 i = 0; i < WBC_LEN; i++) s += wbc_pat(i);
    return s;
}

// Another file of the session with WBC_LEN bytes held. The server gives every file one
// number, so two of them need generations (rec.gens).
// The session's receive: it sleeps, as a pipe's does, while the server holds its answers
// back.
static struct p9_transport_ops g_wbc_ops;
static struct Rendez           g_wbc_answer;    // starts zeroed, as rendez_init leaves it
static bool                    g_wbc_mute;

static int wbc_answers(void *arg) {
    (void)arg;
    return __atomic_load_n(&g_wbc_mute, __ATOMIC_ACQUIRE) ? 0 : 1;
}

static int wbc_recv(void *ctx, u8 *buf, size_t cap) {
    if (!wbc_answers(NULL) && sleep(&g_wbc_answer, wbc_answers, NULL) != SLEEP_OK) return -1;
    return g_wbc_ops.recv(ctx, buf, cap);
}

static void wbc_mute(bool on) {
    __atomic_store_n(&g_wbc_mute, on, __ATOMIC_RELEASE);
    if (!on) (void)wakeup(&g_wbc_answer);
}

static struct Spoor *wbc_file(struct wbc *w) {
    struct Spoor *nc = spoor_clone(w->root);
    if (!nc) return NULL;
    struct Walkqid *wq = dev9p.walk(w->root, nc, NULL, 0);
    if (!wq) { nc->aux = NULL; spoor_unref(nc); return NULL; }   // it shares root's priv
    walkqid_free(wq);
    struct Spoor *f = dev9p.create(nc, "wbfile", 1 /*OWRITE*/, 0644u, 1000u);
    if (!f) { spoor_clunk(nc); return NULL; }
    u8 chunk[WBC_LEN];
    for (u32 i = 0; i < WBC_LEN; i++) chunk[i] = wbc_pat(i);
    if (dev9p.write(f, chunk, WBC_LEN, 0) != (long)WBC_LEN ||
        ((struct dev9p_priv *)f->aux)->wb_len != WBC_LEN) {
        spoor_clunk(f);
        return NULL;
    }
    return f;
}

static bool wbc_open_as(struct wbc *w, bool gens) {
    g_rec_a = (struct srv_rec){0};
    g_rec_a.gens = gens;
    g_wire_rec = &g_rec_a;
    g_wire_n   = 0;
    if (p9_mq_loopback_init(fx_mq_a(), rec_responder, &g_rec_a) != 0) return false;
    g_wbc_ops = p9_mq_loopback_ops_for(fx_mq_a());
    struct p9_transport_ops ops = g_wbc_ops;
    ops.recv = wbc_recv;
    w->a = closer_session(ops);
    if (!w->a) { p9_mq_loopback_destroy(fx_mq_a()); return false; }
    w->root = p9_attached_root_spoor(w->a);
    ((struct dev9p_priv *)w->root->aux)->attached_owner = w->a;
    p9_attached_ref(w->a);
    w->a->client->loose = true;
    __atomic_store_n(&w->a->client->cacheable, true, __ATOMIC_RELAXED);
    w->budget0 = dev9p_wb_budget_used();
    w->f = wbc_file(w);
    if (!w->f) return false;
    w->fid = ((struct dev9p_priv *)w->f->aux)->fid;
    return __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE) == 0;   // staged
}

static bool wbc_open(struct wbc *w) { return wbc_open_as(w, false); }

static void wbc_end(struct wbc *w) {
    if (w->root) spoor_clunk(w->root);
    if (w->a) p9_attached_unref(w->a);           // the construction reference, last
    p9_mq_loopback_destroy(fx_mq_a());
}

static void wbc_unstall(struct wbc *w) { closer_unstall(w->a->client); }

static struct test_dying g_wbc_thread;
static int               g_wbc_crc;

// A descriptor's close: the last close, then the slot's reference.
static int wbc_fd_close(struct Spoor *c) {
    int frc = dev9p.fd_close(c, true);
    int crc = spoor_clunk_rc(c);
    return frc ? frc : crc;
}

static void wbc_drop(void *arg) {
    (void)arg;
    g_wbc_crc = wbc_fd_close(g_t1_spoor);
}

static void wbc_exit_drop(void *arg) {
    (void)arg;
    struct Thread *self = current_thread();
    self->exit_close_active = true;
    g_wbc_crc = wbc_fd_close(g_t1_spoor);
    self->exit_close_active = false;
}

static bool g_wm_there, g_wm_go, g_wm_end;
static void wm_drop(void *arg) {
    __atomic_store_n(&g_wm_there, true, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&g_wm_go, __ATOMIC_ACQUIRE)) sched();
    wbc_drop(arg);
    // This thread's stack is the pool's: freed now, it would be the memory the closer lacks.
    while (!__atomic_load_n(&g_wm_end, __ATOMIC_ACQUIRE)) sched();
}

// What a closer sends is somebody else's. With no memory for a tag it waits, as a user's
// thread does, and has nothing of the reserve, which is for the TCB's own requests.
void test_p9_closer_waits_for_memory_as_a_user(void) {
    enum { HALF = P9_TAG_CHUNK / 2 };
    static u8 frame[64];
    u16 tags[HALF];
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct wbc w = {0};
    bool opened = wbc_open(&w), started = false, waited = false;
    u32 held = 0, chunks_full = 0, chunks = 0, nwrite = 0;
    g_wm_there = g_wm_go = g_wm_end = false;
    if (opened) {
        struct p9_client *c = w.a->client;
        p9_session_use_pool(&c->session, NULL, NULL, 0);
        spin_lock(&c->lock);
        for (; held < HALF; held++) {
            u32 size; u8 type;
            int len = p9_session_send_fsync(&c->session, frame, sizeof(frame), 0, 0);
            if (len <= 0 || p9_peek_header(frame, (size_t)len, &size, &type, &tags[held]) < 0) break;
        }
        spin_unlock(&c->lock);
        hold_reader(c, true);
        g_t1_spoor = w.f;
        started = test_dying_start(&g_wbc_thread, wm_drop, NULL, /*dead_now=*/true);
        TEST_YIELD_UNTIL_SOFT(!started || __atomic_load_n(&g_wm_there, __ATOMIC_ACQUIRE));
        (void)image_cache_evict_idle_for_test();
        u32 park = capacity_pool_pages() - capacity_pool_charged();
        capacity_pool_park_for_test(park);
        __atomic_store_n(&g_wm_go, true, __ATOMIC_RELEASE);
        TEST_YIELD_UNTIL_SOFT(!started || __atomic_load_n(&c->send_waiters, __ATOMIC_ACQUIRE) == 1u ||
                              __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE) != 0u);
        waited      = __atomic_load_n(&c->send_waiters, __ATOMIC_ACQUIRE) == 1u &&
                      __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE) == 0u;
        chunks_full = c->session.n_chunks;
        capacity_pool_unpark_for_test(park);
        __atomic_store_n(&g_wm_end, true, __ATOMIC_RELEASE);
        TEST_YIELD_UNTIL_SOFT(!started || __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE) == 1u);
        nwrite = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
        chunks = c->session.n_chunks;
        spin_lock(&c->lock);
        for (u32 i = 0; i < held; i++) (void)p9_session_retract_unsent(&c->session, tags[i]);
        spin_unlock(&c->lock);
        wbc_unstall(&w);
        TEST_YIELD_UNTIL_SOFT(!started || test_dying_done(&g_wbc_thread));
        if (started && test_dying_done(&g_wbc_thread)) test_dying_reap(&g_wbc_thread);
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    struct srv_rec rec; rec_take(&rec);
    if (opened && closer_quiet()) wbc_end(&w);
    TEST_ASSERT(opened && started, "a closing thread, its bytes staged");
    TEST_EXPECT_EQ(held, (u32)HALF, "premise: ops hold their half of the tags");
    TEST_ASSERT(waited && chunks_full == 1u, "with a full pool the closer's write waits for a tag");
    TEST_ASSERT(nwrite == 1u && chunks == 2u, "memory comes, and it goes out");
    TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "with the staged bytes");
}

// A killed thread's own last close cannot send, so it never flushes: it hands
// the staged run to a closer, which writes it. Before part C the close's flush
// failed at once and the run was freed with the priv.
void test_p9_closer_dying_close_hands_off_staged_run(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w);
    bool started = false;
    if (opened) {
        g_t1_spoor = w.f;
        g_wbc_crc  = 1;
        started = test_dying_start(&g_wbc_thread, wbc_drop, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec; rec_take(&rec);
    u64 budget = dev9p_wb_budget_used();
    wbc_end(&w);

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)(s64)g_wbc_crc, 0ull, "the close reports nothing lost");
    TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "the closer wrote the kept run");
    TEST_EXPECT_EQ(rec.write_off, 0ull, "at offset 0");
    TEST_EXPECT_EQ((u64)rec.write_len, (u64)WBC_LEN, "all of it");
    TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "the bytes write() took");
    TEST_ASSERT(rec.write_at < rec.clunk_at, "then the Tclunk");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "one close job ran");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors, "and it lost nothing");
    TEST_EXPECT_EQ(st.dropped, base.dropped, "no entry was dropped");
    TEST_EXPECT_EQ(st.sent, base.sent + 1, "a closer sent the Tclunk");
    TEST_EXPECT_EQ(budget, w.budget0, "the run's budget charge came back");
}

// B-3h (ARCH 9.6.11): a killed lock holder's release. The open file's staged
// run, which another Proc still shares (so no close of it hands the run over),
// is written by a closer before the lock fid's Tclunk releases the lock. The
// dying thread can send neither: its flush goes to the closer as a job alone,
// and its Tclunk after it.
static struct Spoor *g_lr_owner;

static void lr_release(void *arg) {
    (void)arg;
    spoor_clunk(g_lr_owner);
}

void test_p9_closer_dying_lock_release_flushes_shared_run(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w);
    bool started = false;
    u32 ofid = P9_NOFID;
    if (opened) {
        int err = 0;
        g_lr_owner = dev9p.lock_owner(w.f, &err);
        if (g_lr_owner) {
            ofid = ((struct dev9p_priv *)g_lr_owner->aux)->fid;
            ((struct dev9p_priv *)g_lr_owner->aux)->lock_granted = true;   // taken before the bytes came
            started = test_dying_start(&g_wbc_thread, lr_release, NULL, /*dead_now=*/true);
            if (started) {
                TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
                test_dying_reap(&g_wbc_thread);
            }
            TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, ofid));
            TEST_YIELD_UNTIL_SOFT(closer_quiet());
        }
    }
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec; rec_take(&rec);   // before the shared file's own close
    int crc = w.f ? spoor_clunk_rc(w.f) : 0;
    wbc_end(&w);

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(ofid != P9_NOFID, "a lock fid minted from it");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "a closer wrote the shared run");
    TEST_EXPECT_EQ((u64)rec.write_len, (u64)WBC_LEN, "all of it");
    TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "the bytes write() took");
    TEST_ASSERT(srv_clunked(&rec, ofid), "the lock fid's Tclunk was sent");
    TEST_ASSERT(rec.write_at < rec.clunk_at, "after the run landed");
    TEST_ASSERT(!srv_clunked(&rec, w.fid), "and the shared file stayed open");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "one job ran");
    TEST_EXPECT_EQ(st.sent, base.sent + 1, "one Tclunk sent: the lock fid's");
    TEST_EXPECT_EQ(st.dropped, base.dropped, "and the job alone asked for none");
    TEST_EXPECT_EQ(st.refused, base.refused, "nor had one refused");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "the shared file's close later loses nothing");
}

static void wbs_release(void *arg) {
    (void)arg;
    (void)dev9p_wb_queue_for_test(g_t1_spoor);
}

// A held run is flushed a second after its first byte, though nobody closes, syncs or
// looks at the file (LARDER-DESIGN 12.7), and the open goes on holding what comes later.
void test_p9_closer_an_old_run_lands(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w);
    u64  since = 0, since1 = 0, since2 = 1, since3 = 0, early = 0, next = 1;
    bool armed = false, armed1 = true, armed3 = false;
    u32  w_early = 1, w_later = 1;
    long more = 0, later = 0;
    struct srv_rec rec = {0};
    if (opened) {
        u8 tail[16] = {0};
        armed   = dev9p_wb_ager_armed_for_test();
        since   = dev9p_wb_since_for_test(w.f);
        early   = dev9p_wb_sweep_for_test(since + DEV9P_WB_AGE_NS - 1);
        w_early = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
        more    = dev9p.write(w.f, tail, sizeof(tail), WBC_LEN);
        since1  = dev9p_wb_since_for_test(w.f);
        armed1  = dev9p_wb_ager_armed_for_test();
        next    = dev9p_wb_sweep_for_test(since + DEV9P_WB_AGE_NS);
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE) != 0);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        rec_take(&rec);
        since2  = dev9p_wb_since_for_test(w.f);
        later   = dev9p.write(w.f, tail, sizeof(tail), WBC_LEN + sizeof(tail));
        w_later = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
        since3  = dev9p_wb_since_for_test(w.f);
        armed3  = dev9p_wb_ager_armed_for_test();
        (void)dev9p_wb_sweep_for_test(since3 + DEV9P_WB_AGE_NS);
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE) != 1);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    struct p9_closer_stats st = closer_now();
    u32 w_end = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
    int crc = w.f ? wbc_fd_close(w.f) : 0;
    TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
    bool clunked = srv_clunked(&g_rec_a, w.fid);
    u32 w_close = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
    wbc_end(&w);
    TEST_YIELD_UNTIL_SOFT(closer_quiet());

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(since != 0, "the run says when it began");
    TEST_ASSERT(armed, "and has armed the ager");
    TEST_EXPECT_EQ(early, since + DEV9P_WB_AGE_NS, "a look before its time says when to look again");
    TEST_EXPECT_EQ((u64)w_early, 0ull, "and sends nothing");
    TEST_EXPECT_EQ((u64)more, 16ull, "an append to it is held");
    TEST_EXPECT_EQ(since1, since, "and makes it no younger");
    TEST_ASSERT(!armed1, "nor arms the ager again");
    TEST_EXPECT_EQ(next, 0ull, "a look at its time leaves nothing to come back for");
    TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "one Twrite");
    TEST_EXPECT_EQ((u64)rec.write_len, (u64)WBC_LEN + 16ull, "with all of the run");
    TEST_EXPECT_EQ((u64)rec.write_off, 0ull, "from its start");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 2, "each run sent by a closer's job");
    TEST_EXPECT_EQ(since2, 0ull, "nothing is held behind it");
    TEST_EXPECT_EQ((u64)later, 16ull, "the open writes on");
    TEST_EXPECT_EQ((u64)w_later, 1ull, "and holds that");
    TEST_ASSERT(since3 != 0 && armed3, "a run of its own, with an age of its own");
    TEST_EXPECT_EQ((u64)w_end, 2ull, "which lands in its turn");
    TEST_EXPECT_EQ((s64)crc, 0ll, "the close loses nothing");
    TEST_EXPECT_EQ((u64)w_close, 2ull, "and has nothing left to send");
    TEST_ASSERT(clunked, "but the fid's Tclunk: the ager kept no hold on the open");
}

// A server that does not answer holds its own closer: the ager queues one flush and does
// not wait, nor queue another while that one stands.
void test_p9_closer_an_old_run_is_queued_once(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w);
    u64  n1 = 1, n2 = 1;
    u64  pend1 = 0, pend2 = 0;
    u32  w0 = 1;
    if (opened) {
        u64 at  = dev9p_wb_since_for_test(w.f) + DEV9P_WB_AGE_NS;
        closer_stall(w.a->client);
        n1    = dev9p_wb_sweep_for_test(at);
        pend1 = closer_now().pending;
        n2    = dev9p_wb_sweep_for_test(at + DEV9P_WB_AGE_NS);
        pend2 = closer_now().pending;
        w0    = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
        wbc_unstall(&w);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    struct p9_closer_stats st = closer_now();
    u32 w1  = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
    int crc = w.f ? wbc_fd_close(w.f) : 0;
    wbc_end(&w);
    TEST_YIELD_UNTIL_SOFT(closer_quiet());

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_EXPECT_EQ(n1, 0ull, "the ager has handed the run on");
    TEST_EXPECT_EQ(pend1, base.pending + 1, "one flush is queued");
    TEST_EXPECT_EQ(n2, 0ull, "a second later it has nothing to do");
    TEST_EXPECT_EQ(pend2, pend1, "and queues no other");
    TEST_EXPECT_EQ((u64)w0, 0ull, "with nothing at the server yet");
    TEST_EXPECT_EQ((u64)w1, 1ull, "which gets the run when it takes requests again");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "from one job");
    TEST_EXPECT_EQ((s64)crc, 0ll, "and the close has nothing left to send");
}

static void wbc_set_since(struct Spoor *f, u64 at) {
    struct dev9p_priv *p = (struct dev9p_priv *)f->aux;
    spin_lock(&p->wb_lock);
    p->wb_since = at;
    spin_unlock(&p->wb_lock);
}

static u32 wbc_nwrite(void) { return __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE); }

// Two files of different age, the older one made first and then second: each lands in
// its own time, and the ager comes back for the older one first.
void test_p9_closer_old_runs_land_in_their_turn(void) {
    for (u32 i = 0; i < 2; i++) {
        TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
        struct wbc w = {0};
        bool opened = wbc_open_as(&w, true);
        struct Spoor *g = opened ? wbc_file(&w) : NULL;
        u64 n0 = 0, n1 = 0, n2 = 1, due = 0;
        u32 w0 = 1, w1 = 0, w2 = 0;
        bool older_first = false;
        if (g) {
            struct Spoor *older = i ? g : w.f, *newer = i ? w.f : g;
            u64 s = dev9p_wb_since_for_test(w.f);
            wbc_set_since(older, s);
            wbc_set_since(newer, s + 1000u);
            due = s + DEV9P_WB_AGE_NS;
            n0  = dev9p_wb_sweep_for_test(due - 1);
            TEST_YIELD_UNTIL_SOFT(closer_quiet());
            w0  = wbc_nwrite();
            n1  = dev9p_wb_sweep_for_test(due);
            TEST_YIELD_UNTIL_SOFT(wbc_nwrite() != 0 && closer_quiet());
            w1  = wbc_nwrite();
            older_first = dev9p_wb_since_for_test(older) == 0 &&
                          dev9p_wb_since_for_test(newer) != 0;
            n2  = dev9p_wb_sweep_for_test(due + 1000u);
            TEST_YIELD_UNTIL_SOFT(wbc_nwrite() > 1 && closer_quiet());
            w2  = wbc_nwrite();
        }
        int gc = g ? wbc_fd_close(g) : 0, fc = w.f ? wbc_fd_close(w.f) : 0;
        wbc_end(&w);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());

        TEST_ASSERT(opened && g, "two staged files on a closer session");
        TEST_EXPECT_EQ(n0, due, "the ager comes back for the older one");
        TEST_EXPECT_EQ((u64)w0, 0ull, "and has sent nothing before");
        TEST_EXPECT_EQ(n1, due + 1000u, "then for the newer one");
        TEST_EXPECT_EQ((u64)w1, 1ull, "with one run sent");
        TEST_ASSERT(older_first, "the older one's");
        TEST_EXPECT_EQ(n2, 0ull, "then for nothing");
        TEST_EXPECT_EQ((u64)w2, 2ull, "with both sent");
        TEST_ASSERT(gc == 0 && fc == 0, "and the closes lose nothing");
    }
}

// More files due at once than one look carries: none is forgotten.
void test_p9_closer_old_runs_past_one_look_land(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open_as(&w, true);
    struct Spoor *g[8] = {0};
    bool all = opened;
    u64  next = 1;
    if (opened) {
        u64 s = dev9p_wb_since_for_test(w.f);
        for (u32 k = 0; k < 8; k++) {
            g[k] = wbc_file(&w);
            all  = all && g[k];
            if (g[k]) wbc_set_since(g[k], s);
        }
        next = dev9p_wb_sweep_for_test(s + DEV9P_WB_AGE_NS);
        TEST_YIELD_UNTIL_SOFT(wbc_nwrite() >= 9 && closer_quiet());
    }
    struct p9_closer_stats st = closer_now();
    u32 sent = wbc_nwrite();
    int lost = 0;
    for (u32 k = 0; k < 8; k++) if (g[k] && wbc_fd_close(g[k]) != 0) lost++;
    if (w.f && wbc_fd_close(w.f) != 0) lost++;
    u32 sent2 = wbc_nwrite();
    wbc_end(&w);
    TEST_YIELD_UNTIL_SOFT(closer_quiet());

    TEST_ASSERT(all, "nine staged files with one number: one bucket");
    TEST_EXPECT_EQ(next, 0ull, "one turn has them all on their way");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 9, "in a job each");
    TEST_EXPECT_EQ((u64)sent, 9ull, "and each run is sent");
    TEST_EXPECT_EQ((u64)sent2, 9ull, "so the closes send nothing");
    TEST_EXPECT_EQ((u64)lost, 0ull, "and lose nothing");
}

// No memory for the job: the run stays held, and the ager comes back a second later.
void test_p9_closer_an_old_run_without_a_job_is_tried_again(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct wbc w = {0};
    bool opened = wbc_open(&w);
    u64  at = 0, n1 = 0, n2 = 1;
    u32  left = 1, w1 = 1, w2 = 0;
    if (opened) {
        at = dev9p_wb_since_for_test(w.f) + DEV9P_WB_AGE_NS;
        (void)p9_closer_fail_nodes_for_test(1);
        n1   = dev9p_wb_sweep_for_test(at);
        left = p9_closer_fail_nodes_for_test(0);
        w1   = wbc_nwrite();
        n2   = dev9p_wb_sweep_for_test(at + DEV9P_WB_AGE_NS);
        TEST_YIELD_UNTIL_SOFT(wbc_nwrite() != 0 && closer_quiet());
        w2   = wbc_nwrite();
    }
    int crc = w.f ? wbc_fd_close(w.f) : 0;
    TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
    bool clunked = srv_clunked(&g_rec_a, w.fid);
    wbc_end(&w);
    TEST_YIELD_UNTIL_SOFT(closer_quiet());

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_EXPECT_EQ((u64)left, 0ull, "premise: the job's entry found no memory");
    TEST_EXPECT_EQ(n1, at + DEV9P_WB_AGE_NS, "the ager comes back a second later");
    TEST_EXPECT_EQ((u64)w1, 0ull, "with nothing sent");
    TEST_EXPECT_EQ(n2, 0ull, "and has it on its way then");
    TEST_EXPECT_EQ((u64)w2, 1ull, "to the server");
    TEST_EXPECT_EQ((s64)crc, 0ll, "the close loses nothing");
    TEST_ASSERT(clunked, "and the refused job kept no hold on the open");
}

// The ager itself, which the kernel starts behind the suite: asleep while nothing is
// held, woken by a run, asleep until that is a second old, and done when it is on its
// way. Nobody else looks at the file.
static void wbc_ager(void *arg) {
    (void)arg;
    dev9p_wb_ager_turn_for_test();
}

void test_p9_closer_the_ager_lands_a_run_by_itself(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    (void)dev9p_wb_sweep_for_test(0);              // what earlier tests armed
    bool idle = !dev9p_wb_ager_armed_for_test();
    bool started = test_dying_start(&g_wbc_thread, wbc_ager, NULL, /*dead_now=*/false);
    if (started) TEST_YIELD_UNTIL_SOFT(test_dying_parked(&g_wbc_thread) ||
                                       test_dying_done(&g_wbc_thread));
    bool asleep = started && !test_dying_done(&g_wbc_thread);
    struct wbc w = {0};
    bool opened = wbc_open(&w);
    u64  since = opened ? dev9p_wb_since_for_test(w.f) : 0, landed = 0;
    if (opened && asleep) {
        TEST_YIELD_UNTIL_SOFT(wbc_nwrite() != 0);
        landed = timer_now_ns();
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_wbc_thread));
    }
    bool done = started && test_dying_done(&g_wbc_thread);
    u32  sent = wbc_nwrite();
    int  crc  = w.f ? wbc_fd_close(w.f) : 0;
    if (started) {
        if (!done) test_dying_kill(&g_wbc_thread);
        TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
        test_dying_reap(&g_wbc_thread);
    }
    wbc_end(&w);
    TEST_YIELD_UNTIL_SOFT(closer_quiet());

    TEST_ASSERT(idle && started, "the ager, with nothing held");
    TEST_ASSERT(asleep, "sleeps");
    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_EXPECT_EQ((u64)sent, 1ull, "its run is sent, though nobody asked");
    TEST_ASSERT(landed >= since + DEV9P_WB_AGE_NS, "and not before it is a second old");
    TEST_ASSERT(done, "then nothing is held, and the turn is over");
    TEST_EXPECT_EQ((s64)crc, 0ll, "the close loses nothing");
}

// A run that begins behind the ager's look: the flag says so, and no look forgets it.
static struct wbc *g_wbc_behind;
static struct Spoor *g_wbc_later;

static void wbc_begins(void *arg) {
    (void)arg;
    g_wbc_later = wbc_file(g_wbc_behind);
}

void test_p9_closer_a_run_behind_the_look_arms_the_ager(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct wbc w = {0};
    bool opened = wbc_open_as(&w, true);
    u64  next = 1;
    bool armed = false, idle = true;
    g_wbc_later  = NULL;
    g_wbc_behind = &w;
    if (opened) {
        u64 at = dev9p_wb_since_for_test(w.f) + DEV9P_WB_AGE_NS;
        dev9p_wb_test_window(DEV9P_WINDOW_SWEEP, wbc_begins, NULL);
        next  = dev9p_wb_sweep_for_test(at);
        armed = dev9p_wb_ager_armed_for_test();
        if (g_wbc_later) {
            (void)dev9p_wb_sweep_for_test(dev9p_wb_since_for_test(g_wbc_later) + DEV9P_WB_AGE_NS);
            idle = !dev9p_wb_ager_armed_for_test();
        }
        TEST_YIELD_UNTIL_SOFT(wbc_nwrite() >= 2 && closer_quiet());
    }
    u32 sent = wbc_nwrite();
    int gc = g_wbc_later ? wbc_fd_close(g_wbc_later) : 0, fc = w.f ? wbc_fd_close(w.f) : 0;
    wbc_end(&w);
    TEST_YIELD_UNTIL_SOFT(closer_quiet());

    TEST_ASSERT(opened && g_wbc_later, "a staged file, and one that begins behind the look");
    TEST_EXPECT_EQ(next, 0ull, "the look has not seen it");
    TEST_ASSERT(armed, "but the ager is armed for it");
    TEST_ASSERT(idle, "CONTROL: a look with nothing behind it leaves the flag down");
    TEST_EXPECT_EQ((u64)sent, 2ull, "both runs are sent");
    TEST_ASSERT(gc == 0 && fc == 0, "and the closes lose nothing");
}

// The ager's job can hold the open's last reference: the program closed the file while
// the job stood. The file's Tclunk goes out while the job still counts as owed, so an op
// that waits for the room the close gives back comes behind it.
void test_p9_closer_an_old_runs_job_clunks_before_it_is_done(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct wbc w = {0};
    bool opened = wbc_open(&w), early = true;
    if (opened) {
        u64 at = dev9p_wb_since_for_test(w.f) + DEV9P_WB_AGE_NS;
        g_rec_a.owes = w.a;
        closer_stall(w.a->client);
        (void)dev9p_wb_sweep_for_test(at);
        spoor_clunk(w.f);                          // the program's; the job has its own
        early = srv_clunked(&g_rec_a, w.fid);
        wbc_unstall(&w);
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    struct srv_rec rec; rec_take(&rec);
    g_rec_a.owes = NULL;
    wbc_end(&w);
    TEST_YIELD_UNTIL_SOFT(closer_quiet());

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(!early, "the program's close does not end the open");
    TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "the job sends the run");
    TEST_ASSERT(srv_clunked(&rec, w.fid), "and its end sends the Tclunk");
    TEST_ASSERT(rec.write_at < rec.clunk_at, "in that order");
    TEST_EXPECT_EQ(rec.owed, 1ull, "while the job is still owed");
}

// A run queued, the open is the job's and the program's: the sweep keeps no reference. One
// that it gave back later could be the last, and send the Tclunk where nobody counts it as
// owed. Here both of the others are gone before the sweep goes on.
static struct wbc *g_wbg;               // NULL: the hook has run
static bool        g_wbg_over, g_wbg_clunked;

static void wbg_others_go(void *arg) {
    struct wbc *w = (struct wbc *)arg;
    spoor_clunk(w->f);                         // the program's
    TEST_YIELD_UNTIL_SOFT(closer_quiet());     // and the job's
    g_wbg_over    = closer_quiet();
    g_wbg_clunked = srv_clunked(&g_rec_a, w->fid);
    g_wbg         = NULL;
}

void test_p9_closer_the_sweep_keeps_no_open(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct wbc w = {0};
    bool opened = wbc_open(&w);
    g_wbg      = &w;
    g_wbg_over = g_wbg_clunked = false;
    if (opened) {
        dev9p_wb_test_window(DEV9P_WINDOW_GIVEN, wbg_others_go, &w);
        (void)dev9p_wb_sweep_for_test(dev9p_wb_since_for_test(w.f) + DEV9P_WB_AGE_NS);
        dev9p_wb_test_window(DEV9P_WINDOW_GIVEN, NULL, NULL);
        if (g_wbg) spoor_clunk(w.f);
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid) && closer_quiet());
    }
    struct srv_rec rec; rec_take(&rec);
    wbc_end(&w);
    TEST_YIELD_UNTIL_SOFT(closer_quiet());

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(g_wbg == NULL, "premise: the sweep queued its run");
    TEST_ASSERT(g_wbg_over, "premise: the job is over before the sweep goes on");
    TEST_ASSERT(g_wbg_clunked, "and the open with it");
    TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "the run was sent");
    TEST_EXPECT_EQ((u64)rec.nclunk, 1ull, "and one Tclunk");
}

// A run that a program's own flush has in the air is on its way: the ager queues no job
// beside it. A caught note can end that flush, so it looks again a second later.
void test_p9_closer_an_old_run_in_the_air_is_not_queued(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w);
    u64  at = 0, n1 = 0, n2 = 1;
    u64  jobs1 = 1;
    if (opened) {
        at = dev9p_wb_since_for_test(w.f) + DEV9P_WB_AGE_NS;
        dev9p_wb_test_flight(w.f, DEV9P_FLIGHT_BEGINS);
        n1    = dev9p_wb_sweep_for_test(at);
        jobs1 = closer_now().pending + closer_now().jobs - base.pending - base.jobs;
        dev9p_wb_test_flight(w.f, DEV9P_FLIGHT_GIVEN_UP);
        n2    = dev9p_wb_sweep_for_test(at + DEV9P_WB_AGE_NS);
        TEST_YIELD_UNTIL_SOFT(wbc_nwrite() != 0 && closer_quiet());
    }
    u32 sent = wbc_nwrite();
    int crc  = w.f ? wbc_fd_close(w.f) : 0;
    wbc_end(&w);
    TEST_YIELD_UNTIL_SOFT(closer_quiet());

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_EXPECT_EQ(jobs1, 0ull, "no job is queued beside the flush");
    TEST_EXPECT_EQ(n1, at + DEV9P_WB_AGE_NS, "but the ager comes back");
    TEST_EXPECT_EQ(n2, 0ull, "and has the run on its way then");
    TEST_EXPECT_EQ((u64)sent, 1ull, "to the server");
    TEST_EXPECT_EQ((s64)crc, 0ll, "the close loses nothing");
}

// A closer's job owes the run that stood when it came. The writer has the next one in the
// air before the closer runs: the job is over, the session's next entry has its turn, and
// the ager hears of the run that it passed over for the job's mark.
void test_p9_closer_a_flush_job_owes_one_run(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct wbc w = {0};
    bool opened = wbc_open(&w), started = false, waited = false, over = false, armed = false;
    u32  w1 = 1, w2 = 0;
    u64  n = 1;
    if (opened) {
        struct dev9p_priv *p = (struct dev9p_priv *)w.f->aux;
        dev9p_wb_test_flight(w.f, DEV9P_FLIGHT_BEGINS);
        spin_lock(&p->wb_lock);
        p->wb_aging = true;                        // as the ager's own job is queued
        spin_unlock(&p->wb_lock);
        (void)dev9p_wb_sweep_for_test(0);          // takes the flag down
        u64 s0     = dev9p_wb_flush_sleeps();
        g_t1_spoor = w.f;
        started    = test_dying_start(&g_wbc_thread, wbs_release, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        TEST_YIELD_UNTIL_SOFT(dev9p_wb_flush_sleeps() > s0);
        waited = dev9p_wb_flush_sleeps() > s0;
        dev9p_wb_test_flight(w.f, DEV9P_FLIGHT_NEXT);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        over  = closer_quiet();
        armed = dev9p_wb_ager_armed_for_test();
        w1    = wbc_nwrite();
        dev9p_wb_test_flight(w.f, DEV9P_FLIGHT_GIVEN_UP);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());     // a job that stayed for it
        n = dev9p_wb_sweep_for_test(dev9p_wb_since_for_test(w.f) + DEV9P_WB_AGE_NS);
        TEST_YIELD_UNTIL_SOFT(wbc_nwrite() != 0 && closer_quiet());
        w2 = wbc_nwrite();
    }
    int crc = w.f ? wbc_fd_close(w.f) : 0;
    wbc_end(&w);
    TEST_YIELD_UNTIL_SOFT(closer_quiet());

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(started && waited, "premise: a job waits for the peer's flush");
    TEST_ASSERT(over, "and is over when that lands, though the next is in the air");
    TEST_EXPECT_EQ((u64)w1, 0ull, "with nothing sent");
    TEST_ASSERT(armed, "the ager is armed for the run that stands");
    TEST_EXPECT_EQ(n, 0ull, "and has it on its way in its time");
    TEST_EXPECT_EQ((u64)w2, 1ull, "to the server");
    TEST_EXPECT_EQ((s64)crc, 0ll, "the close loses nothing");
}

// A program that is stopped (^Z) with its flush in the air holds nobody up. The stop waits
// for the flush, so the file's writer goes on when the server has answered; the program
// parks behind it, with nothing in its hands, and its fsync ends well when it is continued.
// 0: stopped while the flush waits for room. 1: with its Twrite sent, another thread the
// session's reader. 2: the reader itself, asleep in the receive, which a stop unwinds.
static struct test_dying g_wbs_peer;
static int               g_wbs_rc;
static long              g_wbs_got;

static void wbs_fsync(void *arg) {
    (void)arg;
    g_wbs_rc = dev9p.fsync(g_t1_spoor, 0);
}

static void wbs_append(void *arg) {
    (void)arg;
    u8 tail[16] = {0};
    g_wbs_got = dev9p.write(g_t1_spoor, tail, sizeof(tail), WBC_LEN);
}

static void wbs_stop(const struct test_dying *d, bool on) {
    irq_state_t s = proc_table_lock_acquire();
    if (on) (void)proc_job_stop_proc(d->proc);
    else    proc_job_cont_proc(d->proc);
    proc_table_lock_release(s);
}

static bool wbs_stop_parked(const struct test_dying *d) {
    struct test_thread_view v = test_dying_view(d);
    return v.present && v.state == THREAD_SLEEPING && v.on_debug_rendez;
}

// *done: it ended by itself.
static void wbs_finish(struct test_dying *d, bool *done) {
    TEST_YIELD_UNTIL_SOFT(test_dying_done(d));
    *done = test_dying_done(d);
    if (!*done) test_dying_kill(d);
    TEST_YIELD_UNTIL(test_dying_done(d));
    test_dying_reap(d);
}

void test_p9_closer_a_stop_waits_for_the_flush(void) {
    for (u32 i = 0; i < 3; i++) {
        TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
        struct wbc w = {0};
        bool opened = wbc_open(&w), started = false, waits = false, wrote = false, parked = false,
             peer = false, synced = false, woken = false, sleeps_on = false;
        u32  air = 0, seats = 1, held = 0;
        g_wbs_rc  = 1;
        g_wbs_got = 0;
        if (opened) {
            struct p9_client  *c = w.a->client;
            struct dev9p_priv *p = (struct dev9p_priv *)w.f->aux;
            g_t1_spoor = w.f;
            if (i == 0)      closer_stall(c);
            else if (i == 1) hold_reader(c, true);
            else             wbc_mute(true);
            started = test_dying_start(&g_wbc_thread, wbs_fsync, NULL, /*dead_now=*/false);
            TEST_YIELD_UNTIL_SOFT(!started || (test_dying_parked(&g_wbc_thread) &&
                                               (i ? wbc_nwrite() == 1u : closer_send_waits(c))));
            waits = started && test_dying_parked(&g_wbc_thread);
            air   = wbc_nwrite();
            struct test_thread_view v = test_dying_view(&g_wbc_thread);
            const u64 seen = v.nsched;
            if (started) wbs_stop(&g_wbc_thread, true);
            TEST_YIELD_UNTIL_SOFT(!started || (test_dying_view(&g_wbc_thread).nsched != seen &&
                                               test_dying_parked(&g_wbc_thread)));
            v         = test_dying_view(&g_wbc_thread);
            woken     = v.present && v.nsched != seen;
            sleeps_on = v.present && v.state == THREAD_SLEEPING && !v.on_debug_rendez;
            peer = test_dying_start(&g_wbs_peer, wbs_append, NULL, /*dead_now=*/false);
            TEST_YIELD_UNTIL_SOFT(!peer || test_dying_parked(&g_wbs_peer) || test_dying_done(&g_wbs_peer));
            if (i == 2) wbc_mute(false);
            else        wbc_unstall(&w);
            if (peer) wbs_finish(&g_wbs_peer, &wrote);
            TEST_YIELD_UNTIL_SOFT(!started || wbs_stop_parked(&g_wbc_thread) || test_dying_done(&g_wbc_thread));
            parked = started && wbs_stop_parked(&g_wbc_thread);
            spin_lock(&p->wb_lock);
            seats = p->wb_flushers;
            held  = p->wb_len;
            spin_unlock(&p->wb_lock);
            if (started) wbs_stop(&g_wbc_thread, false);
            if (started) wbs_finish(&g_wbc_thread, &synced);
        }
        struct srv_rec rec; rec_take(&rec);
        int crc = w.f ? wbc_fd_close(w.f) : 0;
        wbc_end(&w);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());

        TEST_ASSERT(opened && started && peer, "a staged file, its program's fsync, and a writer");
        TEST_ASSERT(waits, "premise: the fsync's flush waits");
        TEST_EXPECT_EQ((u64)air, i ? 1ull : 0ull, i ? "with its Twrite sent" : "for room to send it");
        TEST_ASSERT(woken, "premise: the stop wakes it");
        TEST_ASSERT(sleeps_on, "and it sleeps on for its server");
        TEST_ASSERT(wrote, "the writer goes on, though the program is stopped");
        TEST_EXPECT_EQ((u64)g_wbs_got, 16ull, "with all it wrote");
        TEST_ASSERT(parked, "the stop parks the program behind its flush");
        TEST_EXPECT_EQ((u64)seats, 0ull, "with no flusher's place");
        TEST_EXPECT_EQ((u64)held, 16ull, "and the writer's bytes are held");
        TEST_ASSERT(synced, "continued, it goes on");
        TEST_EXPECT_EQ((s64)g_wbs_rc, 0ll, "and its fsync has succeeded");
        TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "the run was sent once");
        TEST_EXPECT_EQ((s64)crc, 0ll, "the close loses nothing");
    }
}

// A plain exit close waits for its server (I-38: the parent's wait returns after
// the flush). A kill that finds the Proc terminating forces it (part B): the
// close returns without the server, and the closer writes the run once the
// server answers (part C). Every send meets a full ring, so before the kill
// nothing reaches the server and the close sleeps; the only way the bytes land
// is the closer's write.
void test_p9_closer_forced_exit_close_hands_off_flush(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w);
    bool started = false, waited = false, returned = false;
    u32  before = 0;
    if (opened) {
        g_t1_spoor = w.f;
        g_wbc_crc  = 1;
        hold_reader(w.a->client, true);
        p9_mq_loopback_set_eagain_budget(fx_mq_a(), 0xffffffffu);
        started = test_dying_start(&g_wbc_thread, wbc_exit_drop, NULL,
                                   /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL_SOFT(test_dying_parked(&g_wbc_thread) ||
                                  test_dying_done(&g_wbc_thread));
            waited = !test_dying_done(&g_wbc_thread);
            // The bare call is sound here: the Proc's one thread sleeps in the
            // close, and nothing else kills or reaps it.
            proc_group_kill(g_wbc_thread.proc);
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_wbc_thread));
            returned = test_dying_done(&g_wbc_thread);
        }
        before = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
        wbc_unstall(&w);
        if (started) {
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_wbc_thread));
            if (test_dying_done(&g_wbc_thread)) test_dying_reap(&g_wbc_thread);
        }
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec; rec_take(&rec);
    u64 budget = dev9p_wb_budget_used();
    if (!g_wbc_thread.proc) wbc_end(&w);        // a closer still running keeps it

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(started, "a closing thread");
    TEST_ASSERT(waited, "a plain exit close waits for its server (control)");
    TEST_ASSERT(returned, "the forcing kill ended the close without the server");
    TEST_EXPECT_EQ((u64)before, 0ull, "nothing reached the server before then");
    TEST_EXPECT_EQ((u64)(s64)g_wbc_crc, 0ull, "the close reports nothing lost");
    TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "the closer wrote the run");
    TEST_EXPECT_EQ(rec.write_off, 0ull, "at offset 0");
    TEST_EXPECT_EQ((u64)rec.write_len, (u64)WBC_LEN, "all of it");
    TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "the bytes write() took");
    TEST_ASSERT(rec.write_at < rec.clunk_at, "then the Tclunk");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "one close job ran");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors, "and it lost nothing");
    TEST_EXPECT_EQ(st.dropped, base.dropped, "no entry was dropped");
    TEST_EXPECT_EQ(budget, w.budget0, "the run's budget charge came back");
}

// A last reference never waits for its server, on any thread: an exec evicting
// an image, a reap draining a mapping, and the Loom SQPOLL kthread, which
// loom_free joins without bound. This thread has no kill to end a wait and no
// mark that it is special. Every send meets a full ring; the drop returns at once
// and the closer writes the run later.
static struct Spoor  *g_kc_spoor;
static volatile int   g_kc_crc;
static volatile bool  g_kc_done;
static volatile bool  g_kc_exited;

static void kc_entry(void) {
    g_kc_crc = spoor_clunk_rc(g_kc_spoor);
    __atomic_store_n(&g_kc_done, true, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_kc_exited);
}

void test_p9_closer_kthread_close_hands_off_staged_run(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w);
    struct Thread *t = NULL;
    bool returned = false;
    u32  before = 0;
    if (opened) {
        g_kc_spoor  = w.f;
        g_kc_crc    = 1;
        g_kc_done   = false;
        g_kc_exited = false;
        hold_reader(w.a->client, true);
        p9_mq_loopback_set_eagain_budget(fx_mq_a(), 0xffffffffu);
        t = test_kthread_create(kc_entry);
        if (t) {
            ready(t);
            TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_kc_done, __ATOMIC_ACQUIRE));
            returned = __atomic_load_n(&g_kc_done, __ATOMIC_ACQUIRE);
        }
        before = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
        wbc_unstall(&w);
        if (t) {
            TEST_YIELD_UNTIL(__atomic_load_n(&g_kc_done, __ATOMIC_ACQUIRE));
            TEST_KTHREAD_JOIN(t, &g_kc_exited);
        }
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec; rec_take(&rec);
    u64 budget = dev9p_wb_budget_used();
    wbc_end(&w);

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(t != NULL, "a kernel thread");
    TEST_ASSERT(returned, "its last close returned without waiting");
    TEST_EXPECT_EQ((u64)before, 0ull, "nothing reached the server before then");
    TEST_EXPECT_EQ((u64)(s64)g_kc_crc, 0ull, "the close reports nothing lost");
    TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "the closer wrote the run");
    TEST_EXPECT_EQ((u64)rec.write_len, (u64)WBC_LEN, "all of it");
    TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "the bytes write() took");
    TEST_ASSERT(rec.write_at < rec.clunk_at, "then the Tclunk");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "one close job ran");
    TEST_EXPECT_EQ(st.dropped, base.dropped, "no entry was dropped");
    TEST_EXPECT_EQ(budget, w.budget0, "the run's budget charge came back");
}

// A dying thread's last close, with a holder that may never let go (a read-only
// map's reference): it can send nothing, and no last reference is coming to hand
// the work on. So a closer lands the run and releases the lock now, with the
// holder alive.
static void hc_close(void *arg) {
    (void)arg;
    g_wbc_crc = dev9p.fd_close(g_t1_spoor, true);
}

void test_p9_closer_dying_last_close_with_holder(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w), took = false, staged = false, started = false;
    u32  nwrite0 = 0, nlock0 = 0, inside = 0, past = 0;
    u64  own0 = 0, own1 = 0;
    u8   pg[16];
    if (opened) {
        took = dev9p.lock(w.f, SYS_FILE_LOCK_WR, 0, 0, NULL) == 0;   // lands the first run
        u8 chunk[WBC_LEN];
        for (u32 i = 0; i < WBC_LEN; i++) chunk[i] = wbc_pat(i);
        staged  = dev9p.write(w.f, chunk, WBC_LEN, WBC_LEN) == (long)WBC_LEN;
        // The grant dropped what the first run installed. An own page that ends
        // where this run starts: a flush that installed would extend it.
        larder_page_install_own(&w.a->client->larder, w.f->qid.path, 0, 0, chunk, WBC_LEN);
        nwrite0 = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
        nlock0  = __atomic_load_n(&g_rec_a.nlock, __ATOMIC_ACQUIRE);
        inside  = larder_page_serve(&w.a->client->larder, w.f->qid.path, 0, 0,
                                    sizeof(pg), 0, pg, NULL);
        own0    = w.a->client->larder.page_own_installs;
        spoor_ref(w.f);            // the holder
        g_t1_spoor = w.f;
        g_wbc_crc  = 1;
        started = test_dying_start(&g_wbc_thread, hc_close, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_rec_a.nlock, __ATOMIC_ACQUIRE) > nlock0);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec; rec_take(&rec);   // with the holder alive
    u64 budget = dev9p_wb_budget_used();
    if (opened) {
        own1 = w.a->client->larder.page_own_installs;
        past = larder_page_serve(&w.a->client->larder, w.f->qid.path, 0, 0,
                                 sizeof(pg), 0, pg, NULL);
        spoor_clunk(w.f);          // the slot's
        spoor_clunk(w.f);
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    bool clunked = opened && srv_clunked(&g_rec_a, w.fid);
    wbc_end(&w);

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(took, "a lock");
    TEST_ASSERT(staged, "and a run staged under it");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)inside, (u64)sizeof(pg), "an own page ends where the run starts");
    TEST_EXPECT_EQ(own1, own0, "a flush past the last close extends nothing");
    TEST_EXPECT_EQ((u64)past, 0ull, "and the file's pages have gone");
    TEST_EXPECT_EQ((u64)(s64)g_wbc_crc, 0ull, "the close reports nothing lost");
    TEST_EXPECT_EQ((u64)rec.nwrite, (u64)nwrite0 + 1, "a closer landed the run");
    TEST_EXPECT_EQ(rec.write_off, (u64)WBC_LEN, "at its offset");
    TEST_EXPECT_EQ((u64)rec.write_len, (u64)WBC_LEN, "all of it");
    TEST_EXPECT_EQ((u64)rec.nlock, (u64)nlock0 + 1, "then released the lock");
    TEST_EXPECT_EQ((u64)rec.lock_type, (u64)P9_LOCK_TYPE_UNLCK, "with an unlock");
    TEST_ASSERT(rec.lock_cid_len > 0, "naming what the take named");
    TEST_ASSERT(rec.write_at < rec.lock_at, "sent after the run landed");
    TEST_ASSERT(!srv_clunked(&rec, w.fid), "the holder keeps the fid");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "one job ran");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors, "and it lost nothing");
    TEST_EXPECT_EQ(budget, w.budget0, "the run's budget charge came back");
    TEST_ASSERT(clunked, "the holder's drop clunked the fid");
}

// The same with the image cache's keep, which is no reference and counts as a
// holder all the same. The cache takes no open that can stage (its keep would
// outlive the holder's entry in the registry), so only a lock is owed.
void test_p9_closer_dying_last_close_with_cache_keep(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w), staging = true, plain = false, took = false, started = false;
    struct Spoor *g = NULL;
    u32 gfid = P9_NOFID, nlock0 = 0;
    if (opened) {
        staging = dev9p.content_versioned(w.f);
        struct Spoor *nc = spoor_clone(w.root);
        struct Walkqid *wq = nc ? dev9p.walk(w.root, nc, NULL, 0) : NULL;
        if (wq)      { walkqid_free(wq); g = nc; }
        else if (nc) { nc->aux = NULL; spoor_unref(nc); }
    }
    if (g) {
        gfid   = ((struct dev9p_priv *)g->aux)->fid;
        plain  = dev9p.content_versioned(g);
        took   = dev9p.lock(g, SYS_FILE_LOCK_WR, 0, 0, NULL) == 0;
        nlock0 = __atomic_load_n(&g_rec_a.nlock, __ATOMIC_ACQUIRE);
        spoor_ref(g);              // the cache's
        spoor_keep(g);
        g_t1_spoor = g;
        g_wbc_crc  = 1;
        started = test_dying_start(&g_wbc_thread, hc_close, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_rec_a.nlock, __ATOMIC_ACQUIRE) > nlock0);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec; rec_take(&rec);   // with the keep alive
    bool kept = false;
    if (g) {
        spoor_clunk(g);            // the slot's: the keep is the last hold
        kept = p9_session_fid_bound(&w.a->client->session, gfid);
        spoor_unkeep(g);
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, gfid));
    }
    bool clunked = g && srv_clunked(&g_rec_a, gfid);
    if (opened) {
        spoor_clunk(w.f);          // the file wbc_open staged: its own hand-off
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    wbc_end(&w);

    TEST_ASSERT(opened, "a session");
    TEST_ASSERT(!staging, "the cache takes no open that can stage");
    TEST_ASSERT(plain, "it takes one that cannot");
    TEST_ASSERT(took, "which has a lock");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)(s64)g_wbc_crc, 0ull, "the close reports nothing lost");
    TEST_EXPECT_EQ((u64)rec.nlock, (u64)nlock0 + 1, "a closer released the lock beside the keep");
    TEST_EXPECT_EQ((u64)rec.lock_type, (u64)P9_LOCK_TYPE_UNLCK, "with an unlock");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "by a job");
    TEST_ASSERT(!srv_clunked(&rec, gfid) && kept, "the keep keeps the fid");
    TEST_ASSERT(clunked, "and its drop clunked it");
}

// That close's job fails: write() said those bytes were written and nobody reads
// the latch from here on, so the job says so. The lock and the buffer still go.
void test_p9_closer_job_loses_a_run_loudly(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w), took = false, staged = false, started = false;
    u32  nlock0 = 0;
    if (opened) {
        took = dev9p.lock(w.f, SYS_FILE_LOCK_WR, 0, 0, NULL) == 0;   // lands the first run
        u8 chunk[WBC_LEN];
        for (u32 i = 0; i < WBC_LEN; i++) chunk[i] = wbc_pat(i);
        staged = dev9p.write(w.f, chunk, WBC_LEN, WBC_LEN) == (long)WBC_LEN;
        nlock0 = __atomic_load_n(&g_rec_a.nlock, __ATOMIC_ACQUIRE);
        p9_close_flush_quiet_for_test(true);
        g_rec_a.fail_writes = 1;
        spoor_ref(w.f);            // the holder
        g_t1_spoor = w.f;
        g_wbc_crc  = 1;
        started = test_dying_start(&g_wbc_thread, hc_close, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_rec_a.nlock, __ATOMIC_ACQUIRE) > nlock0);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        p9_close_flush_quiet_for_test(false);
    }
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec; rec_take(&rec);
    u64 budget = dev9p_wb_budget_used();
    if (opened) {
        spoor_clunk(w.f);          // the holder's
        spoor_clunk(w.f);          // the slot's
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    wbc_end(&w);

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(took, "a lock");
    TEST_ASSERT(staged, "and a run staged under it");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)rec.fail_writes, 0ull, "the server refused the write");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "one job ran");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors + 1, "and it reported the loss");
    TEST_EXPECT_EQ((u64)rec.nlock, (u64)nlock0 + 1, "the lock went anyway");
    TEST_EXPECT_EQ((u64)rec.lock_type, (u64)P9_LOCK_TYPE_UNLCK, "by an unlock");
    TEST_EXPECT_EQ(budget, w.budget0, "and the buffer came back");
}

// A dying last close of an attach root: the session owns the fid, so no clunk
// follows to release the lock. With no holder at all, a closer still does it.
void test_p9_closer_dying_last_close_of_a_root(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w), took = false, started = false;
    u32  nlock0 = 0;
    int  ref = 0;
    if (opened) {
        took   = dev9p.lock(w.root, SYS_FILE_LOCK_WR, 0, 0, NULL) == 0;
        nlock0 = __atomic_load_n(&g_rec_a.nlock, __ATOMIC_ACQUIRE);
        ref    = __atomic_load_n(&w.root->ref, __ATOMIC_ACQUIRE);
        g_t1_spoor = w.root;
        g_wbc_crc  = 1;
        started = test_dying_start(&g_wbc_thread, hc_close, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_rec_a.nlock, __ATOMIC_ACQUIRE) > nlock0);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec; rec_take(&rec);
    if (opened) {
        spoor_clunk(w.f);          // the file wbc_open staged: its own hand-off
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    wbc_end(&w);

    TEST_ASSERT(opened, "a session");
    TEST_ASSERT(took, "a lock on its root");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)ref, 1ull, "the root has no other holder");
    TEST_EXPECT_EQ((u64)rec.nlock, (u64)nlock0 + 1, "a closer released the lock");
    TEST_EXPECT_EQ((u64)rec.lock_type, (u64)P9_LOCK_TYPE_UNLCK, "with an unlock");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "by a job");
}

// A peer is flushing when the last close comes, and that close's thread is dying.
// The job waits for it asleep (no death ends a closer's wait, and a hung server
// can make it long), and what the peer installed goes when it retires: that write
// lands past the last close, unordered with the file's later writers.
void test_p9_closer_job_waits_out_a_peer_flush(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w), started = false;
    u64  sleeps0 = 0, sleeps = 0;
    u32  nwrite_mid = 1, inside = 0, past = 1;
    u8   pg[16];
    if (opened) {
        dev9p_wb_test_flight(w.f, DEV9P_FLIGHT_BEGINS);   // the peer: wbc_open's run is on the wire
        spoor_ref(w.f);            // the holder
        sleeps0 = dev9p_wb_flush_sleeps();
        g_t1_spoor = w.f;
        g_wbc_crc  = 1;
        started = test_dying_start(&g_wbc_thread, hc_close, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        TEST_YIELD_UNTIL_SOFT(dev9p_wb_flush_sleeps() > sleeps0);
        sleeps     = dev9p_wb_flush_sleeps();
        nwrite_mid = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);

        // The peer's write lands: its install, then its retirement.
        u8 chunk[WBC_LEN];
        for (u32 i = 0; i < WBC_LEN; i++) chunk[i] = wbc_pat(i);
        larder_page_install_own(&w.a->client->larder, w.f->qid.path, 0, 0, chunk, WBC_LEN);
        inside = larder_page_serve(&w.a->client->larder, w.f->qid.path, 0, 0,
                                   sizeof(pg), 0, pg, NULL);
        dev9p_wb_test_flight(w.f, DEV9P_FLIGHT_LANDS);
        TEST_YIELD_UNTIL_SOFT(closer_now().jobs > base.jobs);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        past = larder_page_serve(&w.a->client->larder, w.f->qid.path, 0, 0,
                                 sizeof(pg), 0, pg, NULL);
    }
    struct p9_closer_stats st = closer_now();
    u32 nwrite_end = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
    u64 budget = dev9p_wb_budget_used();
    if (opened) {
        spoor_clunk(w.f);          // the holder's
        spoor_clunk(w.f);          // the slot's
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    wbc_end(&w);

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(started, "a dying thread");
    TEST_ASSERT(sleeps > sleeps0, "the closer slept on the peer's flush");
    TEST_EXPECT_EQ((u64)nwrite_mid, 0ull, "and sent nothing while it did");
    TEST_EXPECT_EQ((u64)inside, (u64)sizeof(pg), "the peer's pages served");
    TEST_EXPECT_EQ((u64)past, 0ull, "until the job dropped them");
    TEST_EXPECT_EQ((u64)nwrite_end, 0ull, "the peer's run was the only write");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "one job ran");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors, "and it lost nothing");
    TEST_EXPECT_EQ(budget, w.budget0, "the buffer came back");
}

// The path a lock takes: a dying thread's release queues one job and its last
// close a second, and the first job's flush retires before the second looks. The
// first stands in for itself here, held at the peer's flush. Its install landed
// past the last close, unordered with the file's later writers, so the second job
// goes by what stood at that close and not by what it finds.
static void hc_sync_close(void *arg) {
    (void)arg;
    (void)dev9p_wb_queue_for_test(g_t1_spoor);
    g_wbc_crc = dev9p.fd_close(g_t1_spoor, true);
}

void test_p9_closer_job_drops_a_flush_that_retired_first(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w), started = false;
    u32  inside = 0, past = 1;
    u8   pg[16];
    if (opened) {
        dev9p_wb_test_flight(w.f, DEV9P_FLIGHT_BEGINS);   // the flush: wbc_open's run is on the wire
        g_t1_spoor = w.f;
        g_wbc_crc  = 1;
        started = test_dying_start(&g_wbc_thread, hc_sync_close, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        // The flush lands: its install, then its retirement, with both jobs queued.
        u8 chunk[WBC_LEN];
        for (u32 i = 0; i < WBC_LEN; i++) chunk[i] = wbc_pat(i);
        larder_page_install_own(&w.a->client->larder, w.f->qid.path, 0, 0, chunk, WBC_LEN);
        inside = larder_page_serve(&w.a->client->larder, w.f->qid.path, 0, 0,
                                   sizeof(pg), 0, pg, NULL);
        dev9p_wb_test_flight(w.f, DEV9P_FLIGHT_LANDS);
        TEST_YIELD_UNTIL_SOFT(closer_now().jobs >= base.jobs + 2);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        past = larder_page_serve(&w.a->client->larder, w.f->qid.path, 0, 0,
                                 sizeof(pg), 0, pg, NULL);
    }
    struct p9_closer_stats st = closer_now();
    u32 nwrite = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
    u64 budget = dev9p_wb_budget_used();
    if (opened) {
        spoor_clunk(w.f);          // the slot's
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    wbc_end(&w);

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)inside, (u64)sizeof(pg), "the flush's pages served");
    TEST_EXPECT_EQ((u64)past, 0ull, "until the last close's job dropped them");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 2, "two jobs ran");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors, "and lost nothing");
    TEST_EXPECT_EQ((u64)nwrite, 0ull, "the flush's run was the only write");
    TEST_EXPECT_EQ(budget, w.budget0, "the buffer came back");
}

// The same two jobs, and the server refuses the first one's write. The second has
// nothing to land, and nobody else reads the latch: write() said those bytes were
// written, so it reports them.
void test_p9_closer_job_reports_a_first_jobs_loss(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w), started = false;
    if (opened) {
        dev9p_wb_test_flight(w.f, DEV9P_FLIGHT_BEGINS);   // holds the first job until both are queued
        p9_close_flush_quiet_for_test(true);
        g_rec_a.fail_writes = 1;
        g_t1_spoor = w.f;
        g_wbc_crc  = 1;
        started = test_dying_start(&g_wbc_thread, hc_sync_close, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        dev9p_wb_test_flight(w.f, DEV9P_FLIGHT_GIVEN_UP);   // the run stays: the first job lands it
        TEST_YIELD_UNTIL_SOFT(closer_now().jobs >= base.jobs + 2);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        p9_close_flush_quiet_for_test(false);
    }
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec; rec_take(&rec);
    u64 budget = dev9p_wb_budget_used();
    if (opened) {
        spoor_clunk(w.f);          // the slot's
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    wbc_end(&w);

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)rec.fail_writes, 0ull, "the server refused the write");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 2, "two jobs ran");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors + 1, "and the last close's reported it, once");
    TEST_EXPECT_EQ((u64)(s64)g_wbc_crc, 0ull, "the close itself reported nothing");
    TEST_EXPECT_EQ(budget, w.budget0, "the buffer came back");
}

// The same first job, and it fails before the close comes: no run stands at that
// close, so no second job follows it, and a dying thread's answer reaches nobody.
// The close says it.
static u64 g_hc_jobs;

static void hc_sync_then_close(void *arg) {
    (void)arg;
    (void)dev9p_wb_queue_for_test(g_t1_spoor);
    TEST_YIELD_UNTIL_SOFT(closer_now().jobs >= g_hc_jobs);
    g_wbc_crc = dev9p.fd_close(g_t1_spoor, true);
}

void test_p9_closer_dying_close_reports_a_retired_flush(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w), started = false;
    if (opened) {
        p9_close_flush_quiet_for_test(true);
        g_rec_a.fail_writes = 1;
        g_t1_spoor = w.f;
        g_wbc_crc  = 0;
        g_hc_jobs  = base.jobs + 1;
        started = test_dying_start(&g_wbc_thread, hc_sync_then_close, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        p9_close_flush_quiet_for_test(false);
    }
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec; rec_take(&rec);
    u64 budget = dev9p_wb_budget_used();
    if (opened) {
        spoor_clunk(w.f);          // the slot's
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    wbc_end(&w);

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)rec.fail_writes, 0ull, "the server refused the write");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "one job ran");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors + 1, "and the close reported its loss");
    TEST_ASSERT(g_wbc_crc != 0, "the answer nobody got");
    TEST_EXPECT_EQ(budget, w.budget0, "the buffer came back");
}

// A live thread's last close fails its flush. close(2) hands that to the program,
// which is all it owes. An exit's close has no program to hand it to.
void test_p9_closer_unheard_close_reports_its_loss(void) {
    for (u32 i = 0; i < 2; i++) {
        bool heard = i == 0;
        TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
        struct p9_closer_stats base = closer_now();
        struct wbc w = {0};
        bool opened = wbc_open(&w);
        int  crc = 0;
        if (opened) {
            p9_close_flush_quiet_for_test(true);
            g_rec_a.fail_writes = 1;
            crc = dev9p.fd_close(w.f, heard);
            p9_close_flush_quiet_for_test(false);
        }
        struct p9_closer_stats st = closer_now();
        if (opened) {
            spoor_clunk(w.f);      // the slot's
            TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
            TEST_YIELD_UNTIL_SOFT(closer_quiet());
        }
        wbc_end(&w);

        TEST_ASSERT(opened, "a staged file on a closer session");
        TEST_ASSERT(crc != 0, "the server refused the write");
        if (heard)
            TEST_EXPECT_EQ(st.job_errors, base.job_errors, "the program hears it");
        else
            TEST_EXPECT_EQ(st.job_errors, base.job_errors + 1, "nobody does: the close says it");
    }
}

// A dying last close with a holder and a lock, and no run: the job only unlocks.
// What landed before that close landed inside the open, so its pages stand.
void test_p9_closer_job_keeps_what_landed_inside_the_open(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w), took = false, started = false;
    u32  nlock0 = 0, inside = 0, past = 0;
    u8   pg[16];
    if (opened) {
        took = dev9p.lock(w.f, SYS_FILE_LOCK_WR, 0, 0, NULL) == 0;   // lands the run
        u8 chunk[WBC_LEN];
        for (u32 i = 0; i < WBC_LEN; i++) chunk[i] = wbc_pat(i);
        // The grant dropped what the run installed. One that lands after a grant
        // stays, as this page does.
        larder_page_install_own(&w.a->client->larder, w.f->qid.path, 0, 0, chunk, WBC_LEN);
        nlock0 = __atomic_load_n(&g_rec_a.nlock, __ATOMIC_ACQUIRE);
        inside = larder_page_serve(&w.a->client->larder, w.f->qid.path, 0, 0,
                                   sizeof(pg), 0, pg, NULL);
        spoor_ref(w.f);            // the holder
        g_t1_spoor = w.f;
        g_wbc_crc  = 1;
        started = test_dying_start(&g_wbc_thread, hc_close, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_rec_a.nlock, __ATOMIC_ACQUIRE) > nlock0);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        past = larder_page_serve(&w.a->client->larder, w.f->qid.path, 0, 0,
                                 sizeof(pg), 0, pg, NULL);
    }
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec; rec_take(&rec);
    if (opened) {
        spoor_clunk(w.f);          // the holder's
        spoor_clunk(w.f);          // the slot's
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    wbc_end(&w);

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(took, "a lock");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)inside, (u64)sizeof(pg), "its page serves");
    TEST_EXPECT_EQ((u64)past, (u64)sizeof(pg), "and still does past the close's job");
    TEST_EXPECT_EQ((u64)(s64)g_wbc_crc, 0ull, "the close reports nothing lost");
    TEST_EXPECT_EQ((u64)rec.nlock, (u64)nlock0 + 1, "the job released the lock");
    TEST_EXPECT_EQ((u64)rec.lock_type, (u64)P9_LOCK_TYPE_UNLCK, "with an unlock");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "one job ran");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors, "and it lost nothing");
}

// A close job whose write the server refuses once is run again, as a Tclunk
// that meets back-pressure is: a write never sent for want of memory comes back
// the same -EIO, and the run's explicit offsets make the resend idempotent.
void test_p9_closer_close_job_retries_a_refused_write(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w);
    bool started = false;
    if (opened) {
        g_rec_a.fail_writes = 1;
        g_t1_spoor = w.f;
        g_wbc_crc  = 1;
        started = test_dying_start(&g_wbc_thread, wbc_drop, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec; rec_take(&rec);
    u64 budget = dev9p_wb_budget_used();
    wbc_end(&w);

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)(s64)g_wbc_crc, 0ull, "the close reports nothing lost");
    TEST_EXPECT_EQ((u64)rec.nwrite_refused, 1ull, "the server refused the first write");
    TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "the closer wrote the run again");
    TEST_EXPECT_EQ((u64)rec.write_len, (u64)WBC_LEN, "all of it");
    TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "the bytes write() took");
    TEST_ASSERT(rec.write_at < rec.clunk_at, "then the Tclunk");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "one close job ran");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors, "and it lost nothing");
    TEST_EXPECT_EQ(budget, w.budget0, "the run's budget charge came back");
}

// LARDER-DESIGN 12.6: the run a killed writer's last reference hands to a closer
// stays findable. Its job takes the open's place in the holder registry until
// its release, so another open's fsync of the file waits for the closer's write
// and clunk instead of reaching the server first. Every send meets a full ring
// until the server is let answer, so the closer holds the run while the peer's
// leg runs. Rlcreate and Rlopen name the same qid.path here.
static struct Spoor      *g_pw_peer;
static struct test_dying  g_pw_thread;
static int                g_pw_rc;

static void pw_fsync(void *arg) {
    (void)arg;
    g_pw_rc = dev9p.fsync(g_pw_peer, 0);
}

static struct Spoor *pw_open_peer(struct wbc *w) {
    struct Spoor *nc = spoor_clone(w->root);
    if (!nc) return NULL;
    const char *names[1] = { "wbfile" };
    struct Walkqid *wq = dev9p.walk(w->root, nc, names, 1);
    if (!wq || wq->nqid != 1) {
        // Unbound, the clone shares root's priv: detach it, never clunk it.
        if (wq) walkqid_free(wq);
        nc->aux = NULL;
        spoor_unref(nc);
        return NULL;
    }
    walkqid_free(wq);
    struct Spoor *o = dev9p.open(nc, 0 /*OREAD*/);
    if (!o) spoor_clunk(nc);
    return o;
}

// What /ctl/power says in a machine that is closing.
static bool closing_says(const char *want) {
    char b[32];
    proc_sessions_close(SESSIONS_END_OFF);
    size_t n = power_format(NULL, b, sizeof b), i = 0;
    proc_sessions_reopen_for_test();
    while (i < n && want[i] && b[i] == want[i]) i++;
    return i == n && !want[i];
}

void test_p9_closer_peer_waits_out_a_handed_off_run(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    u32 holders0 = dev9p_wb_holders();
    u64 waits0   = dev9p_wb_leg_waits();
    struct wbc w = {0};
    bool opened = wbc_open(&w);
    bool peered = false, started = false, handed = false;
    bool peer_started = false, waited = false, peer_done = false;
    u32  holders_held = 0, fsync_held = 0, write_held = 0;
    const bool none_before = closing_says("closing off 0\n");
    bool counted = false;
    g_pw_peer = NULL;
    if (opened) {
        g_pw_peer = pw_open_peer(&w);
        peered = g_pw_peer != NULL;
    }
    if (peered) {
        hold_reader(w.a->client, true);
        p9_mq_loopback_set_eagain_budget(fx_mq_a(), 0xffffffffu);
        g_t1_spoor = w.f;
        g_wbc_crc  = 1;
        started = test_dying_start(&g_wbc_thread, wbc_drop, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_wbc_thread));
            handed = test_dying_done(&g_wbc_thread);
            if (handed) test_dying_reap(&g_wbc_thread);
        }
        holders_held = dev9p_wb_holders();
        if (handed) counted = closing_says("closing off 1\n");
        g_pw_rc = 1;
        peer_started = test_dying_start(&g_pw_thread, pw_fsync, NULL, /*dead_now=*/false);
        if (peer_started) {
            TEST_YIELD_UNTIL_SOFT(dev9p_wb_leg_waits() > waits0 ||
                                  test_dying_done(&g_pw_thread));
            waited = dev9p_wb_leg_waits() > waits0;
        }
        fsync_held = __atomic_load_n(&g_rec_a.nfsync, __ATOMIC_ACQUIRE);
        write_held = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
        wbc_unstall(&w);
        if (peer_started) {
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_pw_thread));
            peer_done = test_dying_done(&g_pw_thread);
            if (peer_done) test_dying_reap(&g_pw_thread);
        }
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec; rec_take(&rec);
    u32 holders_end = dev9p_wb_holders();
    const bool none_after = closing_says("closing off 0\n");
    int pcc = peered && peer_done ? wbc_fd_close(g_pw_peer) : 0;
    u64 budget = dev9p_wb_budget_used();
    if (!g_wbc_thread.proc && !g_pw_thread.proc) wbc_end(&w);   // a thread still running keeps it

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(peered, "a peer open of the same file");
    TEST_ASSERT(started, "a dying thread");
    TEST_ASSERT(handed, "its last close returned without the server");
    TEST_EXPECT_EQ((u64)holders_held, (u64)holders0 + 1ull,
                   "the run's job took the open's place in the registry");
    TEST_ASSERT(none_before, "the end of the machine has nothing to wait for before (control)");
    TEST_ASSERT(counted, "it waits for a run that the closer still has to write");
    TEST_ASSERT(none_after, "and no longer when that has landed");
    TEST_ASSERT(peer_started, "a peer thread");
    TEST_ASSERT(waited, "the peer's fsync waited for the run");
    TEST_EXPECT_EQ((u64)fsync_held, 0ull, "and sent nothing meanwhile");
    TEST_EXPECT_EQ((u64)write_held, 0ull, "while the closer could not write (control)");
    TEST_ASSERT(peer_done, "the peer's fsync returned once the server answered");
    TEST_EXPECT_EQ((u64)(s64)g_pw_rc, 0ull, "and succeeded");
    TEST_EXPECT_EQ((u64)(s64)g_wbc_crc, 0ull, "the killed close reports nothing lost");
    TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "the closer wrote the run");
    TEST_EXPECT_EQ((u64)rec.write_len, (u64)WBC_LEN, "all of it");
    TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "the bytes write() took");
    TEST_ASSERT(rec.write_at < rec.clunk_at, "then the Tclunk");
    TEST_EXPECT_EQ((u64)rec.nfsync, 1ull, "one Tfsync");
    TEST_ASSERT(rec.clunk_at < rec.fsync_at, "after the closer's job was done");
    TEST_EXPECT_EQ((u64)holders_end, (u64)holders0, "the job left the registry at its release");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "one close job ran");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors, "and it lost nothing");
    TEST_EXPECT_EQ(budget, w.budget0, "the run's budget charge came back");
    TEST_EXPECT_EQ((u64)(s64)pcc, 0ull, "the peer closes");
}

// LARDER-DESIGN 12.6: a holder's last descriptor closes staged on a thread that
// may not wait while another reference keeps the open (a map, a Loom op), so a
// closer job does its flush. Once that job has landed the run the open leaves
// the registry, though its last reference has not gone: another open of the
// file may hold it meanwhile.
void test_p9_closer_lock_flush_job_leaves_the_registry(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    u32 holders0 = dev9p_wb_holders();
    struct wbc w = {0};
    bool opened = wbc_open(&w);
    bool started = false, handed = false, early_clunk = true;
    u32  holders_open = 0, holders_job = 0;
    struct srv_rec rec_job = {0};
    if (opened) {
        holders_open = dev9p_wb_holders();
        spoor_ref(w.f);                  // what a map or a Loom op holds
        g_t1_spoor = w.f;
        g_wbc_crc  = 1;
        started = test_dying_start(&g_wbc_thread, wbc_drop, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_wbc_thread));
            handed = test_dying_done(&g_wbc_thread);
            if (handed) test_dying_reap(&g_wbc_thread);
        }
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE) >= 1 &&
                              closer_quiet());
        holders_job = dev9p_wb_holders();
        rec_take(&rec_job);
        early_clunk = srv_clunked(&g_rec_a, w.fid);
        spoor_clunk(w.f);                // the last reference
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    struct p9_closer_stats st = closer_now();
    u32 holders_end = dev9p_wb_holders();
    bool clunked = opened && srv_clunked(&g_rec_a, w.fid);
    u64 budget = dev9p_wb_budget_used();
    if (!g_wbc_thread.proc) wbc_end(&w);        // a dropper still running keeps it

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_EXPECT_EQ((u64)holders_open, (u64)holders0 + 1ull, "the create-born open holds the file");
    TEST_ASSERT(started, "a dying thread");
    TEST_ASSERT(handed, "its last close returned without the server");
    TEST_EXPECT_EQ((u64)(s64)g_wbc_crc, 0ull, "and reports nothing lost");
    TEST_EXPECT_EQ((u64)rec_job.nwrite, 1ull, "a closer job wrote the run");
    TEST_EXPECT_EQ((u64)rec_job.write_len, (u64)WBC_LEN, "all of it");
    TEST_EXPECT_EQ((u64)rec_job.write_sum, (u64)wbc_sum(), "the bytes write() took");
    TEST_ASSERT(!early_clunk, "the fid stays bound: another reference keeps the open");
    TEST_EXPECT_EQ((u64)holders_job, (u64)holders0,
                   "the open left the registry once its run landed, before its last reference");
    TEST_ASSERT(clunked, "the last reference clunks the fid");
    TEST_EXPECT_EQ((u64)holders_end, (u64)holders0, "and the registry is as it was");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors, "nothing lost");
    TEST_EXPECT_EQ(budget, w.budget0, "the run's budget charge came back");
}

// Vote M27: a run a closer's job loses reached no program, so it is recorded
// against the file, and an open made before the loss hears it at its next fsync,
// once. Here the server refuses the close job's write on every try.
void test_p9_closer_close_job_loss_reaches_a_peer_fsync(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w), peered = false, started = false;
    struct Spoor *peer = NULL;
    int f1 = 1, f2 = 1;
    u32 nfs1 = 0xffffffffu, nfs2 = 0xffffffffu;
    if (opened) {
        peer   = pw_open_peer(&w);
        peered = peer != NULL;
    }
    if (peered) {
        p9_close_flush_quiet_for_test(true);
        g_rec_a.fail_writes = 64;        // past every retry
        g_t1_spoor = w.f;
        g_wbc_crc  = 1;
        started = test_dying_start(&g_wbc_thread, wbc_drop, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));   // the retries take about a second
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        g_rec_a.fail_writes = 0;
        p9_close_flush_quiet_for_test(false);
        f1   = dev9p.fsync(peer, 0);
        nfs1 = __atomic_load_n(&g_rec_a.nfsync, __ATOMIC_ACQUIRE);
        f2   = dev9p.fsync(peer, 0);
        nfs2 = __atomic_load_n(&g_rec_a.nfsync, __ATOMIC_ACQUIRE);
    }
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec; rec_take(&rec);
    int pcc = peered ? wbc_fd_close(peer) : 0;
    u64 budget = dev9p_wb_budget_used();
    wbc_end(&w);

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(peered, "a peer open of the same file");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)(s64)g_wbc_crc, 0ull, "its close reports nothing: the job carries the run");
    TEST_ASSERT(rec.nwrite_refused >= 2u, "the server refused the job's write, try after try");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors + 1, "and the job lost the run");
    TEST_EXPECT_EQ((u64)(s64)f1, (u64)(s64)-T_E_IO, "the peer's next fsync hears the loss");
    TEST_EXPECT_EQ((u64)nfs1, 0ull, "before any Tfsync");
    TEST_EXPECT_EQ((u64)(s64)f2, 0ull, "once");
    TEST_EXPECT_EQ((u64)nfs2, 1ull, "the next fsync syncs");
    TEST_EXPECT_EQ((u64)(s64)pcc, 0ull, "the peer closes");
    TEST_EXPECT_EQ(budget, w.budget0, "the run's budget charge came back");
}

// The hand-off arms that lose a run before any closer has it -- no job could be
// allocated, or no closer entry for it -- record it as a closer's job does (votes
// M27, M30a): the run never reached the server, the dying close reports the loss
// to its caller, and a peer opened before hears it at its next fsync, once, before
// any Tfsync. The fid is clunked all the same.
static void closer_hand_off_loss(bool node) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct wbc w = {0};
    bool opened = wbc_open(&w), peered = false, started = false, clunked = false;
    struct Spoor *peer = NULL;
    int f1 = 1, f2 = 1;
    u32 nfs1 = 0xffffffffu, nfs2 = 0xffffffffu, left = 0xffffffffu;
    if (opened) {
        peer   = pw_open_peer(&w);
        peered = peer != NULL;
    }
    if (peered) {
        p9_close_flush_quiet_for_test(true);
        if (node) (void)p9_closer_fail_nodes_for_test(1);
        else      (void)dev9p_wb_fail_close_jobs_for_test(1);
        g_t1_spoor = w.f;
        g_wbc_crc  = 1;
        started = test_dying_start(&g_wbc_thread, wbc_drop, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        left = node ? p9_closer_fail_nodes_for_test(0) : dev9p_wb_fail_close_jobs_for_test(0);
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        clunked = srv_clunked(&g_rec_a, w.fid);
        p9_close_flush_quiet_for_test(false);
        f1   = dev9p.fsync(peer, 0);
        nfs1 = __atomic_load_n(&g_rec_a.nfsync, __ATOMIC_ACQUIRE);
        f2   = dev9p.fsync(peer, 0);
        nfs2 = __atomic_load_n(&g_rec_a.nfsync, __ATOMIC_ACQUIRE);
    }
    struct srv_rec rec; rec_take(&rec);
    int pcc = peered ? wbc_fd_close(peer) : 0;
    u64 budget = dev9p_wb_budget_used();
    wbc_end(&w);

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(peered, "a peer open of the same file");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)left, 0ull, node ? "the closer entry's allocation failed"
                                         : "the close job's allocation failed");
    TEST_EXPECT_EQ((u64)(s64)g_wbc_crc, (u64)(s64)-T_E_NOMEM, "the dying close reports the loss to its caller");
    TEST_EXPECT_EQ((u64)rec.nwrite, 0ull, "the run never reached the server");
    TEST_ASSERT(clunked, "the fid is clunked all the same");
    TEST_EXPECT_EQ((u64)(s64)f1, (u64)(s64)-T_E_IO, "the peer's next fsync hears the loss");
    TEST_EXPECT_EQ((u64)nfs1, 0ull, "before any Tfsync");
    TEST_EXPECT_EQ((u64)(s64)f2, 0ull, "once");
    TEST_EXPECT_EQ((u64)nfs2, 1ull, "the next fsync syncs");
    TEST_EXPECT_EQ((u64)(s64)pcc, 0ull, "the peer closes");
    TEST_EXPECT_EQ(budget, w.budget0, "the run's budget charge came back");
}

void test_p9_closer_hand_off_job_oom_reaches_a_peer_fsync(void)  { closer_hand_off_loss(false); }
void test_p9_closer_hand_off_node_oom_reaches_a_peer_fsync(void) { closer_hand_off_loss(true); }

// The same for a lock-flush job: a last close on a thread that may not wait,
// with another reference keeping the open, hands its flush to a job, and the
// server refuses it past the last close.
void test_p9_closer_lock_flush_job_loss_reaches_a_peer_fsync(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w), peered = false, started = false;
    struct Spoor *peer = NULL;
    int f1 = 1, f2 = 1;
    u32 nfs1 = 0xffffffffu, nfs2 = 0xffffffffu, refused = 0;
    if (opened) {
        peer   = pw_open_peer(&w);
        peered = peer != NULL;
    }
    if (peered) {
        p9_close_flush_quiet_for_test(true);
        g_rec_a.fail_writes = 1;         // a job alone runs once
        spoor_ref(w.f);                  // what a map or a Loom op holds
        g_t1_spoor = w.f;
        g_wbc_crc  = 1;
        started = test_dying_start(&g_wbc_thread, wbc_drop, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_rec_a.nwrite_refused, __ATOMIC_ACQUIRE) >= 1 &&
                              closer_quiet());
        refused = __atomic_load_n(&g_rec_a.nwrite_refused, __ATOMIC_ACQUIRE);
        g_rec_a.fail_writes = 0;
        p9_close_flush_quiet_for_test(false);
        f1   = dev9p.fsync(peer, 0);
        nfs1 = __atomic_load_n(&g_rec_a.nfsync, __ATOMIC_ACQUIRE);
        f2   = dev9p.fsync(peer, 0);
        nfs2 = __atomic_load_n(&g_rec_a.nfsync, __ATOMIC_ACQUIRE);
        spoor_clunk(w.f);                // the last reference
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    struct p9_closer_stats st = closer_now();
    int pcc = peered ? wbc_fd_close(peer) : 0;
    u64 budget = dev9p_wb_budget_used();
    wbc_end(&w);

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(peered, "a peer open of the same file");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)(s64)g_wbc_crc, 0ull, "its close reports nothing: a job flushes");
    TEST_EXPECT_EQ((u64)refused, 1ull, "the server refused the job's flush");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors + 1, "which the job reported");
    TEST_EXPECT_EQ((u64)(s64)f1, (u64)(s64)-T_E_IO, "the peer's next fsync hears the loss");
    TEST_EXPECT_EQ((u64)nfs1, 0ull, "before any Tfsync");
    TEST_EXPECT_EQ((u64)(s64)f2, 0ull, "once");
    TEST_EXPECT_EQ((u64)nfs2, 1ull, "the next fsync syncs");
    TEST_EXPECT_EQ((u64)(s64)pcc, 0ull, "the peer closes");
    TEST_EXPECT_EQ(budget, w.budget0, "the run's budget charge came back");
}

// An exits() close sets no group_exit_msg, so its first kill wins the CAS; the
// final-close mark the at-exit close sets is what makes that kill find the close
// under way and force it (part B). The Proc's own thread runs the real at-exit
// close over a handle table holding the staged file; every send meets a full
// ring, so the close sleeps until the kill.
static hidx_t g_xc_fd;

static void xc_exit_close(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    g_xc_fd = handle_alloc(self, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, g_t1_spoor);
    if (g_xc_fd < 0) { spoor_clunk(g_t1_spoor); return; }
    proc_close_handles_at_exit_for_test(self);
}

void test_p9_closer_first_kill_forces_exits_close(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w);
    bool started = false, waited = false, first = false, returned = false;
    u32  before = 0;
    if (opened) {
        g_t1_spoor = w.f;                         // the handle table adopts it
        g_xc_fd    = -1;
        hold_reader(w.a->client, true);
        p9_mq_loopback_set_eagain_budget(fx_mq_a(), 0xffffffffu);
        started = test_dying_start(&g_wbc_thread, xc_exit_close, NULL,
                                   /*dead_now=*/false);
        if (started) {
            TEST_YIELD_UNTIL_SOFT(test_dying_parked(&g_wbc_thread) ||
                                  test_dying_done(&g_wbc_thread));
            waited = !test_dying_done(&g_wbc_thread);
            first  = __atomic_load_n(&g_wbc_thread.proc->group_exit_msg,
                                     __ATOMIC_ACQUIRE) == NULL;
            // The bare call is sound here: the Proc's one thread sleeps in the
            // close, and nothing else kills or reaps it.
            proc_group_kill(g_wbc_thread.proc);
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_wbc_thread));
            returned = test_dying_done(&g_wbc_thread);
        }
        before = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
        wbc_unstall(&w);
        if (started) {
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_wbc_thread));
            if (test_dying_done(&g_wbc_thread)) test_dying_reap(&g_wbc_thread);
        }
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
    }
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec; rec_take(&rec);
    u64 budget = dev9p_wb_budget_used();
    if (!g_wbc_thread.proc) wbc_end(&w);        // a closer still running keeps it

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(started, "a closing thread");
    TEST_ASSERT(g_xc_fd >= 0, "the staged file is in its handle table");
    TEST_ASSERT(waited, "an unforced exits() close waits for its server (control)");
    TEST_ASSERT(first, "the kill is the first termination");
    TEST_ASSERT(returned, "one kill forced the exits() close");
    TEST_EXPECT_EQ((u64)before, 0ull, "nothing reached the server before then");
    TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "the closer wrote the run");
    TEST_EXPECT_EQ((u64)rec.write_len, (u64)WBC_LEN, "all of it");
    TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "the bytes write() took");
    TEST_ASSERT(rec.write_at < rec.clunk_at, "then the Tclunk");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "one close job ran");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors, "and it lost nothing");
    TEST_EXPECT_EQ(st.dropped, base.dropped, "no entry was dropped");
    TEST_EXPECT_EQ(budget, w.budget0, "the run's budget charge came back");
}

// The exit wins in the final close (I-24, ARCH 7.9.1 part B,
// dec-2026-10-13-exit-wins-final-close): a kill that lands after a Proc's last
// thread committed to exit forces its final close and leaves the exit's
// status, whether the thread left by exits() or as the last SYS_THREAD_EXIT. A
// real child holds the staged file in its handle table and every send meets a
// full ring, so its close sleeps until a kill forces it. The kill lands while
// the close sleeps, or at its start: on the exiting thread, between the
// commit's unlock and the close, where only a mark published at the commit
// lets a first kill find the close under way.
static struct Proc   *volatile g_xw_proc;
static volatile int            g_xw_tid;
static volatile bool           g_xw_last_out;
static volatile bool           g_xw_window;
static volatile bool           g_xw_hook_ran;

static void xw_window_kill(void) {
    proc_exit_close_test_set_window_hook(NULL);
    g_xw_hook_ran = true;
    irq_state_t s = proc_table_lock_acquire();
    proc_group_kill(current_thread()->proc);
    proc_table_lock_release(s);
}

static void xw_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    g_xc_fd = handle_alloc(self, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, g_t1_spoor);
    if (g_xc_fd < 0) { spoor_clunk(g_t1_spoor); exits_code(3, "no handle"); }
    if (g_xw_window) proc_exit_close_test_set_window_hook(xw_window_kill);
    __atomic_store_n(&g_xw_tid, current_thread()->tid, __ATOMIC_RELEASE);
    __atomic_store_n(&g_xw_proc, self, __ATOMIC_RELEASE);
    if (g_xw_last_out) thread_exit_self();
    exits_code(5, "five");
}

static bool xw_zombie(void) {
    struct Proc *p = __atomic_load_n(&g_xw_proc, __ATOMIC_ACQUIRE);
    return p && __atomic_load_n(&p->state, __ATOMIC_ACQUIRE) == PROC_STATE_ZOMBIE;
}

// The child's thread is freed at its last switch-out (ARCH 7.3.2), which a
// kill in the close window can bring before this runs, so it is read by tid.
static bool xw_in_close(void) {
    struct Proc *p = __atomic_load_n(&g_xw_proc, __ATOMIC_ACQUIRE);
    return p &&
           (__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_EXIT_CLOSING) &&
           test_thread_sleeping(p, __atomic_load_n(&g_xw_tid, __ATOMIC_ACQUIRE));
}

struct xw_obs {
    bool opened, started, installed, slept, forced, hook_ran, reaped;
    int  status;
    u32  before, nwrite, write_len, write_sum;
    // What the server and the pool showed when the waits for the clunk and the
    // quiet pool ended, and how long each took: on a mismatch xw_expect prints
    // them, and a second, longer look tells a slow closer from a stuck one.
    bool clunked, quiet;
    u32  nclunk, nmsg;
    u64  clunk_wait_ns, quiet_wait_ns;
    struct p9_closer_stats base, at;
    bool late_clunked, late_quiet;
    u32  late_nwrite;
    u64  late_wait_ns;
    struct p9_closer_stats late;
    int  self_tid, child_pid;
    u32  nwire;
    struct wire_ent wire[WIRE_LOG];
};

static void xw_run(bool last_out, bool window, struct xw_obs *o) {
    struct wbc w = {0};
    for (size_t i = 0; i < sizeof(*o); i++) ((u8 *)o)[i] = 0;
    o->status = -1;
    o->base   = closer_now();
    o->opened = wbc_open(&w);
    if (o->opened) {
        g_t1_spoor    = w.f;                     // the child's handle table adopts it
        g_xc_fd       = -1;
        g_xw_proc     = NULL;
        g_xw_tid      = 0;
        g_xw_last_out = last_out;
        g_xw_window   = window;
        g_xw_hook_ran = false;
        hold_reader(w.a->client, true);
        p9_mq_loopback_set_eagain_budget(fx_mq_a(), 0xffffffffu);
        int pid = rfork(RFPROC, xw_child, NULL);
        o->started   = pid > 0;
        o->child_pid = pid;
        if (o->started) {
            TEST_YIELD_UNTIL_SOFT(xw_zombie() || xw_in_close());
            o->installed = g_xc_fd >= 0;
            o->slept     = !xw_zombie() && xw_in_close();
            if (!window && o->slept) {
                // Only this test, the child's parent, reaps it, so the Proc
                // outlives the call.
                irq_state_t s = proc_table_lock_acquire();
                proc_group_kill(g_xw_proc);
                proc_table_lock_release(s);
                TEST_YIELD_UNTIL_SOFT(xw_zombie());
            }
            o->forced = xw_zombie();             // before the server answered
        }
        o->hook_ran = g_xw_hook_ran;
        o->before   = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
        wbc_unstall(&w);
        if (o->started) {
            // A close that never ends fails here rather than hanging the
            // suite; the fixture it still uses is then left alone.
            TEST_YIELD_UNTIL_SOFT(xw_zombie());
            int st = -1;
            if (xw_zombie())
                o->reaped = wait_pid_for(pid, WAIT_PACKED, &st) == pid;
            o->status = st;
        }
        proc_exit_close_test_set_window_hook(NULL);
        if (o->started && !o->reaped) return;
        u64 t0 = timer_now_ns();
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, w.fid));
        u64 t1 = timer_now_ns();
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        u64 t2 = timer_now_ns();
        o->clunk_wait_ns = t1 - t0;
        o->quiet_wait_ns = t2 - t1;
        o->clunked = srv_clunked(&g_rec_a, w.fid);
        o->quiet   = closer_quiet();
        o->at      = closer_now();
        o->nclunk  = __atomic_load_n(&g_rec_a.nclunk, __ATOMIC_ACQUIRE);
        o->nmsg    = g_rec_a.nmsg;
    }
    o->nwrite    = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
    o->write_len = g_rec_a.write_len;
    o->write_sum = g_rec_a.write_sum;
    if (o->opened && (o->nwrite != 1 || !o->clunked || !o->quiet)) {
        // The second look: up to ten budgets more for the write, the clunk and
        // a quiet pool. A closer that is only slow gets there; a lost one never.
        u64 t3 = timer_now_ns(), stop = t3 + 10ull * TEST_YIELD_BUDGET_NS;
        while (!(__atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE) >= 1 &&
                 srv_clunked(&g_rec_a, w.fid) && closer_quiet()) &&
               timer_now_ns() < stop)
            sched();
        o->late_wait_ns = timer_now_ns() - t3;
        o->late_nwrite  = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
        o->late_clunked = srv_clunked(&g_rec_a, w.fid);
        o->late_quiet   = closer_quiet();
        o->late         = closer_now();
    }
    o->self_tid = current_thread()->tid;
    o->nwire    = g_wire_n;
    for (u32 i = 0; i < g_wire_n && i < WIRE_LOG; i++) o->wire[i] = g_wire[i];
    wbc_end(&w);
}

static void xw_put(const char *k, u64 v) {
    uart_puts(" ");
    uart_puts(k);
    uart_puts("=");
    uart_putdec(v);
}

static void xw_diag(const struct xw_obs *o, int code) {
    uart_puts("    xw-diag code=");
    uart_putdec((u64)code);
    xw_put("nwrite", o->nwrite);       xw_put("write_len", o->write_len);
    xw_put("nclunk", o->nclunk);       xw_put("nmsg", o->nmsg);
    xw_put("clunked", o->clunked);     xw_put("quiet", o->quiet);
    xw_put("clunk_wait_ms", o->clunk_wait_ns / 1000000ull);
    xw_put("quiet_wait_ms", o->quiet_wait_ns / 1000000ull);
    xw_put("jobs+", o->at.jobs - o->base.jobs);
    xw_put("job_errors+", o->at.job_errors - o->base.job_errors);
    xw_put("dropped+", o->at.dropped - o->base.dropped);
    xw_put("refused+", o->at.refused - o->base.refused);
    xw_put("sent+", o->at.sent - o->base.sent);
    xw_put("threads", o->at.threads);  xw_put("idle", o->at.idle);
    xw_put("idle_parked", o->at.idle_parked);
    xw_put("retired", o->at.retired);  xw_put("runq", o->at.runq);
    xw_put("pending", o->at.pending);
    uart_puts("\n    xw-diag late:");
    xw_put("wait_ms", o->late_wait_ns / 1000000ull);
    xw_put("nwrite", o->late_nwrite);  xw_put("clunked", o->late_clunked);
    xw_put("quiet", o->late_quiet);
    xw_put("jobs+", o->late.jobs - o->base.jobs);
    xw_put("job_errors+", o->late.job_errors - o->base.job_errors);
    xw_put("dropped+", o->late.dropped - o->base.dropped);
    xw_put("pending", o->late.pending);
    uart_puts("\n    xw-diag wire:");
    xw_put("self_tid", (u64)o->self_tid);
    xw_put("child_pid", (u64)o->child_pid);
    xw_put("n", o->nwire);
    for (u32 i = 0; i < o->nwire && i < WIRE_LOG; i++) {
        const struct wire_ent *e = &o->wire[i];
        uart_puts("\n    xw-diag wire:");
        xw_put("type", e->type);  xw_put("tag", e->tag);
        xw_put("tid", (u64)e->tid); xw_put("pid", (u64)e->pid);
        if (e->type == P9_TWRITE) { xw_put("off", e->off); xw_put("len", e->len); }
    }
    uart_puts("\n");
}

// Static: two observations with their stats copies are too big for the stack
// the suite runs on.
static struct xw_obs g_xw_ex, g_xw_lo;

static void xw_expect(const struct xw_obs *o, int code) {
    TEST_ASSERT(o->opened, "a staged file on a closer session");
    TEST_ASSERT(o->started && o->installed, "a child holding it in its handle table");
    TEST_ASSERT(o->reaped, "the child was reaped");
    TEST_ASSERT(o->forced, "the kill forced the final close: it ended before the server answered");
    TEST_EXPECT_EQ((u64)o->before, 0ull, "nothing reached the server before the unstall");
    TEST_EXPECT_NE(o->status, WAIT_STATUS_SIGNALED(NOTE_SIG_KILL),
        "the kill replaced the exit's status");
    TEST_EXPECT_EQ(o->status, WAIT_STATUS_EXITED(code), "the exit's own status stands");
    if (o->nwrite != 1 || !o->clunked || !o->quiet) xw_diag(o, code);
    TEST_EXPECT_EQ((u64)o->nwrite, 1ull, "the closer wrote the run");
    TEST_EXPECT_EQ((u64)o->write_len, (u64)WBC_LEN, "all of it");
    TEST_EXPECT_EQ((u64)o->write_sum, (u64)wbc_sum(), "the bytes write() took");
}

void test_p9_closer_kill_in_final_close_keeps_exit(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct xw_obs *ex = &g_xw_ex, *lo = &g_xw_lo;
    xw_run(false, false, ex);
    xw_run(true,  false, lo);
    TEST_ASSERT(ex->slept && lo->slept,
        "premise: each close waited for its server until the kill");
    xw_expect(ex, 5);                            // exits_code(5)
    xw_expect(lo, 0);                            // the SYS_THREAD_EXIT convention
}

void test_p9_closer_kill_at_final_close_start_forces_it(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct xw_obs *ex = &g_xw_ex, *lo = &g_xw_lo;
    xw_run(false, true, ex);
    xw_run(true,  true, lo);
    TEST_ASSERT(ex->hook_ran && lo->hook_ran, "premise: each kill landed in the window");
    xw_expect(ex, 5);
    xw_expect(lo, 0);
}

// A Loom op drives the fid straight to the wire, past every write-behind path,
// so registering a dev9p Spoor flushes its staged run and stops it staging: a
// Loom FSYNC then reaches the server after the bytes write() took, and a later
// write() goes straight through. The control is the fixture: before the
// registration the same kind of write() staged, with nothing on the wire. The
// flush's own pages go too -- the ring's WRITEs would leave them stale -- and
// so does the buffer, which nothing can stage into again.
void test_p9_closer_loom_register_flushes_staged_run(void) {
    struct wbc w = {0};
    bool opened = wbc_open(&w);
    struct Loom *l = NULL;
    int  reg = -1, entered = -1, crc = -1;
    s32  cres = -1;
    u32  after_reg = 0, after_append = 0;
    u8   tail[16];
    for (u32 i = 0; i < sizeof(tail); i++) tail[i] = (u8)(0xA0u + i);
    u32  paged = ~0u;
    u64  owned = 0, budget_reg = 0;
    u8   page[WBC_LEN];
    struct srv_rec rec = {0}, rec_reg = {0};
    if (opened) {
        l = loom_create(8, 16, false);
        if (l) {
            spoor_ref(w.f);                       // the table adopts this one
            rights_t rt = RIGHT_READ | RIGHT_WRITE;
            u64 owned0 = w.a->client->larder.page_own_installs;
            reg = loom_register_handles(l, &w.f, &rt, 1);
            if (reg != 0) spoor_clunk(w.f);
            after_reg  = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
            rec_take(&rec_reg);
            owned      = w.a->client->larder.page_own_installs - owned0;
            budget_reg = dev9p_wb_budget_used();
            u64 seq0  = 0;
            paged = larder_page_serve(&w.a->client->larder, w.f->qid.path, 0, 0,
                                      WBC_LEN, 0, page, &seq0);
            if (reg == 0) {
                struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
                struct loom_sqe *sqes = (struct loom_sqe *)(l->ring_kva + l->sqe_off);
                struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);
                u32 *sqa = (u32 *)(l->ring_kva + l->sq_array_off);
                for (u32 i = 0; i < sizeof(sqes[0]); i++) ((u8 *)&sqes[0])[i] = 0;
                sqes[0].opcode     = LOOM_OP_FSYNC;
                sqes[0].handle_idx = 0;
                sqes[0].user_data  = 0x10037u;
                sqa[0] = 0;
                __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);
                entered = loom_enter(l, /*to_submit=*/1, /*min_complete=*/1, 0);
                if (l->cq_tail >= 1) cres = cqes[0].result;
            }
            (void)dev9p.write(w.f, tail, sizeof(tail), WBC_LEN);
            after_append = __atomic_load_n(&g_rec_a.nwrite, __ATOMIC_ACQUIRE);
            loom_unref(l);
        }
        rec_take(&rec);
        crc = spoor_clunk_rc(w.f);
    }
    wbc_end(&w);

    TEST_ASSERT(opened, "a staged file on a closer session");
    TEST_ASSERT(l != NULL, "loom_create");
    TEST_EXPECT_EQ((u64)(s64)reg, 0ull, "the registration succeeds");
    TEST_EXPECT_EQ((u64)after_reg, 1ull, "and flushed the staged run");
    TEST_EXPECT_EQ(rec_reg.write_off, 0ull, "from offset 0");
    TEST_EXPECT_EQ((u64)rec_reg.write_len, (u64)WBC_LEN, "all of it");
    TEST_EXPECT_EQ((u64)rec_reg.write_sum, (u64)wbc_sum(), "the bytes write() took");
    TEST_EXPECT_EQ(owned, 1ull, "the flush cached its page (control)");
    TEST_EXPECT_EQ((u64)paged, 0ull, "and the registration dropped it");
    TEST_EXPECT_EQ(budget_reg, w.budget0, "and gave back the staging buffer");
    TEST_EXPECT_EQ((u64)rec.write_off, (u64)WBC_LEN, "the last Twrite is the append");
    TEST_EXPECT_EQ((u64)entered, 1ull, "one SQE consumed");
    TEST_EXPECT_EQ((u64)(s64)cres, 0ull, "the Loom fsync succeeds");
    TEST_EXPECT_EQ((u64)rec.nfsync, 1ull, "the server saw one Tfsync");
    TEST_ASSERT(rec.fsync_at > rec_reg.nmsg && rec.fsync_at < rec.write_at,
                "after the run's Twrite and before the append's");
    TEST_EXPECT_EQ((u64)after_append, 2ull, "a write() after it goes straight through");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "the close reports nothing lost");
}

// =============================================================================
// A server that stops answering holds only its own session's closer. The
// closer that took its work waits for room or a reply; the spare that closer spawned
// sends another session's Tclunk meanwhile. When the stalled server dies, its
// session's entry is dropped quietly -- its fids died with it -- and the pool
// shrinks back to one idle closer, every spare reaped.
// =============================================================================

// A server that stops answering: while `stalled`, the c2s ring is full, for who
// asks and for who sends, and there is no reply until the test lets it go, and then
// EOF -- the server died. Otherwise it is the mq loopback.
struct stall_tp {
    struct p9_mq_loopback   mq;
    struct p9_transport_ops inner;
    bool                    stalled;
    bool                    released;
    bool                    blocked;             // a reader waits for a reply
    bool                    inited;
    struct Rendez           r;
};

static struct stall_tp *fx_stall(void) {
    static void *slot;
    return test_fixture(&slot, sizeof(struct stall_tp));
}

static int stall_send(void *ctx, const u8 *buf, size_t len) {
    struct stall_tp *st = (struct stall_tp *)ctx;
    if (__atomic_load_n(&st->stalled, __ATOMIC_ACQUIRE)) return P9_TRANSPORT_EAGAIN;
    return st->inner.send(st->inner.ctx, buf, len);
}

// Files no hook: nothing makes room here.
static bool stall_send_ready(void *ctx, size_t need, struct poll_waiter *pw) {
    struct stall_tp *st = (struct stall_tp *)ctx;
    if (__atomic_load_n(&st->stalled, __ATOMIC_ACQUIRE)) return false;
    return st->inner.send_ready(st->inner.ctx, need, pw);
}

static int stall_released(void *arg) {
    struct stall_tp *st = (struct stall_tp *)arg;
    return __atomic_load_n(&st->released, __ATOMIC_ACQUIRE) ? 1 : 0;
}

static int stall_recv(void *ctx, u8 *buf, size_t cap) {
    struct stall_tp *st = (struct stall_tp *)ctx;
    if (__atomic_load_n(&st->stalled, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&st->blocked, true, __ATOMIC_RELEASE);
        (void)sleep(&st->r, stall_released, st);
        return 0;
    }
    return st->inner.recv(st->inner.ctx, buf, cap);
}

static int stall_close(void *ctx) {
    struct stall_tp *st = (struct stall_tp *)ctx;
    return st->inner.close(st->inner.ctx);
}

static int stall_recv_now(void *ctx, u8 *buf, size_t cap) {
    struct stall_tp *st = (struct stall_tp *)ctx;
    if (__atomic_load_n(&st->stalled, __ATOMIC_ACQUIRE))
        return stall_released(st) ? 0 : P9_TRANSPORT_EAGAIN;
    return st->inner.recv_now(st->inner.ctx, buf, cap);
}

static bool stall_recv_ready(void *ctx, struct poll_waiter *pw) {
    struct stall_tp *st = (struct stall_tp *)ctx;
    bool ready = st->inner.recv_ready(st->inner.ctx, pw);
    if (!__atomic_load_n(&st->stalled, __ATOMIC_ACQUIRE)) return ready;
    if (pw) __atomic_store_n(&st->blocked, true, __ATOMIC_RELEASE);
    return stall_released(st);
}

static struct p9_transport_ops stall_init(struct stall_tp *st, struct srv_rec *rec) {
    st->stalled  = false;
    st->released = false;
    st->blocked  = false;
    rendez_init(&st->r);
    st->inited   = true;
    (void)p9_mq_loopback_init(&st->mq, rec_responder, rec);
    st->inner = p9_mq_loopback_ops_for(&st->mq);
    struct p9_transport_ops ops = st->inner;
    ops.send              = stall_send;
    ops.send_ready        = stall_send_ready;
    ops.recv              = stall_recv;
    ops.close             = stall_close;
    ops.recv_ready        = stall_recv_ready;
    ops.recv_now          = stall_recv_now;
    ops.hangup            = NULL;   // the inner's would take the wrapper's ctx
    ops.gone              = NULL;
    ops.ctx               = st;
    return ops;
}

static void stall_release(struct stall_tp *st) {
    __atomic_store_n(&st->released, true, __ATOMIC_RELEASE);
    (void)wakeup(&st->r);
    poll_waiter_list_wake(&st->mq.ready_list);
}

static struct p9_attached *g_st_a;
static struct p9_attached *g_st_b;

// PLAIN: the pool as it runs. FAIL: the spare that A's closer spawns fails to
// start, so no closer is idle when B's fid is handed over, and the hand-off
// spawns the spare. HOLD_FAIL and HOLD_OK: B's fid is handed over while that
// spawn is still running, and fails or succeeds.
enum stall_mode { STALL_PLAIN, STALL_FAIL, STALL_HOLD_FAIL, STALL_HOLD_OK };

static void stalled_body(enum stall_mode mode) {
    bool fail = mode == STALL_FAIL || mode == STALL_HOLD_FAIL;
    bool hold = mode == STALL_HOLD_FAIL || mode == STALL_HOLD_OK;
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    g_rec_a = (struct srv_rec){0};
    g_rec_b = (struct srv_rec){0};
    struct p9_attached *a = g_st_a = closer_session(stall_init(fx_stall(), &g_rec_a));
    TEST_ASSERT(a != NULL, "session A");
    TEST_EXPECT_EQ(p9_mq_loopback_init(fx_mq_b(), rec_responder, &g_rec_b), 0, "mq B");
    struct p9_attached *b = g_st_b = closer_session(p9_mq_loopback_ops_for(fx_mq_b()));
    TEST_ASSERT(b != NULL, "session B");
    u32 fa, fb;
    TEST_EXPECT_EQ(p9_client_walk_one(a->client, 0, &fa, (const u8 *)"a", 1, NULL), 0,
                   "A binds a fid");
    TEST_EXPECT_EQ(p9_client_walk_one(b->client, 0, &fb, (const u8 *)"b", 1, NULL), 0,
                   "B binds a fid");

    __atomic_store_n(&fx_stall()->stalled, true, __ATOMIC_RELEASE);
    if (fail) p9_closer_fail_spawns_for_test(1);
    if (hold) p9_closer_hold_spawn_for_test(true);
    TEST_EXPECT_EQ(p9_attached_defer_clunk(a, fa), 0, "A's fid to the pool");
    if (hold) {
        // A's closer is inside its spare's spawn. B's hand-off finds no closer
        // idle and a spare starting, so it leaves the spare to that spawn.
        TEST_YIELD_UNTIL(p9_closer_spawn_held_for_test());
        TEST_EXPECT_EQ(p9_attached_defer_clunk(b, fb), 0, "B's fid to the pool");
        struct p9_closer_stats h = closer_now();
        TEST_EXPECT_EQ((u64)h.runq, (u64)1, "B waits for a closer");
        TEST_EXPECT_EQ(h.spawned, base.spawned + (fail ? 0u : 1u),
                       "B's hand-off spawned nothing");
        p9_closer_hold_spawn_for_test(false);
        TEST_YIELD_UNTIL(__atomic_load_n(&fx_stall()->blocked, __ATOMIC_ACQUIRE));
    } else {
        TEST_YIELD_UNTIL(__atomic_load_n(&fx_stall()->blocked, __ATOMIC_ACQUIRE));
        if (fail) {
            // A's closer tried its spare before it began to send.
            struct p9_closer_stats f = closer_now();
            TEST_EXPECT_EQ(f.spawn_failed, base.spawn_failed + 1, "the spare failed to start");
            TEST_EXPECT_EQ((u64)f.threads, (u64)1, "A's closer is the only one");
            TEST_EXPECT_EQ((u64)f.idle, (u64)0, "and it is busy");
        }
        TEST_EXPECT_EQ(p9_attached_defer_clunk(b, fb), 0, "B's fid to the pool");
    }

    TEST_YIELD_UNTIL(srv_clunked(&g_rec_b, fb));
    TEST_YIELD_UNTIL(closer_now().sent == base.sent + 1);
    struct p9_closer_stats st = closer_now();
    TEST_EXPECT_EQ(st.pending, base.pending + 1, "A's entry still waits on its server");
    TEST_ASSERT(!srv_clunked(&g_rec_a, 10), "A's server saw no Tclunk");
    TEST_ASSERT(!a->client->dead, "A's session is live, only silent");

    stall_release(fx_stall());                     // A's server dies
    TEST_YIELD_UNTIL(closer_now().dropped == base.dropped + 1);
    TEST_YIELD_UNTIL(closer_quiet());
    st = closer_now();
    TEST_EXPECT_EQ(st.sent, base.sent + 1, "only B's Tclunk was sent");
    TEST_EXPECT_EQ(st.refused, base.refused, "nothing refused");
    TEST_EXPECT_EQ(st.live_refusals, base.live_refusals,
                   "no refusal line: A's fids died with its session");
    TEST_EXPECT_EQ(st.spawned - base.spawned, (u64)2,
                   "a spare for each closer that took work");
    TEST_EXPECT_EQ(st.reaped - base.reaped, (u64)2, "both spares' worth reaped");
    TEST_EXPECT_EQ(st.spawn_failed, base.spawn_failed + (fail ? 1u : 0u),
                   "no other spawn failed");
    TEST_ASSERT(a->client->dead, "A's session died with its server");
}

static void stalled_run(enum stall_mode mode) {
    g_st_a = NULL;
    g_st_b = NULL;
    stalled_body(mode);
    // The body may have stopped at a failed assertion with a spawn held, or a
    // closer still waiting on A's server. Let both go whatever happened, or that
    // closer waits for the rest of the boot. No assertion here: a second
    // failure would overwrite the first one's message.
    p9_closer_hold_spawn_for_test(false);
    (void)p9_closer_fail_spawns_for_test(0);
    if (fx_stall()->inited) stall_release(fx_stall());
    struct test_limit deadline = test_limit(TEST_YIELD_BUDGET_NS);
    while (!closer_quiet() && test_limit_left(&deadline)) sched();
    if (g_st_b) p9_attached_unref(g_st_b);
    if (g_st_a) p9_attached_unref(g_st_a);
    p9_mq_loopback_destroy(fx_mq_b());
    p9_mq_loopback_destroy(&fx_stall()->mq);
}

void test_p9_closer_stalled_session_holds_one_closer(void) {
    stalled_run(STALL_PLAIN);
}

// The spare that a busy closer spawns can fail to start (its stack is an
// allocation). The closer then serves a server that never answers, and no
// closer is idle, so the next hand-off spawns the spare itself. Before, every
// other session's Tclunks waited on that one server.
void test_p9_closer_failed_spawn_retried_by_hand_off(void) {
    stalled_run(STALL_FAIL);
}

// A hand-off made while that spawn is failing sees a spare starting and
// spawns none. The failing spawn tries again for it; before, it gave up, and
// the session waited behind a server that never answers.
void test_p9_closer_hand_off_inside_failed_spawn_retried(void) {
    stalled_run(STALL_HOLD_FAIL);
}

// A spawned closer counts as starting until its first loop top, not until
// its creation: a hand-off in between spawns no second spare.
void test_p9_closer_hand_off_inside_spawn_no_duplicate(void) {
    stalled_run(STALL_HOLD_OK);
}

// =============================================================================
// A sender that waits for room with no reader to wait behind reads the replies
// itself. Killed while it waits for one, it comes back with nothing read -- which is
// not a dead server -- so the session stays live, and its Tclunk was never built: the
// fid is still bound for the closer.
// =============================================================================

static struct test_dying   g_sp_dying;
static struct p9_attached *g_sp_a;
static int                 g_sp_rc;

static u32 g_sp_fid;

static void sp_clunk(void *arg) {
    (void)arg;
    g_sp_rc = p9_client_clunk_async(g_sp_a->client, g_sp_fid);
}

static void self_pump_body(void) {
    g_rec_a = (struct srv_rec){0};
    struct p9_attached *a = g_sp_a = closer_session(stall_init(fx_stall(), &g_rec_a));
    TEST_ASSERT(a != NULL, "session");
    struct p9_client *c = a->client;
    TEST_EXPECT_EQ(p9_client_walk_one(c, 0, &g_sp_fid, (const u8 *)"a", 1, NULL), 0,
                   "binds a fid");

    __atomic_store_n(&fx_stall()->stalled, true, __ATOMIC_RELEASE);
    g_sp_rc = 0x7fffffff;
    TEST_ASSERT(test_dying_start(&g_sp_dying, sp_clunk, NULL, /*dead_now=*/false),
                "sender");
    TEST_YIELD_UNTIL(test_dying_parked(&g_sp_dying) &&
                     __atomic_load_n(&fx_stall()->blocked, __ATOMIC_ACQUIRE));
    TEST_ASSERT(p9_session_fid_bound(&c->session, g_sp_fid), "nothing is built while it waits");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&c->session), (u64)0, "and it holds no tag");
    test_dying_kill(&g_sp_dying);
    TEST_YIELD_UNTIL(test_dying_done(&g_sp_dying));
    test_dying_reap(&g_sp_dying);
    TEST_EXPECT_EQ((u64)(s64)g_sp_rc, (u64)(s64)-P9_E_AGAIN, "not sent: -P9_E_AGAIN");
    TEST_ASSERT(!c->dead, "a killed reader is not a dead server");
    TEST_ASSERT(!c->reader_active, "the reader role was let go");
    TEST_ASSERT(p9_session_fid_bound(&c->session, g_sp_fid), "the fid is still bound");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&c->session), (u64)0, "no tag is held");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&c->session), (u64)0, "no slot held");

    __atomic_store_n(&fx_stall()->stalled, false, __ATOMIC_RELEASE);
    TEST_EXPECT_EQ(p9_client_clunk_async(c, g_sp_fid), 0, "the closer's clunk");
    TEST_ASSERT(srv_clunked(&g_rec_a, g_sp_fid), "reaches the server");
}

void test_p9_closer_clunk_killed_while_self_pumping(void) {
    g_sp_a = NULL;
    self_pump_body();
    // After a failed assertion the sender may still wait in A's recv: let it
    // go and reap it before its session goes. No assertion here (see above).
    if (fx_stall()->inited) stall_release(fx_stall());
    if (g_sp_dying.proc) {
        test_dying_kill(&g_sp_dying);
        struct test_limit deadline = test_limit(TEST_YIELD_BUDGET_NS);
        while (!__atomic_load_n(&g_sp_dying.exited, __ATOMIC_ACQUIRE) &&
               test_limit_left(&deadline))
            sched();
        if (!__atomic_load_n(&g_sp_dying.exited, __ATOMIC_ACQUIRE)) return;   // leak, not UAF
        test_dying_reap(&g_sp_dying);
    }
    if (g_sp_a) p9_attached_unref(g_sp_a);
    p9_mq_loopback_destroy(&fx_stall()->mq);
}

// =============================================================================
// flush(5), end to end: a walk whose owner dies is flushed, its late Rwalk
// binds the new fid, and the session's orphan sink hands that fid to a closer,
// which clunks it. Before, the fid stayed on the server until the session
// ended.
// =============================================================================

static struct test_dying   g_fw_dying;
static struct p9_attached *g_fw_a;
static int                 g_fw_rc;

static u32                 g_fw_fid;

static void fw_walk(void *arg) {
    (void)arg;
    g_fw_rc = p9_client_walk_one(g_fw_a->client, 0, &g_fw_fid, (const u8 *)"w", 1, NULL);
}

void test_p9_closer_flushed_walk_fid_clunked(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    g_rec_a = (struct srv_rec){0};
    TEST_EXPECT_EQ(p9_mq_loopback_init(fx_mq_a(), rec_responder, &g_rec_a), 0, "mq");
    struct p9_attached *a = closer_session(p9_mq_loopback_ops_for(fx_mq_a()));
    TEST_ASSERT(a != NULL, "session");
    struct Spoor *root = p9_attached_root_spoor(a);   // installs the orphan sink
    TEST_ASSERT(root != NULL, "root Spoor");
    int held0 = a->held, ref0 = a->ref;
    g_fw_a = a;

    // The mq's recv never blocks, so the test holds the reader role, as a
    // peer blocked in recv would, and the walker parks behind it.
    hold_reader(a->client, true);
    g_fw_rc = 0x7fffffff;
    TEST_ASSERT(test_dying_start(&g_fw_dying, fw_walk, NULL, /*dead_now=*/false),
                "walker");
    TEST_YIELD_UNTIL(test_dying_parked(&g_fw_dying) &&
                     __atomic_load_n(&g_rec_a.nwalk, __ATOMIC_ACQUIRE) == 1);
    // The walk took its number at the build; the server saw it, and the dead
    // walker never learns it.
    u32 wf = g_rec_a.walk_newfid;
    TEST_ASSERT(p9_session_n_reserved_slots(&a->client->session) == 1,
                "the walk holds its slot");
    test_dying_kill(&g_fw_dying);
    TEST_YIELD_UNTIL(test_dying_done(&g_fw_dying));
    test_dying_reap(&g_fw_dying);
    hold_reader(a->client, false);
    TEST_EXPECT_EQ((u64)(s64)g_fw_rc, (u64)(s64)-P9_E_IO, "the dead owner's walk failed");
    TEST_EXPECT_EQ((u64)g_fw_fid, (u64)P9_NOFID, "and bound nothing for it");
    TEST_EXPECT_EQ((u64)__atomic_load_n(&g_rec_a.nflush, __ATOMIC_ACQUIRE), (u64)1,
                   "and was flushed");

    // A survivor's reader drains the late Rwalk, then the Rflush.
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(a->client), 1, "the late Rwalk");
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(a->client), 1, "the Rflush");
    TEST_YIELD_UNTIL(srv_clunked(&g_rec_a, wf));
    TEST_YIELD_UNTIL(closer_quiet());
    struct p9_closer_stats st = closer_now();
    TEST_EXPECT_EQ(st.sent, base.sent + 1, "a closer clunked the orphan");
    TEST_EXPECT_EQ(st.live_refusals, base.live_refusals, "no refusal line");
    TEST_EXPECT_EQ(a->client->orphan_handed, (u64)1, "the fid went to the sink");
    TEST_ASSERT(!p9_session_fid_bound(&a->client->session, wf), "the orphan is clunked");
    TEST_YIELD_UNTIL(__atomic_load_n(&a->ref, __ATOMIC_ACQUIRE) == ref0);
    TEST_EXPECT_EQ(a->held, held0, "and the session has the holders it had");

    spoor_clunk(root);
    p9_attached_unref(a);
    p9_mq_loopback_destroy(fx_mq_a());
}

// =============================================================================
// The orphan sink cannot allocate its node, so the fid stays bound. On a live
// session that is a leak, reported like the hand-off's; on a session a peer
// already saw die, the fid died with it, and nothing is reported -- as the
// sink's twin without the failure drops the entry.
// =============================================================================

void test_p9_closer_orphan_oom_on_dead_session_quiet(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    g_rec_a = (struct srv_rec){0};
    TEST_EXPECT_EQ(p9_mq_loopback_init(fx_mq_a(), rec_responder, &g_rec_a), 0, "mq");
    struct p9_attached *a = closer_session(p9_mq_loopback_ops_for(fx_mq_a()));
    TEST_ASSERT(a != NULL, "session");
    struct Spoor *root = p9_attached_root_spoor(a);   // installs the orphan sink
    TEST_ASSERT(root != NULL, "root Spoor");
    struct p9_client *c = a->client;
    TEST_ASSERT(c->orphan_sink != NULL, "the sink is installed");
    u32 of;
    TEST_EXPECT_EQ(p9_client_walk_one(c, 0, &of, (const u8 *)"o", 1, NULL), 0,
                   "binds a fid");

    p9_client_mark_devgone(c);
    (void)p9_closer_fail_nodes_for_test(1);
    spin_lock(&c->lock);
    int rc = c->orphan_sink(c->orphan_sink_arg, of, /*exempt=*/true);
    spin_unlock(&c->lock);
    TEST_EXPECT_EQ(p9_closer_fail_nodes_for_test(0), 0u, "the sink's node failed");
    TEST_EXPECT_EQ((u64)(s64)rc, (u64)(s64)-1, "the fid was not queued");
    TEST_ASSERT(p9_session_fid_bound(&c->session, of), "it stays with the session");
    struct p9_closer_stats st = closer_now();
    TEST_EXPECT_EQ(st.live_refusals, base.live_refusals,
                   "no refusal line: the fid died with its session");
    TEST_EXPECT_EQ(st.pending, base.pending, "nothing queued");

    spoor_clunk(root);
    p9_attached_unref(a);
    p9_mq_loopback_destroy(fx_mq_a());
}

// =============================================================================
// A server named a share in an answer whose asker had died. The closer gives it
// back to the registry, whose few entries are the whole system's. Not when the id
// is another server's, and not when the session's list is full: then it is the
// server's until it takes it back itself. Many are one entry of the closer's, which
// the end of the machine does not wait for.
// =============================================================================

static u64 g_late_share;

static int share_responder(void *ctx, const u8 *req, size_t req_len,
                           u8 *resp, size_t resp_cap) {
    int n = rec_responder(ctx, req, req_len, resp, resp_cap);
    if (n == P9_HDR_LEN + 16 && resp[4] == P9_RWEFT)
        for (u32 i = 0; i < 8; i++) resp[P9_HDR_LEN + i] = (u8)(g_late_share >> (8 * i));
    return n;
}

static void late_asks(void *arg) {
    struct p9_weft_geom geom;
    (void)p9_client_weft((struct p9_client *)arg, 0, &geom);
}

void test_p9_closer_late_share_goes_back(void) {
    // The server's own comes second: the session's one entry has then been round before.
    enum { ANOTHERS, OWN, FULL, LEGS };
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct Proc *server = proc_alloc();
    struct Burrow *v = burrow_create_anon(PAGE_SIZE, false);
    TEST_ASSERT(server && v, "a server and its ring");
    g_rec_a = (struct srv_rec){0};
    TEST_EXPECT_EQ(p9_mq_loopback_init(fx_mq_a(), share_responder, &g_rec_a), 0, "mq");
    struct p9_attached *a = closer_session(p9_mq_loopback_ops_for(fx_mq_a()));
    TEST_ASSERT(a != NULL, "session");
    struct Spoor *root = p9_attached_root_spoor(a);   // installs the share sink
    TEST_ASSERT(root != NULL, "root Spoor");
    struct p9_client *c = a->client;

    bool asked[LEGS] = { false }, left[LEGS] = { false }, stuck = false, again = false;
    int  holds[LEGS] = { 0 };
    for (int leg = 0; leg < LEGS && !stuck; leg++) {
        p9_client_set_server(c, proc_stripes(server) + (leg == ANOTHERS));
        g_late_share = weft_share_register(server, v);
        hold_reader(c, true);
        asked[leg] = g_late_share && test_dying_start(&g_t1_dying, late_asks, c, false);
        if (asked[leg]) {
            TEST_YIELD_UNTIL_SOFT(test_dying_parked(&g_t1_dying));
            test_dying_kill(&g_t1_dying);
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_t1_dying));
            stuck = !test_dying_done(&g_t1_dying);
            if (!stuck) test_dying_reap(&g_t1_dying);
        }
        if (stuck) break;
        if (leg == FULL) p9_late_shares_full_for_test(a, true);
        hold_reader(c, false);
        for (int i = 0; i < 2; i++) (void)p9_client_reader_pump_ready(c);   // the Rweft, the Rflush
        if (leg == FULL) {
            spin_lock(&c->lock);
            again = c->share_sink && c->share_sink(c->share_sink_arg, ~(u64)3) == 0;
            spin_unlock(&c->lock);
        }
        if (leg == FULL) p9_late_shares_full_for_test(a, false);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        holds[leg] = burrow_handle_count(v);
        struct Burrow *still = weft_share_claim_from(g_late_share, proc_stripes(server), NULL);
        left[leg] = still != NULL;
        if (still) burrow_unref(still);
    }
    TEST_ASSERT(!stuck, "an asker did not end: the session it waits on, its server and its ring stay");
    const u64 handed = c->shares_handed, kept = c->shares_kept;

    // As many at once as the registry has room for.
    u64 id[WEFT_MAX_SHARES];
    u32 shared = 0, took = 0;
    while (shared < WEFT_MAX_SHARES && (id[shared] = weft_share_register(server, v)) != 0) shared++;
    spin_lock(&c->lock);
    for (u32 i = 0; i < shared; i++) took += c->share_sink && c->share_sink(c->share_sink_arg, id[i]) == 0;
    spin_unlock(&c->lock);
    const u32 waited_for = p9_closer_jobs_left();
    const u64 pending    = closer_now().pending - base.pending;
    TEST_YIELD_UNTIL_SOFT(closer_quiet());
    const int after = burrow_handle_count(v);
    weft_share_release_owner(server);
    struct p9_closer_stats st = closer_now();
    spoor_clunk(root);
    p9_attached_unref(a);
    p9_mq_loopback_destroy(fx_mq_a());
    burrow_unref(v);
    server->state = PROC_STATE_ZOMBIE;
    proc_free(server);

    TEST_ASSERT(asked[OWN] && asked[ANOTHERS] && asked[FULL], "three askers died in their calls");
    TEST_ASSERT(!left[OWN], "the share is out of the registry");
    TEST_EXPECT_EQ(holds[OWN], 1, "and its hold on the ring has gone");
    TEST_ASSERT(left[ANOTHERS], "a server gives back what it offered, and nobody else's");
    TEST_ASSERT(left[FULL], "with no room in the list it stays the server's");
    TEST_ASSERT(again, "one that stands in the list needs no room");
    TEST_EXPECT_EQ(handed, (u64)2, "two were handed on");
    TEST_EXPECT_EQ(kept, (u64)1, "and one was not");
    TEST_ASSERT(shared > 8u, "many shares at once");
    TEST_EXPECT_EQ(took, shared, "are all taken");
    TEST_ASSERT(pending <= 2u, "by one entry, which may be queued again as it is served");
    TEST_EXPECT_EQ(waited_for, 0u, "that nobody waits for");
    TEST_EXPECT_EQ(after, 1, "and all given back");
    TEST_EXPECT_EQ(st.jobs, base.jobs, "none of them is a close's job");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors, "nor a loss");
}

// =============================================================================
// An unlock waits for room. Nothing would release its range before the fid's clunk
// if a full ring made it fail (the aux join's audit round 3 F2: the unlock a lock
// call owes when its descriptor was closed during the call kept the Proc's lock for
// its life while the call answered EBADF). So a lock call's unlock (dev9p.lock, the
// re-check's path), a last close's (dev9p.fd_close) and a closer's, for a close on a
// thread a death has reached, wait until the ring takes the frame, with nothing on
// the wire; and so does the question a close's whole-file unlock begins with
// (dev9p.lock_ident). A death ends the wait: the unlock stays owed to the clunk.
// =============================================================================

struct uo {
    struct p9_attached *a;
    struct Spoor       *root;
    struct Spoor       *f;
    u32                 fid;
};

// A leg whose sender never returned leaves its session behind rather than free
// what that sender reads, and every later leg refuses to start beside it.
static bool g_uo_abandoned;

static bool uo_open(struct uo *u) {
    if (g_uo_abandoned) return false;
    g_rec_a = (struct srv_rec){0};
    if (p9_mq_loopback_init(fx_mq_a(), rec_responder, &g_rec_a) != 0) return false;
    u->a = closer_session(p9_mq_loopback_ops_for(fx_mq_a()));
    if (!u->a) { p9_mq_loopback_destroy(fx_mq_a()); return false; }
    u->root = p9_attached_root_spoor(u->a);
    if (u->root) {
        // The attach syscall's stamp, which the closer's hand-off needs.
        struct dev9p_priv *rp = (struct dev9p_priv *)u->root->aux;
        rp->attached_owner = u->a;
        p9_attached_ref(u->a);
        u->f = spoor_clone(u->root);
    }
    if (u->f) {
        const char *name = "victim";
        struct Walkqid *w = dev9p.walk(u->root, u->f, &name, 1);
        if (w) {
            walkqid_free(w);
            u->fid = ((struct dev9p_priv *)u->f->aux)->fid;
        } else {
            spoor_clunk(u->f);
            u->f = NULL;
        }
    }
    return u->root && u->f;
}

static void uo_end(struct uo *u) {
    if (!u->a) return;
    if (u->f) spoor_clunk(u->f);
    if (u->root) spoor_clunk(u->root);
    p9_attached_unref(u->a);                     // the construction reference, last
    p9_mq_loopback_destroy(fx_mq_a());
}

// The leg's teardown, once nothing it started still runs.
static void uo_finish(struct uo *u, bool sender_gone) {
    if (sender_gone) uo_end(u);
    else             g_uo_abandoned = true;
}

static u32 uo_nlock(void)    { return __atomic_load_n(&g_rec_a.nlock, __ATOMIC_ACQUIRE); }
static u32 uo_ngetattr(void) { return __atomic_load_n(&g_rec_a.ngetattr, __ATOMIC_ACQUIRE); }

// A take the server grants, so that the open holds a lock its close must give up.
static int uo_take(struct uo *u) {
    return dev9p.lock(u->f, SYS_FILE_LOCK_WR, 0, 0, NULL);
}

enum uo_mode { UO_UNLOCK, UO_CLOSE, UO_IDENT };

static struct Spoor  *g_uo_spoor;
static volatile int   g_uo_rc;
static volatile bool  g_uo_done;
static volatile bool  g_uo_exited;
static enum uo_mode   g_uo_mode;

static void uo_entry(void) {
    int rc;
    switch (g_uo_mode) {
    case UO_CLOSE: rc = dev9p.fd_close(g_uo_spoor, /*heard=*/true);              break;
    case UO_IDENT: rc = dev9p.lock_ident(g_uo_spoor);                            break;
    default:       rc = dev9p.lock(g_uo_spoor, SYS_FILE_LOCK_UN, 0, 0, NULL);  break;
    }
    g_uo_rc = rc;
    __atomic_store_n(&g_uo_done, true, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_uo_exited);
}

// The sender runs on a kernel thread while the ring is full. It must wait, with
// nothing on the wire; once there is room it sends, and the server sees it once.
struct uo_out {
    bool thread, waited, joined;
    u32  nlock_starved, nlock_end, ngetattr_starved, ngetattr_end;
    u8   type_end;
    int  rc;
};

static void uo_starve_and_feed(struct uo *u, enum uo_mode mode, struct uo_out *o) {
    struct p9_client *c = u->a->client;
    u32 nlock0 = uo_nlock(), ga0 = uo_ngetattr();
    g_uo_spoor  = u->f;
    g_uo_rc     = 1;
    g_uo_done   = false;
    g_uo_exited = false;
    g_uo_mode   = mode;
    closer_stall(c);
    struct Thread *t = test_kthread_create(uo_entry);
    o->thread = t != NULL;
    if (t) {
        ready(t);
        TEST_YIELD_UNTIL_SOFT(closer_send_waits(c) ||
                              __atomic_load_n(&g_uo_done, __ATOMIC_ACQUIRE));
    }
    o->nlock_starved    = uo_nlock() - nlock0;
    o->ngetattr_starved = uo_ngetattr() - ga0;
    o->waited = t && closer_send_waits(c) && !__atomic_load_n(&g_uo_done, __ATOMIC_ACQUIRE);
    closer_unstall(c);
    if (t) {
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_uo_done, __ATOMIC_ACQUIRE));
        if (__atomic_load_n(&g_uo_done, __ATOMIC_ACQUIRE))
            o->joined = test_kthread_join_free(t, &g_uo_exited);
    }
    o->nlock_end    = uo_nlock() - nlock0;
    o->ngetattr_end = uo_ngetattr() - ga0;
    o->type_end     = g_rec_a.lock_type;
    o->rc           = g_uo_rc;
}

void test_p9_closer_unlock_waits_for_room(void) {
    struct uo u = {0};
    bool opened = uo_open(&u);
    struct uo_out o = {0};
    if (opened) uo_starve_and_feed(&u, UO_UNLOCK, &o);
    uo_finish(&u, !o.thread || o.joined);

    TEST_ASSERT(opened, "a walked file on its own session");
    TEST_ASSERT(o.thread, "a kernel thread");
    TEST_ASSERT(o.waited, "dev9p's unlock waits while the ring is full");
    TEST_ASSERT(o.joined, "and returns once there is room");
    TEST_EXPECT_EQ(o.nlock_starved, 0u, "nothing reached the server meanwhile");
    TEST_EXPECT_EQ((u64)(s64)o.rc, 0, "then the unlock is answered");
    TEST_EXPECT_EQ(o.nlock_end, 1u, "one Tlock reached the server");
    TEST_EXPECT_EQ((u32)o.type_end, (u32)P9_LOCK_TYPE_UNLCK, "and it unlocks");
}

void test_p9_closer_close_unlock_waits_for_room(void) {
    struct uo u = {0};
    bool opened = uo_open(&u);
    int  trc = 1;
    bool held = false, held_after = true;
    struct uo_out o = {0};
    if (opened) {
        trc = uo_take(&u);
        held = ((struct dev9p_priv *)u.f->aux)->lock_granted;
        uo_starve_and_feed(&u, UO_CLOSE, &o);
        held_after = ((struct dev9p_priv *)u.f->aux)->lock_granted;
    }
    uo_finish(&u, !o.thread || o.joined);

    TEST_ASSERT(opened, "a walked file on its own session");
    TEST_EXPECT_EQ((u64)(s64)trc, 0, "the take is granted");
    TEST_ASSERT(held, "CONTROL: the open holds a lock its close must give up");
    TEST_ASSERT(o.thread, "a kernel thread");
    TEST_ASSERT(o.waited, "the last close waits while the ring is full");
    TEST_ASSERT(o.joined, "and returns once there is room");
    TEST_EXPECT_EQ(o.nlock_starved, 0u, "nothing reached the server meanwhile");
    TEST_EXPECT_EQ((u64)(s64)o.rc, 0, "then the close returns");
    TEST_EXPECT_EQ(o.nlock_end, 1u, "one Tlock reached the server");
    TEST_EXPECT_EQ((u32)o.type_end, (u32)P9_LOCK_TYPE_UNLCK, "and it unlocks");
    TEST_ASSERT(!held_after, "the open holds nothing after its close");
}

// An exit's close (exit_close_active, as proc_close_handles_at_exit sets it) waits
// for room as any close does: its Proc is ending, and that death does not reach it.
// A kill that finds the Proc ending forces the close (ARCH 7.9.1 part B). The unlock
// it could not send stays owed, and with nothing else holding the open, the clunk
// that follows releases it.
static struct test_dying g_uo_dying;
static volatile int      g_uo_dying_rc;

static void uo_exit_close(void *arg) {
    struct Thread *self = current_thread();
    self->exit_close_active = true;
    g_uo_dying_rc = dev9p.fd_close((struct Spoor *)arg, /*heard=*/false);
    self->exit_close_active = false;
}

void test_p9_closer_exit_close_unlock_killed_stays_owed(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct uo u = {0};
    bool opened = uo_open(&u);
    int  trc = 1;
    bool started = false, waited = false, returned = false, reaped = false;
    bool owed = false, clunked = false, quiet = false;
    u32  nlock0 = 0, nlock_starved = 1, nlock_end = 1;
    struct p9_closer_stats st = base;
    if (opened) {
        struct p9_client *c = u.a->client;
        trc = uo_take(&u);
        nlock0 = uo_nlock();
        g_uo_dying_rc = 1;
        closer_stall(c);
        started = test_dying_start(&g_uo_dying, uo_exit_close, u.f, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL_SOFT(closer_send_waits(c) || test_dying_done(&g_uo_dying));
            waited = closer_send_waits(c) && !test_dying_done(&g_uo_dying);
            // The bare call is sound here: the Proc's one thread sleeps in the
            // close, and nothing else kills or reaps it.
            proc_group_kill(g_uo_dying.proc);
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_uo_dying));
        }
        returned      = started && test_dying_done(&g_uo_dying);
        nlock_starved = uo_nlock() - nlock0;
        owed          = ((struct dev9p_priv *)u.f->aux)->lock_granted;
        closer_unstall(c);
        if (started && !returned) TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_uo_dying));
        if (started && test_dying_done(&g_uo_dying)) {
            test_dying_reap(&g_uo_dying);
            reaped = true;
            // The open's last reference: its clunk releases what the fid holds.
            spoor_clunk(u.f);
            u.f = NULL;
            TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, u.fid));
            TEST_YIELD_UNTIL_SOFT(closer_quiet());
        }
        clunked   = srv_clunked(&g_rec_a, u.fid);
        quiet     = closer_quiet();
        nlock_end = uo_nlock() - nlock0;
        st        = closer_now();
    }
    uo_finish(&u, !started || reaped);

    TEST_ASSERT(opened, "a walked file on its own session");
    TEST_EXPECT_EQ((u64)(s64)trc, 0, "the take is granted");
    TEST_ASSERT(started, "a thread in its exit's close");
    TEST_ASSERT(waited, "the close of a Proc that is ending waits while the ring is full");
    TEST_ASSERT(returned, "a kill that finds it ending ends the wait");
    TEST_EXPECT_EQ((u64)(s64)g_uo_dying_rc, 0, "and it reports nothing");
    TEST_EXPECT_EQ(nlock_starved, 0u, "its unlock never reached the server");
    TEST_ASSERT(owed, "and stays owed");
    TEST_ASSERT(clunked, "the last reference's clunk reaches the server");
    TEST_EXPECT_EQ(nlock_end, 0u, "and it is all the server saw: the clunk releases the locks");
    TEST_EXPECT_EQ(st.jobs, base.jobs, "no close job: nothing else held the open");
    TEST_EXPECT_EQ(st.unlocks_lost, base.unlocks_lost, "nothing was reported lost");
    TEST_ASSERT(quiet, "the pool is quiet again");
}

// A refusal is the server's answer: an exit's
// close owes nothing after one, whatever the ecode -- EAGAIN, and EINTR, which a caught note's flush shares, though
// a close has no note to take.
void test_p9_closer_exit_close_refused_unlock_is_answered(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    static const u32 ecodes[2] = { T_E_AGAIN, T_E_INTR };
    struct uo u = {0};
    bool opened = uo_open(&u);
    int  trc[2] = { 1, 1 };
    bool started[2] = { false, false }, reaped[2] = { false, false };
    bool owed[2] = { true, true };
    u32  nlock[2] = { 0, 0 };
    if (opened) {
        for (int i = 0; i < 2; i++) {
            trc[i] = uo_take(&u);
            u32 nlock0 = uo_nlock();
            g_rec_a.fail_unlock_ecode = ecodes[i];
            g_rec_a.fail_unlocks      = 1;
            g_uo_dying_rc = 1;
            started[i] = test_dying_start(&g_uo_dying, uo_exit_close, u.f, /*dead_now=*/false);
            if (started[i]) {
                TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_uo_dying));
                if (test_dying_done(&g_uo_dying)) {
                    test_dying_reap(&g_uo_dying);
                    reaped[i] = true;
                }
            }
            nlock[i] = uo_nlock() - nlock0;
            owed[i]  = ((struct dev9p_priv *)u.f->aux)->lock_granted;
            g_rec_a.fail_unlocks = 0;
            if (!reaped[i]) break;
        }
    }
    TEST_YIELD_UNTIL_SOFT(closer_quiet());
    bool quiet = closer_quiet();
    struct p9_closer_stats st = closer_now();
    uo_finish(&u, !started[0] || (reaped[0] && (!started[1] || reaped[1])));

    // Each round says which it is, so a red names the ecode without a reading of
    // the code.
    static const char *const take_msg[2] = {
        "EAGAIN round: the take is granted", "EINTR round: the take is granted" };
    static const char *const ret_msg[2] = {
        "EAGAIN round: the exit's close returns", "EINTR round: the exit's close returns" };
    static const char *const sent_msg[2] = {
        "EAGAIN round: its one unlock reached the server, which refused it",
        "EINTR round: its one unlock reached the server, which refused it" };
    static const char *const owed_msg[2] = {
        "EAGAIN round: a refusal is an answer, nothing stays owed",
        "EINTR round: a refusal is an answer, nothing stays owed" };
    TEST_ASSERT(opened, "a walked file on its own session");
    for (int i = 0; i < 2; i++) {
        TEST_EXPECT_EQ((u64)(s64)trc[i], 0, take_msg[i]);
        TEST_ASSERT(started[i] && reaped[i], ret_msg[i]);
        TEST_EXPECT_EQ(nlock[i], 1u, sent_msg[i]);
        TEST_ASSERT(!owed[i], owed_msg[i]);
    }
    TEST_EXPECT_EQ(st.jobs, base.jobs, "no close job");
    TEST_EXPECT_EQ(st.unlocks_lost, base.unlocks_lost, "nothing was reported lost");
    TEST_ASSERT(quiet, "the pool is quiet again");
}

// A death reaches the closing thread, and another reference keeps the open
// alive: its close hands the unlock to a closer, which waits for room too.
static void uo_dying_close(void *arg) {
    g_uo_dying_rc = dev9p.fd_close((struct Spoor *)arg, /*heard=*/false);
}

void test_p9_closer_closer_unlock_waits_for_room(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct uo u = {0};
    bool opened = uo_open(&u);
    int  trc = 1;
    bool started = false, waited = false, quiet = false, held_after = true;
    u32  nlock0 = 0, nlock_starved = 0, nlock_end = 0;
    u8   type_end = 0;
    struct p9_closer_stats st = base;
    if (opened) {
        struct p9_client *c = u.a->client;
        trc = uo_take(&u);
        nlock0 = uo_nlock();
        spoor_ref(u.f);                          // the reference that keeps it alive
        g_uo_dying_rc = 1;
        closer_stall(c);
        started = test_dying_start(&g_uo_dying, uo_dying_close, u.f, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_uo_dying));
            TEST_YIELD_UNTIL_SOFT(closer_send_waits(c));
        }
        nlock_starved = uo_nlock() - nlock0;
        waited = started && test_dying_done(&g_uo_dying) && closer_send_waits(c);
        closer_unstall(c);
        if (started) {
            TEST_YIELD_UNTIL_SOFT(uo_nlock() > nlock0);
            TEST_YIELD_UNTIL_SOFT(closer_quiet());
            if (test_dying_done(&g_uo_dying)) test_dying_reap(&g_uo_dying);
        }
        quiet      = closer_quiet();
        nlock_end  = uo_nlock() - nlock0;
        type_end   = g_rec_a.lock_type;
        held_after = ((struct dev9p_priv *)u.f->aux)->lock_granted;
        st = closer_now();
        spoor_clunk(u.f);                        // the extra reference
    }
    uo_finish(&u, quiet && !g_uo_dying.proc);   // a closer still running keeps the leg

    TEST_ASSERT(opened, "a walked file on its own session");
    TEST_EXPECT_EQ((u64)(s64)trc, 0, "the take is granted");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)(s64)g_uo_dying_rc, 0, "its close returns at once");
    TEST_ASSERT(waited, "the closer waits while the ring is full");
    TEST_EXPECT_EQ(nlock_starved, 0u, "nothing reached the server meanwhile");
    TEST_EXPECT_EQ(nlock_end, 1u, "then the closer's Tlock reached the server");
    TEST_EXPECT_EQ((u32)type_end, (u32)P9_LOCK_TYPE_UNLCK, "and it unlocks");
    TEST_ASSERT(!held_after, "the open holds nothing");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "one close job ran");
    TEST_EXPECT_EQ(st.unlocks_lost, base.unlocks_lost, "nothing was reported lost");
    TEST_ASSERT(quiet, "the pool is quiet again");
}

// A closer's unlock that the server refuses is answered, not lost: Stratum
// answers ESTALE for a file unlinked or replaced under the lock, whose records
// went with it. No line, no count, and the grant is gone.
void test_p9_closer_closer_refused_unlock_is_answered(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct uo u = {0};
    bool opened = uo_open(&u);
    int  trc = 1;
    bool started = false, quiet = false, held_after = true;
    u32  nlock0 = 0, nlock_end = 0;
    struct p9_closer_stats st = base;
    if (opened) {
        trc = uo_take(&u);
        nlock0 = uo_nlock();
        spoor_ref(u.f);                          // the reference that keeps it alive
        g_uo_dying_rc = 1;
        g_rec_a.fail_unlock_ecode = T_E_STALE;
        g_rec_a.fail_unlocks      = 1;
        started = test_dying_start(&g_uo_dying, uo_dying_close, u.f, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_uo_dying));
            TEST_YIELD_UNTIL_SOFT(uo_nlock() > nlock0 && closer_quiet());
            if (test_dying_done(&g_uo_dying)) test_dying_reap(&g_uo_dying);
        }
        quiet      = closer_quiet();
        nlock_end  = uo_nlock() - nlock0;
        held_after = ((struct dev9p_priv *)u.f->aux)->lock_granted;
        st         = closer_now();
        g_rec_a.fail_unlocks = 0;
        spoor_clunk(u.f);                        // the extra reference
    }
    uo_finish(&u, quiet && !g_uo_dying.proc);   // a closer still running keeps the leg

    TEST_ASSERT(opened, "a walked file on its own session");
    TEST_EXPECT_EQ((u64)(s64)trc, 0, "the take is granted");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)(s64)g_uo_dying_rc, 0, "its close returns at once");
    TEST_EXPECT_EQ(nlock_end, 1u, "the closer's one unlock reached the server, which refused it");
    TEST_EXPECT_EQ(st.unlocks_lost, base.unlocks_lost, "a refusal is no loss: nothing reported");
    TEST_ASSERT(!held_after, "and the grant is gone");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 1, "one close job ran");
    TEST_ASSERT(quiet, "the pool is quiet again");
}

// A close's whole-file unlock through a Proc's lock owner first learns the
// identity of the file closed (handle.c, lock_owners_on_close). A Tgetattr that
// failed for want of room would lose that unlock one round trip earlier.
void test_p9_closer_lock_ident_waits_for_room(void) {
    struct uo u = {0};
    bool opened = uo_open(&u);
    u8   ident0 = 0xff, ident_end = DEV9P_IDENT_UNKNOWN;
    struct uo_out o = {0};
    if (opened) {
        struct dev9p_priv *fp = (struct dev9p_priv *)u.f->aux;
        ident0 = __atomic_load_n(&fp->lock_ident, __ATOMIC_ACQUIRE);
        uo_starve_and_feed(&u, UO_IDENT, &o);
        ident_end = __atomic_load_n(&fp->lock_ident, __ATOMIC_ACQUIRE);
    }
    uo_finish(&u, !o.thread || o.joined);

    TEST_ASSERT(opened, "a walked file on its own session");
    TEST_EXPECT_EQ((u32)ident0, (u32)DEV9P_IDENT_UNKNOWN,
                   "CONTROL: the walked file's identity is not known yet");
    TEST_ASSERT(o.thread, "a kernel thread");
    TEST_ASSERT(o.waited, "the identity learn waits while the ring is full");
    TEST_ASSERT(o.joined, "and returns once there is room");
    TEST_EXPECT_EQ(o.ngetattr_starved, 0u, "nothing reached the server meanwhile");
    TEST_EXPECT_EQ((u64)(s64)o.rc, 0, "then it is answered");
    TEST_EXPECT_EQ(o.ngetattr_end, 1u, "one Tgetattr reached the server");
    TEST_ASSERT(ident_end != DEV9P_IDENT_UNKNOWN, "and the file's identity is known");
}

// The wait ends when the session dies, with no room ever had: the server drops
// the fid's locks with the session, and nothing could send the unlock now.
void test_p9_closer_unlock_ends_when_its_session_dies(void) {
    struct uo u = {0};
    bool opened = uo_open(&u);
    bool thread = false, waited = false, returned = false, joined = false;
    u32  nlock_end = 1;
    int  rc = 1;
    if (opened) {
        struct p9_client *c = u.a->client;
        g_uo_spoor  = u.f;
        g_uo_rc     = 1;
        g_uo_done   = false;
        g_uo_exited = false;
        g_uo_mode   = UO_UNLOCK;
        closer_stall(c);
        struct Thread *t = test_kthread_create(uo_entry);
        thread = t != NULL;
        if (t) {
            ready(t);
            TEST_YIELD_UNTIL_SOFT(closer_send_waits(c) ||
                                  __atomic_load_n(&g_uo_done, __ATOMIC_ACQUIRE));
            waited = closer_send_waits(c) && !__atomic_load_n(&g_uo_done, __ATOMIC_ACQUIRE);
            p9_client_mark_devgone(c);
            TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_uo_done, __ATOMIC_ACQUIRE));
            returned = __atomic_load_n(&g_uo_done, __ATOMIC_ACQUIRE);
            if (returned) joined = test_kthread_join_free(t, &g_uo_exited);
        }
        rc        = g_uo_rc;
        nlock_end = uo_nlock();
        p9_mq_loopback_set_eagain_budget(fx_mq_a(), 0);
        hold_reader(c, false);
    }
    uo_finish(&u, !thread || joined);

    TEST_ASSERT(opened, "a walked file on its own session");
    TEST_ASSERT(thread, "a kernel thread");
    TEST_ASSERT(waited, "CONTROL: the unlock is waiting when the session dies");
    TEST_ASSERT(returned, "the session's death ends the wait");
    TEST_EXPECT_EQ((u64)(s64)rc, (u64)(s64)-T_E_IO, "the unlock answers EIO");
    TEST_EXPECT_EQ(nlock_end, 0u, "nothing reached the server");
}

// =============================================================================
// An op the server refuses for want of room, behind a close that a closer still
// holds (docs/FID-LIFECYCLE-DESIGN.md section 9, vote 214). The server gives
// room back at a Tclunk, as Stratum does at the last close of an unlinked file.
// The close stands behind a job that runs until the test opens its gate, so the
// op is always sent first.
// =============================================================================

struct rr_gate {
    struct p9_close_job job;      // first: the closer hands back this pointer
    volatile bool       open;
};
static struct rr_gate g_rr_gate;

static int rr_gate_run(struct p9_close_job *job, struct p9_client *c, u32 fid) {
    (void)c; (void)fid;
    while (!__atomic_load_n(&((struct rr_gate *)job)->open, __ATOMIC_ACQUIRE)) sched();
    return 0;
}
static void rr_gate_release(struct p9_close_job *job) { (void)job; }

static void rr_gate_open(void) { __atomic_store_n(&g_rr_gate.open, true, __ATOMIC_RELEASE); }

// The gate, then the close of a fid of its own. After it the server refuses
// `type` until that close, or for good.
static bool rr_owe(struct p9_attached *a, u8 type, bool for_good) {
    u32 fid = P9_NOFID;
    if (p9_client_walk_one(a->client, 0, &fid, (const u8 *)"u", 1, NULL) != 0) return false;
    g_rr_gate = (struct rr_gate){ .job = { .run = rr_gate_run, .release = rr_gate_release }, .open = false };
    g_rec_a.nroom = g_rec_a.nroom_refused = 0;
    g_rec_a.room_after = for_good ? 0xffffffffu : g_rec_a.nclunk + 1u;
    g_rec_a.room_type  = type;
    return p9_attached_defer_close(a, P9_NOFID, &g_rr_gate.job) == 0 &&
           p9_attached_defer_clunk(a, fid) == 0;
}

enum rr_op { RR_WRITE, RR_CREATE, RR_MKDIR, RR_OPEN, RR_RENAME, RR_UNLINK, RR_WSTAT,
             RR_WSTAT_TWO, RR_FSYNC, RR_OPS };
static const u8 rr_type[RR_OPS] = {
    [RR_WRITE] = P9_TWRITE,   [RR_CREATE] = P9_TLCREATE, [RR_MKDIR]     = P9_TMKDIR,
    [RR_OPEN]  = P9_TLOPEN,   [RR_RENAME] = P9_TRENAMEAT, [RR_UNLINK]   = P9_TUNLINKAT,
    [RR_WSTAT] = P9_TSETATTR, [RR_WSTAT_TWO] = P9_TSETATTR, [RR_FSYNC]  = P9_TFSYNC,
};

// A session that stages nothing, a file open on it, and a walked Spoor of the
// root for the op that needs an unopened one.
struct rr {
    struct p9_attached *a;
    struct Spoor       *root, *f, *nc;
    enum rr_op          op;
    long                rc;
};
static struct rr         g_rr;
static struct test_dying g_rr_thread;

static struct Spoor *rr_clone(struct Spoor *root) {
    struct Spoor *nc = spoor_clone(root);
    if (!nc) return NULL;
    struct Walkqid *wq = dev9p.walk(root, nc, NULL, 0);
    if (!wq) { nc->aux = NULL; spoor_unref(nc); return NULL; }   // it shares root's priv
    walkqid_free(wq);
    return nc;
}

static void rr_end(void) {
    if (g_rr.nc)   spoor_clunk(g_rr.nc);
    if (g_rr.f)    spoor_clunk(g_rr.f);
    if (g_rr.root) spoor_clunk(g_rr.root);
    if (g_rr.a)    p9_attached_unref(g_rr.a);
    p9_mq_loopback_destroy(fx_mq_a());
}

static bool rr_open(enum rr_op op) {
    g_rec_a = (struct srv_rec){0};
    g_rr    = (struct rr){ .op = op, .rc = 1 };
    if (p9_mq_loopback_init(fx_mq_a(), rec_responder, &g_rec_a) != 0) return false;
    g_rr.a = closer_session(p9_mq_loopback_ops_for(fx_mq_a()));
    if (!g_rr.a) return false;
    g_rr.root = p9_attached_root_spoor(g_rr.a);
    if (!g_rr.root) return false;
    ((struct dev9p_priv *)g_rr.root->aux)->attached_owner = g_rr.a;
    p9_attached_ref(g_rr.a);
    struct Spoor *nc = rr_clone(g_rr.root);
    if (!nc) return false;
    g_rr.f = dev9p.create(nc, "rrfile", 1 /*OWRITE*/, 0644u, 1000u);
    if (!g_rr.f) { spoor_clunk(nc); return false; }
    g_rr.nc = rr_clone(g_rr.root);
    return g_rr.nc != NULL;
}

static long rr_call(void *arg) {
    (void)arg;
    struct dev9p_priv *np = (struct dev9p_priv *)g_rr.nc->aux;
    switch (g_rr.op) {
    case RR_WRITE: {
        long r = dev9p.write(g_rr.f, "room", 4, 0);
        return r == 4 ? 0 : r;
    }
    case RR_CREATE:
        return dev9p.create(g_rr.nc, "n", 1 /*OWRITE*/, 0644u, 1000u) ? 0 : np->create_errno;
    case RR_MKDIR:
        return dev9p.create(g_rr.nc, "n", 0, SYS_WALK_CREATE_DMDIR | 0755u, 1000u)
                   ? 0 : np->create_errno;
    case RR_OPEN:
        return dev9p.open(g_rr.nc, 1 | 0x10 /*OWRITE|OTRUNC*/) ? 0 : np->open_errno;
    case RR_RENAME:    return dev9p.rename(g_rr.root, "a", g_rr.root, "b");
    case RR_UNLINK:    return dev9p.unlink(g_rr.root, "a", 0);
    case RR_WSTAT:     return dev9p.wstat_native(g_rr.f, T_WSTAT_SIZE, 0, 0, 0, 4096, NULL);
    case RR_WSTAT_TWO: return dev9p.wstat_native(g_rr.f, T_WSTAT_SIZE | T_WSTAT_MODE, 0600u, 0, 0,
                                                 4096, NULL);
    case RR_FSYNC:     return dev9p.fsync(g_rr.f, 0);
    default:           return 1;
    }
}

static void rr_entry(void *arg) { g_rr.rc = rr_call(arg); }

// One op of a live Proc's thread behind the held close. `kill`: a kill ends its
// wait instead of the gate.
struct rr_out {
    bool opened, owed, started, waited, held, done;
    u32  sent_held;       // requests of the op's type while the close was held
    u32  nroom, nroom_refused;   // and in the end, with how many refused
    long rc;
};

static void rr_run(enum rr_op op, bool for_good, bool kill, struct rr_out *o) {
    *o = (struct rr_out){ .rc = 1 };
    struct p9_closer_stats base = closer_now();
    o->opened = rr_open(op);
    if (o->opened) o->owed = rr_owe(g_rr.a, rr_type[op], for_good);
    if (o->owed) o->started = test_dying_start(&g_rr_thread, rr_entry, NULL, /*dead_now=*/false);
    if (o->started) {
        TEST_YIELD_UNTIL_SOFT((closer_now().room_waits > base.room_waits &&
                               test_dying_parked(&g_rr_thread)) ||
                              test_dying_done(&g_rr_thread));
        o->waited    = closer_now().room_waits > base.room_waits;
        o->held      = !test_dying_done(&g_rr_thread);
        o->sent_held = __atomic_load_n(&g_rec_a.nroom, __ATOMIC_ACQUIRE);
        if (kill) {
            test_dying_kill(&g_rr_thread);
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_rr_thread));
            o->done = test_dying_done(&g_rr_thread);
        }
    }
    rr_gate_open();
    if (o->started) {
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_rr_thread));
        if (!kill) o->done = test_dying_done(&g_rr_thread);
        if (test_dying_done(&g_rr_thread)) test_dying_reap(&g_rr_thread);
    }
    TEST_YIELD_UNTIL_SOFT(closer_quiet());
    o->rc  = g_rr.rc;
    o->nroom         = g_rec_a.nroom;
    o->nroom_refused = g_rec_a.nroom_refused;
    g_rec_a.room_type = 0;
    if (!g_rr_thread.proc && closer_quiet()) rr_end();     // else someone still uses it
}

void test_p9_closer_refused_op_waits_for_the_closes_before_it(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    for (u32 op = 0; op < RR_OPS; op++) {
        struct rr_out o;
        rr_run((enum rr_op)op, /*for_good=*/false, /*kill=*/false, &o);
        TEST_ASSERT(o.opened && o.owed && o.started, "a session with a close owed, and a thread");
        TEST_ASSERT(o.waited && o.held, "the op waits while the close is held");
        TEST_ASSERT(o.done, "and returns once it is sent");
        TEST_EXPECT_EQ((u64)o.rc, 0ull, "the op succeeds: its last try came after the Tclunk");
        // A Tsetattr of two things is tried once, after the wait.
        bool once = op == RR_WSTAT_TWO;
        TEST_EXPECT_EQ((u64)o.sent_held, once ? 0ull : 1ull, "tries before the wait");
        TEST_EXPECT_EQ((u64)o.nroom_refused, once ? 0ull : 1ull, "of which refused");
        TEST_EXPECT_EQ((u64)o.nroom, once ? 1ull : 2ull, "tries in all");
    }
}

// The second answer stands, and an op with no close before it has only one.
void test_p9_closer_refused_op_is_refused_in_the_end(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct rr_out o;
    rr_run(RR_UNLINK, /*for_good=*/true, /*kill=*/false, &o);
    TEST_ASSERT(o.opened && o.owed && o.started, "a session with a close owed, and a thread");
    TEST_ASSERT(o.waited && o.held && o.done, "the op waits, then returns");
    TEST_EXPECT_EQ((u64)o.rc, (u64)(s64)-T_E_NOSPC, "refused again, it answers ENOSPC");
    TEST_EXPECT_EQ((u64)o.nroom, 2ull, "after two tries, no more");

    rr_run(RR_UNLINK, /*for_good=*/true, /*kill=*/true, &o);
    TEST_ASSERT(o.waited && o.held, "it waits");
    TEST_ASSERT(o.done, "and a kill ends the wait with the close still held");
    TEST_EXPECT_EQ((u64)o.nroom, 1ull, "nothing more is sent");

    u64 waits0 = closer_now().room_waits;
    bool opened = rr_open(RR_UNLINK);
    long rc = 1;
    if (opened) {
        g_rec_a.room_type  = P9_TUNLINKAT;
        g_rec_a.room_after = 0xffffffffu;
        rc = rr_call(NULL);
    }
    u32 tries = g_rec_a.nroom;
    g_rec_a.room_type = 0;
    rr_end();
    TEST_ASSERT(opened, "a session with no close owed");
    TEST_EXPECT_EQ((u64)rc, (u64)(s64)-T_E_NOSPC, "ENOSPC at once");
    TEST_EXPECT_EQ((u64)tries, 1ull, "after one try");
    TEST_EXPECT_EQ(closer_now().room_waits, waits0, "and no wait");
}

// The op's close stands behind closers that cannot serve it: the only one waits on
// a server that never answers, and every spare was refused for want of memory. No
// close comes that would try again, so the op's own wait does (K-F4). `fails`: the
// refusals to come. The spare of the stuck closer takes one, each of the two
// hand-offs three, and a look of the wait three.
struct rs_out {
    bool opened, stuck, owed, done, clunked;
    u64  failed;
    long rc;
};

static void rs_run(u32 fails, struct rs_out *o) {
    *o = (struct rs_out){ .rc = 1 };
    struct p9_closer_stats base = closer_now();
    g_rec_b = (struct srv_rec){0};
    struct p9_attached *s = closer_session(stall_init(fx_stall(), &g_rec_b));
    u32 fs = P9_NOFID;
    o->opened = rr_open(RR_UNLINK) && s &&
                p9_client_walk_one(s->client, 0, &fs, (const u8 *)"s", 1, NULL) == 0;
    if (o->opened) {
        __atomic_store_n(&fx_stall()->stalled, true, __ATOMIC_RELEASE);
        (void)p9_closer_fail_spawns_for_test(fails);
        if (p9_attached_defer_clunk(s, fs) == 0)
            TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&fx_stall()->blocked, __ATOMIC_ACQUIRE));
        o->stuck = closer_now().idle == 0 && closer_now().threads == 1;
    }
    if (o->stuck) o->owed = rr_owe(g_rr.a, rr_type[RR_UNLINK], /*for_good=*/false);
    rr_gate_open();                          // only a closer is missing
    if (o->owed && test_dying_start(&g_rr_thread, rr_entry, NULL, /*dead_now=*/false)) {
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_rr_thread));
        o->done = test_dying_done(&g_rr_thread);
        o->rc   = g_rr.rc;
        if (!o->done) test_dying_kill(&g_rr_thread);
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_rr_thread));
        if (test_dying_done(&g_rr_thread)) test_dying_reap(&g_rr_thread);
    }
    o->clunked = g_rec_a.nclunk > 0;
    (void)p9_closer_fail_spawns_for_test(0);
    o->failed = closer_now().spawn_failed - base.spawn_failed;
    if (fx_stall()->inited) stall_release(fx_stall());
    TEST_YIELD_UNTIL_SOFT(closer_quiet());
    g_rec_a.room_type = 0;
    if (!g_rr_thread.proc && closer_quiet()) {
        rr_end();
        if (s) p9_attached_unref(s);
        p9_mq_loopback_destroy(&fx_stall()->mq);
    }
}

void test_p9_closer_refused_op_gets_itself_a_closer(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct rs_out o;
    rs_run(/*fails=*/10, &o);
    TEST_ASSERT(o.opened && o.stuck && o.owed, "a close behind the only closer, which is stuck");
    TEST_EXPECT_EQ(o.failed, 10ull, "every spare refused, the wait's own first one too");
    TEST_ASSERT(o.done, "the op returns with the other server still silent");
    TEST_ASSERT(o.clunked, "once the closer it spawned has sent the close");
    TEST_EXPECT_EQ((u64)o.rc, 0ull, "and succeeds");

    TEST_ASSERT(closer_quiet(), "the pool is quiet again");
    rs_run(/*fails=*/0xffffffffu, &o);
    TEST_ASSERT(o.opened && o.stuck && o.owed, "the same, and no memory to come");
    TEST_ASSERT(o.done, "the op does not wait for ever");
    TEST_ASSERT(!o.clunked, "for a close that nobody sends");
    TEST_EXPECT_EQ((u64)o.rc, (u64)(s64)-T_E_NOSPC, "the server's refusal stands");
}

// That state for a file with a held run: its session owes a close, and the only closer is
// stuck with another session's.
struct rl_stuck { struct p9_attached *s; bool on, owed; };

static void rl_stick(struct rl_stuck *k, struct p9_attached *a) {
    u32 fs = P9_NOFID;
    g_rec_b = (struct srv_rec){0};
    k->on   = true;
    k->s    = closer_session(stall_init(fx_stall(), &g_rec_b));
    if (!k->s || p9_client_walk_one(k->s->client, 0, &fs, (const u8 *)"s", 1, NULL) != 0) return;
    __atomic_store_n(&fx_stall()->stalled, true, __ATOMIC_RELEASE);
    (void)p9_closer_fail_spawns_for_test(0xffffffffu);
    if (p9_attached_defer_clunk(k->s, fs) == 0)
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&fx_stall()->blocked, __ATOMIC_ACQUIRE));
    if (closer_now().idle == 0 && closer_now().threads == 1)
        k->owed = rr_owe(a, P9_TWRITE, /*for_good=*/false);
}

// Closers again, and room.
static void rl_unstick(struct rl_stuck *k) {
    (void)p9_closer_fail_spawns_for_test(0);
    rr_gate_open();
    if (k->on) stall_release(fx_stall());
    TEST_YIELD_UNTIL_SOFT(closer_quiet());
    g_rec_a.room_type = 0;
}

static void rl_end(struct rl_stuck *k) {
    if (k->s) p9_attached_unref(k->s);
    if (k->on) p9_mq_loopback_destroy(&fx_stall()->mq);
}

// A leg whose wait for room gives up, in the state of the test above: the run that it owed
// is held still. So what stood behind the leg is refused: another open's change would be
// undone when the older bytes land, and a stat would be told of a time from before them.
enum rl_op { RL_CHANGE, RL_ASK, RL_OWN, RL_OPS, RL_LOCK = RL_OPS, RL_TAKE, RL_CLOSE, RL_SYNC,
             RL_PEER_UNLOCK, RL_PEER_TAKE, RL_PEER_CLOSE };
static struct Spoor *g_rl_peer;

static void rl_entry(void *arg) {
    struct t_stat st;
    switch ((enum rl_op)(u64)arg) {
    case RL_CHANGE: g_rr.rc = dev9p.wstat_native(g_rl_peer, T_WSTAT_SIZE, 0, 0, 0, 0, NULL); break;
    case RL_ASK:    g_rr.rc = dev9p.stat_native(g_rl_peer, &st);  break;
    case RL_OWN:    g_rr.rc = dev9p.stat_landed(g_t1_spoor, &st); break;
    case RL_LOCK:   g_rr.rc = dev9p.lock(g_t1_spoor, SYS_FILE_LOCK_UN, 0, 0, NULL); break;
    case RL_CLOSE:  g_rr.rc = dev9p.fd_close(g_t1_spoor, /*heard=*/true); break;
    case RL_TAKE:   g_rr.rc = dev9p.lock(g_t1_spoor, SYS_FILE_LOCK_WR, 0, 0, NULL); break;
    case RL_SYNC:   g_rr.rc = dev9p.fsync(g_rl_peer, 0); break;
    case RL_PEER_UNLOCK: g_rr.rc = dev9p.lock(g_rl_peer, SYS_FILE_LOCK_UN, 0, 0, NULL); break;
    case RL_PEER_TAKE:   g_rr.rc = dev9p.lock(g_rl_peer, SYS_FILE_LOCK_WR, 0, 0, NULL); break;
    case RL_PEER_CLOSE:  g_rr.rc = dev9p.fd_close(g_rl_peer, /*heard=*/true); break;
    }
}

// `who` takes a lock, which lands what is held, and then the holder writes: a run under it.
static bool rl_run_under_lock(struct wbc *w, struct Spoor *who) {
    u8 chunk[WBC_LEN];
    for (u32 i = 0; i < WBC_LEN; i++) chunk[i] = wbc_pat(i);
    return dev9p.lock(who, SYS_FILE_LOCK_RD, 0, 0, NULL) == 0 &&
           dev9p.write(w->f, chunk, WBC_LEN, WBC_LEN) == (long)WBC_LEN &&
           ((struct dev9p_priv *)w->f->aux)->wb_len == WBC_LEN;
}

// The same with another open's lock.
static bool rl_locked_run(struct wbc *w) {
    g_rl_peer = pw_open_peer(w);
    return g_rl_peer && rl_run_under_lock(w, g_rl_peer);
}

// Whether the op returned by itself; what it sent goes to *sent. While it waits for room,
// `beside` is synced, if there is one.
static bool rl_run(enum rl_op op, struct Spoor *f, struct Spoor *beside, long *rc, u32 *sent) {
    u32 n0     = g_rec_a.nmsg;
    u64 waits  = closer_now().room_waits;
    g_t1_spoor = f;
    g_rr.rc    = 1;
    if (!test_dying_start(&g_rr_thread, rl_entry, (void *)(u64)op, /*dead_now=*/false)) return false;
    if (beside) {
        TEST_YIELD_UNTIL_SOFT(closer_now().room_waits != waits || test_dying_done(&g_rr_thread));
        (void)dev9p.fsync(beside, 0);
    }
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_rr_thread));
    bool done = test_dying_done(&g_rr_thread);
    if (!done) test_dying_kill(&g_rr_thread);
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_rr_thread));
    if (test_dying_done(&g_rr_thread)) test_dying_reap(&g_rr_thread);
    *rc   = g_rr.rc;
    *sent = g_rec_a.nmsg - n0;
    return done;
}

void test_p9_closer_refused_leg_keeps_the_run(void) {
    static const char *const who[RL_OPS] = { "another open's truncate", "another open's fstat", "the writer's own fstat" };
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct wbc w = {0};
    struct rl_stuck k = {0};
    u32  sent[RL_OPS] = {0}, left[RL_OPS] = {0};
    long rc[RL_OPS] = { 1, 1, 1 };
    bool stages = false;
    bool opened = wbc_open(&w);
    g_rl_peer = opened ? pw_open_peer(&w) : NULL;
    struct dev9p_priv *fp = opened ? (struct dev9p_priv *)w.f->aux : NULL;
    // Its open's leg asked by the number that the walk named, another one here: the run is held yet.
    bool held = g_rl_peer && fp->wb_len == WBC_LEN;
    if (held) rl_stick(&k, w.a);
    bool done = k.owed;
    for (u32 i = 0; done && i < RL_OPS; i++) {
        done    = rl_run((enum rl_op)i, w.f, NULL, &rc[i], &sent[i]);
        left[i] = fp->wb_len;
    }
    stages = fp && fp->wb_known;
    rl_unstick(&k);
    int sync = 1, crc = 1;
    struct srv_rec rec = {0};
    if (!g_rr_thread.proc && closer_quiet()) {
        if (k.owed) sync = dev9p.fsync(w.f, 0);
        rec_take(&rec);
        if (g_rl_peer) (void)wbc_fd_close(g_rl_peer);
        if (w.f) crc = wbc_fd_close(w.f);
        wbc_end(&w);
        rl_end(&k);
    }

    TEST_ASSERT(opened && held, "a held run, and another open of its file");
    TEST_ASSERT(k.owed, "a close behind the only closer, which is stuck");
    TEST_ASSERT(done, "no op waits for ever");
    for (u32 i = 0; i < RL_OPS; i++) {
        TEST_EXPECT_EQ((u64)rc[i], (u64)(s64)-T_E_NOSPC, who[i]);
        TEST_EXPECT_EQ((u64)sent[i], 2ull, "only the run was sent, before the wait and behind it");
        TEST_EXPECT_EQ((u64)left[i], (u64)WBC_LEN, "it is held still");
    }
    TEST_ASSERT(stages, "and its writer goes on staging");
    TEST_EXPECT_EQ((u64)(s64)sync, 0ull, "with room again an fsync");
    TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "lands it");
    TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "byte for byte");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "the close reports nothing lost");
}

// A wait that gives up knows of closers alone. The run may have landed meanwhile through
// another flusher, or the server have room again that no close of ours gave: so it is tried
// once more, and a peer's fsync tells of no loss that did not happen.
void test_p9_closer_a_wait_given_up_looks_again(void) {
    for (u32 other = 0; other < 2u; other++) {
        TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
        struct wbc w = {0};
        struct rl_stuck k = {0};
        u32  sent = 0, left = 1;
        long rc = 1;
        bool opened = wbc_open(&w), done = false;
        g_rl_peer = opened ? pw_open_peer(&w) : NULL;
        struct dev9p_priv *fp = opened ? (struct dev9p_priv *)w.f->aux : NULL;
        bool held = g_rl_peer && fp->wb_len == WBC_LEN;
        if (held) rl_stick(&k, w.a);
        struct srv_rec rec = {0};
        if (k.owed) {
            g_rec_a.room_refusals = 1;
            done = rl_run(RL_SYNC, w.f, other ? w.f : NULL, &rc, &sent);
            left = fp->wb_len;
        }
        rec_take(&rec);
        rl_unstick(&k);
        int crc = 1;
        if (!g_rr_thread.proc && closer_quiet()) {
            if (g_rl_peer) (void)wbc_fd_close(g_rl_peer);
            if (w.f) crc = wbc_fd_close(w.f);
            wbc_end(&w);
            rl_end(&k);
        }

        TEST_ASSERT(opened && held, "a held run, and another open of its file");
        TEST_ASSERT(k.owed, "a close behind the only closer, which is stuck");
        TEST_ASSERT(done, "the peer's fsync does not wait for ever");
        TEST_EXPECT_EQ((u64)rec.nroom_refused, 1ull, "the run was refused");
        TEST_EXPECT_EQ((u64)rc, 0ull, "and the fsync tells of no loss");
        TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "the run landed once");
        TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "byte for byte");
        TEST_EXPECT_EQ((u64)rec.nfsync, (u64)(1u + other), "each fsync was sent");
        TEST_ASSERT(rec.write_at < rec.fsync_at, "behind it");
        TEST_EXPECT_EQ((u64)sent, (u64)(3u + other), "and nothing else");
        TEST_EXPECT_EQ((u64)left, 0ull, "nothing is held");
        TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "the close reports nothing lost");
    }
}

// In that state a take is refused as the other operations are. An unlock cannot be: nobody
// may be kept out by it, and whoever takes the lock next would find the run land over its own
// bytes. So the try behind the wait is the run's last: it lands, or an fsync tells of the loss.
// The run of another open is no other matter: who holds it says nothing of who wrote it.
void test_p9_closer_lock_passes_no_held_run(void) {
    enum { LOST, LANDS, TAKE, NO_LOCK, LEGS };
    for (u32 i = 0; i < 2u * LEGS; i++) {
        u32 leg = i % LEGS;
        bool peer = i >= LEGS;
        TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
        struct wbc w = {0};
        struct rl_stuck k = {0};
        u32  sent = 0, left = 1, landed = 0;
        long rc = 1;
        bool locked = leg == LOST || leg == LANDS;
        bool opened = wbc_open(&w), done = false;
        g_rl_peer = opened && peer ? pw_open_peer(&w) : NULL;
        opened = opened && (g_rl_peer || !peer);
        if (opened && locked) opened = rl_run_under_lock(&w, peer ? g_rl_peer : w.f);
        landed = g_rec_a.nwrite;
        if (opened) rl_stick(&k, w.a);
        struct srv_rec then = {0};
        if (k.owed) {
            enum rl_op op = peer ? (leg == TAKE ? RL_PEER_TAKE : RL_PEER_UNLOCK)
                                 : (leg == TAKE ? RL_TAKE : RL_LOCK);
            g_rec_a.room_refusals = leg == LANDS ? 1u : 0u;
            done = rl_run(op, w.f, NULL, &rc, &sent);
            left = ((struct dev9p_priv *)w.f->aux)->wb_len;
        }
        rec_take(&then);
        rl_unstick(&k);
        int sync = 1;
        struct srv_rec rec = {0};
        if (!g_rr_thread.proc && closer_quiet()) {
            if (k.owed) sync = dev9p.fsync(w.f, 0);
            rec_take(&rec);
            if (g_rl_peer) (void)wbc_fd_close(g_rl_peer);
            if (w.f) (void)wbc_fd_close(w.f);
            wbc_end(&w);
            rl_end(&k);
        }

        TEST_ASSERT(opened && k.owed, "a held run, and a close behind the only closer, which is stuck");
        TEST_ASSERT(done, "the call does not wait for ever");
        TEST_EXPECT_EQ((u64)then.nroom_refused, leg == LANDS ? 1ull : 2ull, "the run was refused, before the wait and behind it");
        if (leg == TAKE || leg == NO_LOCK) {
            // An unlock with no lock behind it gives nothing up, and may be a mere reader's.
            TEST_EXPECT_EQ((u64)rc, leg == TAKE ? (u64)(s64)-T_E_NOLCK : 0ull, "a take is refused, an unlock is answered");
            TEST_EXPECT_EQ((u64)sent, leg == TAKE ? 2ull : 3ull, "and only that one is sent");
            TEST_EXPECT_EQ((u64)left, (u64)WBC_LEN, "the run is held still");
            TEST_EXPECT_EQ((u64)(s64)sync, 0ull, "with room again an fsync");
            TEST_EXPECT_EQ((u64)rec.nwrite, (u64)landed + 1u, "lands it");
            TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "byte for byte");
            continue;
        }
        TEST_EXPECT_EQ((u64)rc, 0ull, "an unlock is answered");
        TEST_EXPECT_EQ((u64)sent, 3ull, "the run was sent twice, and one Tlock");
        TEST_EXPECT_EQ((u64)then.nlock, 2ull, "behind the take's");
        TEST_EXPECT_EQ((u64)then.lock_at, (u64)then.nmsg, "behind the run");
        TEST_EXPECT_EQ((u64)left, 0ull, "nothing is held past it");
        TEST_EXPECT_EQ((u64)(s64)sync, leg == LANDS ? 0ull : (u64)(s64)-T_E_NOSPC, "the next fsync tells whether it is lost");
        TEST_EXPECT_EQ((u64)rec.nwrite, (u64)landed + (leg == LANDS ? 1u : 0u), "and nothing lands later");
    }
}

// A last close that gives a lock up is no more to be refused than an unlock is, and it can
// tell its program: the run lands behind the wait or is lost there, and the unlock follows it
// either way.
void test_p9_closer_a_last_close_is_the_last_try(void) {
    for (u32 lands = 0; lands < 2u; lands++) {
        TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
        struct wbc w = {0};
        struct rl_stuck k = {0};
        u8   more[WBC_LEN] = {0};
        u32  sent = 0, left = 1;
        long rc = 1;
        bool opened = wbc_open(&w), staged = false, done = false, kept = true;
        if (opened)
            staged = dev9p.lock(w.f, SYS_FILE_LOCK_WR, 0, 0, NULL) == 0 &&
                     dev9p.write(w.f, more, WBC_LEN, WBC_LEN) == (long)WBC_LEN &&
                     ((struct dev9p_priv *)w.f->aux)->wb_len == WBC_LEN;
        if (staged) rl_stick(&k, w.a);
        struct srv_rec then = {0}, rec = {0};
        if (k.owed) {
            g_rec_a.room_refusals = lands;
            done = rl_run(RL_CLOSE, w.f, NULL, &rc, &sent);
            left = ((struct dev9p_priv *)w.f->aux)->wb_len;
            kept = ((struct dev9p_priv *)w.f->aux)->lock_granted;
        }
        rec_take(&then);
        rl_unstick(&k);
        rec_take(&rec);
        if (!g_rr_thread.proc && closer_quiet()) {
            if (w.f) spoor_clunk(w.f);
            wbc_end(&w);
            rl_end(&k);
        }

        TEST_ASSERT(opened && staged, "a lock, and a run held under it");
        TEST_ASSERT(k.owed, "a close behind the only closer, which is stuck");
        TEST_ASSERT(done, "the last close does not wait for ever");
        TEST_EXPECT_EQ((u64)rc, lands ? 0ull : (u64)(s64)-T_E_NOSPC, "and tells whether the run is lost");
        TEST_EXPECT_EQ((u64)then.nroom_refused, 2ull - lands, "which was refused");
        TEST_EXPECT_EQ((u64)sent, 3ull, "the run was sent twice, and one unlock");
        TEST_EXPECT_EQ((u64)then.nlock, 2ull, "behind the take's");
        TEST_EXPECT_EQ((u32)then.lock_type, (u32)P9_LOCK_TYPE_UNLCK, "that gives the lock up");
        TEST_EXPECT_EQ((u64)then.lock_at, (u64)then.nmsg, "after the run");
        TEST_EXPECT_EQ((u64)left, 0ull, "nothing is held");
        TEST_ASSERT(!kept, "and no lock");
        TEST_EXPECT_EQ((u64)rec.nwrite, 1ull + lands, "nothing lands later");
    }
}

// With no lock to give up, a last close leaves a run that the server has no room for to a
// closer: it goes behind the close that makes the room, and lands.
void test_p9_closer_a_last_close_without_a_lock_hands_its_run_on(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct wbc w = {0};
    struct rl_stuck k = {0};
    u32  sent = 0, left = 0;
    long rc = 1;
    bool opened = wbc_open(&w), done = false;
    if (opened) rl_stick(&k, w.a);
    if (k.owed) {
        done = rl_run(RL_CLOSE, w.f, NULL, &rc, &sent);
        left = ((struct dev9p_priv *)w.f->aux)->wb_len;
        spoor_clunk(w.f);
        w.f = NULL;
    }
    struct srv_rec then = {0}, rec = {0};
    rec_take(&then);
    rl_unstick(&k);
    rec_take(&rec);
    if (!g_rr_thread.proc && closer_quiet()) {
        if (w.f) (void)wbc_fd_close(w.f);
        wbc_end(&w);
        rl_end(&k);
    }

    TEST_ASSERT(opened && k.owed, "a held run, and a close behind the only closer, which is stuck");
    TEST_ASSERT(done, "the last close does not wait for ever");
    TEST_EXPECT_EQ((u64)rc, 0ull, "and tells of no loss");
    TEST_EXPECT_EQ((u64)sent, 2ull, "it has sent the run twice");
    TEST_EXPECT_EQ((u64)then.nroom_refused, 2ull, "refused both times");
    TEST_EXPECT_EQ((u64)left, (u64)WBC_LEN, "which is held still");
    TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "a closer lands it, once");
    TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "byte for byte");
    TEST_ASSERT(srv_clunked(&rec, w.fid), "and clunks the file");
}

// The writer's descriptor may be a child's by now: no table of the Proc that gives the lock
// up names the open whose run was written under it. (Here none names any.) An
// unlock, a conversion and the close that gives the lock up land the run first.
void test_p9_closer_an_unlock_lands_a_run_no_table_names(void) {
    static const enum rl_op ops[] = { RL_PEER_UNLOCK, RL_PEER_TAKE, RL_PEER_CLOSE };
    for (u32 i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
        struct wbc w = {0};
        u32  sent = 0, left = 1;
        long rc = 1;
        g_rl_peer = NULL;
        bool opened = wbc_open(&w), staged = opened && rl_locked_run(&w), done = false;
        if (staged) {
            done = rl_run(ops[i], w.f, NULL, &rc, &sent);
            left = ((struct dev9p_priv *)w.f->aux)->wb_len;
        }
        struct srv_rec rec = {0};
        rec_take(&rec);
        if (!g_rr_thread.proc) {
            if (g_rl_peer) (void)wbc_fd_close(g_rl_peer);
            if (w.f) (void)wbc_fd_close(w.f);
            TEST_YIELD_UNTIL_SOFT(closer_quiet());
            wbc_end(&w);
        }

        TEST_ASSERT(opened && staged, "a lock, and a run that another open holds under it");
        TEST_ASSERT(done, "the call returns");
        TEST_EXPECT_EQ((u64)rc, 0ull, "well");
        TEST_EXPECT_EQ((u64)sent, 2ull, "having sent the run and one Tlock");
        TEST_EXPECT_EQ((u64)rec.write_off, (u64)WBC_LEN, "that run");
        TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "byte for byte");
        TEST_ASSERT(rec.write_at < rec.lock_at, "the run first");
        TEST_EXPECT_EQ((u32)rec.lock_type, ops[i] == RL_PEER_TAKE ? (u32)P9_LOCK_TYPE_WRLCK : (u32)P9_LOCK_TYPE_UNLCK,
                       "then what was asked for");
        TEST_EXPECT_EQ((u64)left, 0ull, "nothing is held");
    }
}

// A thread that a death has reached sends neither. It leaves a closer the runs of the file,
// whoever has them, and behind them what gives the lock up: the clunk, or the unlock where
// something else holds the open.
void test_p9_closer_a_dying_close_leaves_the_files_runs_first(void) {
    for (u32 shared = 0; shared < 2u; shared++) {
        TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
        struct p9_closer_stats base = closer_now();
        struct wbc w = {0};
        u32  pfid = P9_NOFID, left = 1;
        g_rl_peer = NULL;
        bool opened = wbc_open(&w), staged = opened && rl_locked_run(&w), started = false;
        if (staged) {
            pfid = ((struct dev9p_priv *)g_rl_peer->aux)->fid;
            if (shared) spoor_ref(g_rl_peer);
            g_t1_spoor = g_rl_peer;
            g_wbc_crc  = 1;
            started = test_dying_start(&g_wbc_thread, wbc_drop, NULL, /*dead_now=*/true);
            if (started) {
                TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
                test_dying_reap(&g_wbc_thread);
            }
            TEST_YIELD_UNTIL_SOFT(shared ? __atomic_load_n(&g_rec_a.nlock, __ATOMIC_ACQUIRE) > 1u
                                         : srv_clunked(&g_rec_a, pfid));
            TEST_YIELD_UNTIL_SOFT(closer_quiet());
            left = ((struct dev9p_priv *)w.f->aux)->wb_len;
        }
        struct p9_closer_stats st = closer_now();
        struct srv_rec rec = {0};
        rec_take(&rec);
        if (g_rl_peer && (shared || !started)) spoor_clunk(g_rl_peer);
        if (w.f) (void)wbc_fd_close(w.f);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        wbc_end(&w);

        TEST_ASSERT(opened && staged, "a lock, and a run that another open holds under it");
        TEST_ASSERT(started, "a dying thread");
        TEST_EXPECT_EQ((u64)(s64)g_wbc_crc, 0ull, "the close of the lock's open reports nothing");
        TEST_EXPECT_EQ((u64)rec.nwrite, 2ull, "a closer lands the other's run, behind what the take landed");
        TEST_EXPECT_EQ((u64)rec.write_off, (u64)WBC_LEN, "that run");
        TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "byte for byte");
        TEST_EXPECT_EQ((u64)left, 0ull, "nothing is held");
        TEST_EXPECT_EQ((u64)rec.nlock, 1ull + shared, "one unlock, where the open lives on");
        TEST_ASSERT(srv_clunked(&rec, pfid) == !shared, "and the clunk, where it does not");
        TEST_ASSERT(rec.write_at < (shared ? rec.lock_at : rec.clunk_at), "behind the run");
        TEST_EXPECT_EQ(st.jobs, base.jobs + 1 + shared, "the closer had one job for each");
        TEST_EXPECT_EQ(st.job_errors, base.job_errors, "and lost nothing");
    }
}

// The server names files by a number alone when the lock's open comes, so that open's file may
// be any of three of that number: the runs of all three go ahead of its clunk.
void test_p9_closer_a_dying_close_leaves_every_run_first(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    struct Spoor *g[2] = {0};
    u8   chunk[WBC_LEN];
    u32  pfid = P9_NOFID, landed = 0, left = 1;
    bool nameless = false, started = false;
    for (u32 i = 0; i < WBC_LEN; i++) chunk[i] = wbc_pat(i);
    g_rl_peer = NULL;
    bool opened = wbc_open_as(&w, true);
    for (u32 i = 0; i < 2u; i++) opened = opened && (g[i] = wbc_file(&w)) != NULL;
    g_rec_a.gens = false;
    bool staged = opened && rl_locked_run(&w);
    for (u32 i = 0; i < 2u; i++)
        staged = staged && dev9p.write(g[i], chunk, WBC_LEN, WBC_LEN) == (long)WBC_LEN &&
                 ((struct dev9p_priv *)g[i]->aux)->wb_len == WBC_LEN;
    if (staged) {
        nameless   = ((struct dev9p_priv *)g_rl_peer->aux)->wb_name == DEV9P_WB_NONE;
        pfid       = ((struct dev9p_priv *)g_rl_peer->aux)->fid;
        landed     = wbc_nwrite();
        g_t1_spoor = g_rl_peer;
        started    = test_dying_start(&g_wbc_thread, wbc_drop, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, pfid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        left = ((struct dev9p_priv *)w.f->aux)->wb_len;
        for (u32 i = 0; i < 2u; i++) left += ((struct dev9p_priv *)g[i]->aux)->wb_len;
    }
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec = {0};
    rec_take(&rec);
    if (g_rl_peer && !started) (void)wbc_fd_close(g_rl_peer);
    for (u32 i = 0; i < 2u; i++) if (g[i]) (void)wbc_fd_close(g[i]);
    if (w.f) (void)wbc_fd_close(w.f);
    TEST_YIELD_UNTIL_SOFT(closer_quiet());
    wbc_end(&w);

    TEST_ASSERT(opened && staged, "a lock, and a run in each of three files of one number");
    TEST_ASSERT(nameless, "the lock's open is named by that number");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)rec.nwrite, (u64)landed + 3u, "all three runs land");
    TEST_EXPECT_EQ((u64)left, 0ull, "nothing is held");
    TEST_ASSERT(srv_clunked(&rec, pfid), "the clunk goes out");
    TEST_ASSERT(rec.write_at < rec.clunk_at, "behind the last of them");
    TEST_EXPECT_EQ(st.jobs, base.jobs + 3, "in a job each");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors, "and lost nothing");
}

// A writer killed in its last close leaves its run with a closer: no descriptor names it, and
// no open has it. An unlock, a conversion and the close that gives a lock up wait for it. The
// closers are stuck here, and there is memory for another one only as they wait, or as the
// close comes: they get themselves one.
void test_p9_closer_an_unlock_waits_for_a_closed_run(void) {
    enum { CALL, CLOSE, TAKE, LEGS };
    for (u32 leg = 0; leg < LEGS; leg++) {
        TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
        struct wbc w = {0};
        struct rl_stuck k = {0};
        bool opened = wbc_open(&w), taken = false, handed = false, waited = false, done = false;
        u32  early = 1, late = 0;
        long rc = 1;
        g_rl_peer = NULL;
        if (opened) taken = rl_locked_run(&w);
        if (taken) rl_stick(&k, w.a);
        if (k.owed) {
            g_t1_spoor = w.f;
            g_wbc_crc  = 1;
            if (test_dying_start(&g_wbc_thread, wbc_drop, NULL, /*dead_now=*/true)) {
                TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_wbc_thread));
                handed = test_dying_done(&g_wbc_thread);
                if (handed) test_dying_reap(&g_wbc_thread);
            }
        }
        if (handed) {
            u64 naps  = dev9p_wb_leg_sleeps();
            u64 waits = closer_now().room_waits;
            g_rr.rc   = 1;
            // A close queues its unlock behind the run and waits for a closer to be done.
            if (leg == CLOSE) (void)p9_closer_fail_spawns_for_test(0);
            if (test_dying_start(&g_rr_thread, rl_entry, (void *)(u64)(leg == CLOSE ? RL_PEER_CLOSE : leg == TAKE ? RL_PEER_TAKE : RL_PEER_UNLOCK),
                                 /*dead_now=*/false)) {
                TEST_YIELD_UNTIL_SOFT(dev9p_wb_leg_sleeps() != naps || closer_now().room_waits != waits ||
                                      test_dying_done(&g_rr_thread));
                waited = !test_dying_done(&g_rr_thread);
                early  = g_rec_a.nlock;
                (void)p9_closer_fail_spawns_for_test(0);
                rr_gate_open();
                TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_rr_thread));
                done = test_dying_done(&g_rr_thread);
                late = g_rec_a.nlock;
                if (!done) test_dying_kill(&g_rr_thread);
                TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_rr_thread));
                if (test_dying_done(&g_rr_thread)) test_dying_reap(&g_rr_thread);
                rc = g_rr.rc;
            }
        }
        struct srv_rec rec = {0};
        rec_take(&rec);
        rl_unstick(&k);
        if (!g_rr_thread.proc && !g_wbc_thread.proc && closer_quiet()) {
            if (g_rl_peer) (void)wbc_fd_close(g_rl_peer);
            if (w.f && !handed) spoor_clunk(w.f);
            TEST_YIELD_UNTIL_SOFT(closer_quiet());
            wbc_end(&w);
            rl_end(&k);
        }

        TEST_ASSERT(opened && taken, "a lock, and a run that another open holds under it");
        TEST_ASSERT(k.owed && handed, "the writer dies in its last close, and no closer is there");
        TEST_ASSERT(waited, "the call waits");
        TEST_EXPECT_EQ((u64)early, 1ull, "and its Tlock is not sent");
        TEST_ASSERT(done, "it gets itself a closer");
        TEST_EXPECT_EQ((u64)rc, 0ull, "and is answered");
        TEST_EXPECT_EQ((u64)rec.nwrite, 2ull, "once the run has landed, behind what the first take landed");
        TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "byte for byte");
        TEST_EXPECT_EQ((u64)rec.nlock, 2ull, "one Tlock");
        TEST_EXPECT_EQ((u64)late, 2ull, "sent before the call returned");
        TEST_EXPECT_EQ((u32)rec.lock_type, leg == TAKE ? (u32)P9_LOCK_TYPE_WRLCK : (u32)P9_LOCK_TYPE_UNLCK, "asks for what the call did");
        TEST_ASSERT(rec.write_at < rec.lock_at, "behind the run");
    }
}

// An exit in the same state, with no memory for another closer at all: the writer's close kept
// its run for a closer, and the close that gives the lock up, behind it, does not wait for
// ever, for what the exit holds may be the memory that a closer wants. The unlock follows the
// run when a closer comes.
void test_p9_closer_a_close_leaves_its_unlock_behind_the_run(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct wbc w = {0};
    struct rl_stuck k = {0};
    u32  sent = 0, pfid = P9_NOFID;
    long wrc = 1, rc = 1;
    g_rl_peer = NULL;
    bool opened = wbc_open(&w), staged = opened && rl_locked_run(&w), kept = false, done = false;
    if (staged) {
        pfid = ((struct dev9p_priv *)g_rl_peer->aux)->fid;
        rl_stick(&k, w.a);
    }
    if (k.owed) {
        kept = rl_run(RL_CLOSE, w.f, NULL, &wrc, &sent) && ((struct dev9p_priv *)w.f->aux)->wb_len == WBC_LEN;
        spoor_clunk(w.f);
        w.f  = NULL;
        done = rl_run(RL_PEER_CLOSE, NULL, NULL, &rc, &sent);
        spoor_clunk(g_rl_peer);
        g_rl_peer = NULL;
    }
    struct srv_rec then = {0}, rec = {0};
    rec_take(&then);
    rl_unstick(&k);
    rec_take(&rec);
    if (!g_rr_thread.proc && closer_quiet()) {
        if (g_rl_peer) (void)wbc_fd_close(g_rl_peer);
        if (w.f) (void)wbc_fd_close(w.f);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        wbc_end(&w);
        rl_end(&k);
    }

    TEST_ASSERT(opened && staged, "a lock, and a run that another open holds under it");
    TEST_ASSERT(k.owed && kept, "the writer's last close keeps the run for a closer, and none is there");
    TEST_ASSERT(done, "the close of the lock's open does not wait for ever");
    TEST_EXPECT_EQ((u64)rc, 0ull, "and has nothing to tell");
    TEST_EXPECT_EQ((u64)sent, 0ull, "it sends nothing");
    TEST_EXPECT_EQ((u64)then.nlock, 1ull, "no unlock passes the run");
    TEST_ASSERT(!srv_clunked(&then, pfid), "nor does the clunk");
    TEST_EXPECT_EQ((u64)rec.nwrite, 2ull, "a closer lands it, behind what the take landed");
    TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "byte for byte");
    TEST_EXPECT_EQ((u64)rec.nlock, 2ull, "then sends the unlock");
    TEST_EXPECT_EQ((u32)rec.lock_type, (u32)P9_LOCK_TYPE_UNLCK, "that gives the lock up");
    TEST_ASSERT(rec.write_at < rec.lock_at, "behind the run");
    TEST_ASSERT(srv_clunked(&rec, pfid), "and the clunk");
}

// A dying thread's close queues the file's runs ahead of its release. One whose open is at its
// last reference on another thread is on its way to the queue: before a job has taken the run,
// or between that and the job's place there. The release waits for it to arrive.
static bool g_ho_there, g_ho_go;
static void ho_stand(void *arg) {
    (void)arg;
    __atomic_store_n(&g_ho_there, true, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&g_ho_go, __ATOMIC_ACQUIRE)) sched();
}

void test_p9_closer_a_dying_close_waits_for_a_run_on_its_way(void) {
    static const enum dev9p_window at[] = { DEV9P_WINDOW_LAST_REF, DEV9P_WINDOW_HAND_OFF };
    for (u32 i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
        TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
        struct wbc w = {0};
        u32  pfid = P9_NOFID;
        bool there = false, waited = false, early = true, both = false;
        g_rl_peer = NULL;
        bool opened = wbc_open(&w), staged = opened && rl_locked_run(&w), one = false, two = false;
        if (staged) {
            pfid       = ((struct dev9p_priv *)g_rl_peer->aux)->fid;
            g_ho_there = g_ho_go = false;
            dev9p_wb_test_window(at[i], ho_stand, NULL);
            g_t1_spoor = w.f;
            one = test_dying_start(&g_wbc_thread, wbc_drop, NULL, /*dead_now=*/true);
            if (one) TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_ho_there, __ATOMIC_ACQUIRE));
            there = __atomic_load_n(&g_ho_there, __ATOMIC_ACQUIRE);
        }
        if (there) {
            u64 waits  = dev9p_wb_queue_waits();
            g_t1_spoor = g_rl_peer;
            two = test_dying_start(&g_rr_thread, wbc_drop, NULL, /*dead_now=*/true);
            if (two) TEST_YIELD_UNTIL_SOFT(dev9p_wb_queue_waits() != waits || test_dying_done(&g_rr_thread));
            waited = two && !test_dying_done(&g_rr_thread);
            early  = srv_clunked(&g_rec_a, pfid);
        }
        dev9p_wb_test_window(at[i], NULL, NULL);
        __atomic_store_n(&g_ho_go, true, __ATOMIC_RELEASE);
        TEST_YIELD_UNTIL_SOFT((!one || test_dying_done(&g_wbc_thread)) && (!two || test_dying_done(&g_rr_thread)));
        both = one && two && test_dying_done(&g_wbc_thread) && test_dying_done(&g_rr_thread);
        if (one && test_dying_done(&g_wbc_thread)) test_dying_reap(&g_wbc_thread);
        if (two && test_dying_done(&g_rr_thread)) test_dying_reap(&g_rr_thread);
        if (both) TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, pfid) && srv_clunked(&g_rec_a, w.fid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        struct srv_rec rec = {0};
        rec_take(&rec);
        if (!g_wbc_thread.proc && !g_rr_thread.proc && closer_quiet()) {
            if (g_rl_peer && !two) (void)wbc_fd_close(g_rl_peer);
            if (w.f && !one) (void)wbc_fd_close(w.f);
            TEST_YIELD_UNTIL_SOFT(closer_quiet());
            wbc_end(&w);
        }

        TEST_ASSERT(opened && staged, "a lock, and a run that another open holds under it");
        TEST_ASSERT(there, "the writer dies in its last close, its run not queued yet");
        TEST_ASSERT(waited, "the lock's close waits for that");
        TEST_ASSERT(!early, "and its clunk is not sent");
        TEST_ASSERT(both, "both closes return");
        TEST_EXPECT_EQ((u64)rec.nwrite, 2ull, "the run lands, behind what the take landed");
        TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "byte for byte");
        TEST_ASSERT(srv_clunked(&rec, pfid), "then the clunk goes out");
        TEST_EXPECT_EQ((u32)rec.clunk_fid[rec.nclunk - 1u], pfid, "last of all");
        TEST_ASSERT(rec.write_at < rec.clunk_at, "behind the run");
    }
}

// There is no memory to queue the run: the release cannot be refused and must not pass it, so
// it is lost, as one that the server refuses is, and its writer is told.
void test_p9_closer_a_dying_close_loses_what_it_cannot_queue(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct wbc w = {0};
    u32  pfid = P9_NOFID, left = 1, knob = 1;
    int  crc = 1;
    g_rl_peer = NULL;
    bool opened = wbc_open(&w), staged = opened && rl_locked_run(&w), started = false;
    if (staged) {
        pfid       = ((struct dev9p_priv *)g_rl_peer->aux)->fid;
        g_t1_spoor = g_rl_peer;
        (void)p9_closer_fail_nodes_for_test(1);
        started = test_dying_start(&g_wbc_thread, wbc_drop, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        knob = p9_closer_fail_nodes_for_test(0);
        TEST_YIELD_UNTIL_SOFT(srv_clunked(&g_rec_a, pfid));
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        left = ((struct dev9p_priv *)w.f->aux)->wb_len;
    }
    struct srv_rec rec = {0};
    rec_take(&rec);
    if (g_rl_peer && !started) (void)wbc_fd_close(g_rl_peer);
    if (w.f) crc = wbc_fd_close(w.f);
    TEST_YIELD_UNTIL_SOFT(closer_quiet());
    wbc_end(&w);

    TEST_ASSERT(opened && staged, "a lock, and a run that another open holds under it");
    TEST_ASSERT(started, "a dying thread");
    TEST_EXPECT_EQ((u64)knob, 0ull, "with no memory to queue the run");
    TEST_ASSERT(srv_clunked(&rec, pfid), "the clunk goes out");
    TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "the run does not");
    TEST_EXPECT_EQ((u64)left, 0ull, "and is held no more, to land later");
    TEST_EXPECT_EQ((u64)(s64)crc, (u64)(s64)-T_E_IO, "its writer's close tells");
}

// A last close waits for room, its run lands through another open's flush meanwhile, and a kill
// ends the wait: nothing is lost, and the console is told of nothing. A closer has the close
// that would make room, so the wait does not give up, and nothing but the kill ends it.
void test_p9_closer_a_killed_close_tells_no_loss(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct wbc w = {0};
    u64  told = 1;
    int  sync = 1;
    g_rl_peer = NULL;
    bool opened = wbc_open(&w), owed = false, waits = false, killed = false;
    if (opened) g_rl_peer = pw_open_peer(&w);
    bool held = g_rl_peer && ((struct dev9p_priv *)w.f->aux)->wb_len == WBC_LEN;
    if (held) owed = rr_owe(w.a, P9_TWRITE, /*for_good=*/false);
    if (owed) {
        u64 errors = closer_now().job_errors, naps = closer_now().room_waits;
        g_rec_a.room_refusals = 1;
        g_t1_spoor = w.f;
        g_rr.rc    = 1;
        p9_close_flush_quiet_for_test(true);
        if (test_dying_start(&g_rr_thread, rl_entry, (void *)(u64)RL_CLOSE, /*dead_now=*/false)) {
            TEST_YIELD_UNTIL_SOFT(closer_now().room_waits != naps || test_dying_done(&g_rr_thread));
            sync  = dev9p.fsync(g_rl_peer, 0);
            waits = !test_dying_done(&g_rr_thread);
            test_dying_kill(&g_rr_thread);
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_rr_thread));
            killed = test_dying_done(&g_rr_thread);
        }
        p9_close_flush_quiet_for_test(false);
        told = closer_now().job_errors - errors;
    }
    struct srv_rec rec = {0};
    rec_take(&rec);
    if (owed) rr_gate_open();
    if (g_rr_thread.proc) {
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_rr_thread));
        if (test_dying_done(&g_rr_thread)) test_dying_reap(&g_rr_thread);
    }
    TEST_YIELD_UNTIL_SOFT(closer_quiet());
    g_rec_a.room_type = 0;
    if (!g_rr_thread.proc && closer_quiet()) {
        if (g_rl_peer) (void)wbc_fd_close(g_rl_peer);
        if (w.f) spoor_clunk(w.f);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        wbc_end(&w);
    }

    TEST_ASSERT(opened && held && owed, "a held run, and a close that a closer has");
    TEST_ASSERT(waits, "the last close waits for room");
    TEST_ASSERT(killed, "and a kill ends the wait with that close still held");
    TEST_EXPECT_EQ((u64)rec.nroom_refused, 1ull, "its run was refused");
    TEST_EXPECT_EQ((u64)(s64)sync, 0ull, "a peer's fsync");
    TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "lands it");
    TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "byte for byte");
    TEST_EXPECT_EQ((u64)g_rr.rc, 0ull, "the close tells of no loss");
    TEST_EXPECT_EQ(told, 0ull, "nor does the console");
}

// A last close with no lock kept its run, answered well, and found no memory to queue it; a
// map holds the open. Whoever loses the run then has no write, fsync or close of that open
// left to tell it by: the console is told, once.
void test_p9_closer_a_loss_past_the_last_close_is_told(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct wbc w = {0};
    struct rl_stuck k = {0};
    u32  sent = 0, knob = 1, held = 0, left = 1;
    u64  told = 0;
    long crc = 1, rc = 1;
    int  sync = 1;
    g_rl_peer = NULL;
    bool opened = wbc_open(&w), staged = opened && rl_locked_run(&w), closed = false, done = false;
    if (staged) rl_stick(&k, w.a);
    if (k.owed) {
        u64 errors = closer_now().job_errors;
        spoor_ref(w.f);
        (void)p9_closer_fail_nodes_for_test(1);
        closed = rl_run(RL_CLOSE, w.f, NULL, &crc, &sent);
        knob   = p9_closer_fail_nodes_for_test(0);
        held   = ((struct dev9p_priv *)w.f->aux)->wb_len;
        p9_close_flush_quiet_for_test(true);
        done   = rl_run(RL_PEER_UNLOCK, NULL, NULL, &rc, &sent);
        p9_close_flush_quiet_for_test(false);
        left   = ((struct dev9p_priv *)w.f->aux)->wb_len;
        told   = closer_now().job_errors - errors;
    }
    rl_unstick(&k);
    if (!g_rr_thread.proc && closer_quiet()) {
        if (k.owed) sync = dev9p.fsync(g_rl_peer, 0);
        if (g_rl_peer) (void)wbc_fd_close(g_rl_peer);
        if (w.f && k.owed) spoor_clunk(w.f);
        if (w.f) spoor_clunk(w.f);
        TEST_YIELD_UNTIL_SOFT(closer_quiet());
        wbc_end(&w);
        rl_end(&k);
    }

    TEST_ASSERT(opened && staged && k.owed, "a run held under another open's lock, and no closer");
    TEST_ASSERT(closed, "the writer's last close returns");
    TEST_EXPECT_EQ((u64)crc, 0ull, "with no loss");
    TEST_EXPECT_EQ((u64)knob, 0ull, "and no memory to queue the run");
    TEST_EXPECT_EQ((u64)held, (u64)WBC_LEN, "which is held still");
    TEST_ASSERT(done, "the unlock does not wait for ever");
    TEST_EXPECT_EQ((u64)rc, 0ull, "and is answered");
    TEST_EXPECT_EQ((u64)left, 0ull, "the run is lost to it");
    TEST_EXPECT_EQ(told, 1ull, "and the console is told, once");
    TEST_EXPECT_EQ((u64)(s64)sync, (u64)(s64)-T_E_NOSPC, "as is the next fsync of the file");
}

// The op's own session is being served, behind the gate, while another session's
// close finds no closer and none can be made. The op's room is on its way, so the
// refusals are not its own to give up for (R2K-4): it looks more often than the ten
// refusals that would end a wait for a closer, and goes on.
void test_p9_closer_refused_op_outlasts_another_sessions_refusals(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    g_rec_b = (struct srv_rec){0};
    struct p9_attached *s = closer_session(stall_init(fx_stall(), &g_rec_b));
    u32  fs     = P9_NOFID, looks = 0;
    bool served = false, other = false, started = false, held = false, done = false;
    long rc     = 1;
    bool opened = rr_open(RR_UNLINK) && s &&
                  p9_client_walk_one(s->client, 0, &fs, (const u8 *)"s", 1, NULL) == 0;
    if (opened) {
        (void)p9_closer_fail_spawns_for_test(0xffffffffu);
        if (rr_owe(g_rr.a, rr_type[RR_UNLINK], /*for_good=*/false))
            TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_rr.a->closer_busy, __ATOMIC_ACQUIRE));
        served = g_rr.a->closer_busy && !g_rr.a->closer_queued;
        other  = served && p9_attached_defer_clunk(s, fs) == 0 && s->closer_queued;
    }
    if (other) {
        const u64 failed = closer_now().spawn_failed;       // each look adds three
        started = test_dying_start(&g_rr_thread, rr_entry, NULL, /*dead_now=*/false);
        TEST_YIELD_UNTIL_SOFT(!started || test_dying_done(&g_rr_thread) ||
                              closer_now().spawn_failed >= failed + 3u * 12u);
        looks = (u32)((closer_now().spawn_failed - failed) / 3u);
        held  = started && !test_dying_done(&g_rr_thread);
    }
    (void)p9_closer_fail_spawns_for_test(0);
    rr_gate_open();
    if (started) {
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_rr_thread));
        done = test_dying_done(&g_rr_thread);
        rc   = g_rr.rc;
        if (!done) test_dying_kill(&g_rr_thread);
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_rr_thread));
        if (test_dying_done(&g_rr_thread)) test_dying_reap(&g_rr_thread);
    }
    if (fx_stall()->inited) stall_release(fx_stall());
    TEST_YIELD_UNTIL_SOFT(closer_quiet());
    bool quiet = closer_quiet();
    g_rec_a.room_type = 0;
    if (!g_rr_thread.proc && quiet) {
        rr_end();
        if (s) p9_attached_unref(s);
        p9_mq_loopback_destroy(&fx_stall()->mq);
    }

    TEST_ASSERT(opened, "two sessions");
    TEST_ASSERT(served, "the only closer serves the op's own");
    TEST_ASSERT(other, "and a close of the other waits for one");
    TEST_ASSERT(started && looks >= 11u, "the op looks more than ten times");
    TEST_ASSERT(held, "and waits on");
    TEST_ASSERT(done, "until its own session's close is sent");
    TEST_EXPECT_EQ((u64)rc, 0ull, "which gives it its room");
    TEST_ASSERT(quiet, "the other's close is served in the end");
    TEST_ASSERT(closer_now().spawn_failed > base.spawn_failed, "with refusals on the way");
}

static void rr_release(void *arg) { (void)arg; rr_gate_open(); }

// A caught note ends the wait, and the call answers EINTR with nothing applied.
void test_p9_closer_refused_op_wait_ends_for_a_caught_note(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    bool opened = rr_open(RR_UNLINK);
    bool owed   = opened && rr_owe(g_rr.a, P9_TUNLINKAT, /*for_good=*/false);
    u64  waits0 = closer_now().room_waits;
    struct Proc *p = owed ? test_caught_proc(/*linux_pheno=*/true) : NULL;
    struct test_caught_leg leg = test_caught_run(p, rr_call, NULL, rr_release, NULL, false);
    u64 waits = closer_now().room_waits;
    rr_gate_open();
    TEST_YIELD_UNTIL_SOFT(closer_quiet());
    struct srv_rec rec; rec_take(&rec);
    g_rec_a.room_type = 0;
    if (p) test_caught_proc_free(p, &leg);
    if (!leg.stranded && closer_quiet()) rr_end();

    TEST_ASSERT(opened && owed && p, "a session with a close owed, and a Linux Proc");
    TEST_ASSERT(leg.parked && waits > waits0, "the op waits for the close");
    TEST_ASSERT(leg.posted && leg.on_post, "the note ends the wait");
    TEST_EXPECT_EQ((u64)leg.rc, (u64)(s64)-T_E_INTR, "with EINTR");
    TEST_EXPECT_EQ((u64)rec.nroom, 1ull, "and nothing more was sent");
}

// A write-behind flush that waits holds no place as the file's one flusher: an
// entry it waits for is a job that flushes the same open file, and that job
// waits for the place without end. The job lands the run here, and the fsync
// finds nothing left to write.
static void rf_fsync(void *arg) {
    (void)arg;
    g_rr.rc = dev9p.fsync(g_t1_spoor, 0);
}

static void rf_lock_release(void *arg) {
    (void)arg;
    (void)dev9p_wb_queue_for_test(g_t1_spoor);
}

void test_p9_closer_refused_flush_gives_up_its_place(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct p9_closer_stats base = closer_now();
    struct wbc w = {0};
    bool opened = wbc_open(&w), owed = false, queued = false, started = false;
    bool waited = false, done = false;
    u32  seats = 1, len_held = 0;
    if (opened) {
        g_t1_spoor = w.f;
        g_rr.rc    = 1;
        owed = rr_owe(w.a, P9_TWRITE, /*for_good=*/false);
    }
    if (owed) {
        // A killed lock holder's release queues the flush of the shared open.
        u64 pend0 = closer_now().pending;
        if (test_dying_start(&g_wbc_thread, rf_lock_release, NULL, /*dead_now=*/true)) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        queued  = closer_now().pending == pend0 + 1u;
        started = test_dying_start(&g_rr_thread, rf_fsync, NULL, /*dead_now=*/false);
    }
    if (started) {
        TEST_YIELD_UNTIL_SOFT((closer_now().room_waits > base.room_waits &&
                               test_dying_parked(&g_rr_thread)) ||
                              test_dying_done(&g_rr_thread));
        waited = closer_now().room_waits > base.room_waits;
        struct dev9p_priv *p = (struct dev9p_priv *)w.f->aux;
        spin_lock(&p->wb_lock);
        seats    = p->wb_flushers;
        len_held = p->wb_len;
        spin_unlock(&p->wb_lock);
    }
    rr_gate_open();
    if (started) {
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_rr_thread));
        done = test_dying_done(&g_rr_thread);
        if (!done) {                         // the two wait for each other: end one
            test_dying_kill(&g_rr_thread);
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_rr_thread));
        }
        if (test_dying_done(&g_rr_thread)) test_dying_reap(&g_rr_thread);
    }
    TEST_YIELD_UNTIL_SOFT(closer_quiet());
    struct p9_closer_stats st = closer_now();
    struct srv_rec rec; rec_take(&rec);
    g_rec_a.room_type = 0;
    int crc = 0;
    if (!g_rr_thread.proc && closer_quiet()) {
        if (w.f) crc = wbc_fd_close(w.f);
        wbc_end(&w);
    }

    TEST_ASSERT(opened && owed, "a staged file on a session with a close owed");
    TEST_ASSERT(queued, "and a job behind it that flushes the same open");
    TEST_ASSERT(started && waited, "a refused fsync waits");
    TEST_EXPECT_EQ((u64)seats, 0ull, "holding no flusher's place");
    TEST_EXPECT_EQ((u64)len_held, (u64)WBC_LEN, "with the run still staged");
    TEST_ASSERT(done, "the fsync returns");
    TEST_EXPECT_EQ((u64)g_rr.rc, 0ull, "with nothing lost");
    TEST_EXPECT_EQ((u64)rec.nroom, 2ull, "the run went out twice: refused, then landed");
    TEST_EXPECT_EQ((u64)rec.nwrite, 1ull, "it landed once");
    TEST_EXPECT_EQ((u64)rec.write_sum, (u64)wbc_sum(), "the bytes write() took");
    TEST_ASSERT(rec.clunk_at < rec.write_at && rec.write_at < rec.fsync_at,
                "the Tclunk, the run, the Tfsync");
    TEST_EXPECT_EQ(st.job_errors, base.job_errors, "no job lost a run");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "the close reports nothing lost");
}

// A closer's own flush, refused for good, is behind no close: the one it serves
// is not done before it answers. It fails, its open file keeps the error, and
// the closer goes on.
void test_p9_closer_refused_job_waits_for_no_close(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct wbc w = {0};
    bool opened = wbc_open(&w), owed = false, queued = false;
    u64  waits0 = closer_now().room_waits;
    u32  staged = 1;
    int  frc    = 1;
    if (opened) {
        g_t1_spoor = w.f;
        owed = rr_owe(w.a, P9_TWRITE, /*for_good=*/true);
    }
    if (owed) {
        u64 pend0 = closer_now().pending;    // the job: as in the test above
        if (test_dying_start(&g_wbc_thread, rf_lock_release, NULL, /*dead_now=*/true)) {
            TEST_YIELD_UNTIL(test_dying_done(&g_wbc_thread));
            test_dying_reap(&g_wbc_thread);
        }
        queued = closer_now().pending == pend0 + 1u;
    }
    rr_gate_open();
    TEST_YIELD_UNTIL_SOFT(closer_quiet());
    bool quiet = closer_quiet();
    u64  waits = closer_now().room_waits;
    struct srv_rec rec; rec_take(&rec);
    if (quiet) {
        if (w.f) {
            struct dev9p_priv *p = (struct dev9p_priv *)w.f->aux;
            spin_lock(&p->wb_lock);
            staged = p->wb_len;
            spin_unlock(&p->wb_lock);
            frc = dev9p.fsync(w.f, 0);
            (void)wbc_fd_close(w.f);
        }
        g_rec_a.room_type = 0;
        wbc_end(&w);
    }

    TEST_ASSERT(opened && owed, "a staged file on a session with a close owed");
    TEST_ASSERT(queued, "and a job behind it that flushes the open");
    TEST_ASSERT(quiet, "the closer does not wait for the close it serves");
    TEST_EXPECT_EQ(waits, waits0, "nor for another");
    TEST_EXPECT_EQ((u64)rec.nroom_refused, 1ull, "the run was sent once, and refused");
    TEST_EXPECT_EQ((u64)staged, 0ull, "it is given up");
    TEST_EXPECT_EQ((u64)(s64)frc, (u64)(s64)-T_E_NOSPC, "and the next fsync says so");
}

// A ring's op has no thread to wait: behind such a close it is told to try
// again, and with none owed the server's ENOSPC is its answer.
void test_p9_closer_refused_ring_op_may_be_sent_again(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    bool opened = rr_open(RR_FSYNC), owed = false;
    struct Loom *l = opened ? loom_create(8, 16, false) : NULL;
    int  reg = -1, entered[3] = { -1, -1, -1 };
    s32  res[3] = { 1, 1, 1 };
    if (l) {
        spoor_ref(g_rr.f);                       // the table adopts this one
        rights_t rt = RIGHT_READ | RIGHT_WRITE;
        reg = loom_register_handles(l, &g_rr.f, &rt, 1);
        if (reg != 0) spoor_clunk(g_rr.f);
    }
    if (reg == 0) {
        struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
        struct loom_sqe *sqes = (struct loom_sqe *)(l->ring_kva + l->sqe_off);
        struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);
        u32 *sqa = (u32 *)(l->ring_kva + l->sq_array_off);
        for (u32 i = 0; i < 3; i++) {
            if (i == 0) owed = rr_owe(g_rr.a, P9_TFSYNC, /*for_good=*/false);
            if (i == 1) { rr_gate_open(); TEST_YIELD_UNTIL_SOFT(closer_quiet()); }
            if (i == 2) g_rec_a.room_after = 0xffffffffu;
            for (u32 k = 0; k < sizeof(sqes[0]); k++) ((u8 *)&sqes[i])[k] = 0;
            sqes[i].opcode     = LOOM_OP_FSYNC;
            sqes[i].handle_idx = 0;
            sqes[i].user_data  = 0x2140u + i;
            sqa[i] = i;
            __atomic_store_n(&h->sq_tail, i + 1u, __ATOMIC_RELEASE);
            entered[i] = loom_enter(l, /*to_submit=*/1, /*min_complete=*/i + 1u, 0);
            if (l->cq_tail >= i + 1u) res[i] = cqes[i].result;
        }
    }
    rr_gate_open();
    TEST_YIELD_UNTIL_SOFT(closer_quiet());
    u32 tries = g_rec_a.nroom;
    g_rec_a.room_type = 0;
    if (l) loom_unref(l);
    if (closer_quiet()) rr_end();

    TEST_ASSERT(opened && l && reg == 0 && owed, "a ring on a session with a close owed");
    for (u32 i = 0; i < 3; i++) TEST_EXPECT_EQ((u64)entered[i], 1ull, "one SQE consumed");
    TEST_EXPECT_EQ((u64)(s64)res[0], (u64)(s64)-T_E_AGAIN, "refused behind the close: try again");
    TEST_EXPECT_EQ((u64)(s64)res[1], 0ull, "sent again after it, the op succeeds");
    TEST_EXPECT_EQ((u64)(s64)res[2], (u64)(s64)-T_E_NOSPC, "refused with none owed: ENOSPC");
    TEST_EXPECT_EQ((u64)tries, 3ull, "each op was sent once");
}

// =============================================================================
// A session that only the image cache holds ends (ARCH 21.12 part 7). A program
// that was run from a mount leaves its image cached, and the image keeps its file
// open; the session's server may be waiting for its client to go, as the proxy of
// a home does at the logout. The end is asked for at whichever of the holders goes
// last, so each leg takes them in another order. The loopback sees its transport
// closed when the session is destroyed.
// =============================================================================

struct uh {
    struct uo      o;
    struct Burrow *b;        // the caller's handle on the image
    int            live0;
    bool           cached;
};

static bool uh_ended(void) { return __atomic_load_n(&fx_mq_a()->closed, __ATOMIC_ACQUIRE); }
static bool uh_kept(const struct uh *u) { return image_cache_live_count_for_test() == u->live0 + 1; }

// A session held by its root and one file, and the image of that file, registered and
// held by the caller.
static bool uh_open(struct uh *u) {
    image_cache_evict_idle_for_test();
    if (!uo_open(&u->o)) {
        uo_end(&u->o);
        u->o.a = NULL;
        return false;
    }
    __atomic_store_n(&u->o.a->client->cacheable, true, __ATOMIC_RELAXED);
    u->live0 = image_cache_live_count_for_test();
    spoor_ref(u->o.f);
    u->b = image_lookup_or_create(u->o.f, 0, PAGE_SIZE, /*exec=*/false,
                                  BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    if (!u->b) spoor_clunk(u->o.f);
    u->cached = u->b && uh_kept(u);
    if (u->b && !u->cached) burrow_unref(u->b);
    p9_attached_unref(u->o.a);                   // the construction reference
    return u->cached;
}

static void uh_drop(struct Spoor **c) {
    if (*c) spoor_clunk(*c);
    *c = NULL;
}

// Whatever a leg left, so that a failing one leaks no session into the next test.
static void uh_end(struct uh *u) {
    if (!u->o.a) return;
    uh_drop(&u->o.f);
    uh_drop(&u->o.root);
    image_cache_evict_idle_for_test();
    TEST_YIELD_UNTIL_SOFT(closer_quiet());
    if (uh_ended()) p9_mq_loopback_destroy(fx_mq_a());
    else            g_uo_abandoned = true;
}

void test_p9_closer_unheld_session_ends_at_a_close(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct uh u = {0};
    bool opened = uh_open(&u), idle = false, kept = false, on = false, ended = false, gone = false;
    if (opened) {
        burrow_unref(u.b);
        idle  = uh_kept(&u);                     // two holders: the entry stays
        uh_drop(&u.o.f);                         // handed over; the root still holds
        kept  = uh_kept(&u);
        on    = !uh_ended();
        uh_drop(&u.o.root);
        ended = uh_ended();
        gone  = image_cache_live_count_for_test() == u.live0;
    }
    uh_end(&u);
    TEST_ASSERT(opened, "a file of the session is mapped and cached");
    TEST_ASSERT(idle, "control: unmapped, with the session open, it stays cached");
    TEST_ASSERT(kept && on, "control: and with the file closed, while the root holds the session");
    TEST_ASSERT(gone, "the last holder's close has the cache let the image go");
    TEST_ASSERT(ended, "and the session ends");
}

void test_p9_closer_unheld_session_ends_at_a_hand_over(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct uh u = {0};
    bool opened = uh_open(&u), kept = false, on = false, ended = false, gone = false;
    u64 freed0 = 0, freed = 0;
    if (opened) {
        burrow_unref(u.b);
        uh_drop(&u.o.root);
        kept   = uh_kept(&u);
        on     = !uh_ended();
        freed0 = spoor_total_freed();
        uh_drop(&u.o.f);                         // the file's last reference is the last holder
        freed  = spoor_total_freed() - freed0;
        ended  = uh_ended();
        gone   = image_cache_live_count_for_test() == u.live0;
    }
    uh_end(&u);
    TEST_ASSERT(opened, "a file of the session is mapped and cached");
    TEST_ASSERT(kept && on, "control: an open file holds the session and its image");
    TEST_ASSERT(gone, "its close leaves the cache alone with the session, which lets it go");
    TEST_ASSERT(ended, "and the session ends");
    TEST_EXPECT_EQ(freed, 1ull, "with the file closed once");
}

// `deferred` as a teardown under the space's lock does it, else as vma_free does.
static void unheld_unmap_leg(bool deferred) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct uh u = {0};
    bool opened = uh_open(&u), kept = false, on = false, early = false, freed = true;
    bool ended = false, gone = false;
    if (opened) {
        burrow_acquire_mapping(u.b);
        burrow_unref(u.b);
        uh_drop(&u.o.f);
        uh_drop(&u.o.root);
        kept = uh_kept(&u);                      // nobody can open it, and a program runs in it
        on   = !uh_ended();
        if (deferred) {
            struct Burrow *owed =
                burrow_release_mapping_settled_deferred(u.b, NULL, false, false, NULL);
            early = uh_ended() || !uh_kept(&u);  // the release itself may not close a file
            freed = owed == NULL;                // it is handed back, alive
            burrow_free_deferred(owed);
        } else {
            freed = burrow_release_mapping_freed(u.b);
        }
        ended = uh_ended();
        gone  = image_cache_live_count_for_test() == u.live0;
    }
    uh_end(&u);
    TEST_ASSERT(opened, "a file of the session is mapped and cached");
    TEST_ASSERT(kept && on, "control: a mapped image keeps its session, with no other holder");
    TEST_ASSERT(!early, "the drop of the mapping closes nothing");
    TEST_ASSERT(!freed, "nor says that it freed the pages");
    TEST_ASSERT(gone, "then the cache lets the image go");
    TEST_ASSERT(ended, "and the session ends");
}
void test_p9_closer_unheld_session_ends_at_an_unmap(void) {
    unheld_unmap_leg(false);
    unheld_unmap_leg(true);
}

// An unmap of more than a piece gives most of it back after its hold, in pieces, and the
// image is among those: 300 mappings of a page stand before it.
static u32 g_uh_gaps;
static void uh_gap(struct AddrSpace *as, u64 at) { (void)as; if (at == 0) g_uh_gaps++; }

void test_p9_closer_unheld_session_ends_at_a_long_unmap(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    struct uh u = {0};
    bool opened = uh_open(&u), mapped = opened, kept = false, on = false, ended = false, gone = false;
    s64 va = 0, rc = -1;
    for (u32 i = 0; mapped && i < 300u; i++) {
        s64 at = sys_burrow_reserve_for_proc(p, PAGE_SIZE, i % 2 ? BURROW_PROT_READ
                                             : BURROW_PROT_READ | BURROW_PROT_WRITE, 0);
        if (i == 0) va = at;
        mapped = at > 0 && at == va + (s64)(i * PAGE_SIZE);
    }
    if (mapped) {
        spin_lock(&p->as->lock);
        mapped = burrow_map(p, u.b, (u64)va + 300u * PAGE_SIZE, PAGE_SIZE, VMA_PROT_READ) == 0;
        spin_unlock(&p->as->lock);
    }
    if (opened) burrow_unref(u.b);
    if (mapped) {
        uh_drop(&u.o.f);
        uh_drop(&u.o.root);
        kept      = uh_kept(&u);
        on        = !uh_ended();
        g_uh_gaps = 0;
        burrow_piece_pause_hook_for_test(uh_gap);
        rc = burrow_detach_range(p, (u64)va, 301u * PAGE_SIZE);
        burrow_piece_pause_hook_for_test(NULL);
        ended = uh_ended();
        gone  = image_cache_live_count_for_test() == u.live0;
    }
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    uh_end(&u);
    TEST_ASSERT(mapped, "a file of the session is mapped behind 300 mappings");
    TEST_ASSERT(kept && on, "control: a mapped image keeps its session, with no other holder");
    TEST_ASSERT(rc == 0 && g_uh_gaps == 1u, "one unmap takes all, the last 45 after its hold");
    TEST_ASSERT(gone, "the cache lets the image go");
    TEST_ASSERT(ended, "and the session ends");
}

// The poll pump thread, which holds a session whose server waits for a reader, is the last
// to leave it: files are closed at the end of its pass and not under the registry's lock.
void test_p9_closer_unheld_session_ends_behind_the_pump(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct uh u = {0};
    bool opened = uh_open(&u), held = false, on = false, ended = false;
    if (opened) {
        burrow_unref(u.b);
        TEST_YIELD_UNTIL_SOFT(dev9p_poll_parked_for_test());
        dev9p_poll_test_gc(DEV9P_POLL_MARK_HOLD);
        __atomic_store_n(&fx_mq_a()->starved, true, __ATOMIC_RELEASE);
        srvconn_count_starved_for_test(1);
        srvconn_ring_bell();
        TEST_YIELD_UNTIL_SOFT(dev9p_poll_gc_held_for_test());
        held = dev9p_poll_gc_held_for_test();
        uh_drop(&u.o.f);
        uh_drop(&u.o.root);
        on = !uh_ended() && uh_kept(&u);
        __atomic_store_n(&fx_mq_a()->starved, false, __ATOMIC_RELEASE);
        srvconn_count_starved_for_test(-1);
        dev9p_poll_test_gc(DEV9P_POLL_GC_RUN);
        TEST_YIELD_UNTIL_SOFT(uh_ended());
        ended = uh_ended() && image_cache_live_count_for_test() == u.live0;
    }
    uh_end(&u);
    TEST_ASSERT(opened, "a file of the session is mapped and cached");
    TEST_ASSERT(held, "premise: the pump thread stands before its hook on the session");
    TEST_ASSERT(on, "control: which holds it, and the image with it, past the last close");
    TEST_ASSERT(ended, "its end is the session's, and the image goes");
}

// An open leaves the session's holders once, at its hand-over, and not again when the cache
// gives it back: or a session somebody holds would count as one that nobody does.
void test_p9_closer_unheld_counts_an_open_once(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct uh u = {0};
    bool opened = uh_open(&u), said = true;
    int held0 = 0, held1 = 0, held2 = 0, closed = 0;
    if (opened) {
        burrow_unref(u.b);
        held0  = u.o.a->held;
        uh_drop(&u.o.f);
        held1  = u.o.a->held;
        closed = image_cache_reclaim_dev(dev9p.dc, u.o.a->client->spoor_devno);
        held2  = u.o.a->held;
        said   = dev9p.unheld(u.o.root);
    }
    uh_end(&u);
    TEST_ASSERT(opened, "a file of the session is mapped and cached");
    TEST_EXPECT_EQ(held0, 2, "the root and the file hold it");
    TEST_EXPECT_EQ(held1, 1, "handed over, the file does not");
    TEST_EXPECT_EQ(closed, 1, "the cache gives the file back");
    TEST_EXPECT_EQ(held2, 1, "which changes nothing for the root");
    TEST_ASSERT(!said, "the session is held");
}

// SYS_MMAP's order: the file closes under the call, which then finds no room for the map.
void test_p9_closer_unheld_session_ends_at_a_handle(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct uh u = {0};
    bool opened = uh_open(&u), on = false, ended = false;
    if (opened) {
        uh_drop(&u.o.f);
        uh_drop(&u.o.root);
        on = !uh_ended() && uh_kept(&u);
        burrow_unref(u.b);
        ended = uh_ended() && image_cache_live_count_for_test() == u.live0;
    }
    uh_end(&u);
    TEST_ASSERT(opened, "a file of the session is cached, and the caller holds its image");
    TEST_ASSERT(on, "control: which keeps the session");
    TEST_ASSERT(ended, "until its handle goes unmapped");
}

// A dying thread's close is the last: its Tclunk goes to a closer, whose entry holds the
// session until it is sent.
void test_p9_closer_unheld_session_ends_behind_a_closer(void) {
    TEST_ASSERT(closer_quiet(), "the pool is quiet at entry");
    struct uh u = {0};
    bool opened = uh_open(&u), on = false, started = false, ended = false;
    struct Spoor *g = NULL;
    if (opened) {
        burrow_unref(u.b);
        g = spoor_clone(u.o.root);
        const char *name = "other";
        struct Walkqid *w = g ? dev9p.walk(u.o.root, g, &name, 1) : NULL;
        if (w)      walkqid_free(w);
        else if (g) { g->aux = NULL; spoor_unref(g); g = NULL; }
    }
    if (g) {
        uh_drop(&u.o.f);
        uh_drop(&u.o.root);
        on = !uh_ended() && uh_kept(&u);
        g_t1_spoor = g;
        started = test_dying_start(&g_t1_dying, t1_drop, NULL, /*dead_now=*/true);
        if (started) {
            TEST_YIELD_UNTIL(test_dying_done(&g_t1_dying));
            test_dying_reap(&g_t1_dying);
        } else {
            spoor_clunk(g);
        }
        TEST_YIELD_UNTIL_SOFT(uh_ended());
        ended = uh_ended() && image_cache_live_count_for_test() == u.live0;
    }
    uh_end(&u);
    TEST_ASSERT(opened && g != NULL, "a cached file of the session, and another open one");
    TEST_ASSERT(on, "control: which holds it");
    TEST_ASSERT(started, "a dying thread");
    TEST_ASSERT(ended, "closes it: the closer's end is the session's");
}

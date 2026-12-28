// Who may read the terminal, and how a read of it waits (PTY-DESIGN 4.2,
// specs/pty_read.tla).
//
// Each reader is a thread of a job of its own; the terminal's server is a thread at
// the other end of a real connection, since a terminal is bound on a connection and a
// loopback session has none. The server keeps one typed line as ptyfs does and counts
// what it is asked: a read that would stand there with nothing to give (`plain`) is the
// defect, for the next line typed would go to it whoever is in the foreground by then.
//
//   tty_read.waits_for_readiness        a reader in front waits without taking, then reads
//   tty_read.from_behind_stops_the_job  the whole group, reported as 21; `bg` stops it
//                                       again; `fg` gives it what is queued
//   tty_read.stopped_wait_takes_nothing ^Z on a waiting reader leaves the shell its line
//   tty_read.resume_reaches_a_sleeper   a continue wakes a reader its stop never parked
//   tty_read.fg_beats_the_stop          who was behind a moment ago and is in front now
//                                       is neither stopped nor refused
//   tty_read.stop_beats_the_request     a read not yet at the terminal when its job stops
//                                       is asked for anew
//   tty_read.resume_marks_first         a continue leaves its mark before it lifts the stop
//   tty_read.a_handler_goes_first       a caught note ends the read before it stops again
//   tty_read.refused_when_nothing_stops ignored, masked, orphaned: EIO and no note
//   tty_read.caught                     a handler: EINTR; its own notes: the note and EIO
//   tty_read.asks_its_own_session       masters, other sessions, readiness requests: free
//   tty_read.nonblocking_open_file      O_NONBLOCK of the open file: EAGAIN, no wait
//   tty_read.loom                       one request cannot ask twice
//   tty_read.short_of_memory            a long read goes on with less; a message's cannot

#include "test.h"

#include <thylacine/9p_client.h>
#include <thylacine/9p_srvconn_transport.h>
#include <thylacine/9p_wire.h>
#include <thylacine/dev.h>
#include <thylacine/dev9p.h>
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/loom.h>
#include <thylacine/notes.h>
#include <thylacine/poll.h>
#include <thylacine/proc.h>
#include <thylacine/pts.h>
#include <thylacine/sched.h>
#include <thylacine/spoor.h>
#include <thylacine/srvconn.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vivarium.h>

#include "../../arch/arm64/uaccess.h"
#include "../../mm/slub.h"

#define TT_MASTER 1u
#define TT_SLAVE  0x10u     // the first name test_p9_handshake_reply walks to
#define TT_PAD    0xfeu     // no 9P message: takes room in the ring, has no answer

struct tt;
struct tt_reader {
    struct Proc  *p;
    struct Spoor *sp;
    u64           off;
    bool          masks;    // the thread masks the tty family before it reads
    bool          verdict;  // it has just been told that it is behind, and acts on that
    int           tid;
    bool          unwound;  // the read has ended for a caught note, which is
    u32           claim;    //   this thread's to deliver
    u32           state;    // 1 in the read, 2 back from it (RELEASE)
    long          rc;
    volatile bool exited;
    u8            buf[16];
};

struct tt {
    struct p9_client            client;
    struct p9_srvconn_transport transport;
    struct SrvConn             *cn;
    struct Proc                *server;     // who minted the terminal
    struct Proc                *shell;      // the session's leader
    struct Spoor               *root, *slave;
    struct Thread              *thread;     // the server's
    s64                         id;
    u32                         ops0;
    bool                        transport_up, client_up;
    volatile bool               exited;
    struct tt_reader            r;
    struct Proc                *mate;       // a second member of the reader's group

    // The server's, under `busy`, whose holder may sleep.
    bool                        busy;
    u8                          line[32];
    u32                         held;       // bytes typed and not read
    bool                        hup;
    bool                        armed;      // a readiness request is held
    u16                         arm_tag, arm_mask;
    bool                        stands;     // a read that waits is held, as ptyfs held it
    u16                         read_tag;
    u32                         read_count;
    u32                         asks;       // reads that do not wait
    u32                         plain;      // reads that would
    u32                         arms;
    u32                         taken;      // frames off the ring, the one in hand too
    u8                          recv_buf[8192];
};

static void tt_lock(struct tt *f) {
    while (__atomic_exchange_n(&f->busy, true, __ATOMIC_ACQUIRE)) sched();
}
static void tt_unlock(struct tt *f) { __atomic_store_n(&f->busy, false, __ATOMIC_RELEASE); }
static u32 tt_seen(const u32 *n) { return __atomic_load_n(n, __ATOMIC_ACQUIRE); }
static void tt_count(u32 *n) { __atomic_fetch_add(n, 1u, __ATOMIC_RELEASE); }

static void tt_send(struct tt *f, u8 type, u16 tag, const u8 *body, u32 n) {
    u8 r[P9_HDR_LEN + 4 + sizeof(f->line)];
    (void)test_p9_header_reply(r, sizeof(r), type, tag);
    r[0] = (u8)(P9_HDR_LEN + n);
    for (u32 i = 0; i < n; i++) r[P9_HDR_LEN + i] = body[i];
    (void)srvconn_server_send(f->cn, r, (long)(P9_HDR_LEN + n));
}
static void tt_rread(struct tt *f, u16 tag, const u8 *bytes, u32 n) {
    u8 body[4 + sizeof(f->line)] = { (u8)n };
    for (u32 i = 0; i < n; i++) body[4 + i] = bytes[i];
    tt_send(f, P9_RREAD, tag, body, 4 + n);
}
static u16 tt_level(const struct tt *f, u16 mask) {
    return (u16)(((f->held ? POLLIN : 0) | (f->hup ? POLLIN | POLLHUP : 0)) & (mask | POLLERR | POLLHUP));
}
static void tt_revents(struct tt *f, u16 tag, u16 rv) {
    const u8 le[4] = { (u8)rv, (u8)(rv >> 8), 0, 0 };
    tt_rread(f, tag, le, 4);
}

static u32 tt_le32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static void tt_give(struct tt *f, u16 tag, u32 count) {
    const u32 n = f->held < count ? f->held : count;
    tt_rread(f, tag, f->line, n);
    for (u32 i = n; i < f->held; i++) f->line[i - n] = f->line[i];
    __atomic_store_n(&f->held, f->held - n, __ATOMIC_RELEASE);
}

static void tt_read_asked(struct tt *f, u16 tag, u64 off, u32 count) {
    if (off >= P9_DATA_ASK && (off & P9_DATA_READY)) {
        const u16 mask = (u16)(off & P9_POLL_MASK), rv = tt_level(f, mask);
        if (!(off & P9_POLL_SNAPSHOT)) {
            tt_count(&f->arms);
            if (rv == 0) { f->arm_tag = tag; f->arm_mask = mask; __atomic_store_n(&f->armed, true, __ATOMIC_RELEASE); return; }
        }
        tt_revents(f, tag, rv);
        return;
    }
    const bool nowait = off >= P9_DATA_ASK && (off & P9_DATA_NOWAIT);
    tt_count(nowait ? &f->asks : &f->plain);
    const u8 again[4] = { T_E_AGAIN };
    if (f->held != 0 || f->hup) tt_give(f, tag, count);
    else if (nowait)            tt_send(f, P9_RLERROR, tag, again, 4);
    else { f->stands = true; f->read_tag = tag; f->read_count = count; }
}

static void tt_answer(struct tt *f, const u8 *req, u32 size) {
    const u8  type = req[4];
    const u16 tag  = (u16)(req[5] | ((u16)req[6] << 8));
    u8 r[64];
    switch (type) {
    case P9_TVERSION: case P9_TATTACH: case P9_TWALK: {
        int n = test_p9_handshake_reply(req, size, type, tag, r, sizeof(r));
        if (n > 0) (void)srvconn_server_send(f->cn, r, n);
        return;
    }
    case P9_TLOPEN: {
        const u8 qid[P9_QID_LEN + 4] = { P9_QTFILE | P9_QTPOLL, 0, 0, 0, 0, TT_SLAVE };
        tt_send(f, P9_RLOPEN, tag, qid, sizeof(qid));
        return;
    }
    case P9_TREAD:
        tt_read_asked(f, tag, (u64)tt_le32(req + 11) | ((u64)tt_le32(req + 15) << 32), tt_le32(req + 19));
        return;
    case P9_TFLUSH:
        if (f->armed && f->arm_tag == (u16)(req[7] | ((u16)req[8] << 8)))
            __atomic_store_n(&f->armed, false, __ATOMIC_RELEASE);
        if (f->stands && f->read_tag == (u16)(req[7] | ((u16)req[8] << 8))) f->stands = false;
        tt_send(f, P9_RFLUSH, tag, NULL, 0);
        return;
    case P9_TCLUNK:
        tt_send(f, P9_RCLUNK, tag, NULL, 0);
        return;
    case TT_PAD:
        return;
    default: {
        const u8 nosys[4] = { T_E_OPNOTSUPP };
        tt_send(f, P9_RLERROR, tag, nosys, 4);
        return;
    }
    }
}

static void tt_serve(void *arg) {
    struct tt *f = arg;
    u8 req[256];
    for (;;) {
        u32 got = 0, want = P9_HDR_LEN;
        while (got < want) {
            long n = srvconn_server_recv_blocking(f->cn, req + got, (long)(want - got));
            if (n <= 0) goto out;
            got += (u32)n;
            if (got == P9_HDR_LEN && want == P9_HDR_LEN) want = tt_le32(req);
            if (want < P9_HDR_LEN || want > sizeof(req)) goto out;
        }
        tt_count(&f->taken);
        tt_lock(f);
        tt_answer(f, req, want);
        tt_unlock(f);
    }
out:
    test_kthread_park_terminal(&f->exited);
}

// Typed bytes and a hang-up answer what is held: a read that stands there before
// anything else, whoever sent it.
static void tt_tell(struct tt *f) {
    if (f->stands && (f->held != 0 || f->hup)) { f->stands = false; tt_give(f, f->read_tag, f->read_count); }
    const u16 rv = tt_level(f, f->arm_mask);
    if (!f->armed || rv == 0) return;
    __atomic_store_n(&f->armed, false, __ATOMIC_RELEASE);
    tt_revents(f, f->arm_tag, rv);
}
static void tt_type(struct tt *f, const char *s) {
    tt_lock(f);
    u32 n = f->held;
    for (; *s && n < sizeof(f->line); s++) f->line[n++] = (u8)*s;
    __atomic_store_n(&f->held, n, __ATOMIC_RELEASE);
    tt_tell(f);
    tt_unlock(f);
}
static void tt_hangup(struct tt *f) {
    tt_lock(f);
    f->hup = true;
    tt_tell(f);
    tt_unlock(f);
}

static const char *tt_up(struct tt *f) {
    f->ops0 = dev9p_poll_op_count_for_test();
    if (!(f->server = proc_alloc())) return "no server Proc";
    if (!(f->shell = proc_alloc()))  return "no shell Proc";
    proc_test_link(f->shell);
    f->cn = srvconn_create(proc_stripes(f->server), f->server->pid, PRINCIPAL_INVALID, false, 0,
                           PRINCIPAL_INVALID, SRVCONN_MSIZE);
    if (!f->cn) return "no connection";
    if (!(f->thread = test_kthread_create_with_arg(tt_serve, f))) return "no server thread";
    ready(f->thread);
    if (p9_srvconn_transport_init(&f->transport, f->cn) != 0) return "no transport";
    f->transport_up = true;
    if (p9_client_init(&f->client, 0, 8192, p9_srvconn_transport_ops(&f->transport),
                       f->recv_buf, sizeof(f->recv_buf)) != 0) return "no client";
    f->client_up = true;
    const u8 name[] = { '/' };
    if (p9_client_handshake(&f->client, name, 1, name, 1, 0) != 0) return "no handshake";
    if (!(f->root = dev9p_attach_client(&f->client, 0)))           return "no root";
    if (!(f->slave = spoor_clone(f->root)))                        return "no clone";
    const char *leaf = "0";
    struct Walkqid *w = dev9p.walk(f->root, f->slave, &leaf, 1);
    if (!w) return "no walk";
    walkqid_free(w);
    if (!dev9p.open(f->slave, 0)) return "no open";
    if (f->slave->qid.path != TT_SLAVE || !(f->slave->qid.type & QTPOLL)) return "not the slave's file";
    f->id = pts_mint(f->server, f->cn, TT_MASTER);
    if (f->id <= 0)                                                     return "no terminal";
    if (pts_bind_slave(f->server, f->cn, TT_SLAVE, (u64)f->id) != 0)    return "no slave binding";
    if (pts_tty_acquire(f->shell, f->cn, TT_SLAVE) != 0)                return "the session has no terminal";
    return NULL;
}

static void tt_drop(struct Proc **pp) {
    struct Proc *p = *pp;
    if (!p) return;
    *pp = NULL;
    proc_test_unlink(p);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

static bool tt_returned(const struct tt_reader *r) {
    return __atomic_load_n(&r->state, __ATOMIC_ACQUIRE) == 2u;
}

// Ends the reader whatever holds it: the terminal goes, so nobody asks about it, a
// stopped job is continued, and the line reads as ended.
static bool tt_reader_down(struct tt *f) {
    struct tt_reader *r = &f->r;
    if (r->tid != 0) {
        (void)proc_job_cont_pgrp(r->p->pgid);
        TEST_YIELD_UNTIL_SOFT(tt_returned(r));
        if (!tt_returned(r)) return false;
        test_thread_join_reaped(r->p, r->tid, &r->exited);
        if (!__atomic_load_n(&r->exited, __ATOMIC_ACQUIRE)) return false;
        r->tid = 0;
    }
    tt_drop(&r->p);
    if (f->mate) f->mate->threads = NULL;     // a static, which outlives the Proc
    tt_drop(&f->mate);
    return true;
}

// False, with everything left standing, when a thread still uses it.
static bool tt_down(struct tt *f) {
    if (f->id > 0) (void)pts_free(f->server, (u64)f->id);
    if (f->thread) tt_hangup(f);
    if (!tt_reader_down(f)) return false;
    if (f->slave) spoor_clunk(f->slave);
    if (f->root)  spoor_clunk(f->root);
    TEST_YIELD_UNTIL_SOFT(dev9p_poll_snap_count_for_test() == 0 &&
                          dev9p_poll_op_count_for_test() == f->ops0 && dev9p_poll_parked_for_test());
    if (f->client_up) { (void)p9_client_close(&f->client); p9_client_destroy(&f->client); }
    if (f->transport_up) p9_srvconn_transport_destroy(&f->transport);
    if (f->cn) srvconn_teardown(f->cn);
    if (f->thread && !test_kthread_join_free(f->thread, &f->exited)) return false;
    if (f->cn) srvconn_unref(f->cn);
    tt_drop(&f->shell);
    if (f->server) { f->server->state = PROC_STATE_ZOMBIE; proc_free(f->server); }
    return true;
}

// One terminal a case. NULL, or what went wrong first.
static const char *tt_run(const char *(*body)(struct tt *f)) {
    struct tt *f = kmalloc(sizeof(*f), KP_ZERO);
    if (!f) return "no memory for the terminal";
    const char *why = tt_up(f);
    if (!why) why = body(f);
    if (!tt_down(f)) return why ? why : "a thread of the case never came back";
    kfree(f);
    return why;
}
#define TT_CASE(body) do { const char *_why = tt_run(body); TEST_ASSERT(_why == NULL, _why); } while (0)
#define TT(c, why)      do { if (!(c)) return (why); } while (0)
#define TT_SOON(c, why) do { TEST_YIELD_UNTIL_SOFT(c); if (!(c)) return (why); } while (0)

// A job of the shell's session: a group of its own, which the shell anchors. Without
// the anchor nobody could continue it, and it is orphaned.
static bool tt_job(struct tt *f, bool anchored) {
    struct Proc *p = proc_alloc();
    if (!p) return false;
    p->state = PROC_STATE_ALIVE;
    p->sid   = (u32)f->shell->pid;
    p->pgid  = (u32)p->pid;
    if (anchored) proc_test_link_child(f->shell, p); else proc_test_link(p);
    f->r.p  = p;
    f->r.sp = f->slave;
    return true;
}
static bool tt_foreground(struct tt *f, const struct Proc *p) {
    return pts_tty_set_fg(f->shell, f->cn, TT_SLAVE, p->pgid) == 0;
}
static bool tt_continue(struct tt *f) {
    return pts_tty_cont(f->shell, f->cn, TT_SLAVE, f->r.p->pgid) >= 1;
}
static u32 tt_notes(struct Proc *p, const char *name) {
    struct NoteQueue *q = p->notes;
    u32 found = 0;
    spin_lock(&q->lock);
    for (u32 n = 0, i = q->head; n < q->count; n++, i = (i + 1) % NOTE_RING_SLOTS) {
        const char *a = q->ring[i].name, *b = name;
        while (*a && *a == *b) { a++; b++; }
        if (*a == *b) found++;
    }
    spin_unlock(&q->lock);
    return found;
}

static void tt_read_entry(void *arg) {
    struct tt_reader *r = arg;
    if (r->masks) current_thread()->note_mask |= 1ull << NOTE_BIT_TTY;
    __atomic_store_n(&r->state, 1u, __ATOMIC_RELEASE);
    current_thread()->note_interruptible = true;    // the dispatcher, for a read of a terminal
    r->rc = r->verdict ? proc_job_read_behind(current_thread(), r->sp)
                       : dev9p.read(r->sp, r->buf, (long)sizeof(r->buf), (s64)r->off);
    current_thread()->note_interruptible = false;
    r->unwound = current_thread()->note_call_unwound;
    r->claim   = current_thread()->note_claim;
    __atomic_store_n(&r->state, 2u, __ATOMIC_RELEASE);
    test_thread_park_terminal(&r->exited);
}
static bool tt_start(struct tt *f) {
    struct Thread *t = thread_create_with_arg(f->r.p, tt_read_entry, &f->r);
    if (!t) return false;
    f->r.tid = t->tid;
    ready(t);
    return true;
}
// Asleep on the terminal's readiness after its nth question, not inside a request.
static bool tt_waits(struct tt *f, u32 asks) {
    return tt_seen(&f->asks) == asks && __atomic_load_n(&f->armed, __ATOMIC_ACQUIRE) &&
           test_thread_sleeping(f->r.p, f->r.tid) && !test_thread_view(f->r.p, f->r.tid).on_debug_rendez;
}
static bool tt_stopped(struct tt *f) {
    return test_thread_view(f->r.p, f->r.tid).on_debug_rendez &&
           __atomic_load_n(&f->r.p->job_stop_req, __ATOMIC_ACQUIRE) != 0;
}
static bool tt_got(const struct tt *f, const char *s) {
    long n = 0;
    for (; s[n]; n++) if (f->r.buf[n] != (u8)s[n]) return false;
    return f->r.rc == n;
}

// ---------------------------------------------------------------------------
// In front
// ---------------------------------------------------------------------------
static const char *tt_front_waits(struct tt *f) {
    TT(tt_job(f, true) && tt_foreground(f, f->r.p) && tt_start(f), "the reader's set-up");
    TT_SOON(tt_waits(f, 1), "a reader in front of an empty line sleeps on its readiness");
    TT(tt_seen(&f->plain) == 0, "and no read stands at the server");
    tt_type(f, "ls\n");
    TT_SOON(tt_returned(&f->r), "a typed line ends the wait");
    TT(tt_got(f, "ls\n"), "and the read brings it");
    TT(tt_seen(&f->asks) == 2 && tt_seen(&f->plain) == 0, "asked for twice, neither time a read that waits");
    return NULL;
}
static const char *tt_front_ready(struct tt *f) {
    tt_type(f, "ls\n");
    TT(tt_job(f, true) && tt_foreground(f, f->r.p) && tt_start(f), "the reader's set-up");
    TT_SOON(tt_returned(&f->r), "a line that is there is read");
    TT(tt_got(f, "ls\n"), "whole");
    TT(tt_seen(&f->asks) == 1 && tt_seen(&f->arms) == 0 && tt_seen(&f->plain) == 0, "with one request");
    return NULL;
}
static const char *tt_front_nowait(struct tt *f) {
    f->r.off = P9_DATA_ASK | P9_DATA_NOWAIT;
    TT(tt_job(f, true) && tt_foreground(f, f->r.p) && tt_start(f), "the reader's set-up");
    TT_SOON(tt_returned(&f->r), "a caller that will not wait");
    TT(f->r.rc == -T_E_AGAIN, "is told EAGAIN");
    TT(tt_seen(&f->arms) == 0, "and nothing was waited for");
    return NULL;
}
static const char *tt_front_hangup(struct tt *f) {
    TT(tt_job(f, true) && tt_foreground(f, f->r.p) && tt_start(f), "the reader's set-up");
    TT_SOON(tt_waits(f, 1), "premise: the reader waits");
    tt_hangup(f);
    TT_SOON(tt_returned(&f->r), "the hang-up ends the wait");
    TT(f->r.rc == 0, "as the end of input");
    return NULL;
}
void test_tty_read_waits_for_readiness(void) {
    TT_CASE(tt_front_waits);
    TT_CASE(tt_front_ready);
    TT_CASE(tt_front_nowait);
    TT_CASE(tt_front_hangup);
}

// ---------------------------------------------------------------------------
// From behind: the job stops
// ---------------------------------------------------------------------------
static struct Thread g_tt_mate;     // zeroed: an unmasked thread that sleeps on nothing

static bool tt_job_with_mate(struct tt *f, u64 mask) {
    if (!tt_job(f, true) || !(f->mate = proc_alloc())) return false;
    f->mate->state      = PROC_STATE_ALIVE;
    f->mate->sid        = f->r.p->sid;
    f->mate->pgid       = f->r.p->pgid;
    g_tt_mate.magic     = THREAD_MAGIC;
    g_tt_mate.note_mask = mask;
    f->mate->threads    = &g_tt_mate;
    proc_test_link_child(f->shell, f->mate);
    return true;
}

static const char *tt_behind_stops(struct tt *f) {
    TT(tt_job_with_mate(f, 0), "the job, with a second member");
    tt_type(f, "ls\n");
    TT(tt_foreground(f, f->shell) && tt_start(f), "the shell in front, the reader behind");
    TT_SOON(tt_stopped(f), "a read from behind stops its reader");
    TT(f->r.p->stop_report == NOTE_SIG_TTIN, "reported as SIGTTIN");
    TT(f->mate->job_stop_req != 0 && f->mate->stop_report == NOTE_SIG_TTIN, "and the whole group with it");
    TT(tt_notes(f->r.p, NOTE_NAME_TTY_TTIN) == 0, "the stop consumed the note");
    TT(tt_seen(&f->asks) == 0 && tt_seen(&f->plain) == 0 && tt_seen(&f->held) == 3, "nothing was asked of the terminal");

    f->r.p->stop_report = 0;
    TT(tt_continue(f), "`bg` continues it");
    TT_SOON(f->r.p->stop_report == NOTE_SIG_TTIN && tt_stopped(f), "and it stops at the same question");
    TT(tt_seen(&f->asks) == 0 && tt_seen(&f->held) == 3, "again with nothing taken");

    TT(tt_foreground(f, f->r.p) && tt_continue(f), "`fg` continues it in front");
    TT_SOON(tt_returned(&f->r), "and the read goes on");
    TT(tt_got(f, "ls\n"), "with what the shell had not read");
    TT(tt_seen(&f->plain) == 0, "and never as a read that waits");
    return NULL;
}
static const char *tt_behind_nowait(struct tt *f) {
    f->r.off = P9_DATA_ASK | P9_DATA_NOWAIT;
    TT(tt_job(f, true) && tt_foreground(f, f->shell) && tt_start(f), "the reader's set-up");
    TT_SOON(tt_stopped(f), "a caller that will not wait is stopped too");
    TT(tt_seen(&f->asks) == 0, "before it asks");
    return NULL;
}
// The second member's only thread masks the class when the fan asks, and has let it in by the
// time the note is queued, as a wait with a mask of its own does (specs/pty_stop_post.tla).
static struct tt *g_tt_opens;
static bool g_tt_opened;
static void tt_mate_opens(struct Proc *q, bool posted) {
    if (!posted || !g_tt_opens || q != g_tt_opens->mate) return;
    if (g_tt_opened) g_tt_mate.note_mask = 0;
}
static void tt_opens_set(struct Thread *t) {    // on the reader, whose fan it is
    if (g_tt_opens && t->proc == g_tt_opens->r.p) proc_test_set_job_stop_window(tt_mate_opens);
}
static const char *tt_mate(struct tt *f, bool opens) {
    TT(tt_job_with_mate(f, 1ull << NOTE_BIT_TTY), "the job, with a member that masks the class");
    TT(tt_foreground(f, f->shell), "the shell in front");
    g_tt_opened = opens;
    g_tt_opens  = f;
    proc_job_hooks_for_test(NULL, tt_opens_set);
    bool started = tt_start(f);
    TEST_YIELD_UNTIL_SOFT(tt_stopped(f));
    proc_job_hooks_for_test(NULL, NULL);
    proc_test_set_job_stop_window(NULL);
    g_tt_opens = NULL;
    g_tt_mate.note_mask = 0;
    TT(started && tt_stopped(f), "the reader stops");
    if (!opens) {
        TT(f->mate->job_stop_req == 0 && tt_notes(f->mate, NOTE_NAME_TTY_TTIN) == 1,
           "control: a member that masks the class runs on, and has the note");
        return NULL;
    }
    TT(f->mate->job_stop_req != 0, "a member that let the class in meanwhile sleeps over the stop");
    TT(f->mate->stop_report == NOTE_SIG_TTIN, "its stop is reported as another");
    TT(tt_notes(f->mate, NOTE_NAME_TTY_TTIN) == 0, "the stop left its note");
    return NULL;
}
static const char *tt_mate_masks(struct tt *f) { return tt_mate(f, false); }
static const char *tt_mate_lets_it_in(struct tt *f) { return tt_mate(f, true); }
void test_tty_read_from_behind_asks_again(void) {
    TT_CASE(tt_mate_masks);
    TT_CASE(tt_mate_lets_it_in);
}

void test_tty_read_from_behind_stops_the_job(void) {
    TT_CASE(tt_behind_stops);
    TT_CASE(tt_behind_nowait);
}

// ---------------------------------------------------------------------------
// Stopped while it waits
// ---------------------------------------------------------------------------
static const char *tt_stopped_wait(struct tt *f) {
    TT(tt_job(f, true) && tt_foreground(f, f->r.p) && tt_start(f), "the reader's set-up");
    TT_SOON(tt_waits(f, 1), "premise: the reader waits");
    TT(pts_tty_signal(f->server, (u64)f->id, TTY_SIG_TSTP) == 1, "^Z");
    TT_SOON(tt_stopped(f), "stops it");
    TT(f->r.p->stop_report == NOTE_SIG_TSTP, "reported as the suspend key's");
    TT(tt_foreground(f, f->shell), "the shell takes the terminal back");
    tt_type(f, "ls\n");
    for (u32 i = 0; i < 64; i++) sched();
    TT(tt_seen(&f->held) == 3 && tt_seen(&f->asks) == 1 && tt_seen(&f->plain) == 0,
       "a line typed at the shell stays the shell's");
    tt_lock(f);                                   // the shell reads it
    __atomic_store_n(&f->held, 0u, __ATOMIC_RELEASE);
    tt_unlock(f);
    TT(tt_foreground(f, f->r.p) && tt_continue(f), "`fg`");
    TT_SOON(tt_waits(f, 2), "the reader asks again and waits again");
    tt_type(f, "x\n");
    TT_SOON(tt_returned(&f->r), "and has the next line");
    TT(tt_got(f, "x\n"), "alone");
    TT(tt_seen(&f->plain) == 0, "and never as a read that waits");
    return NULL;
}
void test_tty_read_stopped_wait_takes_nothing(void) { TT_CASE(tt_stopped_wait); }

// A stop wakes its sleepers; one that is back in its sleep before it looked is not
// parked when the continue comes. Set by hand here: the stop is raised with no wake.
static const char *tt_resume_reaches(struct tt *f) {
    TT(tt_job(f, true) && tt_foreground(f, f->r.p) && tt_start(f), "the reader's set-up");
    TT_SOON(tt_waits(f, 1), "premise: the reader waits");
    __atomic_store_n(&f->r.p->job_stop_req, 1u, __ATOMIC_RELEASE);
    TT(tt_foreground(f, f->shell), "the shell takes the terminal back");
    TT(tt_waits(f, 1), "premise: it has not looked");
    TT(tt_continue(f), "`bg`");
    TT_SOON(f->r.p->stop_report == NOTE_SIG_TTIN && tt_stopped(f), "the reader asks who is in front, and stops");
    TT(tt_seen(&f->asks) == 1 && tt_seen(&f->plain) == 0, "having asked the terminal nothing");
    return NULL;
}
void test_tty_read_resume_reaches_a_sleeper(void) { TT_CASE(tt_resume_reaches); }

// The reader has found itself behind, and `fg` puts its job in front before it acts on
// that. The job was not stopped, so the continue of `fg` did nothing, and no other comes.
static const char *tt_acts_in_front(struct tt *f) {
    f->r.verdict = true;
    TT(tt_foreground(f, f->r.p) && tt_start(f), "the reader's set-up");
    TT_SOON(tt_returned(&f->r) || tt_stopped(f), "the reader acts");
    TT(tt_returned(&f->r) && f->r.rc == 0, "by asking again");
    TT(f->r.p->job_stop_req == 0 && f->r.p->stop_report == 0, "nothing stopped");
    TT(tt_notes(f->r.p, NOTE_NAME_TTY_TTIN) == 0, "and nobody was told of a read from behind");
    return NULL;
}
static const char *tt_front_default(struct tt *f) {
    TT(tt_job(f, true), "a job");
    return tt_acts_in_front(f);
}
static const char *tt_front_masked(struct tt *f) {
    TT(tt_job(f, true), "a job");
    f->r.masks = true;
    return tt_acts_in_front(f);
}
static const char *tt_front_handler(struct tt *f) {
    TT(tt_job(f, true), "a job");
    f->r.p->handler_va = 0x4000u;
    return tt_acts_in_front(f);
}
// The same by the read itself: `fg` comes after its question and before the lock.
static struct tt *g_tt_moved;
static void tt_fg_comes(struct Thread *t) {
    struct tt *f = g_tt_moved;
    if (f && t->proc == f->r.p) (void)tt_foreground(f, f->r.p);
}
static const char *tt_front_by_then(struct tt *f) {
    TT(tt_job(f, true) && tt_foreground(f, f->shell), "the shell in front, the reader behind");
    g_tt_moved = f;
    proc_job_hooks_for_test(NULL, tt_fg_comes);
    bool started = tt_start(f);
    TEST_YIELD_UNTIL_SOFT(tt_waits(f, 1) || tt_stopped(f));
    proc_job_hooks_for_test(NULL, NULL);
    g_tt_moved = NULL;
    TT(started && !tt_stopped(f), "a reader that `fg` has put in front does not stop");
    TT(tt_waits(f, 1) && f->r.p->stop_report == 0, "it asks the terminal, and waits there");
    return NULL;
}
void test_tty_read_fg_beats_the_stop(void) {
    TT_CASE(tt_front_by_then);
    TT_CASE(tt_front_default);
    TT_CASE(tt_front_masked);
    TT_CASE(tt_front_handler);
}

// Leaves the ring to the server with no room for a read. The caller holds the server's
// lock, so the server takes one frame more and stands there.
static bool tt_fill(struct tt *f) {
    u8 pad[P9_HDR_LEN + 64] = { 0 };
    const u32 taken = tt_seen(&f->taken);
    (void)test_p9_header_reply(pad, sizeof(pad), TT_PAD, 0);
    pad[0] = (u8)sizeof(pad);
    if (srvconn_client_send_frame(f->cn, pad, (long)sizeof(pad)) != (long)sizeof(pad)) return false;
    TEST_YIELD_UNTIL_SOFT(tt_seen(&f->taken) == taken + 1u);
    if (tt_seen(&f->taken) != taken + 1u) return false;
    while (srvconn_client_send_frame(f->cn, pad, (long)sizeof(pad)) == (long)sizeof(pad)) { }
    pad[0] = P9_HDR_LEN;
    while (srvconn_client_send_frame(f->cn, pad, P9_HDR_LEN) == P9_HDR_LEN) { }
    return true;
}
// ^Z, the shell takes the terminal back, and `bg`, all while the read cannot be sent.
static const char *tt_stop_unsent(struct tt *f) {
    TT(tt_start(f), "the reader");
    TT_SOON(test_thread_sleeping(f->r.p, f->r.tid), "premise: the read waits to be sent");
    TT(pts_tty_signal(f->server, (u64)f->id, TTY_SIG_TSTP) == 1, "^Z");
    TT_SOON(tt_stopped(f), "stops it");
    f->r.p->stop_report = 0;
    TT(tt_foreground(f, f->shell) && tt_continue(f), "`bg`");
    return NULL;
}
static const char *tt_line_is_whole(struct tt *f) {
    TT_SOON(tt_returned(&f->r) || (f->r.p->stop_report == NOTE_SIG_TTIN && tt_stopped(f)), "the reader goes on");
    TT(!tt_returned(&f->r), "and stops as one that reads from behind");
    TT_SOON(__atomic_load_n(&f->cn->c2s.count, __ATOMIC_ACQUIRE) == 0, "the server has heard everything");
    TT(tt_seen(&f->asks) == 0 && tt_seen(&f->plain) == 0 && tt_seen(&f->held) == 3, "and the shell's line is the shell's");
    return NULL;
}
static const char *tt_no_room(struct tt *f) {
    tt_type(f, "ls\n");
    TT(tt_job(f, true) && tt_foreground(f, f->r.p), "a job in front");
    tt_lock(f);
    const char *why = tt_fill(f) ? tt_stop_unsent(f) : "premise: a full ring";
    tt_unlock(f);
    return why ? why : tt_line_is_whole(f);
}
static const char *tt_no_tag(struct tt *f) {
    tt_type(f, "ls\n");
    TT(tt_job(f, true) && tt_foreground(f, f->r.p), "a job in front");
    const u32 most = f->client.session.ops_max;
    f->client.session.ops_max = 0;
    const char *why = tt_stop_unsent(f);
    f->client.session.ops_max = most;
    return why ? why : tt_line_is_whole(f);
}
// Stopped and continued before the thread that waits to send has looked. Set by hand:
// the stop is raised with no wake.
static const char *tt_stop_unseen(struct tt *f) {
    tt_type(f, "ls\n");
    TT(tt_job(f, true) && tt_foreground(f, f->r.p), "a job in front");
    const char *why = NULL;
    tt_lock(f);
    if (!tt_fill(f) || !tt_start(f)) why = "premise: a full ring, and the reader";
    TEST_YIELD_UNTIL_SOFT(why || test_thread_sleeping(f->r.p, f->r.tid));
    if (!why && !test_thread_sleeping(f->r.p, f->r.tid)) why = "premise: the read waits to be sent";
    if (!why) {
        __atomic_store_n(&f->r.p->job_stop_req, 1u, __ATOMIC_RELEASE);
        if (!tt_foreground(f, f->shell) || !tt_continue(f)) why = "the shell takes the terminal, and `bg`";
    }
    tt_unlock(f);
    return why ? why : tt_line_is_whole(f);
}
// Room comes while the stop is on. By hand again: the server drains the ring, and that wakes the
// thread, which finds room and a stop.
static const char *tt_room_in_the_stop(struct tt *f) {
    tt_type(f, "ls\n");
    TT(tt_job(f, true) && tt_foreground(f, f->r.p), "a job in front");
    const char *why = NULL;
    tt_lock(f);
    if (!tt_fill(f) || !tt_start(f)) why = "premise: a full ring, and the reader";
    TEST_YIELD_UNTIL_SOFT(why || test_thread_sleeping(f->r.p, f->r.tid));
    if (!why && !test_thread_sleeping(f->r.p, f->r.tid)) why = "premise: the read waits to be sent";
    if (!why) __atomic_store_n(&f->r.p->job_stop_req, 1u, __ATOMIC_RELEASE);
    tt_unlock(f);
    if (why) return why;
    TT_SOON(tt_returned(&f->r) || tt_stopped(f), "room wakes it");
    TT(tt_stopped(f), "and it stops with the read unsent");
    TT_SOON(__atomic_load_n(&f->cn->c2s.count, __ATOMIC_ACQUIRE) == 0, "the server has heard everything");
    TT(tt_seen(&f->asks) == 0 && tt_seen(&f->held) == 3, "and was asked nothing");
    f->r.p->stop_report = 0;
    TT(tt_foreground(f, f->shell) && tt_continue(f), "`bg`");
    return tt_line_is_whole(f);
}
static const char *tt_stopped_first(struct tt *f) {
    tt_type(f, "ls\n");
    TT(tt_job(f, true) && tt_foreground(f, f->r.p), "a job in front");
    __atomic_store_n(&f->r.p->job_stop_req, 1u, __ATOMIC_RELEASE);   // ^Z, before its thread comes to the read
    TT(tt_start(f), "the reader");
    TT_SOON(tt_returned(&f->r) || tt_stopped(f), "comes to the read");
    TT(tt_stopped(f), "and stops at it");
    f->r.p->stop_report = 0;
    TT(tt_foreground(f, f->shell) && tt_continue(f), "`bg`");
    return tt_line_is_whole(f);
}
void test_tty_read_stop_beats_the_request(void) {
    TT_CASE(tt_no_room);
    TT_CASE(tt_no_tag);
    TT_CASE(tt_stop_unseen);
    TT_CASE(tt_room_in_the_stop);
    TT_CASE(tt_stopped_first);
}

// A thread that asks between a resume's two stores has to see one of them.
static struct { struct Proc *p; u32 windows, blind; } g_tt_between;
static void tt_between(struct Proc *m) {
    if (m != g_tt_between.p) return;
    g_tt_between.windows++;
    for (struct Thread *t = m->threads; t; t = t->next_in_proc)
        if (!proc_stop_requested(m) && !__atomic_load_n(&t->job_continued, __ATOMIC_ACQUIRE)) g_tt_between.blind++;
}
static const char *tt_marks_first(struct tt *f) {
    TT(tt_job(f, true) && tt_foreground(f, f->r.p) && tt_start(f), "the reader's set-up");
    TT_SOON(tt_waits(f, 1), "premise: the reader waits, and has cleared its mark");
    TT(pts_tty_signal(f->server, (u64)f->id, TTY_SIG_TSTP) == 1, "^Z");
    TT_SOON(tt_stopped(f), "stops it");
    g_tt_between.p = f->r.p;
    g_tt_between.windows = g_tt_between.blind = 0;
    proc_job_hooks_for_test(tt_between, NULL);
    bool went = tt_continue(f);
    proc_job_hooks_for_test(NULL, NULL);
    TT(went && g_tt_between.windows == 1u, "one resume");
    TT(g_tt_between.blind == 0u, "in which the stop or the mark is there to be seen");
    return NULL;
}
void test_tty_read_resume_marks_first(void) { TT_CASE(tt_marks_first); }

// ---------------------------------------------------------------------------
// From behind, and nothing would stop it
// ---------------------------------------------------------------------------
static bool tt_linux_for(struct Proc *p, enum viv_signote which, u64 handler) {
    const struct viv_ksigaction act = { .handler = handler };
    p->sigtab = (struct viv_sigtab *)kzalloc(sizeof(struct viv_sigtab), 0);   // proc_free frees it
    if (!p->sigtab || !viv_sigtab_set(p->sigtab, which, &act)) return false;
    p->phenotype = PHENO_LINUX;
    return true;
}
static bool tt_linux(struct Proc *p, u64 handler) { return tt_linux_for(p, VIV_SIGNOTE_TTY_TTIN, handler); }
// The read fails with `rc`, the Proc is not stopped, `notes` of the note are queued,
// and the terminal was asked for nothing.
static const char *tt_fails(struct tt *f, long rc, u32 notes) {
    tt_type(f, "ls\n");
    TT(tt_foreground(f, f->shell) && tt_start(f), "the shell in front, the reader behind");
    TT_SOON(tt_returned(&f->r), "the read comes back");
    TT(f->r.rc == rc, "with the error this disposition has");
    TT(f->r.p->job_stop_req == 0 && f->r.p->stop_report == 0, "nothing stopped");
    TT(tt_notes(f->r.p, NOTE_NAME_TTY_TTIN) == notes, "the notes this disposition has");
    TT(tt_seen(&f->asks) == 0 && tt_seen(&f->plain) == 0 && tt_seen(&f->held) == 3, "and the line is whole");
    return NULL;
}
static const char *tt_ignored(struct tt *f) {
    TT(tt_job(f, true) && tt_linux(f->r.p, VIV_SIG_IGN), "a job that ignores SIGTTIN");
    return tt_fails(f, -T_E_IO, 0);
}
static const char *tt_masked(struct tt *f) {
    TT(tt_job(f, true), "a job");
    f->r.masks = true;
    return tt_fails(f, -T_E_IO, 0);
}
static const char *tt_orphaned(struct tt *f) {
    TT(tt_job(f, false), "a job nobody could continue");
    return tt_fails(f, -T_E_IO, 0);
}
void test_tty_read_refused_when_nothing_stops(void) {
    TT_CASE(tt_ignored);
    TT_CASE(tt_masked);
    TT_CASE(tt_orphaned);
}

static const char *tt_handler(struct tt *f) {
    TT(tt_job(f, true), "a job");
    f->r.p->handler_va = 0x4000u;
    return tt_fails(f, -T_E_INTR, 1);
}
static const char *tt_linux_handler(struct tt *f) {
    TT(tt_job(f, true) && tt_linux(f->r.p, 0x4000u), "a job that handles SIGTTIN");
    return tt_fails(f, -T_E_INTR, 1);
}
static const char *tt_own_notes(struct tt *f) {
    TT(tt_job(f, true), "a job");
    notes_mark_self_managing(f->r.p);
    return tt_fails(f, -T_E_IO, 1);
}
void test_tty_read_caught(void) {
    TT_CASE(tt_handler);
    TT_CASE(tt_linux_handler);
    TT_CASE(tt_own_notes);
}

// `kill %1` on a stopped job whose program handles SIGTERM: the note, then the continue. The read
// has to end for the handler, and not stop the job again with the note still queued.
static const char *tt_ends_for_a_handler(struct tt *f, u32 asks) {
    TT(notes_post(f->r.p, "term", 0u, NULL, true) == 0, "the note");
    for (u32 i = 0; i < 64; i++) sched();
    TT(tt_stopped(f) && !tt_returned(&f->r), "does not end the stop");
    f->r.p->stop_report = 0;
    TT(tt_continue(f), "the continue does");
    TT_SOON(tt_returned(&f->r) || f->r.p->stop_report != 0, "the reader goes on");
    TT(tt_returned(&f->r) && f->r.rc == -T_E_INTR, "and makes way for the handler");
    TT(f->r.unwound && f->r.claim != 0u, "which this thread runs, and the call can start again after it");
    TT(f->r.p->job_stop_req == 0 && f->r.p->stop_report == 0, "without another stop");
    TT(tt_notes(f->r.p, NOTE_NAME_TTY_TTIN) == 0 && tt_seen(&f->asks) == asks, "or another question");
    return NULL;
}
static const char *tt_handler_behind(struct tt *f) {
    TT(tt_job(f, true) && tt_linux_for(f->r.p, VIV_SIGNOTE_TERM, 0x4000u), "a job that handles SIGTERM");
    TT(tt_foreground(f, f->shell) && tt_start(f), "the shell in front, the reader behind");
    TT_SOON(tt_stopped(f), "premise: it stops");
    return tt_ends_for_a_handler(f, 0);
}
static const char *tt_handler_waiting(struct tt *f) {
    TT(tt_job(f, true) && tt_linux_for(f->r.p, VIV_SIGNOTE_TERM, 0x4000u), "a job that handles SIGTERM");
    TT(tt_foreground(f, f->r.p) && tt_start(f), "in front");
    TT_SOON(tt_waits(f, 1), "premise: the reader waits");
    TT(pts_tty_signal(f->server, (u64)f->id, TTY_SIG_TSTP) == 1, "^Z");
    TT_SOON(tt_stopped(f), "stops it");
    TT(tt_foreground(f, f->shell), "the shell takes the terminal back");
    return tt_ends_for_a_handler(f, 1);
}
void test_tty_read_a_handler_goes_first(void) {
    TT_CASE(tt_handler_behind);
    TT_CASE(tt_handler_waiting);
}

// ---------------------------------------------------------------------------
// Who is asked at all
// ---------------------------------------------------------------------------
static const char *tt_who(struct tt *f) {
    TT(tt_job(f, true), "a job");
    struct Proc *p = f->r.p;
    TT(tt_foreground(f, p) && pts_reader_of(p, f->slave) == PTS_READ_FRONT, "the foreground group is in front");
    TT(pts_reader_of(f->shell, f->slave) == PTS_READ_BEHIND, "the shell that gave it the terminal is behind");
    TT(tt_foreground(f, f->shell) && pts_reader_of(p, f->slave) == PTS_READ_BEHIND, "and the other way round");
    TT(pts_reader_of(NULL, f->slave) == PTS_READ_BEHIND, "nobody at all is behind");
    TT(pts_reader_of(f->server, f->slave) == PTS_READ_FREE, "another session is not asked");
    f->slave->qid.path = TT_MASTER;
    enum pts_reader master = pts_reader_of(p, f->slave);
    f->slave->qid.path = 0x99;
    enum pts_reader other = pts_reader_of(p, f->slave);
    f->slave->qid.path = TT_SLAVE;
    TT(master == PTS_READ_FREE, "nor is a reader of the master's side");
    TT(other == PTS_READ_FREE, "nor of a file that is no terminal");
    TT(pts_free(f->server, (u64)f->id) == 0, "the terminal goes");
    f->id = 0;
    TT(pts_reader_of(p, f->slave) == PTS_READ_FREE, "and with it the question");
    return NULL;
}
static const char *tt_other_session(struct tt *f) {
    TT(tt_job(f, true) && tt_foreground(f, f->shell), "a job");
    f->r.p->sid = (u32)f->r.p->pid;
    tt_type(f, "ls\n");
    TT(tt_start(f), "a reader of another session");
    TT_SOON(tt_returned(&f->r), "reads");
    TT(tt_got(f, "ls\n") && tt_seen(&f->plain) == 1 && tt_seen(&f->asks) == 0, "with the request it always made");
    return NULL;
}
static const char *tt_readiness_from_behind(struct tt *f) {
    f->r.off = P9_DATA_READY | P9_DATA_ASK | P9_POLL_SNAPSHOT | POLLIN;
    tt_type(f, "ls\n");
    TT(tt_job(f, true) && tt_foreground(f, f->shell) && tt_start(f), "the reader's set-up");
    TT_SOON(tt_returned(&f->r), "a readiness request from behind is answered");
    TT(f->r.rc == 4 && f->r.buf[0] == POLLIN && f->r.p->job_stop_req == 0, "and stops nobody");
    TT(tt_seen(&f->held) == 3, "and takes nothing");
    return NULL;
}
// O_NONBLOCK is kept with the open file, and the caller's own offset says nothing: the
// kernel tells the server, for a reader of the session and for one of another.
static const char *tt_file_that_never_waits(struct tt *f, bool other) {
    spoor_flag_set(f->slave, CNONBLOCK);
    TT(tt_job(f, true) && tt_foreground(f, f->r.p), "the job");
    if (other) f->r.p->sid = (u32)f->r.p->pid;
    TT(tt_start(f), "the reader");
    TT_SOON(tt_returned(&f->r), "a read of an empty line comes back");
    TT(f->r.rc == -T_E_AGAIN, "with EAGAIN");
    TT(tt_seen(&f->asks) == 1 && tt_seen(&f->plain) == 0 && tt_seen(&f->arms) == 0, "after one question that does not wait");
    return NULL;
}
static const char *tt_file_front(struct tt *f)  { return tt_file_that_never_waits(f, false); }
static const char *tt_file_other(struct tt *f)  { return tt_file_that_never_waits(f, true); }
static const char *tt_file_has_a_line(struct tt *f) {
    spoor_flag_set(f->slave, CNONBLOCK);
    tt_type(f, "ls\n");
    TT(tt_job(f, true) && tt_foreground(f, f->r.p) && tt_start(f), "the reader's set-up");
    TT_SOON(tt_returned(&f->r), "a line that is there");
    TT(tt_got(f, "ls\n"), "is read by it like any other");
    return NULL;
}
void test_tty_read_nonblocking_open_file(void) {
    TT_CASE(tt_file_front);
    TT_CASE(tt_file_other);
    TT_CASE(tt_file_has_a_line);
}
void test_tty_read_asks_its_own_session(void) {
    TT_CASE(tt_who);
    TT_CASE(tt_other_session);
    TT_CASE(tt_readiness_from_behind);
}

// ---------------------------------------------------------------------------
// Loom
// ---------------------------------------------------------------------------
static s32 tt_loom_read(struct Loom *l, u64 off) {
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_sqe *q      = (struct loom_sqe *)(l->ring_kva + l->sqe_off);
    struct loom_cqe *c      = (struct loom_cqe *)(l->ring_kva + l->cqe_off);
    const u32 at = l->sq_head & (l->sq_entries - 1u), done = l->cq_tail;
    q[at] = (struct loom_sqe){ .opcode = LOOM_OP_READ, .offset = off, .len = 8 };
    ((u32 *)(l->ring_kva + l->sq_array_off))[at] = at;
    __atomic_store_n(&h->sq_tail, l->sq_head + 1u, __ATOMIC_RELEASE);
    if (loom_enter(l, 1, 1, 0) != 1 || l->cq_tail != done + 1u) return 0x7fffffff;
    s32 rc = c[done & (l->cq_entries - 1u)].result;
    __atomic_store_n(&h->cq_head, done + 1u, __ATOMIC_RELEASE);
    return rc;
}
static const char *tt_loom(struct tt *f) {
    TT(tt_job(f, true), "a job");
    struct Proc *p = f->r.p;
    struct loom_params kp;
    hidx_t fd = -1;
    TT(sys_loom_setup_for_proc(p, 8, 0, &kp, &fd) == 0, "its ring");
    struct Handle h;
    TT(handle_get(p, fd, &h) == 0, "the ring's object");
    struct Loom *l = (struct Loom *)h.obj;
    handle_put(&h);                               // p's table holds it
    s64 va = sys_burrow_attach_for_proc(p, PAGE_SIZE);
    struct loom_buf_reg b = { .va = (u64)va, .len = PAGE_SIZE };
    TT(va > 0 && sys_loom_register_buffers_for_proc(p, fd, &b, 1) == 0, "its buffer");
    struct Spoor *sp = f->slave;
    const rights_t rd = RIGHT_READ;
    spoor_ref(sp);
    if (loom_register_handles(l, &sp, &rd, 1) != 0) { spoor_clunk(sp); return "its file"; }

    const u64 now = P9_DATA_ASK | P9_DATA_NOWAIT;
    tt_type(f, "ls\n");
    TT(tt_foreground(f, p), "in front");
    TT(tt_loom_read(l, 0) == -T_E_INVAL, "a read that could wait is refused");
    TT(tt_foreground(f, f->shell), "behind");
    TT(tt_loom_read(l, now) == -T_E_IO, "one that could not is refused too");
    TT(tt_seen(&f->asks) == 0 && tt_seen(&f->plain) == 0 && tt_seen(&f->held) == 3, "neither reached the terminal");
    TT(p->job_stop_req == 0 && tt_notes(p, NOTE_NAME_TTY_TTIN) == 0, "and a ring stops nobody");
    TT(tt_loom_read(l, P9_DATA_READY | P9_DATA_ASK | P9_POLL_SNAPSHOT | POLLIN) == 4, "a readiness request goes");
    TT(tt_foreground(f, p) && tt_loom_read(l, now) == 3, "control: in front, the line is read");
    TT(tt_loom_read(l, now) == -T_E_AGAIN, "and then there is none");
    p->sid = (u32)p->pid;
    tt_type(f, "x\n");
    TT(tt_loom_read(l, 0) == 2 && tt_seen(&f->plain) == 1, "control: another session's read is as it was");
    return NULL;
}
void test_tty_read_loom(void) { TT_CASE(tt_loom); }

// ---------------------------------------------------------------------------
// No room to stage a long read in: past the bounce budget, and past what the Proc's
// calls may hold. The same call on a file that carries the mark and is no terminal is
// the control: its bytes may be one datagram.
// ---------------------------------------------------------------------------
#define TT_LONG (4u * PAGE_SIZE)
static struct {
    struct Proc *p;
    hidx_t       fd;
    u64          va;
    s64          message, line;
    u8           got[3];
    bool         there;
} g_tt_long;

static long tt_long_reads(void *arg) {
    struct tt *f    = arg;
    struct Proc *p  = g_tt_long.p;
    const u32 whole = p->page_budget;
    g_tt_long.there = test_user_pages_in(g_tt_long.va, TT_LONG);
    p->bounce_bytes = PROC_BOUNCE_MAX;
    p->page_budget  = 1u;
    f->slave->qid.path = 0x99;
    g_tt_long.message  = sys_read_staged(p, g_tt_long.fd, g_tt_long.va, TT_LONG, false, 0);
    f->slave->qid.path = TT_SLAVE;
    g_tt_long.line     = sys_read_staged(p, g_tt_long.fd, g_tt_long.va, TT_LONG, false, 0);
    p->page_budget  = whole;
    p->bounce_bytes = 0;
    g_tt_long.there = g_tt_long.there && uaccess_copy_in(g_tt_long.got, g_tt_long.va, 3) == 0;
    return 0;
}
static const char *tt_short_of_memory(struct tt *f) {
    for (size_t i = 0; i < sizeof(g_tt_long); i++) ((u8 *)&g_tt_long)[i] = 0;
    struct Proc *p = g_tt_long.p = test_caught_proc(/*linux_pheno=*/false);
    TT(p, "a Proc");
    spoor_ref(f->slave);
    g_tt_long.fd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, f->slave);
    if (g_tt_long.fd < 0) spoor_clunk(f->slave);
    g_tt_long.va = g_tt_long.fd >= 0 ? test_user_pages(p, TT_LONG) : 0;
    tt_type(f, "ls\n");
    struct test_caught_leg leg = test_caught_run(g_tt_long.va ? p : NULL, tt_long_reads, NULL, NULL, f, false);
    test_caught_proc_free(p, &leg);
    TT(leg.joined && g_tt_long.there, "the terminal, pages and a thread on them");
    TT(g_tt_long.message == -T_E_NOMEM, "control: a message's read is refused, for there is no room");
    TT(g_tt_long.line == 3 && g_tt_long.got[0] == 'l' && g_tt_long.got[2] == '\n', "the terminal's brings the line");
    return NULL;
}
void test_tty_read_short_of_memory(void) { TT_CASE(tt_short_of_memory); }

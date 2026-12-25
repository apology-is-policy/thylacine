// A mount finds its service again by name (docs/NET-SUPERVISION-DESIGN.md; specs/srv_again.tla).
//
// The server is a kernel thread: it accepts on the posted name, answers Tversion, Tattach, a
// zero-element Twalk and Tclunk, and ends when its service is tombstoned. sa_kill is a server's
// death as the kernel sees it: the name first, then the connections it had accepted.

#include "test.h"

#include <thylacine/9p_attach.h>
#include <thylacine/9p_client.h>
#include <thylacine/9p_wire.h>
#include <thylacine/dev.h>
#include <thylacine/dev9p.h>
#include <thylacine/devsrv.h>
#include <thylacine/errno.h>
#include <thylacine/poll.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/spoor.h>
#include <thylacine/srvconn.h>
#include <thylacine/stalk.h>
#include <thylacine/territory.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

#include "../../arch/arm64/timer.h"

#define SA_NAME   "sagain"
#define SA_CONNS  4u
#define SA_QROOT  0x5a5aull
#define SA_SLACK  (2ull * 1000ull * 1000ull * 1000ull)

struct sa_srv {
    struct Proc            *proc;
    struct SrvService      *svc;
    struct Thread          *t;
    struct SrvConn *volatile cn[SA_CONNS];
    volatile u32            taken;      // connections accepted
    volatile bool           mute;       // take them and answer nothing
    volatile bool           exited;
};
struct sa_walk {
    struct Spoor  *src;
    struct Spoor  *volatile got;
    volatile int   why;
    volatile u64   t0, t1;
    volatile bool  done, exited;
    struct Thread *t;
};
static struct sa_srv  g_sa_s[2];
static struct sa_walk g_sa_w[2];

static void sa_put(u8 *b, u64 v, u32 n) { for (u32 i = 0; i < n; i++) b[i] = (u8)(v >> (8u * i)); }

static bool sa_read(struct SrvConn *cn, u8 *b, u32 n) {
    for (u32 have = 0; have < n;) {
        long r = srvconn_server_recv_blocking(cn, b + have, (long)(n - have));
        if (r <= 0) return false;
        have += (u32)r;
    }
    return true;
}

static void sa_serve(struct sa_srv *s, struct SrvConn *cn) {
    u8 q[256], a[32];
    while (sa_read(cn, q, 7)) {
        u32 size = (u32)q[0] | (u32)q[1] << 8 | (u32)q[2] << 16 | (u32)q[3] << 24;
        if (size < 7u || size > sizeof(q) || !sa_read(cn, q + 7, size - 7u)) return;
        while (s->mute && srvconn_is_live(cn)) sched();
        u32 n = 7;
        a[5] = q[5]; a[6] = q[6];
        a[4] = (u8)(q[4] + 1u);
        if (q[4] == P9_TVERSION) {
            for (u32 i = 7; i < 11; i++) a[i] = q[i];
            sa_put(a + 11, 8, 2);
            for (u32 i = 0; i < 8; i++) a[13 + i] = (u8)"9P2000.L"[i];
            n = 21;
        } else if (q[4] == P9_TATTACH) {
            a[7] = P9_QTDIR; sa_put(a + 8, 0, 4); sa_put(a + 12, SA_QROOT, 8);
            n = 20;
        } else if (q[4] == P9_TWALK) {
            sa_put(a + 7, 0, 2);
            n = 9;
        }
        sa_put(a, n, 4);
        if (srvconn_server_send_blocking(cn, a, (long)n) != (long)n) return;
    }
}

static void sa_server(void *arg) {
    struct sa_srv *s = arg;
    struct SrvConn *cn;
    while (s->taken < SA_CONNS && (cn = srv_accept_blocking(s->svc, proc_stripes(s->proc)))) {
        s->cn[s->taken] = cn;
        __atomic_store_n(&s->taken, s->taken + 1u, __ATOMIC_RELEASE);
        sa_serve(s, cn);
    }
    test_kthread_park_terminal(&s->exited);
}

static bool sa_post_as(struct sa_srv *s, u32 principal, bool mute) {
    *s = (struct sa_srv){ .mute = mute };
    s->proc = proc_alloc();
    if (!s->proc) return false;
    s->proc->principal_id = principal;
    proc_mark_may_post_service(s->proc);
    struct Spoor *root = devsrv_attach_registry(srv_boot_registry());
    int h = root ? devsrv_post_listener(s->proc, root, SA_NAME, 6, SRV_MODE_9P, false, false, false) : -1;
    if (root) spoor_clunk(root);
    s->svc = h >= 0 ? srv_lookup_in(srv_boot_registry(), SA_NAME, 6) : NULL;
    s->t = s->svc ? test_kthread_create_with_arg(sa_server, s) : NULL;
    if (s->t) ready(s->t);
    return s->t != NULL;
}
static bool sa_post(struct sa_srv *s) { return sa_post_as(s, PRINCIPAL_SYSTEM, false); }

static void sa_tombstone(struct sa_srv *s) { if (s->proc) srv_proc_exit_notify(s->proc); }

static bool sa_bury(struct sa_srv *s) {
    for (u32 i = 0; i < SA_CONNS; i++) if (s->cn[i]) srvconn_teardown(s->cn[i]);
    bool gone = true;
    if (s->t) {
        TEST_YIELD_UNTIL_SOFT(s->exited);
        gone = s->exited && test_kthread_join_free(s->t, &s->exited);
    }
    if (!gone) return false;            // a thread that never exited keeps what it may touch
    for (u32 i = 0; i < SA_CONNS; i++) if (s->cn[i]) { srvconn_unref(s->cn[i]); s->cn[i] = NULL; }
    if (s->proc) { s->proc->state = PROC_STATE_ZOMBIE; proc_free(s->proc); s->proc = NULL; }
    s->t = NULL;
    return true;
}
static bool sa_kill(struct sa_srv *s) { sa_tombstone(s); return sa_bury(s); }

// A session made by opening the name for `who`, as joey makes /net's.
static struct Spoor *sa_open(struct Proc *who) {
    struct Spoor *root = devsrv_attach_registry(srv_boot_registry());
    struct Spoor *leaf = root ? spoor_clone(root) : NULL;
    const char *names[1] = { SA_NAME };
    struct Walkqid *w = leaf ? devsrv.walk(root, leaf, names, 1) : NULL;
    struct Spoor *got = NULL;
    if (w) { walkqid_free(w); got = devsrv_open_connect(who, leaf, 0); }
    if (leaf) spoor_clunk(leaf);
    if (root) spoor_clunk(root);
    return got;
}

static void sa_walker(void *arg) {
    struct sa_walk *w = arg;
    int why = -1;
    w->t0  = timer_now_ns();
    w->got = w->src->dev->again(w->src, &why);
    w->t1  = timer_now_ns();
    w->why = why;
    __atomic_store_n(&w->done, true, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&w->exited);
}
static bool sa_go(struct sa_walk *w, struct Spoor *src) {
    *w = (struct sa_walk){ .src = src };
    w->t = test_kthread_create_with_arg(sa_walker, w);
    if (w->t) ready(w->t);
    return w->t != NULL;
}
static bool sa_back(struct sa_walk *w) {
    if (!w->t) return true;
    u64 until = timer_now_ns() + SRVCONN_HANDSHAKE_DEADLINE_NS + SA_SLACK;
    while (!w->exited && timer_now_ns() < until) sched();
    return w->exited && test_kthread_join_free(w->t, &w->exited);
}

static u32 g_sa_rows;
static bool sa_count(const char *l, int id, u32 m, u32 o, u32 s, const struct p9_client_ctl *c, void *a) {
    (void)l; (void)id; (void)m; (void)o; (void)s; (void)c; (void)a;
    g_sa_rows++;
    return true;
}
static u32 sa_sessions(void) { g_sa_rows = 0; p9_attached_ctl_iterate(sa_count, NULL); return g_sa_rows; }

static struct Proc *sa_maker(void) {
    struct Proc *p = proc_alloc();
    if (p) { p->principal_id = 4242u; p->territory = p->territory ? p->territory : territory_alloc(); }
    return p;
}
static void sa_maker_ends(struct Proc *p) { if (p) { p->state = PROC_STATE_ZOMBIE; proc_free(p); } }

// ---- a path through the mount goes into the new server's tree -----------------------------------
void test_srv_again_a_path_finds_the_new_server(void) {
    srv_registry_reset();
    u32 rows0 = sa_sessions();
    struct sa_srv *a = &g_sa_s[0], *b = &g_sa_s[1];
    struct Proc *who = sa_maker();
    bool up = who && who->territory && sa_post(a);
    struct Spoor *root = up ? sa_open(who) : NULL;
    struct Spoor *mp = spoor_alloc(&devnone), *none = NULL, *now = NULL, *more = NULL;
    if (mp) mp->qid.path = 0x5a01u;
    bool mounted = root && mp && mount(who->territory, root, mp, MNOEXEC) == 0;

    bool dead = up && sa_kill(a);
    int  rc_none = mounted ? stalk_cross_mounts(who, mp, &none, NULL, NULL) : 7;
    bool again   = dead && sa_post(b);
    int  rc_now  = mounted && again ? stalk_cross_mounts(who, mp, &now, NULL, NULL) : 7;
    int  rc_more = now ? stalk_cross_mounts(who, mp, &more, NULL, NULL) : 7;

    struct SrvConn *cn = b->cn[0];
    u32  taken    = b->taken;
    bool fresh    = now && root && now->devno != root->devno && now->qid.path == SA_QROOT;
    bool same     = now && more && now->devno == more->devno;
    bool as_maker = cn && cn->peer_principal == 4242u && cn->peer_pid == who->pid &&
                    !cn->peer_console;
    bool covered  = now && mount_noexec_covers(who->territory, now->dc, now->devno);
    bool old_too  = now && mount_noexec_covers_file(who->territory, root);
    bool old_dead = root && root->dev->lends && !root->dev->lends(root);

    if (none) spoor_clunk(none);
    if (now)  spoor_clunk(now);
    if (more) spoor_clunk(more);
    if (mounted) unmount(who->territory, mp);
    if (root) spoor_clunk(root);
    if (mp)   spoor_clunk(mp);
    bool buried = sa_kill(b);
    sa_maker_ends(who);
    u32 rows1 = sa_sessions();
    srv_registry_reset();

    TEST_ASSERT(up && mounted, "premise: a posted service, its session mounted");
    TEST_ASSERT(dead && buried, "the servers' threads ended");
    TEST_ASSERT(rc_none == -1 && !none, "no service: the crossing fails, as it does today");
    TEST_ASSERT(again, "premise: the name posted again");
    TEST_ASSERT(rc_now == 0 && now, "the next path crosses into the new server's tree");
    TEST_ASSERT(fresh, "which is another device instance");
    TEST_ASSERT(rc_more == 0 && same, "and so does the one after it, into the same");
    TEST_EXPECT_EQ((u64)taken, 1ull, "over one connection");
    TEST_ASSERT(as_maker, "made for whom the mount was made, without the console");
    TEST_ASSERT(covered, "the entry's MNOEXEC covers the new tree");
    TEST_ASSERT(old_too, "and still a file of the old one");
    TEST_ASSERT(old_dead, "whose session stays dead");
    TEST_EXPECT_EQ((u64)rows1, (u64)rows0, "no session is left behind");
}

// ---- two at once make one session ----------------------------------------------------------------
void test_srv_again_two_paths_make_one_session(void) {
    srv_registry_reset();
    u32 rows0 = sa_sessions();
    struct sa_srv *a = &g_sa_s[0], *b = &g_sa_s[1];
    struct sa_walk *v = &g_sa_w[0], *w = &g_sa_w[1];
    *v = *w = (struct sa_walk){0};
    struct Proc *who = sa_maker();
    bool up = who && sa_post(a);
    struct Spoor *root = up ? sa_open(who) : NULL;
    bool dead = up && sa_kill(a);
    bool post = root && dead && sa_post_as(b, PRINCIPAL_SYSTEM, /*mute=*/true);
    bool go = post && sa_go(v, root);
    if (go) TEST_YIELD_UNTIL_SOFT(b->taken == 1u && v->t->state == THREAD_SLEEPING);
    bool go2 = go && sa_go(w, root);
    if (go2) TEST_YIELD_UNTIL_SOFT(w->t->state == THREAD_SLEEPING);
    bool both_wait = go2 && !v->done && !w->done;
    b->mute = false;
    bool back = sa_back(v) && sa_back(w);
    u32  taken = b->taken;
    bool one = v->got && w->got && v->got->devno == w->got->devno;
    if (v->got) spoor_clunk(v->got);
    if (w->got) spoor_clunk(w->got);
    if (root) spoor_clunk(root);
    bool buried = sa_kill(b);
    sa_maker_ends(who);
    u32 rows1 = sa_sessions();
    srv_registry_reset();
    TEST_ASSERT(up && post, "premise: a dead session and the name posted again");
    TEST_ASSERT(both_wait, "premise: one opens the name while the other waits");
    TEST_ASSERT(back && buried, "every thread ended");
    TEST_ASSERT(one, "both are given the same session");
    TEST_EXPECT_EQ((u64)taken, 1ull, "over one connection");
    TEST_EXPECT_EQ((u64)rows1, (u64)rows0, "no session is left behind");
}

// ---- the opener's server dies under it: the one who waited opens in its turn ---------------------
void test_srv_again_a_lost_opening_passes_the_turn(void) {
    srv_registry_reset();
    struct sa_srv *a = &g_sa_s[0], *b = &g_sa_s[1];
    static struct sa_srv g_sa_third;
    struct sa_srv *c = &g_sa_third;
    *c = (struct sa_srv){0};
    struct sa_walk *v = &g_sa_w[0], *w = &g_sa_w[1];
    *v = *w = (struct sa_walk){0};
    struct Proc *who = sa_maker();
    bool up = who && sa_post(a);
    struct Spoor *root = up ? sa_open(who) : NULL;
    bool dead = up && sa_kill(a);
    bool post = root && dead && sa_post_as(b, PRINCIPAL_SYSTEM, /*mute=*/true);
    bool go = post && sa_go(v, root);
    if (go) TEST_YIELD_UNTIL_SOFT(b->taken == 1u && v->t->state == THREAD_SLEEPING);
    bool go2 = go && sa_go(w, root);
    if (go2) TEST_YIELD_UNTIL_SOFT(w->t->state == THREAD_SLEEPING);
    bool both_wait = go2 && !v->done && !w->done;
    // The name first, and posted anew before the opener learns of its loss.
    sa_tombstone(b);
    bool third  = both_wait && sa_post(c);
    bool buried = sa_bury(b);
    bool back   = sa_back(v) && sa_back(w);
    bool lost   = !v->got && v->why == 0;
    bool found  = w->got != NULL;
    u64  took   = w->t1 - w->t0;
    if (v->got) spoor_clunk(v->got);
    if (w->got) spoor_clunk(w->got);
    if (root) spoor_clunk(root);
    bool buried_c = sa_kill(c);
    sa_maker_ends(who);
    srv_registry_reset();
    TEST_ASSERT(up && post, "premise: a dead session and the name posted again");
    TEST_ASSERT(both_wait && third, "premise: one opens, one waits, and the name has a third server");
    TEST_ASSERT(back && buried && buried_c, "every thread ended");
    TEST_ASSERT(lost, "the opener's path fails as a dead mount's does");
    TEST_ASSERT(found, "the one who waited is not told so: it opens the name itself");
    TEST_ASSERT(took < SRVCONN_HANDSHAKE_DEADLINE_NS, "and did not wait for a time limit");
}

// ---- a server that never answers costs its time limit once ----------------------------------------
void test_srv_again_a_time_limit_is_sat_through_once(void) {
    srv_registry_reset();
    struct sa_srv *a = &g_sa_s[0], *b = &g_sa_s[1];
    struct sa_walk *v = &g_sa_w[0], *w = &g_sa_w[1];
    *v = *w = (struct sa_walk){0};
    struct Proc *who = sa_maker();
    bool up = who && sa_post(a);
    struct Spoor *root = up ? sa_open(who) : NULL;
    bool dead = up && sa_kill(a);
    bool post = root && dead && sa_post_as(b, PRINCIPAL_SYSTEM, /*mute=*/true);
    bool go = post && sa_go(v, root);
    if (go) TEST_YIELD_UNTIL_SOFT(b->taken == 1u && v->t->state == THREAD_SLEEPING);
    bool go2 = go && sa_go(w, root);
    if (go2) TEST_YIELD_UNTIL_SOFT(w->t->state == THREAD_SLEEPING);
    bool both_wait = go2 && !v->done && !w->done;
    bool back = sa_back(v) && sa_back(w);
    u32  taken = b->taken;
    u64  took = w->t1 - v->t0;
    bool none = !v->got && !w->got && v->why == 0 && w->why == 0;
    if (v->got) spoor_clunk(v->got);
    if (w->got) spoor_clunk(w->got);
    if (root) spoor_clunk(root);
    bool buried = sa_kill(b);
    sa_maker_ends(who);
    srv_registry_reset();
    TEST_ASSERT(up && post && both_wait, "premise: one opens the name of a mute server, one waits");
    TEST_ASSERT(back && buried, "every thread ended");
    TEST_ASSERT(none, "both fail as a dead mount's path does");
    TEST_ASSERT(took >= SRVCONN_HANDSHAKE_DEADLINE_NS, "after the handshake's time limit");
    TEST_EXPECT_EQ((u64)taken, 1ull, "which only one of them ran into");
}

// ---- who may take the server's place, and who may not ask -----------------------------------------
void test_srv_again_only_the_same_server_takes_the_place(void) {
    srv_registry_reset();
    struct sa_srv *a = &g_sa_s[0], *b = &g_sa_s[1];
    struct Proc *who = sa_maker();
    bool up = who && sa_post(a);
    struct Spoor *root = up ? sa_open(who) : NULL;
    bool dead = up && sa_kill(a);
    int why = -1;
    bool post = root && dead && sa_post_as(b, 777u, false);
    struct Spoor *other = post ? root->dev->again(root, &why) : NULL;
    u32 taken = b->taken;
    bool buried = sa_kill(b);

    struct SrvAgain of = { .view = srv_boot_registry(), .peer_stripes = who ? proc_stripes(who) : 0,
                           .peer_principal = 4242u, .server_principal = PRINCIPAL_SYSTEM,
                           .name_len = 6, .name = SA_NAME };
    bool post2 = buried && sa_post(b);
    int  self_why = 0, plain_why = -1;
    struct Spoor *self  = post2 ? devsrv_open_again(&of, proc_stripes(b->proc), &self_why) : NULL;
    u32 taken2 = b->taken;
    struct Spoor *plain = post2 ? devsrv_open_again(&of, 0, &plain_why) : NULL;
    bool plain_ok = plain != NULL;
    if (other) spoor_clunk(other);
    if (self)  spoor_clunk(self);
    if (plain) spoor_clunk(plain);
    if (root)  spoor_clunk(root);
    bool buried2 = sa_kill(b);
    sa_maker_ends(who);
    srv_registry_reset();
    TEST_ASSERT(up && post && post2, "premise: the name posted by another principal, then by the first's");
    TEST_ASSERT(buried && buried2, "every thread ended");
    TEST_ASSERT(!other && why == 0, "another principal's post does not take the place");
    TEST_EXPECT_EQ((u64)taken, 0ull, "nor hears of it");
    TEST_ASSERT(!self && self_why == T_E_IO, "a server on a path through its own mount is refused");
    TEST_EXPECT_EQ((u64)taken2, 0ull, "before it has a connection from itself");
    TEST_ASSERT(plain_ok && plain_why == 0, "CONTROL: anybody else's path opens it");
}

// ---- the mount table: the source changes, and no cycle comes of it --------------------------------
void test_srv_again_the_entry_takes_the_new_source(void) {
    struct Territory *t = territory_alloc();
    struct Spoor *old = spoor_alloc(&devnone), *now = spoor_alloc(&devnone), *bad = spoor_alloc(&devnone);
    struct Spoor *p1 = spoor_alloc(&devnone), *p2 = spoor_alloc(&devnone);
    bool made = t && old && now && bad && p1 && p2;
    if (made) {
        old->devno = 31; now->devno = 32; bad->devno = 33;
        p1->qid.path = 0x5a11u; p2->qid.path = 0x5a12u;
    }
    bool m = made && mount(t, old, p1, MNOEXEC) == 0 && mount(t, old, p2, 0) == 0;
    int  rc = m ? mount_source_replace(t, old, now) : 7;
    bool both = m && !mount_noexec_covers(t, '-', 31) && mount_noexec_covers(t, '-', 32);
    u32  fl = 0;
    struct Spoor *l1 = m ? mount_lookup(t, p1, &fl) : NULL, *l2 = m ? mount_lookup(t, p2, &fl) : NULL;
    bool swapped = l1 == now && l2 == now;
    if (l1) spoor_clunk(l1);
    if (l2) spoor_clunk(l2);
    // A point in the third tree already leads back to p1: p1 -> bad would close the ring.
    bool ring = m && mount(t, p1, bad, 0) == 0;
    int  rc2 = ring ? mount_source_replace(t, now, bad) : 7;
    struct Spoor *l3 = ring ? mount_lookup(t, p1, &fl) : NULL;
    bool kept = l3 == now;
    if (l3) spoor_clunk(l3);
    if (t) territory_unref(t);
    int refs = made ? old->ref + now->ref + bad->ref + p1->ref + p2->ref : 0;
    if (old) spoor_clunk(old);
    if (now) spoor_clunk(now);
    if (bad) spoor_clunk(bad);
    if (p1) spoor_clunk(p1);
    if (p2) spoor_clunk(p2);
    TEST_ASSERT(m, "premise: one source at two points");
    TEST_EXPECT_EQ(rc, 0, "the source is replaced");
    TEST_ASSERT(swapped, "at both of its points");
    TEST_ASSERT(both, "and what the entry says of its device goes with it");
    TEST_ASSERT(ring, "premise: a mount that leads from the third tree back to the first point");
    TEST_EXPECT_EQ(rc2, -1, "a source that would close a ring of mounts is refused (I-3)");
    TEST_ASSERT(kept, "and the entry keeps the one it had");
    TEST_EXPECT_EQ(refs, 5, "every reference came back");
}

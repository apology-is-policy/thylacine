// A mount finds its service again by name (docs/NET-SUPERVISION-DESIGN.md; specs/srv_again.tla).
//
// The server is a kernel thread: it accepts on the posted name, answers Tversion, Tattach, a
// zero-element Twalk and Tclunk, and ends when its service is tombstoned. sa_kill is a server's
// death as the kernel sees it: the name first, then the connections it had accepted.

#include "test.h"

#include <thylacine/9p_attach.h>
#include <thylacine/9p_client.h>
#include <thylacine/9p_wire.h>
#include <thylacine/caps.h>
#include <thylacine/dev.h>
#include <thylacine/dev9p.h>
#include <thylacine/devsrv.h>
#include <thylacine/errno.h>
#include <thylacine/memaccount.h>
#include <thylacine/path.h>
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
#include "../../mm/slub.h"

#define SA_NAME   "sagain"
#define SA_CONNS  4u
#define SA_QROOT  0x5a5aull                 // what Rattach says; the kernel's root has path 0
#define SA_SLACK  TEST_YIELD_BUDGET_NS

struct sa_srv {
    struct Proc            *proc;
    struct SrvService      *svc;
    struct Thread          *t;
    struct SrvConn *volatile cn[SA_CONNS];
    volatile u32            taken;      // connections accepted
    volatile u32            n_uname;    // whom the last Tattach was for
    volatile bool           mute;       // take them and answer nothing
    volatile bool           shut;       // take none yet
    bool                    drops;      // and then none whose client has gone
    volatile u32            dropped;
    volatile u8             hold;       // the message the first connection gets no answer to
    volatile u8             holding;    // the one it waits with now
    volatile u64            in;         // the number of the directory any name names
    u64                     stripes;    // the poster's
    volatile bool           exited;
};
struct sa_walk {
    struct Spoor  *src;
    struct Spoor  *volatile got;
    volatile int   why;
    volatile u64   t0, t1;
    volatile bool  go, done, exited;
    struct Thread *t;
};
static struct sa_srv     g_sa_s[2];
static struct sa_walk    g_sa_w[2];
static struct test_dying g_sa_dy;       // a walker with a Proc of its own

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
        while (s->hold == q[4] && s->taken == 1u && srvconn_is_live(cn)) { s->holding = q[4]; sched(); }
        s->holding = 0;
        u32 n = 7;
        a[5] = q[5]; a[6] = q[6];
        a[4] = (u8)(q[4] + 1u);
        if (q[4] == P9_TVERSION) {
            for (u32 i = 7; i < 11; i++) a[i] = q[i];
            sa_put(a + 11, 8, 2);
            for (u32 i = 0; i < 8; i++) a[13 + i] = (u8)"9P2000.L"[i];
            n = 21;
        } else if (q[4] == P9_TATTACH) {
            const u8 *u = q + size - 4u;
            s->n_uname = (u32)u[0] | (u32)u[1] << 8 | (u32)u[2] << 16 | (u32)u[3] << 24;
            a[7] = P9_QTDIR; sa_put(a + 8, 0, 4); sa_put(a + 12, SA_QROOT, 8);
            n = 20;
        } else if (q[4] == P9_TWALK) {
            u32 names = q[15] ? 1u : 0u;
            sa_put(a + 7, names, 2);
            a[9] = P9_QTDIR; sa_put(a + 10, 0, 4); sa_put(a + 14, s->in, 8);
            n = 9u + 13u * names;
        }
        sa_put(a, n, 4);
        if (srvconn_server_send_blocking(cn, a, (long)n) != (long)n) return;
    }
}

static void sa_server(void *arg) {
    struct sa_srv *s = arg;
    struct SrvConn *cn;
    while (s->shut && s->svc->state == SRV_STATE_LIVE) sched();
    while (s->taken < SA_CONNS && (cn = srv_accept_blocking(s->svc, s->stripes))) {
        if (s->drops && !srvconn_is_live(cn)) { s->dropped++; srvconn_unref(cn); continue; }
        s->cn[s->taken] = cn;
        __atomic_store_n(&s->taken, s->taken + 1u, __ATOMIC_RELEASE);
        sa_serve(s, cn);
    }
    test_kthread_park_terminal(&s->exited);
}

enum sa_how { SA_SERVES, SA_MUTE, SA_SHUT };
// Post the name for `p`, which the server owns from here on.
static bool sa_post_in(struct sa_srv *s, struct Proc *p, u32 principal, enum sa_how how) {
    *s = (struct sa_srv){ .mute = how == SA_MUTE, .shut = how == SA_SHUT, .drops = how == SA_SHUT, .proc = p };
    if (!s->proc) return false;
    s->stripes = proc_stripes(p);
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
static bool sa_post_as(struct sa_srv *s, u32 principal, enum sa_how how) {
    return sa_post_in(s, proc_alloc(), principal, how);
}
static bool sa_post(struct sa_srv *s) { return sa_post_as(s, PRINCIPAL_SYSTEM, SA_SERVES); }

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

static void sa_asks(void *arg) {
    struct sa_walk *w = arg;
    int why = -1;
    while (!w->go) sched();
    w->t0  = timer_now_ns();
    w->got = w->src->dev->again(w->src, &why);
    w->t1  = timer_now_ns();
    w->why = why;
    __atomic_store_n(&w->done, true, __ATOMIC_RELEASE);
}
static void sa_walker(void *arg) {
    struct sa_walk *w = arg;
    sa_asks(w);
    test_kthread_park_terminal(&w->exited);
}
static bool sa_go(struct sa_walk *w, struct Spoor *src) {
    *w = (struct sa_walk){ .src = src, .go = true };
    w->t = test_kthread_create_with_arg(sa_walker, w);
    if (w->t) ready(w->t);
    return w->t != NULL;
}
static bool sa_back(struct sa_walk *w) {
    if (!w->t) return true;
    struct test_limit until = test_limit(SRVCONN_HANDSHAKE_DEADLINE_NS + SA_SLACK);
    while (!w->exited && test_limit_left(&until)) sched();
    return w->exited && test_kthread_join_free(w->t, &w->exited);
}

// A Spoor walked from `from`: a directory by a name, or with none a clone.
static struct Spoor *sa_walk_to(struct Spoor *from, const char *name) {
    struct Spoor *nc = spoor_clone(from);
    struct Walkqid *w = nc ? from->dev->walk(from, nc, &name, name ? 1 : 0) : NULL;
    if (w) { walkqid_free(w); return nc; }
    if (nc) { nc->aux = NULL; spoor_unref(nc); }        // still a shallow copy of `from`'s
    return NULL;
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
    u32  uname   = a->n_uname;

    bool dead = up && sa_kill(a);
    int  rc_none = mounted ? stalk_cross_mounts(who, mp, &none, NULL, NULL) : 7;
    bool again   = dead && sa_post(b);
    int  rc_now  = mounted && again ? stalk_cross_mounts(who, mp, &now, NULL, NULL) : 7;
    int  rc_more = now ? stalk_cross_mounts(who, mp, &more, NULL, NULL) : 7;

    struct SrvConn *cn = b->cn[0];
    u32  taken    = b->taken;
    bool fresh    = now && root && now->dc == root->dc && now->devno != root->devno;
    bool same     = now && more && now->devno == more->devno;
    bool as_maker = cn && cn->peer_principal == 4242u && cn->peer_pid == who->pid &&
                    !cn->peer_console && uname == 4242u && b->n_uname == uname;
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

// ---- a server that dies again and again leaves no session behind ----------------------------------
static struct sa_srv g_sa_c;
void test_srv_again_a_second_death_makes_a_third_session(void) {
    srv_registry_reset();
    u32 rows0 = sa_sessions();
    struct sa_srv *a = &g_sa_s[0], *b = &g_sa_s[1], *c = &g_sa_c;
    *b = *c = (struct sa_srv){0};
    struct Proc *who = sa_maker();
    bool up = who && who->territory && sa_post(a);
    struct Spoor *root = up ? sa_open(who) : NULL;
    struct Spoor *mp = spoor_alloc(&devnone), *second = NULL, *third = NULL;
    if (mp) mp->qid.path = 0x5a02u;
    struct Path *slash = path_make_root();
    if (root && slash && !root->path) root->path = path_addelem(slash, SA_NAME, 6);
    path_unref(slash);
    bool mounted = root && root->path && mp && mount(who->territory, root, mp, 0) == 0;

    bool dead  = up && sa_kill(a) && sa_post(b);
    int  rc2   = mounted && dead ? stalk_cross_mounts(who, mp, &second, NULL, NULL) : 7;
    u64  dev2  = second ? second->devno : 0;
    u32  fl    = 0;
    struct Spoor *entry = second ? mount_lookup(who->territory, mp, &fl) : NULL;
    bool named = entry && entry != root && entry->path == root->path;
    if (entry)  spoor_clunk(entry);
    if (second) spoor_clunk(second);
    bool dead2 = dead && sa_kill(b) && sa_post(c);
    int  rc3   = mounted && dead2 ? stalk_cross_mounts(who, mp, &third, NULL, NULL) : 7;
    bool fresh = third && dev2 && third->devno != dev2 && third->devno != root->devno;
    u32  rows  = sa_sessions();         // the first, which `root` holds, and the third
    u32  taken = c->taken;

    if (third) spoor_clunk(third);
    if (mounted) unmount(who->territory, mp);
    if (root) spoor_clunk(root);
    if (mp)   spoor_clunk(mp);
    bool buried = sa_kill(c);
    sa_maker_ends(who);
    u32 rows1 = sa_sessions();
    srv_registry_reset();
    TEST_ASSERT(up && mounted && dead && dead2 && buried, "premise: three servers, one after another");
    TEST_ASSERT(rc2 == 0 && dev2, "a path goes into the second one's tree");
    TEST_ASSERT(named, "whose root goes by the name of the first");
    TEST_ASSERT(rc3 == 0 && fresh, "and after that one's death into the third's");
    TEST_EXPECT_EQ((u64)taken, 1ull, "over one connection");
    TEST_EXPECT_EQ((u64)rows, (u64)rows0 + 2ull, "the second session went with its server");
    TEST_EXPECT_EQ((u64)rows1, (u64)rows0, "and the others with their last holders");
}

// ---- who does not ask: a live session, and a directory below the root ------------------------------
void test_srv_again_only_a_dead_root_asks(void) {
    srv_registry_reset();
    struct sa_srv *a = &g_sa_s[0], *b = &g_sa_s[1];
    *b = (struct sa_srv){0};
    struct Proc *who = sa_maker();
    bool up = who && sa_post(a);
    struct Spoor *root = up ? sa_open(who) : NULL, *live = NULL, *deep = NULL, *now = NULL, *too = NULL;
    // A directory below the root whose number the server chose to be the root's, and a clone of the root.
    a->in = 0;
    struct Spoor *below = root ? sa_walk_to(root, "in") : NULL, *twin = root ? sa_walk_to(root, NULL) : NULL;
    bool alike = below && twin && below->qid.path == root->qid.path && twin->qid.path == root->qid.path;
    int  why = -1, why2 = -1, why3 = -1, why4 = -1;
    u64  t0 = timer_now_ns();
    if (root) live = root->dev->again(root, &why);
    u64  took = timer_now_ns() - t0;
    bool dead = alike && sa_kill(a) && sa_post(b);
    if (dead) deep = below->dev->again(below, &why2);
    u32 taken = b->taken;
    if (dead) now = root->dev->again(root, &why3);
    if (dead) too = twin->dev->again(twin, &why4);
    u64 newest = now ? root->dev->newest(root) : 0, deeper = now ? below->dev->newest(below) : 1;
    u64 of_now = now ? now->dev->newest(now) : 1;
    bool told  = now && newest == now->devno;
    bool both  = now && too && too->devno == now->devno && twin->dev->newest(twin) == newest;
    bool got_live = live != NULL, got_deep = deep != NULL;
    if (live)  spoor_clunk(live);
    if (deep)  spoor_clunk(deep);
    if (now)   spoor_clunk(now);
    if (too)   spoor_clunk(too);
    if (below) spoor_clunk(below);
    if (twin)  spoor_clunk(twin);
    if (root)  spoor_clunk(root);
    bool buried = sa_kill(b);
    sa_maker_ends(who);
    srv_registry_reset();
    TEST_ASSERT(alike, "premise: a session, a directory below its root and a clone of it, all numbered 0");
    TEST_ASSERT(dead && buried, "premise: its server's death, the name posted again");
    TEST_ASSERT(!got_live && why == 0, "a session whose server lives asks for no other");
    TEST_ASSERT(took < SRVCONN_HANDSHAKE_DEADLINE_NS, "nor waits for one");
    TEST_ASSERT(!got_deep && why2 == 0, "a directory below the root of a dead one does not ask");
    TEST_EXPECT_EQ((u64)taken, 0ull, "and the new server hears nothing of it");
    TEST_ASSERT(told && why3 == 0, "CONTROL: its root asks, and then says which session is the newest");
    TEST_ASSERT(both && why4 == 0, "and so does a clone of the root");
    TEST_EXPECT_EQ(of_now, 0ull, "the newest one says that there is none after it");
    TEST_EXPECT_EQ(deeper, 0ull, "and no directory below a root names one");
}

// ---- a service of another kind under the same name ------------------------------------------------
void test_srv_again_another_kind_of_post_is_refused(void) {
    srv_registry_reset();
    struct sa_srv *b = &g_sa_s[1];
    bool post = sa_post(b);
    struct SrvAgain of = { .view = srv_boot_registry(), .peer_principal = 4242u,
                           .server_principal = PRINCIPAL_SYSTEM, .server_cap_posted = true,
                           .name_len = 6, .name = SA_NAME };
    int why = 0, why2 = 0;
    struct Spoor *users = post ? devsrv_open_again(&of, 0, &why) : NULL;
    u32 taken = b->taken;
    bool buried = sa_kill(b);
    srv_registry_reset();

    struct Proc *p = proc_alloc();
    if (p) { p->principal_id = PRINCIPAL_SYSTEM; p->caps = CAP_POST_SERVICE; }
    struct Spoor *dir = devsrv_attach_registry(srv_boot_registry());
    bool bytes = p && dir && devsrv_post_listener(p, dir, SA_NAME, 6, SRV_MODE_BYTE, false, false, false) >= 0;
    struct Spoor *raw = bytes ? devsrv_open_again(&of, 0, &why2) : NULL;
    if (users) spoor_clunk(users);
    if (raw)   spoor_clunk(raw);
    if (dir)   spoor_clunk(dir);
    if (p)     { srv_proc_exit_notify(p); p->state = PROC_STATE_ZOMBIE; proc_free(p); }
    srv_registry_reset();
    TEST_ASSERT(post && buried && bytes, "premise: a trusted 9P service, then a user's byte one, by one name");
    TEST_ASSERT(!users && why == T_E_ACCES, "a mount of a user's own post does not go on with a trusted one");
    TEST_EXPECT_EQ((u64)taken, 0ull, "which hears nothing of it");
    TEST_ASSERT(!raw && why2 == T_E_ACCES, "nor with a byte stream, which anybody may open");
}

// ---- the second crossing of one path, and the directory a union covers -----------------------------
static struct Walkqid *sa_dev_walk(struct Spoor *c, struct Spoor *nc, const char **name, int n) {
    (void)name;
    struct Walkqid *w = n == 0 ? walkqid_alloc(1) : NULL;
    if (w) { nc->qid = c->qid; w->nqid = 0; w->spoor = nc; }
    return w;
}
static struct Dev g_sa_plain = { .dc = 'h', .name = "plain", .walk = sa_dev_walk };

void test_srv_again_a_mount_upon_a_mount_is_followed(void) {
    srv_registry_reset();
    struct sa_srv *a = &g_sa_s[0], *b = &g_sa_s[1];
    *b = (struct sa_srv){0};
    struct Proc *who = sa_maker();
    bool up = who && who->territory && sa_post(a);
    struct Spoor *root = up ? sa_open(who) : NULL, *got = NULL, *cov = NULL, *now = NULL;
    struct Spoor *mp = spoor_alloc(&devnone), *mid = spoor_alloc(&g_sa_plain), *x = spoor_alloc(&devnone);
    if (mp)  mp->qid.path  = 0x5a03u;
    if (mid) mid->qid.path = 0x5a04u;
    if (x)   x->qid.path   = 0x5a05u;
    struct Territory *t = who ? who->territory : NULL, *u = territory_alloc();
    bool made = root && mp && mid && x && u && mount(t, mid, mp, 0) == 0 && mount(t, root, mid, 0) == 0 &&
                mount(u, x, root, MAFTER) == 0;
    bool dead = made && sa_kill(a) && sa_post(b);

    // The covered directory first: nobody has asked for a newer session yet.
    if (dead) who->territory = u;
    int rc_cov = dead ? stalk_cross_mounts(who, root, &cov, NULL, NULL) : 7;
    u32 taken0 = b->taken;
    if (dead) who->territory = t;
    int rc = dead ? stalk_cross_mounts(who, mp, &got, NULL, NULL) : 7;
    bool in = got && got->dc == root->dc && got->devno != root->devno;
    u32 fl = 0, cf = 0;
    now = got ? mount_lookup(t, mid, &fl) : NULL;
    bool entry = now && now != root && now->devno == got->devno;
    int rc_u = now ? mount_source_replace(u, root, now) : 7;
    struct Spoor *still = now ? mount_member_at(u, root, 0, &cf) : NULL;
    bool stays = still == root && cf == MCOVERED;

    if (still) spoor_clunk(still);
    if (now)   spoor_clunk(now);
    if (got)   spoor_clunk(got);
    if (cov)   spoor_clunk(cov);
    if (u)     territory_unref(u);
    if (made)  { unmount(t, mid); unmount(t, mp); }
    if (root)  spoor_clunk(root);
    if (x)     spoor_clunk(x);
    if (mid)   spoor_clunk(mid);
    if (mp)    spoor_clunk(mp);
    bool buried = sa_kill(b);
    sa_maker_ends(who);
    srv_registry_reset();
    TEST_ASSERT(up && made && dead && buried, "premise: a mount upon a mount, a union over the dead root");
    TEST_ASSERT(rc_cov == -1, "the directory a union covers is the old tree's, and dead with it");
    TEST_EXPECT_EQ((u64)taken0, 0ull, "it asks for no newer one");
    TEST_ASSERT(rc == 0 && in, "a path over two mounts goes into the new server's tree");
    TEST_ASSERT(entry, "and the second of them has the new source");
    TEST_ASSERT(rc_u == 0 && stays, "the covered entry stays its point's own directory");
}

// ---- a path that would run in a ring says so ---------------------------------------------------------
void test_srv_again_a_ring_through_the_newer_tree_is_refused(void) {
    srv_registry_reset();
    struct sa_srv *a = &g_sa_s[0], *b = &g_sa_s[1];
    *b = (struct sa_srv){0};
    struct Proc *who = sa_maker();
    struct Territory *t = who ? who->territory : NULL;
    bool up = t && sa_post(a);
    struct Spoor *root = up ? sa_open(who) : NULL, *now = NULL, *got = NULL, *l = NULL;
    struct Spoor *mp = spoor_alloc(&g_sa_plain);
    if (mp) mp->qid.path = 0x5a07u;
    bool made = root && mp && mount(t, root, mp, 0) == 0 && sa_kill(a) && sa_post(b);
    int  why = -1, why2 = 0;
    if (made) now = root->dev->again(root, &why);
    // The point itself, mounted in the newer tree through a descriptor.
    bool ring = now && mount(t, mp, now, 0) == 0;
    int  rc = ring ? stalk_cross_mounts(who, mp, &got, NULL, &why2) : 7;
    u32  fl = 0;
    if (ring) l = mount_lookup(t, mp, &fl);
    bool kept = l == root;
    if (l)    spoor_clunk(l);
    if (got)  spoor_clunk(got);
    if (ring) unmount(t, now);
    if (made) unmount(t, mp);
    if (now)  spoor_clunk(now);
    if (root) spoor_clunk(root);
    if (mp)   spoor_clunk(mp);
    bool buried = sa_kill(b);
    sa_maker_ends(who);
    srv_registry_reset();
    TEST_ASSERT(up && made && ring && buried, "premise: a point mounted in the tree it would lead into");
    TEST_ASSERT(rc == -1 && why2 == T_E_LOOP, "its path fails as a ring of mounts (I-3)");
    TEST_ASSERT(kept, "and its entry keeps the source it had");
}

// ---- a root swap keeps what was mounted in the newer tree ------------------------------------------
void test_srv_again_a_root_swap_keeps_the_newer_tree(void) {
    srv_registry_reset();
    struct sa_srv *a = &g_sa_s[0], *b = &g_sa_s[1];
    *b = (struct sa_srv){0};
    struct Proc *who = sa_maker();
    struct Territory *t = who ? who->territory : NULL;
    bool up = t && sa_post(a);
    struct Spoor *root = up ? sa_open(who) : NULL, *now = NULL;
    struct Spoor *base = spoor_alloc(&devnone), *mp = spoor_alloc(&devnone), *x = spoor_alloc(&devnone);
    struct Spoor *off = spoor_alloc(&devnone);
    bool made = root && base && mp && x && off;
    if (made) {
        base->devno = mp->devno = 41; mp->qid.path = 0x5a06u;
        x->devno = 42;                off->devno   = 43;
    }
    bool dead = made && mount(t, root, mp, 0) == 0 && sa_kill(a) && sa_post(b);
    int  why = -1;
    // Another namespace's path met the new session; this one's entry still has the old source.
    if (dead) now = root->dev->again(root, &why);
    bool in  = now && mount(t, x, now, 0) == 0 && mount(t, x, off, 0) == 0;
    bool swapped = in && territory_chroot(t, base) == 0;
    u32  fl = 0;
    struct Spoor *l1 = swapped ? mount_lookup(t, mp, &fl)  : NULL;
    struct Spoor *l2 = swapped ? mount_lookup(t, now, &fl) : NULL;
    struct Spoor *l3 = swapped ? mount_lookup(t, off, &fl) : NULL;
    bool old_there = l1 == root, new_there = l2 == x, off_gone = l3 == NULL;
    if (l1) spoor_clunk(l1);
    if (l2) spoor_clunk(l2);
    if (l3) spoor_clunk(l3);
    if (now) spoor_clunk(now);
    if (root) spoor_clunk(root);
    bool buried = sa_kill(b);
    sa_maker_ends(who);                 // its namespace, and every entry with it
    if (base) spoor_clunk(base);
    if (mp)   spoor_clunk(mp);
    if (x)    spoor_clunk(x);
    if (off)  spoor_clunk(off);
    srv_registry_reset();
    TEST_ASSERT(up && dead && in && swapped && buried, "premise: a mount in the newer tree, then a root swap");
    TEST_ASSERT(old_there, "the entry of the old session is reached from the new root");
    TEST_ASSERT(new_there, "and so is what was mounted in the tree its paths go into");
    TEST_ASSERT(off_gone, "CONTROL: an entry that no path reaches is dropped");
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
    bool post = root && dead && sa_post_as(b, PRINCIPAL_SYSTEM, SA_MUTE);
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
    struct sa_srv *c = &g_sa_c;
    *c = (struct sa_srv){0};
    struct sa_walk *v = &g_sa_w[0], *w = &g_sa_w[1];
    *v = *w = (struct sa_walk){0};
    struct Proc *who = sa_maker();
    bool up = who && sa_post(a);
    struct Spoor *root = up ? sa_open(who) : NULL;
    bool dead = up && sa_kill(a);
    bool post = root && dead && sa_post_as(b, PRINCIPAL_SYSTEM, SA_MUTE);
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
    bool post = root && dead && sa_post_as(b, PRINCIPAL_SYSTEM, SA_MUTE);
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

// ---- a program that keeps the service's queue full ------------------------------------------------
static struct SrvConnectAdmission g_sa_fill[SRV_ACCEPT_BACKLOG + 1u];
struct sa_full { bool ok, found, buried; u32 filled, dropped, taken; int over, depth, why; u64 kept; };
// A new server has accepted nobody yet, a program's connections fill its queue, and a path crosses
// the mount made for `principal`. Then the program lets go and the server accepts.
static struct sa_full sa_full_queue(u32 principal) {
    srv_registry_reset();
    struct sa_full r = {0};
    struct sa_srv *a = &g_sa_s[0], *b = &g_sa_s[1];
    struct Proc *who = sa_maker(), *user = sa_maker();
    struct MemoryAccount *mine = account_child(account_root());
    if (who) who->principal_id = principal;
    if (who && mine) test_proc_adopt(who, mine);
    struct Spoor *root = who && mine && user && sa_post(a) ? sa_open(who) : NULL;
    struct ProcServiceIdentity id;
    r.ok = sa_kill(a) && root && proc_service_identity_snapshot(user, &id) &&
           sa_post_as(b, PRINCIPAL_SYSTEM, SA_SHUT);
    u32 made = 0;
    if (r.ok) {
        static struct SrvServiceTarget at;
        at.view       = srv_boot_registry();
        at.service    = b->svc;
        at.generation = b->svc->generation;
        at.name_len   = 6;
        for (u32 i = 0; i < 6; i++) at.name[i] = SA_NAME[i];
        for (; made < SRV_ACCEPT_BACKLOG + 1u; made++) {
            if (devsrv_service_prepare(&at, &id, &g_sa_fill[made]) != 0) break;
            r.over = devsrv_connect_publish(&g_sa_fill[made]);
            if (r.over == 0) r.filled++;
        }
    }
    struct sa_walk *w = &g_sa_w[0];
    bool went = r.ok && sa_go(w, root);
    if (went) TEST_YIELD_UNTIL_SOFT(w->done || srv_backlog_depth(b->svc) > (int)SRV_ACCEPT_BACKLOG);
    if (went) r.depth = srv_backlog_depth(b->svc);
    for (u32 i = 0; i < made; i++) {
        srvconn_teardown(g_sa_fill[i].conn);
        devsrv_connect_release(&g_sa_fill[i]);
    }
    b->shut = false;
    r.ok    = went && sa_back(w);
    r.why   = w->why;
    r.found = r.ok && w->got;
    if (r.found) spoor_clunk(w->got);
    r.dropped = b->dropped;
    r.taken = b->taken;
    if (root) spoor_clunk(root);
    r.buried = sa_kill(b);
    sa_maker_ends(who);
    sa_maker_ends(user);
    r.kept = mine ? account_used(mine, CLASS_META) : 1u;
    if (mine) account_unref(mine);
    srv_registry_reset();
    return r;
}
void test_srv_again_a_full_queue_keeps_a_place(void) {
    struct sa_full sys = sa_full_queue(PRINCIPAL_SYSTEM), own = sa_full_queue(4242u);
    TEST_ASSERT(sys.ok && own.ok && sys.buried && own.buried, "every thread ended");
    TEST_EXPECT_EQ((u64)sys.filled, (u64)SRV_ACCEPT_BACKLOG, "premise: the program fills its places");
    TEST_ASSERT(sys.over == -T_E_NOSPC, "and is refused the next");
    TEST_EXPECT_EQ((u64)sys.depth, (u64)SRV_BACKLOG_ROOM, "the system's mount has a place all the same");
    TEST_ASSERT(sys.found && sys.why == 0, "and its path is answered in its turn");
    TEST_EXPECT_EQ((u64)sys.dropped, (u64)SRV_ACCEPT_BACKLOG, "behind the program's connections");
    TEST_EXPECT_EQ((u64)sys.taken, 1ull, "over one of its own");
    TEST_ASSERT(own.over == -T_E_NOSPC && !own.found, "a mount made for a user takes no such place");
    TEST_EXPECT_EQ((u64)own.depth, (u64)SRV_ACCEPT_BACKLOG, "nor waits for one");
    TEST_EXPECT_EQ(own.kept, 0ull, "and pays for no session that it did not get");
}

// ---- an opening that fails half-way ---------------------------------------------------------------
// Each heap block that opening the name takes is refused in its turn, up to an opening that has
// them all. A session's price is asked before the first of them.
void test_srv_again_a_failed_opening_costs_nothing(void) {
    srv_registry_reset();
    struct sa_srv *a = &g_sa_s[0];
    struct MemoryAccount *mine = account_child(account_root());
    struct Proc *who = sa_maker();
    if (who && mine) test_proc_adopt(who, mine);
    bool up = who && mine, opened = false;
    u32 failed = 0, kept = 0;
    for (u32 skip = 0; up && !opened && skip < 64u; skip++) {
        up = sa_post(a);
        kmem_cache_test_refuse("kmalloc", skip);
        struct Spoor *root = up ? sa_open(who) : NULL;
        bool refused = kmem_cache_test_refused();
        if (!root) {
            failed++;
            if (account_used(mine, CLASS_META) != 0) kept++;
        }
        opened = root && !refused;
        if (root) spoor_clunk(root);
        up = sa_kill(a) && up;
    }
    sa_maker_ends(who);
    u64 left = mine ? account_used(mine, CLASS_META) : 1u;
    if (mine) account_unref(mine);
    srv_registry_reset();
    TEST_ASSERT(up && opened, "CONTROL: with every block the name opens");
    TEST_ASSERT(failed > 2, "premise: and without one of several it does not");
    TEST_EXPECT_EQ((u64)kept, 0ull, "a failed opening leaves its payer nothing to pay");
    TEST_EXPECT_EQ(left, 0ull, "nor does the one that went through, closed");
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
    bool post = root && dead && sa_post_as(b, 777u, SA_SERVES);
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

// ---- who pays for the new session ------------------------------------------------------------------
struct sa_paid { struct p9_session_charge charge; bool pooled; };
static struct sa_paid sa_paid_for(struct Spoor *root) {
    struct p9_attached *a = root ? ((struct dev9p_priv *)root->aux)->attached_owner : NULL;
    return a ? (struct sa_paid){ a->charge, a->client->larder.pooled } : (struct sa_paid){ {0, NULL}, false };
}
// A mount made by `principal`, on `on`'s account; the maker ends, and the system's thread is the
// first over the dead session.
static bool sa_again_of(u32 principal, struct MemoryAccount *on, struct sa_paid *was, struct sa_paid *now) {
    srv_registry_reset();
    struct sa_srv *a = &g_sa_s[0], *b = &g_sa_s[1];
    struct Proc *who = sa_maker();
    if (who) {
        who->principal_id = principal;
        account_ref(on);
        account_unref(who->account);
        who->account = on;
    }
    bool up = who && sa_post(a);
    struct Spoor *root = up ? sa_open(who) : NULL;
    *was = sa_paid_for(root);
    bool dead = up && sa_kill(a);
    sa_maker_ends(who);
    int why = -1;
    bool post = root && dead && sa_post(b);
    struct Spoor *got = post ? root->dev->again(root, &why) : NULL;
    bool made = got != NULL && why == 0;
    *now = sa_paid_for(got);
    if (got)  spoor_clunk(got);
    if (root) spoor_clunk(root);
    bool buried = sa_kill(b);
    srv_registry_reset();
    return made && buried;
}
void test_srv_again_the_first_opener_pays(void) {
    struct MemoryAccount *above = account_child(account_root());
    struct MemoryAccount *mine  = above ? account_child(above) : NULL;
    struct sa_paid was[2] = {0}, now[2] = {0};
    bool users  = mine && sa_again_of(4242u, mine, &was[0], &now[0]);
    u64  left   = mine ? account_used(mine, CLASS_META) : 1;
    bool system = mine && sa_again_of(PRINCIPAL_SYSTEM, mine, &was[1], &now[1]);
    if (mine) account_unref(mine);
    u64  kept   = above ? account_used(above, CLASS_META) : 1;  // the page of an account that is not gone
    if (above) account_unref(above);
    TEST_ASSERT(users && system, "premise: a user's mount and the system's each found the new server");
    TEST_ASSERT(was[0].charge.pages > 0 && was[0].charge.sponsor == mine, "premise: the user paid for the first session");
    TEST_ASSERT(now[0].charge.sponsor == mine, "and pays for the next, whoever's path makes it");
    TEST_EXPECT_EQ(now[0].charge.pages, was[0].charge.pages, "the same pages");
    TEST_ASSERT(was[0].pooled && now[0].pooled, "and what it caches is a user's as before");
    TEST_EXPECT_EQ(left, 0ull, "all of it is returned");
    TEST_EXPECT_EQ(kept, 0ull, "and the mount's record lets the account go");
    TEST_ASSERT(now[1].charge.pages == 0 && !was[1].pooled && !now[1].pooled, "CONTROL: nobody pays for the system's");
}

// ---- a payer that has no room for the new session ----------------------------------------------------
// The dead session is held by its mount until the next one is there, so its payer needs room for two.
// Without it the path and an open are refused, and the server hears of neither.
void test_srv_again_no_room_is_no_connection(void) {
    srv_registry_reset();
    struct sa_srv *a = &g_sa_s[0], *b = &g_sa_s[1];
    struct MemoryAccount *mine = account_child(account_root());
    struct Proc *who = sa_maker();
    if (who && mine) test_proc_adopt(who, mine);
    struct Spoor *root = who && mine && sa_post(a) ? sa_open(who) : NULL;
    u64  price = sa_paid_for(root).charge.pages;
    bool dead  = root && sa_kill(a) && sa_post_as(b, PRINCIPAL_SYSTEM, SA_SHUT);
    u64  lim[ACCOUNT_CLASSES];
    for (unsigned c = 0; c < ACCOUNT_CLASSES; c++) lim[c] = ACCOUNT_LIMIT_NONE;
    lim[CLASS_META] = (2u * price - 1u) << PAGE_SHIFT;
    bool bound = dead && account_set_limits(mine, lim) == 0;
    u64  told  = bound ? mine->refused : 0;
    int  why = 0, then_why = -1, depth = -1;
    struct Spoor *no     = bound ? root->dev->again(root, &why) : NULL;
    struct Spoor *opened = bound ? sa_open(who) : NULL;
    if (bound) { depth = srv_backlog_depth(b->svc); told = mine->refused - told; }
    lim[CLASS_META] = (2u * price) << PAGE_SHIFT;
    bool room = bound && account_set_limits(mine, lim) == 0;
    b->shut = false;
    struct Spoor *then = room ? root->dev->again(root, &then_why) : NULL;
    bool found   = then != NULL && then_why == 0;
    u32  dropped = b->dropped;
    if (no)     spoor_clunk(no);
    if (opened) spoor_clunk(opened);
    if (then)   spoor_clunk(then);
    if (root)   spoor_clunk(root);
    bool buried = sa_kill(b);
    sa_maker_ends(who);
    u64 left = mine ? account_used(mine, CLASS_META) : 1u;
    if (mine) account_unref(mine);
    srv_registry_reset();
    TEST_ASSERT(bound && price > 0, "premise: a dead session, and room for another but for a page");
    TEST_ASSERT(buried, "every thread ended");
    TEST_ASSERT(!no && why == T_E_NOMEM, "a path through the mount is refused for want of memory");
    TEST_ASSERT(!opened, "and so is an open");
    TEST_EXPECT_EQ(told, 2ull, "the account is told of both");
    TEST_ASSERT(depth == 0 && dropped == 0, "the server hears of neither");
    TEST_ASSERT(room && found, "CONTROL: with room for two the path goes through");
    TEST_EXPECT_EQ(left, 0ull, "and all of it is returned");
}

// ---- the one who opens is stopped: another takes the turn -----------------------------------------
static void sa_stop(struct Proc *p, bool job, bool on) {
    irq_state_t s = proc_table_lock_acquire();
    if (on && job)       (void)proc_job_stop_proc(p);
    else if (on)         proc_debug_stop_deliver(p);
    else if (job)        proc_job_cont_proc(p);
    else                 proc_debug_resume(p);
    proc_table_lock_release(s);
}

// The opener is stopped while the server holds its answer to `at`, with another walker waiting for
// it or `alone`; then it goes on, or is killed.
struct sa_leg     { u8 at; bool job, die, alone; };
struct sa_stopped { bool up, waits, found, parked, ended, same, buried; u32 meanwhile, taken; u64 took; };
static struct sa_stopped sa_stopped_opener(struct sa_leg leg) {
    srv_registry_reset();
    struct sa_stopped r = {0};
    struct sa_srv *a = &g_sa_s[0], *b = &g_sa_s[1];
    struct sa_walk *v = &g_sa_w[0], *w = &g_sa_w[1];
    *b = (struct sa_srv){0};
    *v = *w = (struct sa_walk){0};
    struct Proc *who = sa_maker();
    struct Spoor *root = who && sa_post(a) ? sa_open(who) : NULL;
    bool dead = root && sa_kill(a) && sa_post(b);
    b->hold = leg.at;
    *v = (struct sa_walk){ .src = root, .go = true };
    r.up = dead && test_dying_start(&g_sa_dy, sa_asks, v, /*dead_now=*/false);
    if (r.up) TEST_YIELD_UNTIL_SOFT(b->holding == leg.at && test_dying_parked(&g_sa_dy));
    bool go2 = r.up && !leg.alone && sa_go(w, root);
    if (go2) TEST_YIELD_UNTIL_SOFT(w->t->state == THREAD_SLEEPING);
    r.waits = r.up && go2 != leg.alone && b->holding == leg.at && !v->done && !w->done;
    if (r.waits) {
        sa_stop(g_sa_dy.proc, leg.job, true);
        TEST_YIELD_UNTIL_SOFT((w->done || leg.alone) && test_dying_view(&g_sa_dy).on_debug_rendez);
        r.found     = w->done && w->got && w->why == 0;
        r.parked    = !v->done && test_dying_view(&g_sa_dy).on_debug_rendez;
        r.took      = w->t1 - w->t0;
        r.meanwhile = b->taken;
        if (leg.die) test_dying_kill(&g_sa_dy);
        else         sa_stop(g_sa_dy.proc, leg.job, false);
    }
    b->hold = 0;
    if (r.up) TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_sa_dy));
    r.ended = r.up && test_dying_done(&g_sa_dy);
    bool back = sa_back(w);
    r.taken = b->taken;
    r.same  = v->got && v->why == 0 && (leg.alone || (w->got && v->got->devno == w->got->devno));
    if (r.ended && v->got) spoor_clunk(v->got);
    if (w->got) spoor_clunk(w->got);
    if (root)   spoor_clunk(root);
    r.buried = sa_kill(b) && back;
    if (r.ended) test_dying_reap(&g_sa_dy);
    sa_maker_ends(who);
    srv_registry_reset();
    return r;
}

void test_srv_again_a_stopped_opener_passes_the_turn(void) {
    static const struct sa_leg legs[] = {
        { .at = P9_TVERSION, .job = true }, { .at = P9_TATTACH }, { .at = P9_TATTACH, .job = true, .die = true },
        { .at = P9_TVERSION, .job = true, .alone = true },
    };
    u32 rows0 = sa_sessions();
    for (u32 i = 0; i < sizeof(legs) / sizeof(legs[0]); i++) {
        struct sa_leg     leg = legs[i];
        struct sa_stopped r   = sa_stopped_opener(leg);
        TEST_ASSERT(r.up && r.waits, "premise: one opens the name, its server holds an answer");
        TEST_ASSERT(r.found || leg.alone, "the opener is stopped: the one who waited opens the name itself");
        TEST_ASSERT(r.took < SRVCONN_HANDSHAKE_DEADLINE_NS, "with no time limit in between");
        TEST_ASSERT(r.parked, "while the first is stopped, as it was told to be");
        TEST_EXPECT_EQ((u64)r.meanwhile, leg.alone ? 1ull : 2ull, "and opens nothing until it goes on");
        TEST_ASSERT(r.ended && r.buried, "every thread ended, the stopped one by its resume or its death");
        TEST_ASSERT(r.same || leg.die, "resumed, it goes into the session the other opened, or opens one");
        TEST_EXPECT_EQ((u64)r.taken, 2ull, "over the connection it gave up and one more");
    }
    TEST_EXPECT_EQ((u64)sa_sessions(), (u64)rows0, "no session is left behind");
}

// ---- the server on a path through its own mount, while somebody else opens it ---------------------
void test_srv_again_a_server_does_not_wait_for_itself(void) {
    srv_registry_reset();
    struct sa_srv *a = &g_sa_s[0], *b = &g_sa_s[1];
    struct sa_walk *v = &g_sa_w[0], *w = &g_sa_w[1];
    *b = (struct sa_srv){0};
    *v = *w = (struct sa_walk){0};
    struct Proc *who = sa_maker();
    struct Spoor *root = who && sa_post(a) ? sa_open(who) : NULL;
    bool dead = root && sa_kill(a);
    *w = (struct sa_walk){ .src = root };
    bool own  = dead && test_dying_start(&g_sa_dy, sa_asks, w, /*dead_now=*/false);
    bool post = own && sa_post_in(b, g_sa_dy.proc, PRINCIPAL_SYSTEM, SA_MUTE);
    bool go   = post && sa_go(v, root);
    if (go) TEST_YIELD_UNTIL_SOFT(b->taken == 1u && v->t->state == THREAD_SLEEPING);
    bool opens = go && b->taken == 1u && !v->done;
    w->go = true;
    if (own) TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_sa_dy));
    bool told  = w->done && !w->got && w->why == T_E_IO;
    bool still = !v->done;
    b->mute = false;
    bool back  = sa_back(v);
    if (own) TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_sa_dy));
    bool ended = own && test_dying_done(&g_sa_dy);
    bool found = v->got != NULL;
    u32  taken = b->taken;
    if (v->got) spoor_clunk(v->got);
    if (ended && w->got) spoor_clunk(w->got);
    if (root) spoor_clunk(root);
    sa_tombstone(b);
    b->proc = NULL;                     // the walker's, which its reap frees
    bool buried = sa_bury(b);
    if (ended) test_dying_reap(&g_sa_dy);
    sa_maker_ends(who);
    srv_registry_reset();
    TEST_ASSERT(opens, "premise: somebody opens the name, whose new server has not answered yet");
    TEST_ASSERT(told, "the server's own path through the mount is refused");
    TEST_ASSERT(still, "at once: nobody had to sit through a time limit for it");
    TEST_ASSERT(back && ended && buried, "every thread ended");
    TEST_ASSERT(found, "and the one who opens is given the session");
    TEST_EXPECT_EQ((u64)taken, 1ull, "over one connection");
}

// ---- what a namespace has mounted inside the old tree ----------------------------------------------
void test_srv_again_a_covered_directory_stays_covered(void) {
    srv_registry_reset();
    struct sa_srv *a = &g_sa_s[0], *b = &g_sa_s[1];
    *b = (struct sa_srv){0};
    struct Proc *who = sa_maker();
    struct Territory *t = who ? who->territory : NULL, *u = territory_alloc();
    struct Spoor *root = t && sa_post(a) ? sa_open(who) : NULL;
    struct Spoor *mp = spoor_alloc(&devnone), *x = spoor_alloc(&devnone);
    if (mp) mp->qid.path = 0x5a08u;
    a->in = 0x5a09u;
    struct Spoor *in = root ? sa_walk_to(root, "in") : NULL;
    bool made = in && u && mp && x && mount(t, root, mp, 0) == 0 && mount(u, root, mp, 0) == 0 &&
                mount(t, x, in, 0) == 0;
    bool dead = made && sa_kill(a);
    struct Spoor *g0 = NULL, *g1 = NULL, *g2 = NULL, *g3 = NULL;
    int  why0 = 0, why1 = 0;
    int  rc0  = dead ? stalk_cross_mounts(who, mp, &g0, NULL, &why0) : 7;
    bool post = dead && sa_post(b);
    int  rc1  = post ? stalk_cross_mounts(who, mp, &g1, NULL, &why1) : 7;
    u32  fl = 0;
    struct Spoor *l = post ? mount_lookup(t, mp, &fl) : NULL;
    bool kept = l == root;
    if (post) who->territory = u;
    int  rc2 = post ? stalk_cross_mounts(who, mp, &g2, NULL, NULL) : 7;
    if (post) { who->territory = t; unmount(t, in); }
    int  rc3 = post ? stalk_cross_mounts(who, mp, &g3, NULL, NULL) : 7;
    bool other = g2 && g2->devno != root->devno, now = g3 && g2 && g3->devno == g2->devno;

    if (l)  spoor_clunk(l);
    if (g0) spoor_clunk(g0);
    if (g1) spoor_clunk(g1);
    if (g2) spoor_clunk(g2);
    if (g3) spoor_clunk(g3);
    if (made) { unmount(t, mp); if (!post) unmount(t, in); }
    if (u)    territory_unref(u);
    if (in)   spoor_clunk(in);
    if (root) spoor_clunk(root);
    if (x)    spoor_clunk(x);
    if (mp)   spoor_clunk(mp);
    bool buried = sa_kill(b);
    sa_maker_ends(who);
    srv_registry_reset();
    TEST_ASSERT(made && post && buried, "premise: a directory of a service's tree is covered in one namespace");
    TEST_ASSERT(rc0 == -1 && why0 != 0, "premise: with no service the mount is dead");
    TEST_ASSERT(rc1 == -1 && why1 == why0, "with the service back it stays so there: the cover would be gone");
    TEST_ASSERT(kept, "its entry keeps the source it had");
    TEST_ASSERT(rc2 == 0 && other, "CONTROL: a namespace that covers nothing goes into the new tree");
    TEST_ASSERT(rc3 == 0 && now, "and so does the first once it has unmounted the cover");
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
    const u32 edits = m ? territory_mount_edits(t) : 0;
    int  rc = m ? mount_source_replace(t, old, now) : 7;
    const bool counted = m && territory_mount_edits(t) != edits;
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
    TEST_ASSERT(counted, "which is an edit of the table");
    TEST_ASSERT(both, "and what the entry says of its device goes with it");
    TEST_ASSERT(ring, "premise: a mount that leads from the third tree back to the first point");
    TEST_EXPECT_EQ(rc2, MOUNT_REPLACE_RING, "a source that would close a ring of mounts is refused (I-3)");
    TEST_ASSERT(kept, "and the entry keeps the one it had");
    TEST_EXPECT_EQ(refs, 5, "every reference came back");
}

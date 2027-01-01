// P5-corvus-srv-impl-a3b / -a3c — kernel-internal tests for the /srv
// per-connection layer: the devsrv walk op, the client-connect path, the
// accept backlog + SYS_SRV_ACCEPT, the connection-Spoor I/O ops,
// connection teardown (a3b), and SYS_SRV_PEER (a3c).
//
// Coverage:
//
//   devsrv.walk_service
//     A walk of the /srv root with a posted service name yields a service
//     Spoor (QTFILE, a devsrv_svc_ref aux); a walk of an unposted name or
//     two components deep fails; a clone (nname=0) stays a /srv root.
//
//   devsrv.accept_immediate
//     With a connection already backlogged, SYS_SRV_ACCEPT returns at once
//     with a KObj_Spoor server endpoint and drains the backlog; the
//     endpoint and the client handle name the same SrvConn.
//
//   devsrv.accept_blocks_then_wakes
//     SYS_SRV_ACCEPT on an empty backlog blocks (THREAD_SLEEPING, the
//     accept-rendez waiter); a client connect wakes it.
//
//   devsrv.conn_io
//     corvus reads c2s bytes off its accepted endpoint via SYS_READ and
//     writes s2c bytes via SYS_WRITE; an empty live connection reads 0;
//     closing the endpoint tears the connection down.
//
//   devsrv.conn_release
//     The connection is held by the client handle + corvus's endpoint;
//     closing one tears the transport down but does not free; closing the
//     last reference frees the SrvConn.
//
//   devsrv.poster_exit_drains_backlog
//     srv_proc_exit_notify on the poster tombstones the service AND tears
//     down + drains every pending backlog connection.
//
//   devsrv.srv_peer_identity
//     SYS_SRV_PEER returns the connection's kernel-stamped peer identity
//     (stripes, console bit, caps); the caps read is live — a mutation of
//     the peer's caps shows on the next call.
//
//   devsrv.srv_peer_dead_peer
//     The dead-Proc guard: a zombie / reaped peer fail-closes caps and the
//     alive bit to 0, while the immutable stripes survives.
//
//   devsrv.srv_peer_renderer_flag
//     cfg-3: srv_peer_info.flags stamps SRV_PEER_FLAG_CONSOLE_RENDERER iff
//     the peer holds the LIVE console-renderer role at query time — absent
//     before the claim, present after, gone again after a release (the
//     revocation-correct live re-check), and fail-closed 0 for a dead peer
//     even while the (dangling) role pointer still names it.
//
//   devsrv.srv_peer_child, devsrv.srv_peer_child_gate
//     SYS_SRV_PEER_CHILD: the peer's living direct child and nobody else, for
//     the poster only, on the accepted end only.
//
//   devsrv.srv_peer_record_whole
//     Either call's record reaches the caller whole, or nothing of it does.
//
//   devsrv.srv_peer_gate
//     Only the service poster may query a connection's peer — a non-poster,
//     even one holding the connection endpoint, is refused; the endpoint
//     must be a KObj_Spoor.
//
//   devsrv.srv_peer_bad_args
//     SYS_SRV_PEER rejects a NULL Proc / NULL out / bad handle.
//
// Each test calls srv_registry_reset() first so it starts from an empty
// registry (the harness runs tests sequentially in one address space).
// The srv_peer tests link their client Proc into the process table
// (make_linked_test_proc) so the live-caps scan can find it.

#include "test.h"

#include <thylacine/9p_client.h>
#include <thylacine/9p_srvconn_transport.h>
#include <thylacine/allowance.h>
#include <thylacine/burrow.h>
#include <thylacine/caps.h>
#include <thylacine/dev.h>
#include <thylacine/devsrv.h>
#include <thylacine/dma_handle.h>
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/image.h>
#include <thylacine/poll.h>
#include <thylacine/memaccount.h>
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/seat.h>
#include <thylacine/spoor.h>
#include <thylacine/srvconn.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vma.h>
#include <thylacine/voucher.h>
#include <thylacine/weft.h>
#include <thylacine/devctl.h>

#include "../../arch/arm64/uaccess.h"
#include "../../mm/phys.h"             // the user pool
#include "../../mm/slub.h"             // kzalloc (the kernel-attach write buffer)

// ---------------------------------------------------------------------------
// Helpers.
// ---------------------------------------------------------------------------

static struct Proc *make_test_proc(void) {
    return proc_alloc();
}

static struct Proc *make_marked_test_proc(void) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    proc_mark_may_post_service(p);
    return p;
}

static void drop_test_proc(struct Proc *p) {
    if (!p) return;
    test_proc_free_drained(p);
}

// A test Proc spliced into the process table so proc_peer_snapshot_by_stripes
// (the SYS_SRV_PEER live-caps scan) can find it — a bare proc_alloc'd
// Proc is invisible to the kproc-rooted table walk.
static struct Proc *make_linked_test_proc(void) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    proc_test_link(p);
    return p;
}

// Tear down a make_linked_test_proc Proc: unlink from the table first so
// no dangling pointer remains, then free. proc_test_unlink is idempotent,
// so a test that already unlinked `p` may still call this.
static void drop_linked_test_proc(struct Proc *p) {
    if (!p) return;
    proc_test_unlink(p);
    test_proc_free_drained(p);
}

// post_svc_byte — post a byte-mode service into the boot registry via the
// production create=post path (devsrv_post_listener on a transient boot /srv
// root). Replaces the retired SYS_POST_SERVICE[_BYTE] name-only entry
// (stalk-3c). Byte mode so the per-test connect (connect_byte) returns
// without a server handshake; none of these tests assert the service mode.
// Returns the listener handle (>= 0) or -1.
static int post_svc_byte(struct Proc *p, const char *name, size_t name_len) {
    struct Spoor *root = devsrv_attach_registry(srv_boot_registry());
    if (!root) return -1;
    int h = devsrv_post_listener(p, root, name, name_len, SRV_MODE_BYTE, false, false, false);
    spoor_clunk(root);
    return h;
}

// connect_byte — open=connect to a byte-mode /srv service: walk /srv/<name>
// to a service-ref Spoor, then devsrv_open_connect -> a CLIENT-direction
// byte-conn endpoint Spoor (CSRVCLIENT). Returns the conn Spoor or NULL; the
// caller owns it (wrap in a KOBJ_SPOOR handle or spoor_clunk). Byte-mode (not
// 9P) so the connect returns without a server handshake -- a unit test has no
// server thread to answer Tversion/Tattach. `name` must be NUL-terminated.
static struct Spoor *connect_byte(struct Proc *p, const char *name) {
    // (U) the connect gate (STALK-DESIGN 5.2 / D8) refuses a capless Proc on a
    // TCB-posted byte service. These tests model a LEGITIMATE dialer -- in
    // production joey, login, or the per-user home proxy, each of which holds
    // CAP_TCB_DIAL -- so the capability is stamped for the duration of the
    // connect and every test goes on exercising its own subject. The gate's own
    // arms are asserted in devsrv.srv_connect_gate{,_decides}.
    //
    // SAVED AND RESTORED, not simply OR-ed in: a fixture that silently widens
    // its argument's authority and leaves it widened corrupts any later
    // assertion ABOUT that authority. It did exactly that -- srv_peer_identity
    // sets client->caps and then asserts SYS_SRV_PEER reads it back, and an
    // un-restored stamp made the live read return the extra bit (audit F2).
    // The gate only consults caps AT the connect, so the narrow scope is
    // sufficient as well as safer.
    caps_t lc_saved_caps = p->caps;
    p->caps |= CAP_TCB_DIAL;
    struct Spoor *root = devsrv_attach_registry(srv_boot_registry());
    if (!root) { p->caps = lc_saved_caps; return NULL; }
    struct Spoor *sref = spoor_clone(root);
    if (!sref) { spoor_clunk(root); p->caps = lc_saved_caps; return NULL; }
    const char *names[1] = { name };
    struct Walkqid *w = devsrv.walk(root, sref, names, 1);
    if (!w) { spoor_clunk(sref); spoor_clunk(root); p->caps = lc_saved_caps; return NULL; }
    walkqid_free(w);
    struct Spoor *cs = devsrv_open_connect(p, sref, /*omode ORDWR*/ 2);
    spoor_clunk(sref);                 // the spent quarry (open-returns-new)
    spoor_clunk(root);
    p->caps = lc_saved_caps;
    return cs;
}

// ---------------------------------------------------------------------------
// devsrv.walk_service
// ---------------------------------------------------------------------------

void test_devsrv_walk_service(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "proc_alloc + mark");
    TEST_ASSERT(post_svc_byte(corvus, "corvus", 6) >= 0,
        "post \"corvus\"");

    struct Spoor *root = devsrv.attach(NULL);
    TEST_ASSERT(root != NULL, "devsrv.attach yields the /srv root");
    TEST_EXPECT_EQ((int)root->qid.type, (int)QTDIR, "/srv root is QTDIR");

    // Walk root → "corvus" yields a service Spoor.
    struct Spoor *nc = spoor_clone(root);
    TEST_ASSERT(nc != NULL, "spoor_clone for the walk target");
    const char *names[1] = { "corvus" };
    struct Walkqid *w = devsrv.walk(root, nc, names, 1);
    TEST_ASSERT(w != NULL, "walk /srv/corvus succeeds");
    TEST_EXPECT_EQ(w->nqid, 1, "one component walked");
    TEST_EXPECT_EQ(w->spoor, nc, "walk positions the supplied Spoor");
    TEST_EXPECT_EQ((int)nc->qid.type, (int)QTFILE,
        "the service Spoor is a file (QTFILE)");
    struct devsrv_svc_ref *ref = (struct devsrv_svc_ref *)nc->aux;
    TEST_ASSERT(ref != NULL, "the service Spoor carries an aux");
    TEST_EXPECT_EQ(ref->magic, DEVSRV_SVC_MAGIC,
        "the aux is a devsrv_svc_ref");
    TEST_EXPECT_EQ((int)ref->name_len, 6, "the aux records the service name");
    walkqid_free(w);
    spoor_clunk(nc);                       // → devsrv_close frees the aux

    // A walk of a name with no LIVE service → NULL.
    struct Spoor *nc2 = spoor_clone(root);
    TEST_ASSERT(nc2 != NULL, "spoor_clone");
    const char *miss[1] = { "absent" };
    TEST_ASSERT(devsrv.walk(root, nc2, miss, 1) == NULL,
        "walk of an unposted name → NULL");
    spoor_clunk(nc2);

    // A walk deeper than one component → NULL (no /srv/<name>/<path> yet).
    struct Spoor *nc3 = spoor_clone(root);
    TEST_ASSERT(nc3 != NULL, "spoor_clone");
    const char *deep[2] = { "corvus", "ctl" };
    TEST_ASSERT(devsrv.walk(root, nc3, deep, 2) == NULL,
        "walk two components deep → NULL");
    spoor_clunk(nc3);

    // A clone (nname == 0) → the supplied Spoor becomes a FRESH /srv root
    // instance over the SAME registry (stalk-3a: the cross_mounts clone-walk;
    // the clone takes its own registry ref, dropped at devsrv_close). Pre-
    // stalk-3a the root carried no aux; now it names its SrvRegistry.
    struct Spoor *nc4 = spoor_clone(root);
    TEST_ASSERT(nc4 != NULL, "spoor_clone");
    struct Walkqid *wc = devsrv.walk(root, nc4, NULL, 0);
    TEST_ASSERT(wc != NULL, "clone walk (nname=0) succeeds");
    TEST_EXPECT_EQ(wc->nqid, 0, "clone walks zero components");
    TEST_ASSERT(nc4->aux == root->aux,
        "the cloned root names the same registry as its source");
    TEST_ASSERT(*(const u64 *)nc4->aux == SRV_REGISTRY_MAGIC,
        "the cloned root's aux is the SrvRegistry (SRV_REGISTRY_MAGIC)");
    walkqid_free(wc);
    spoor_clunk(nc4);

    spoor_clunk(root);
    srv_registry_reset();
    drop_test_proc(corvus);
}

// ---------------------------------------------------------------------------
// devsrv.open_connect_byte — the stalk-3b-β open=connect path (byte-mode).
//
// devsrv_open_connect on a byte-mode service-ref Spoor mints a SrvConn, enqueues
// it on the accept backlog, and returns a CLIENT-direction byte-conn Spoor
// (CSRVCLIENT). The endpoint is a KOBJ_SPOOR and is non-dup-able (the dc='s'
// guard). The 9p-mode path (corvus) is E2E-proven once the clients migrate (3b-β-C)
// since it drives a Tversion/Tattach handshake against a live server.
// ---------------------------------------------------------------------------

void test_devsrv_open_connect_byte(void) {
    srv_registry_reset();

    struct Proc *server = make_marked_test_proc();
    TEST_ASSERT(server != NULL, "server proc");
    TEST_ASSERT(post_svc_byte(server, "stratum-fs", 10) >= 0,
        "post byte-mode \"stratum-fs\"");
    struct SrvService *svc = srv_lookup_in(srv_boot_registry(), "stratum-fs", 10);
    TEST_ASSERT(svc != NULL, "the byte service is registered");

    // Walk /srv -> a service-ref Spoor (devsrv_walk's product).
    struct Spoor *root = devsrv.attach(NULL);
    TEST_ASSERT(root != NULL, "devsrv root");
    struct Spoor *sref = spoor_clone(root);
    TEST_ASSERT(sref != NULL, "spoor_clone for the service-ref");
    const char *names[1] = { "stratum-fs" };
    struct Walkqid *w = devsrv.walk(root, sref, names, 1);
    TEST_ASSERT(w != NULL && w->spoor == sref, "walk /srv/stratum-fs");
    walkqid_free(w);

    // A client opens it. Byte-mode -> a CLIENT-direction byte-conn Spoor. The
    // service-ref Spoor is NOT consumed (stalk clunks the spent quarry); the test
    // clunks it below, mirroring the resolver.
    struct Proc *client = make_test_proc();
    TEST_ASSERT(client != NULL, "client proc");
    // (U) the connect gate: model a LEGITIMATE dialer (production: joey / login /
    // the home proxy, all CAP_TCB_DIAL holders). Restored straight after, so no
    // later assertion ABOUT client->caps sees the fixture's stamp (audit F2).
    caps_t saved_caps = client->caps;
    client->caps |= CAP_TCB_DIAL;
    struct Spoor *cs = devsrv_open_connect(client, sref, /*omode ORDWR*/ 2);
    client->caps = saved_caps;
    TEST_ASSERT(cs != NULL, "devsrv_open_connect -> a conn Spoor");
    TEST_ASSERT(cs != sref, "the returned endpoint is a NEW Spoor (open-returns-new)");
    TEST_EXPECT_EQ((int)cs->dc, (int)'s', "the conn Spoor is a devsrv Spoor");
    TEST_ASSERT((cs->flag & CSRVCLIENT) != 0, "the conn Spoor is the CLIENT endpoint");
    TEST_ASSERT((cs->flag & COPEN) != 0, "the conn Spoor is opened");
    struct SrvConn *cn = devsrv_conn_of(cs);
    TEST_ASSERT(cn != NULL, "the conn Spoor names a SrvConn");
    TEST_ASSERT(srvconn_is_live(cn), "the SrvConn is live");
    TEST_EXPECT_EQ(srv_backlog_depth(svc), 1, "the connection is enqueued for accept");
    spoor_clunk(sref);                 // the spent quarry (stalk would clunk it)

    // The connection endpoint is non-dup-able: install it as a KOBJ_SPOOR handle
    // and assert handle_dup refuses it (the dc='s' NoSrvSpoorDup guard).
    hidx_t ch = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(ch >= 0, "install the conn Spoor as a KOBJ_SPOOR handle");
    TEST_EXPECT_EQ(handle_dup(client, ch, RIGHT_READ), -1,
        "dup of a devsrv conn Spoor (dc='s') -> -1 (NoSrvSpoorDup)");

    // LINEAGE L-3c: the SAME guard on the fork copy, because both create a
    // second handle naming this one connection. This leg is why the guard is
    // one shared predicate: a devsrv Spoor is the only case where the kind
    // (KOBJ_SPOOR) is admissible and the OBJECT is not, so a copy written
    // against kinds alone would pass every other test in the tree and inherit
    // a /srv connection into a child -- blurring the kernel-stamped
    // SO_PEERCRED origin the whole handles.tla SrvHandlesAtOrigin rests on.
    struct Proc *forked = make_test_proc();
    TEST_ASSERT(forked != NULL, "a stand-in forked child");
    TEST_EXPECT_EQ(handle_table_copy_into(forked, client), 0,
        "a devsrv conn Spoor does NOT cross a fork (dc='s'), even though "
        "KOBJ_SPOOR is a transferable kind");
    TEST_EXPECT_EQ(handle_table_count(forked->handles), 0,
        "the child's table is empty -- the skip left no handle behind");
    drop_test_proc(forked);

    handle_close(client, ch);          // releases cs (devsrv_close: not kernel-attached -> teardown + unref)

    // A connect against a TOMBSTONED service mints no service-ref (walk fails),
    // so open=connect is unreachable; the poster-exit also drained the backlog.
    srv_proc_exit_notify(server);
    struct Spoor *sref2 = spoor_clone(root);
    TEST_ASSERT(sref2 != NULL, "spoor_clone");
    TEST_ASSERT(devsrv.walk(root, sref2, names, 1) == NULL,
        "walk of a tombstoned service -> NULL (no service-ref minted)");
    spoor_clunk(sref2);

    spoor_clunk(root);
    srv_registry_reset();
    drop_test_proc(client);
    drop_test_proc(server);
}

// ---------------------------------------------------------------------------
// devsrv.conn_ends -- IMPERIUM-DESIGN 11.3 item 10, /ctl/9p-sessions. A conn's
// counters belong to its two ends: the connecting Proc's principal, captured
// at the connect, and the poster's, captured at the post. Both go into the
// SrvConn by value; the row renders numbers to either end and "-" to anyone
// else (the system principal and a hostowner are devctl.counters_gated's).
// ---------------------------------------------------------------------------

#define ENDS_BUF 4096u
static char *fx_ends_buf(void) {
    static void *slot;
    return test_fixture(&slot, ENDS_BUF);
}

// The conn row whose peer is `pid`, as a reader of `principal` sees it: true
// with *counted set when its byte counters are numbers, false when no such
// row was rendered.
static bool ends_row_counted(u32 principal, int pid, bool *counted) {
    struct Proc r;
    for (size_t i = 0; i < sizeof(r); i++) ((u8 *)&r)[i] = 0;
    r.principal_id = principal;
    size_t n = devctl_format_9p_sessions_for_test(&r, fx_ends_buf(), ENDS_BUF);
    char want[32] = "conn peer=";
    size_t wl = 10;
    char digits[12];
    int nd = 0;
    for (unsigned v = (unsigned)pid; nd == 0 || v; v /= 10) digits[nd++] = (char)('0' + v % 10);
    while (nd) want[wl++] = digits[--nd];
    want[wl++] = ' ';
    for (size_t i = 0; i + wl <= n; i++) {
        if (i && fx_ends_buf()[i - 1] != '\n') continue;
        size_t j = 0;
        while (j < wl && fx_ends_buf()[i + j] == want[j]) j++;
        if (j != wl) continue;
        for (size_t k = i + wl; k + 6 <= n && fx_ends_buf()[k] != '\n'; k++) {
            if (fx_ends_buf()[k] == ' ' && fx_ends_buf()[k + 1] == 'c' && fx_ends_buf()[k + 2] == '2' &&
                fx_ends_buf()[k + 3] == 's' && fx_ends_buf()[k + 4] == '=') {
                *counted = fx_ends_buf()[k + 5] != '-';
                return true;
            }
        }
        return false;
    }
    return false;
}

void test_devsrv_conn_ends(void) {
    srv_registry_reset();
    struct Proc *server = make_marked_test_proc();
    struct Proc *client = make_test_proc();
    TEST_ASSERT(server != NULL && client != NULL, "server and client procs");
    server->principal_id = 0x5E5Eu;
    client->principal_id = 0xC11Eu;
    TEST_ASSERT(post_svc_byte(server, "ends-probe", 10) >= 0, "post \"ends-probe\"");
    // The poster's identity is the post's: a later change moves no end.
    server->principal_id = 0x7777u;

    struct Spoor *cs = connect_byte(client, "ends-probe");
    TEST_ASSERT(cs != NULL, "connect to \"ends-probe\"");
    struct SrvConn *cn = devsrv_conn_of(cs);
    TEST_ASSERT(cn != NULL, "the conn Spoor names a SrvConn");
    TEST_EXPECT_EQ(cn->peer_principal, 0xC11Eu, "the connecting Proc's principal is the client end");
    TEST_EXPECT_EQ(cn->server_principal, 0x5E5Eu, "the poster's principal at the post is the server end");

    bool counted = false;
    TEST_ASSERT(ends_row_counted(0xC11Eu, client->pid, &counted) && counted,
                "the client end reads the conn's counters");
    counted = false;
    TEST_ASSERT(ends_row_counted(0x5E5Eu, client->pid, &counted) && counted,
                "the server end reads the conn's counters");
    counted = true;
    TEST_ASSERT(ends_row_counted(0x7777u, client->pid, &counted) && !counted,
                "the poster's later principal is not an end");
    counted = true;
    TEST_ASSERT(ends_row_counted(0xD00Du, client->pid, &counted) && !counted,
                "a third principal reads '-'");

    spoor_clunk(cs);
    srv_proc_exit_notify(server);
    srv_registry_reset();
    drop_test_proc(client);
    drop_test_proc(server);
}

// ---------------------------------------------------------------------------
// devsrv.kernel_attached_io_refused — stalk-3b-E F1 regression.
//
// After SYS_ATTACH_9P_SRV wraps a byte-conn endpoint (srvconn_set_kernel_
// attached), the c2s/s2c rings are load-bearing for the kernel 9P client.
// A direct read/write on the still-held CSRVCLIENT conn Spoor must be
// REFUSED -- otherwise it drains/interleaves bytes meant for that client
// and corrupts the 9P wire (the same hazard the KOBJ_SRV r/w arms guard;
// the endpoint moved KObj_Srv -> KOBJ_SPOOR in C1 so the I/O guard had to
// follow into devsrv_read/write). Pre-fix the kernel-attached read would
// drain the staged s2c bytes (return 5); post-fix the guard returns -1.
// ---------------------------------------------------------------------------

void test_devsrv_kernel_attached_io_refused(void) {
    srv_registry_reset();

    struct Proc *server = make_marked_test_proc();
    TEST_ASSERT(server != NULL, "server proc");
    TEST_ASSERT(post_svc_byte(server, "stratum-fs", 10) >= 0,
        "post byte-mode \"stratum-fs\"");

    struct Spoor *root = devsrv.attach(NULL);
    TEST_ASSERT(root != NULL, "devsrv root");
    struct Spoor *sref = spoor_clone(root);
    TEST_ASSERT(sref != NULL, "spoor_clone for the service-ref");
    const char *names[1] = { "stratum-fs" };
    struct Walkqid *w = devsrv.walk(root, sref, names, 1);
    TEST_ASSERT(w != NULL && w->spoor == sref, "walk /srv/stratum-fs");
    walkqid_free(w);

    struct Proc *client = make_test_proc();
    TEST_ASSERT(client != NULL, "client proc");
    // (U) the connect gate: model a LEGITIMATE dialer (production: joey / login /
    // the home proxy, all CAP_TCB_DIAL holders). Restored straight after, so no
    // later assertion ABOUT client->caps sees the fixture's stamp (audit F2).
    caps_t saved_caps = client->caps;
    client->caps |= CAP_TCB_DIAL;
    struct Spoor *cs = devsrv_open_connect(client, sref, /*omode ORDWR*/ 2);
    client->caps = saved_caps;
    TEST_ASSERT(cs != NULL, "devsrv_open_connect -> a conn Spoor");
    TEST_ASSERT((cs->flag & CSRVCLIENT) != 0, "the conn Spoor is the CLIENT endpoint");
    struct SrvConn *cn = devsrv_conn_of(cs);
    TEST_ASSERT(cn != NULL, "the conn Spoor names a SrvConn");
    spoor_clunk(sref);                 // the spent quarry (stalk would clunk it)

    // Control: BEFORE kernel-attach the CSRVCLIENT I/O path is live. The
    // server stages bytes on s2c; the client read drains them; a client
    // write fills c2s.
    u8 pong[5] = { 'P', 'O', 'N', 'G', '\n' };
    TEST_EXPECT_EQ(srvconn_server_send(cn, pong, 5), 5L,
        "server stages 5 bytes on s2c");
    u8 rbuf[16];
    TEST_EXPECT_EQ(cs->dev->read(cs, rbuf, 16, 0), 5L,
        "pre-attach: client read drains s2c (path live)");
    u8 hi[3] = { 'H', 'I', '\n' };
    TEST_EXPECT_EQ(cs->dev->write(cs, hi, 3, 0), 3L,
        "pre-attach: client write fills c2s (path live)");

    // stalk-3b-E F1: after kernel-attach, direct I/O on the endpoint is
    // refused. Stage fresh s2c bytes so a pre-fix read would return 5
    // (not block on an empty ring) -- the guard must beat the drain.
    srvconn_set_kernel_attached(cn);
    TEST_EXPECT_EQ(srvconn_server_send(cn, pong, 5), 5L,
        "server stages 5 more bytes on s2c");
    TEST_EXPECT_EQ(cs->dev->read(cs, rbuf, 16, 0), -1L,
        "kernel-attached: client read REFUSED (F1)");
    TEST_EXPECT_EQ(cs->dev->write(cs, hi, 3, 0), -1L,
        "kernel-attached: client write REFUSED (F1)");

    // Release the conn Spoor. devsrv_close honors kernel_attached (skip
    // teardown, just unref the Spoor's create-ref); the backlog ref drops
    // at srv_registry_reset, freeing the SrvConn.
    spoor_clunk(cs);
    spoor_clunk(root);
    srv_registry_reset();
    drop_test_proc(client);
    drop_test_proc(server);
}

// ---------------------------------------------------------------------------
// devsrv.kernel_attached_server_close_eofs — #841 regression.
//
// A kernel-attached SrvConn is one whose c2s/s2c rings the kernel 9P client
// drives (devsrv_open's 9p-mode path / SYS_ATTACH_9P_SRV). devsrv_close honors
// kernel_attached by SKIPPING teardown -- BUT that skip is correct ONLY for the
// CLIENT endpoint (its rings stay live for the kernel client; teardown migrates
// to the adapter's transport.close at p9_attached_destroy). The SERVER endpoint
// (corvus's accepted Spoor -- NO CSRVCLIENT) is the OTHER side of the SAME
// shared SrvConn, carrying the kernel_attached flag the CLIENT's attach set; its
// close means the 9P server is GONE and MUST tear the conn down so the kernel
// client's blocked recv wakes with EOF (ARCH section 21.10: a no-timeout client
// observes connection death via EOF, never a per-op timeout).
//
// Pre-fix devsrv_close skipped teardown on BOTH endpoints when kernel_attached,
// so corvus's post-BadFormat server-side close left joey's rings live + EOF-less
// -> joey's t_close-driven Tclunk blocked forever (the #841 boot hang the no-
// timeout client exposed; the retired 30s per-op deadline had masked it).
// ---------------------------------------------------------------------------

void test_devsrv_kernel_attached_server_close_eofs(void) {
    // Part A: a SERVER-endpoint close on a kernel-attached conn MUST tear down.
    struct SrvConn *cn = srvconn_create(0, 1, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create (server-close case)");
    srvconn_set_kernel_attached(cn);
    TEST_ASSERT(srvconn_is_live(cn), "conn born live");
    srvconn_ref(cn);                                    // inspection ref (survives the Spoor close)
    struct Spoor *srv_ep = devsrv_make_conn_spoor(cn);  // SERVER endpoint: no CSRVCLIENT
    TEST_ASSERT(srv_ep != NULL, "server-endpoint conn Spoor");
    TEST_ASSERT((srv_ep->flag & CSRVCLIENT) == 0,
        "the accepted Spoor is the SERVER endpoint (no CSRVCLIENT)");
    spoor_clunk(srv_ep);                                // -> devsrv_close
    TEST_ASSERT(!srvconn_is_live(cn),
        "#841: server-side close of a kernel-attached conn TEARS DOWN (EOFs the rings)");
    srvconn_unref(cn);                                  // drop inspection ref -> free

    // Part B (control): a CLIENT-endpoint close on a kernel-attached conn must
    // SKIP teardown -- its rings are load-bearing for the kernel 9P client.
    struct SrvConn *cn2 = srvconn_create(0, 1, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn2 != NULL, "srvconn_create (client-close case)");
    srvconn_set_kernel_attached(cn2);
    srvconn_ref(cn2);                                   // inspection ref
    struct Spoor *cli_ep = devsrv_make_conn_spoor(cn2);
    TEST_ASSERT(cli_ep != NULL, "client-endpoint conn Spoor");
    cli_ep->flag |= CSRVCLIENT;                         // the CLIENT direction
    spoor_clunk(cli_ep);                                // -> devsrv_close (skip teardown)
    TEST_ASSERT(srvconn_is_live(cn2),
        "client-side close of a kernel-attached conn SKIPS teardown (rings stay live)");
    srvconn_teardown(cn2);                              // explicit cleanup
    srvconn_unref(cn2);                                 // -> free
}

// ---------------------------------------------------------------------------
// devsrv.kernel_attach_* -- the take ends EL0 I/O already past the entry check.
//
// devsrv.kernel_attached_io_refused covers an EL0 op that arrives after the
// kernel 9P client takes the conn (srvconn_set_kernel_attached). These cover
// the ops already past devsrv's check when the take comes: a write parked on a
// full c2s, a read parked on an empty s2c, a poller, and an op between the
// check and the ring. Each test records what it saw, tears the conn down --
// which ends any op a red verdict left parked -- and joins its threads, and
// only then asserts, so a red leaves nothing parked for the tests after it.
// ---------------------------------------------------------------------------

#define KA_TAIL      7u                              // a write's bytes past c2s's capacity
#define KA_QUIET_NS  (20ull * 1000ull * 1000ull)

struct ka_rig {
    struct Proc    *server, *client;
    struct Spoor   *cs;           // the client endpoint (CSRVCLIENT)
    struct SrvConn *cn;
};

static struct Spoor   *volatile g_ka_cs;
static struct SrvConn *volatile g_ka_cn;
// On the heap, allocated once and never freed: every static counts against the kernel's
// window (ARCH 6.2; the image with the tests sits near it), and the writer thread may outlive a
// failed test, so test_scratch will not do.
#define KA_WBUF_LEN  (2u * SRVCONN_MSIZE + KA_TAIL)
static u8            *g_ka_wbuf;
static u8             g_ka_rbuf[64];
static volatile long  g_ka_wlen;
static volatile u32   g_ka_ran[2];
static volatile long  g_ka_rc[2];
static volatile bool  g_ka_exited[2];

static void ka_quiet(u64 ns) {
    u64 t0 = timer_now_ns();
    while (timer_now_ns() - t0 < ns) sched();
}

// A byte-mode conn with its client endpoint open and both rings empty.
static bool ka_setup(struct ka_rig *r) {
    r->server = r->client = NULL;
    r->cs = NULL;
    r->cn = NULL;
    for (u32 i = 0; i < 2u; i++) {
        g_ka_ran[i] = 0; g_ka_rc[i] = -999; g_ka_exited[i] = false;
    }
    srv_registry_reset();
    r->server = make_marked_test_proc();
    if (!r->server || post_svc_byte(r->server, "ka-svc", 6) < 0) return false;
    r->client = make_test_proc();
    if (!r->client) return false;
    r->cs = connect_byte(r->client, "ka-svc");
    if (!r->cs) return false;
    r->cn = devsrv_conn_of(r->cs);
    g_ka_cs = r->cs;
    g_ka_cn = r->cn;
    return r->cn != NULL && (r->cs->flag & CSRVCLIENT) != 0;
}

// The teardown latches EOF, which ends every parked op; then each thread (slot
// i of g_ka_*) is joined. One that never exits is left with the conn and the
// Procs it may still touch rather than freed under it.
static bool ka_teardown(struct ka_rig *r, struct Thread *const *t, u32 nt) {
    if (r->cn) srvconn_teardown(r->cn);
    bool joined = true;
    for (u32 i = 0; i < nt; i++) {
        if (!t[i]) continue;
        TEST_YIELD_UNTIL_SOFT(g_ka_exited[i]);
        if (!g_ka_exited[i] || !test_kthread_join_free(t[i], &g_ka_exited[i])) joined = false;
    }
    if (!joined) return false;
    if (r->cs) spoor_clunk(r->cs);
    srv_registry_reset();
    drop_test_proc(r->client);
    drop_test_proc(r->server);
    return true;
}

static void ka_writer(void) {           // slot 0: devsrv's blocking write
    g_ka_ran[0]++;
    g_ka_rc[0] = g_ka_cs->dev->write(g_ka_cs, g_ka_wbuf, g_ka_wlen, 0);
    g_ka_ran[0]++;
    test_kthread_park_terminal(&g_ka_exited[0]);
}

static void ka_reader(void) {           // slot 0: devsrv's blocking read
    g_ka_ran[0]++;
    g_ka_rc[0] = g_ka_cs->dev->read(g_ka_cs, g_ka_rbuf, 16, 0);
    g_ka_ran[0]++;
    test_kthread_park_terminal(&g_ka_exited[0]);
}

static void ka_kernel_reader(void) {    // slot 0: the kernel 9P client's recv
    g_ka_ran[0]++;
    g_ka_rc[0] = srvconn_client_recv(g_ka_cn, g_ka_rbuf, 16);
    g_ka_ran[0]++;
    test_kthread_park_terminal(&g_ka_exited[0]);
}

static void ka_el0_reader(void) {       // slot 1: an EL0 read past devsrv's check
    g_ka_ran[1]++;
    g_ka_rc[1] = srvconn_client_recv_user(g_ka_cn, g_ka_rbuf + 32, 16);
    g_ka_ran[1]++;
    test_kthread_park_terminal(&g_ka_exited[1]);
}

// A write of c2s's capacity and KA_TAIL bytes more fills c2s and parks for
// room. The take alone, with nothing drained, must end it: it returns the
// bytes it wrote before the take, and none of its tail follows them.
void test_devsrv_kernel_attach_ends_a_parked_write(void) {
    struct ka_rig r;
    bool premise = ka_setup(&r);
    u32 cap = premise ? r.cn->c2s.cap : 0u;
    if (premise && !g_ka_wbuf) g_ka_wbuf = kzalloc(KA_WBUF_LEN, 0);
    premise = premise && g_ka_wbuf && cap > 0u && cap + KA_TAIL <= KA_WBUF_LEN;
    struct Thread *w = NULL;
    if (premise) {
        for (u32 i = 0; i < cap; i++) g_ka_wbuf[i] = 'Q';
        for (u32 i = 0; i < KA_TAIL; i++) g_ka_wbuf[cap + i] = 'Z';
        g_ka_wlen = (long)(cap + KA_TAIL);
        w = test_kthread_create(ka_writer);
        if (w) ready(w);
    }
    if (w) TEST_YIELD_UNTIL_SOFT(w->state == THREAD_SLEEPING && r.cn->c2s.count == cap);
    bool parked = w && g_ka_ran[0] == 1u && w->state == THREAD_SLEEPING &&
                  r.cn->c2s.count == cap && r.cn->c2s.writing;
    bool returned = false;
    long rc = -999;
    u32 held = 0, q = 0, z = 0, other = 0;
    if (parked) {
        srvconn_set_kernel_attached(r.cn);
        TEST_YIELD_UNTIL_SOFT(g_ka_ran[0] >= 2u);
        returned = g_ka_ran[0] >= 2u;
        rc = g_ka_rc[0];
        held = r.cn->c2s.count;
        // Then the server drains c2s: the write's prefix, and nothing after it.
        u8 d[512];
        for (u32 n = 0; n < cap / (u32)sizeof(d) + 8u; n++) {
            long got = srvconn_server_recv(r.cn, d, (long)sizeof(d));
            if (got <= 0) break;
            for (long i = 0; i < got; i++) {
                if (d[i] == 'Q') q++;
                else if (d[i] == 'Z') z++;
                else other++;
            }
        }
    }
    struct Thread *ts[1] = { w };
    bool clean = ka_teardown(&r, ts, 1u);
    TEST_ASSERT(premise, "premise: a byte conn's client endpoint, and a write of c2s's capacity and more");
    TEST_ASSERT(parked, "premise: the write filled c2s and parked for room, holding the writer role");
    TEST_ASSERT(returned, "the take ended the parked write, with nothing drained");
    TEST_EXPECT_EQ(rc, (long)cap, "the write returned the bytes it wrote before the take");
    TEST_EXPECT_EQ(held, cap, "c2s still held them");
    TEST_ASSERT(q == cap && z == 0u && other == 0u,
        "the server read the write's prefix and no byte of its tail");
    TEST_ASSERT(clean, "every thread exited at the teardown");
}

// A read parked on an empty s2c ends at the take, unread: the server's next
// reply is the kernel 9P client's, and only its recv takes it.
void test_devsrv_kernel_attach_ends_a_parked_read(void) {
    struct ka_rig r;
    bool premise = ka_setup(&r);
    struct Thread *t = premise ? test_kthread_create(ka_reader) : NULL;
    if (t) ready(t);
    if (t) TEST_YIELD_UNTIL_SOFT(t->state == THREAD_SLEEPING && r.cn->s2c.reading);
    bool parked = t && g_ka_ran[0] == 1u && t->state == THREAD_SLEEPING &&
                  r.cn->s2c.reading && r.cn->s2c.count == 0u;
    bool returned = false, staged = false, ctl = false;
    long rc = -999;
    u32 left = 0;
    if (parked) {
        srvconn_set_kernel_attached(r.cn);
        TEST_YIELD_UNTIL_SOFT(g_ka_ran[0] >= 2u);
        returned = g_ka_ran[0] >= 2u;
        rc = g_ka_rc[0];
        u8 pong[5] = { 'P', 'O', 'N', 'G', '\n' };
        staged = srvconn_server_send(r.cn, pong, 5) == 5L;
        ka_quiet(KA_QUIET_NS);
        left = r.cn->s2c.count;
        // Bounded: a red must leave the test thread no wait.
        if (left == 5u) {
            u8 in[16];
            srvconn_set_client_deadline(r.cn, timer_now_ns() + KA_QUIET_NS);
            ctl = srvconn_client_recv(r.cn, in, (long)sizeof(in)) == 5L;
            srvconn_set_client_deadline(r.cn, 0);
        }
    }
    struct Thread *ts[1] = { t };
    bool clean = ka_teardown(&r, ts, 1u);
    TEST_ASSERT(premise, "premise: a byte conn's client endpoint");
    TEST_ASSERT(parked, "premise: the read parked on an empty s2c, holding the reader role");
    TEST_ASSERT(returned, "the take ended the parked read, with no server byte sent");
    TEST_EXPECT_EQ(rc, -1L, "the read returned -1, nothing read");
    TEST_ASSERT(staged, "premise: the server staged a reply");
    TEST_EXPECT_EQ(left, 5u, "no EL0 read took the reply after the take");
    TEST_ASSERT(ctl, "control: the kernel's own recv read it");
    TEST_ASSERT(clean, "every thread exited at the teardown");
}

// No threads: the srvconn calls devsrv's EL0 arms make, called as an op that
// passed devsrv's check before the take would call them. Each answers -1 and
// leaves the ring alone; the kernel 9P client's own calls, and the server
// endpoint's EL0 read, one variable away, still work.
void test_devsrv_kernel_attach_refuses_ops_past_the_entry_check(void) {
    struct ka_rig r;
    bool premise = ka_setup(&r);
    u8 pong[5] = { 'P', 'O', 'N', 'G', '\n' };
    u8 hi[3] = { 'H', 'I', '\n' };
    u8 in[16];
    long rd_blk = -999, rd_nb = -999, wr_nb = -999, wr_blk = -999;
    long k_nb = -999, k_recv = -999, k_frame = -999, srv_rd = -999;
    u32 s2c_left = 0, c2s_used = ~0u;
    if (premise) {
        srvconn_set_kernel_attached(r.cn);
        premise = srvconn_server_send(r.cn, pong, 5) == 5L;
    }
    if (premise) {
        rd_blk = srvconn_client_recv_user(r.cn, in, (long)sizeof(in));
        rd_nb  = srvconn_io_nonblock_user(r.cn, false, false, in, (long)sizeof(in));
        s2c_left = r.cn->s2c.count;
        wr_nb  = srvconn_io_nonblock_user(r.cn, false, true, hi, 3);
        wr_blk = srvconn_client_send_blocking(r.cn, hi, 3);
        c2s_used = r.cn->c2s.count;
        k_nb   = srvconn_io_nonblock(r.cn, false, false, in, 2);
        srvconn_set_client_deadline(r.cn, timer_now_ns() + KA_QUIET_NS);
        k_recv = srvconn_client_recv(r.cn, in, (long)sizeof(in));
        srvconn_set_client_deadline(r.cn, 0);
        u8 frame[16] = { 16, 0, 0, 0 };
        k_frame = srvconn_client_send_frame(r.cn, frame, (long)sizeof(frame));
        srv_rd  = srvconn_io_nonblock_user(r.cn, true, false, in, (long)sizeof(in));
    }
    bool clean = ka_teardown(&r, NULL, 0u);
    TEST_ASSERT(premise, "premise: a byte conn's client endpoint, taken, with a reply staged");
    TEST_EXPECT_EQ(rd_blk, -1L, "an EL0 blocking read past the check is refused");
    TEST_EXPECT_EQ(rd_nb, -1L, "an EL0 nonblocking read past the check is refused");
    TEST_EXPECT_EQ(s2c_left, 5u, "and neither read took the reply");
    TEST_EXPECT_EQ(wr_nb, -1L, "an EL0 nonblocking write past the check is refused");
    TEST_EXPECT_EQ(wr_blk, -1L, "an EL0 blocking write past the check is refused");
    TEST_EXPECT_EQ(c2s_used, 0u, "and neither write put a byte in c2s");
    TEST_EXPECT_EQ(k_nb, 2L, "control: the kernel client's nonblocking read reads");
    TEST_EXPECT_EQ(k_recv, 3L, "control: the kernel client's recv reads the rest");
    TEST_EXPECT_EQ(k_frame, 16L, "control: the kernel client's frame goes in");
    TEST_EXPECT_EQ(srv_rd, 16L, "control: the server endpoint's EL0 read reads it");
    TEST_ASSERT(clean, "the teardown");
}

// The kernel 9P client's reader keeps its role across the take: its recv is
// not an EL0 op. An EL0 read that arrives then must not queue behind it for a
// role it could never use.
void test_devsrv_kernel_attach_never_queues_el0_behind_the_kernel_reader(void) {
    struct ka_rig r;
    bool premise = ka_setup(&r);
    struct Thread *ta = premise ? test_kthread_create(ka_kernel_reader) : NULL;
    if (ta) ready(ta);
    if (ta) TEST_YIELD_UNTIL_SOFT(ta->state == THREAD_SLEEPING && r.cn->s2c.reading);
    bool parked = ta && g_ka_ran[0] == 1u && ta->state == THREAD_SLEEPING &&
                  r.cn->s2c.reading;
    bool still = false;
    struct Thread *tb = NULL;
    if (parked) {
        srvconn_set_kernel_attached(r.cn);
        ka_quiet(KA_QUIET_NS);
        still = g_ka_ran[0] == 1u && ta->state == THREAD_SLEEPING && r.cn->s2c.reading;
        if (still) {
            tb = test_kthread_create(ka_el0_reader);
            if (tb) ready(tb);
        }
    }
    bool returned = false, behind = false;
    long rc = -999;
    if (tb) {
        TEST_YIELD_UNTIL_SOFT(g_ka_ran[1] >= 2u);
        returned = g_ka_ran[1] >= 2u;
        rc = g_ka_rc[1];
        behind = g_ka_ran[0] == 1u && ta->state == THREAD_SLEEPING && r.cn->s2c.reading;
    }
    bool ctl = false;
    if (parked) {
        u8 pong[5] = { 'P', 'O', 'N', 'G', '\n' };
        if (srvconn_server_send(r.cn, pong, 5) == 5L) {
            TEST_YIELD_UNTIL_SOFT(g_ka_ran[0] >= 2u);
            ctl = g_ka_ran[0] >= 2u && g_ka_rc[0] == 5L;
        }
    }
    struct Thread *ts[2] = { ta, tb };
    bool clean = ka_teardown(&r, ts, 2u);
    TEST_ASSERT(premise, "premise: a byte conn's client endpoint");
    TEST_ASSERT(parked, "premise: the kernel's recv parked on an empty s2c, holding the reader role");
    TEST_ASSERT(still, "premise: the take left the kernel's reader asleep, holding the role");
    TEST_ASSERT(tb != NULL, "premise: the EL0 reader's thread");
    TEST_ASSERT(returned, "an EL0 read after the take returned at once, queued behind no reader");
    TEST_EXPECT_EQ(rc, -1L, "with -1, nothing read");
    TEST_ASSERT(behind, "while the kernel's reader still slept, holding the role");
    TEST_ASSERT(ctl, "control: the kernel's reader read the server's reply");
    TEST_ASSERT(clean, "every thread exited at the teardown");
}

// A poller of the client endpoint is woken by the take, and finds the endpoint
// POLLNVAL: an event loop does not sleep on for ever on a conn it lost.
void test_devsrv_kernel_attach_wakes_the_client_pollers(void) {
    struct ka_rig r;
    bool premise = ka_setup(&r);
    struct Rendez pr;
    struct poll_waiter pw;
    rendez_init(&pr);
    poll_waiter_init(&pw, &pr);
    short rev = -1, after = 0;
    bool listed = false, woke = false;
    if (premise) {
        rev = r.cs->dev->poll(r.cs, POLLIN, &pw);
        listed = pw.list == &r.cn->poll_list && (rev & POLLIN) == 0;
    }
    if (listed) {
        srvconn_set_kernel_attached(r.cn);
        woke = pw.ready;
        after = r.cs->dev->poll(r.cs, POLLIN, NULL);
    }
    if (pw.list) poll_waiter_list_unregister(&pw);
    bool clean = ka_teardown(&r, NULL, 0u);
    TEST_ASSERT(premise, "premise: a byte conn's client endpoint");
    TEST_ASSERT(listed, "premise: a poll for POLLIN on an empty s2c listed its hook");
    TEST_ASSERT(woke, "the take woke the client endpoint's poller");
    TEST_EXPECT_EQ(after, (short)POLLNVAL, "which finds the endpoint POLLNVAL");
    TEST_ASSERT(clean, "the teardown");
}

// An EL0 read queued for the reader role before the take, behind the kernel 9P
// client's reader (which keeps its role across the take): the take must end
// it, though the role stays held.
void test_devsrv_kernel_attach_ends_el0_role_waits(void) {
    struct ka_rig r;
    bool premise = ka_setup(&r);
    struct Thread *ta = premise ? test_kthread_create(ka_kernel_reader) : NULL;
    if (ta) ready(ta);
    if (ta) TEST_YIELD_UNTIL_SOFT(ta->state == THREAD_SLEEPING && r.cn->s2c.reading);
    bool parked = ta && g_ka_ran[0] == 1u && ta->state == THREAD_SLEEPING &&
                  r.cn->s2c.reading;
    struct Thread *tb = NULL;
    if (parked) {
        tb = test_kthread_create(ka_el0_reader);
        if (tb) ready(tb);
    }
    if (tb)
        TEST_YIELD_UNTIL_SOFT(tb->state == THREAD_SLEEPING && g_ka_ran[1] == 1u &&
                              poll_waiter_list_count_for_test(&r.cn->s2c.role_waiters) == 1u);
    bool queued = tb && tb->state == THREAD_SLEEPING && g_ka_ran[1] == 1u &&
                  poll_waiter_list_count_for_test(&r.cn->s2c.role_waiters) == 1u;
    bool returned = false, behind = false;
    long rc = -999;
    if (queued) {
        srvconn_set_kernel_attached(r.cn);
        TEST_YIELD_UNTIL_SOFT(g_ka_ran[1] >= 2u);
        returned = g_ka_ran[1] >= 2u;
        rc = g_ka_rc[1];
        // The take readied the kernel's reader too: let it sleep again.
        TEST_YIELD_UNTIL_SOFT(ta->state == THREAD_SLEEPING);
        behind = g_ka_ran[0] == 1u && ta->state == THREAD_SLEEPING && r.cn->s2c.reading;
    }
    bool ctl = false;
    if (parked) {
        u8 pong[5] = { 'P', 'O', 'N', 'G', '\n' };
        if (srvconn_server_send(r.cn, pong, 5) == 5L) {
            TEST_YIELD_UNTIL_SOFT(g_ka_ran[0] >= 2u);
            ctl = g_ka_ran[0] >= 2u && g_ka_rc[0] == 5L;
        }
    }
    struct Thread *ts[2] = { ta, tb };
    bool clean = ka_teardown(&r, ts, 2u);
    TEST_ASSERT(premise, "premise: a byte conn's client endpoint");
    TEST_ASSERT(parked, "premise: the kernel's recv parked on an empty s2c, holding the reader role");
    TEST_ASSERT(queued, "premise: an EL0 read queued for the role behind it");
    TEST_ASSERT(returned, "the take ended the queued EL0 read, though the role stays held");
    TEST_EXPECT_EQ(rc, -1L, "with -1, nothing read");
    TEST_ASSERT(behind, "while the kernel's reader still slept, holding the role");
    TEST_ASSERT(ctl, "control: the kernel's reader read the server's reply");
    TEST_ASSERT(clean, "every thread exited at the teardown");
}

static void ka_take_in_the_poll(struct SrvConn *cn) {
    g_devsrv_poll_test_hook = NULL;
    srvconn_set_kernel_attached(cn);
}

// A take that lands between devsrv_poll's kernel-attached check and its hook's
// registration walks the poll list before the hook is on it. The poll must
// still answer POLLNVAL, and leave no hook to sleep on.
void test_devsrv_kernel_attach_answers_a_poll_registering_after_it(void) {
    struct ka_rig r;
    bool premise = ka_setup(&r);
    struct Rendez pr;
    struct poll_waiter pw;
    rendez_init(&pr);
    poll_waiter_init(&pw, &pr);
    short rev = -1;
    bool taken = false, hooked = true;
    if (premise) {
        g_devsrv_poll_test_hook = ka_take_in_the_poll;
        rev = r.cs->dev->poll(r.cs, POLLIN, &pw);
        g_devsrv_poll_test_hook = NULL;
        taken = srvconn_is_kernel_attached(r.cn);
        hooked = pw.list != NULL;
    }
    if (pw.list) poll_waiter_list_unregister(&pw);
    bool clean = ka_teardown(&r, NULL, 0u);
    TEST_ASSERT(premise, "premise: a byte conn's client endpoint");
    TEST_ASSERT(taken, "premise: the hook took the conn between the poll's check and its sample");
    TEST_EXPECT_EQ(rev, (short)POLLNVAL, "the poll answered POLLNVAL");
    TEST_ASSERT(!hooked, "and left no hook registered");
    TEST_ASSERT(clean, "the teardown");
}

// ---------------------------------------------------------------------------
// devsrv.accept_immediate
// ---------------------------------------------------------------------------

// devsrv.listener_is_a_socket -- a listener is no Spoor, and answers fstat and
// F_GETFL all the same: a socket, open both ways, that is not the file /srv/<name>
// and not another listener. A handle whose post is gone says nothing of the next one's.
void test_devsrv_listener_is_a_socket(void) {
    srv_registry_reset();
    struct Proc *p = make_marked_test_proc(), *q = make_marked_test_proc();
    TEST_ASSERT(p && q, "allocate posters");
    int a = post_svc_byte(p, "a", 1), b = post_svc_byte(p, "b", 1);
    TEST_ASSERT(a >= 0 && b >= 0, "post a and b");
    struct Spoor *root = devsrv_attach_registry(srv_boot_registry());
    TEST_ASSERT(root != NULL, "attach the boot registry");
    u64 names = root->devno;
    spoor_clunk(root);

    struct t_stat sa, sb, old, now;
    s64 ra = sys_fstat_for_proc(p, (u64)a, &sa), rb = sys_fstat_for_proc(p, (u64)b, &sb);
    struct handle_status st;
    int rs = handle_get_status(p, (hidx_t)a, &st);

    srv_proc_exit_notify(p);
    int next = post_svc_byte(q, "a", 1);
    s64 ro = sys_fstat_for_proc(p, (u64)a, &old);
    s64 rn = next >= 0 ? sys_fstat_for_proc(q, (u64)next, &now) : -1;
    srv_proc_exit_notify(q);
    drop_test_proc(p); drop_test_proc(q);
    srv_registry_reset();

    TEST_ASSERT(ra == 0 && rb == 0, "a listener answers fstat");
    TEST_EXPECT_EQ(sa.mode, T_S_IFSOCK | 0666u, "and is a socket");
    TEST_EXPECT_EQ(sa.size, 0, "of no size");
    TEST_ASSERT(sa.devno != names, "it is not the file /srv/a");
    TEST_ASSERT(sa.devno == sb.devno && sa.qid_path != sb.qid_path, "two listeners are two files");
    TEST_ASSERT(rs == 0 && (st.omode & 3u) == 2 && !st.nonblock, "open both ways, and it waits");
    TEST_ASSERT(next >= 0 && ro == 0 && rn == 0, "a handle whose post is gone answers still");
    TEST_EXPECT_EQ(old.mode, T_S_IFSOCK | 0666u, "as a socket");
    TEST_ASSERT(old.qid_path != now.qid_path && old.qid_path != sa.qid_path,
                "that is no post, neither its own nor the next");
}

// devsrv.listener_nowait -- O_NONBLOCK on a listener (vote 222): kept, told, and obeyed
// by accept. It belongs to one post: the next one of the name starts without it, and the
// old handle can neither see nor set that one's.
void test_devsrv_listener_nowait(void) {
    srv_registry_reset();
    struct Proc *p = make_marked_test_proc(), *q = make_marked_test_proc();
    struct Proc *client = make_test_proc();
    TEST_ASSERT(p && q && client, "allocate procs");
    int h = post_svc_byte(p, "a", 1);
    TEST_ASSERT(h >= 0, "post a");

    struct handle_status st;
    bool set  = handle_set_nonblock(p, (hidx_t)h, true) == 0;
    bool told = handle_get_status(p, (hidx_t)h, &st) == 0 && st.nonblock;
    int  none = sys_srv_accept_for_proc(p, (hidx_t)h);
    struct Spoor *cs = connect_byte(client, "a");
    int  got  = cs ? sys_srv_accept_for_proc(p, (hidx_t)h) : -1;
    int  then = sys_srv_accept_for_proc(p, (hidx_t)h);
    if (cs) spoor_clunk(cs);

    srv_proc_exit_notify(p);
    int  gone = sys_srv_accept_for_proc(p, (hidx_t)h);
    int  next = post_svc_byte(q, "a", 1);
    bool fresh  = next >= 0 && handle_get_status(q, (hidx_t)next, &st) == 0 && !st.nonblock;
    bool quiet  = handle_set_nonblock(p, (hidx_t)h, true) == 0 &&
                  handle_get_status(p, (hidx_t)h, &st) == 0 && !st.nonblock;
    bool apart  = next >= 0 && handle_get_status(q, (hidx_t)next, &st) == 0 && !st.nonblock;
    bool q_set  = next >= 0 && handle_set_nonblock(q, (hidx_t)next, true) == 0;
    bool unseen = handle_get_status(p, (hidx_t)h, &st) == 0 && !st.nonblock;
    bool kept   = handle_set_nonblock(p, (hidx_t)h, false) == 0 && q_set &&
                  handle_get_status(q, (hidx_t)next, &st) == 0 && st.nonblock;
    bool off    = next >= 0 && handle_set_nonblock(q, (hidx_t)next, false) == 0 &&
                  handle_get_status(q, (hidx_t)next, &st) == 0 && !st.nonblock;
    srv_proc_exit_notify(q);
    drop_test_proc(client); drop_test_proc(p); drop_test_proc(q);
    srv_registry_reset();

    TEST_ASSERT(set && told, "the flag is kept and told");
    TEST_EXPECT_EQ(none, -(int)T_E_AGAIN, "nobody there: accept says so and does not wait");
    TEST_ASSERT(cs != NULL && got >= 0, "a client that waits is accepted");
    TEST_EXPECT_EQ(then, -(int)T_E_AGAIN, "and then there is nobody again");
    TEST_EXPECT_EQ(gone, -1, "a post that is gone is no empty one");
    TEST_ASSERT(fresh, "the next post of the name waits");
    TEST_ASSERT(quiet && apart, "the old handle does not set the next post's flag");
    TEST_ASSERT(unseen && kept, "nor see it, nor clear it");
    TEST_ASSERT(off, "and the flag comes off");
}

void test_devsrv_accept_immediate(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");
    struct SrvService *svc = srv_lookup_in(srv_boot_registry(), "corvus", 6);
    TEST_ASSERT(svc != NULL, "the service is registered");

    struct Proc *client = make_test_proc();
    TEST_ASSERT(client != NULL, "client proc");

    // The client connects first — the connection waits on the backlog.
    struct Spoor *cs = connect_byte(client, "corvus");
    TEST_ASSERT(cs != NULL, "client open=connect to /srv/corvus");
    int client_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(client_h >= 0, "the client connects");
    TEST_EXPECT_EQ(srv_backlog_depth(svc), 1, "one connection backlogged");

    // corvus accepts — the backlog is non-empty, so accept returns at once.
    int conn_h = sys_srv_accept_for_proc(corvus, (hidx_t)svc_h);
    TEST_ASSERT(conn_h >= 0, "accept returns a connection handle");
    struct Handle ch;
    TEST_ASSERT(handle_get(corvus, conn_h, &ch) == 0, "the accepted handle is installed");
    TEST_EXPECT_EQ((int)ch.kind, (int)KOBJ_SPOOR,
        "the accepted handle is a KObj_Spoor server endpoint");
    TEST_EXPECT_EQ(srv_backlog_depth(svc), 0, "accept drained the backlog");

    // The accepted endpoint and the client's handle name the same SrvConn.
    struct SrvConn *cn_srv = (struct SrvConn *)((struct Spoor *)ch.obj)->aux;
    handle_put(&ch);
    struct SrvConn *cn_cli =
        devsrv_conn_of(cs);
    TEST_EXPECT_EQ(cn_srv, cn_cli,
        "accept and connect name the same connection");

    // A stranger Proc cannot accept the service it never posted.
    struct Proc *stranger = make_marked_test_proc();
    TEST_ASSERT(stranger != NULL, "stranger proc");
    TEST_EXPECT_EQ(sys_srv_accept_for_proc(stranger, (hidx_t)svc_h), -1,
        "a non-poster cannot accept the service");

    srv_registry_reset();
    drop_test_proc(stranger);
    drop_test_proc(client);
    drop_test_proc(corvus);
}

// ---------------------------------------------------------------------------
// devsrv.accept_blocks_then_wakes — threaded.
// ---------------------------------------------------------------------------

static struct Proc *g_da_corvus;
static hidx_t       g_da_svc_h;
static volatile u32 g_da_ran;
static volatile s64 g_da_ret;
static volatile bool g_da_exited;   // #109: terminal-park reap handshake

static void devsrv_accept_worker(void) {
    g_da_ran++;                                          // → 1: pre-accept
    g_da_ret = sys_srv_accept_for_proc(g_da_corvus, g_da_svc_h);
    g_da_ran++;                                          // → 2: post-accept
    test_kthread_park_terminal(&g_da_exited);            // #109: EXITING park
}

void test_devsrv_accept_blocks_then_wakes(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");
    struct SrvService *svc = srv_lookup_in(srv_boot_registry(), "corvus", 6);
    TEST_ASSERT(svc != NULL, "the service is registered");

    struct Proc *client = make_test_proc();
    TEST_ASSERT(client != NULL, "client proc");

    g_da_corvus = corvus;
    g_da_svc_h  = (hidx_t)svc_h;
    g_da_ran    = 0;
    g_da_ret    = -999;
    g_da_exited = false;

    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");

    struct Thread *worker = test_kthread_create(devsrv_accept_worker);
    TEST_ASSERT(worker != NULL, "thread_create(accept worker)");
    ready(worker);

    // Yield: the worker runs, then blocks in accept on the empty backlog. What
    // follows is recorded, and judged only once the worker has parked: a red must
    // not leave it asleep in the accept, a wait no ender reaches.
    TEST_YIELD_UNTIL_SOFT(g_da_ran >= 1u && worker->state == THREAD_SLEEPING);
    u32  ran_asleep = g_da_ran;
    bool sleeping   = worker->state == THREAD_SLEEPING;
    bool waiter     = svc->accept_rendez.waiter == worker;

    // A client connects — the enqueue wakes the blocked accepter.
    struct Spoor *cs = connect_byte(client, "corvus");
    int client_h = cs ? handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs) : -1;
    TEST_YIELD_UNTIL_SOFT(g_da_ran >= 2u);
    u32 ran_woken = g_da_ran;
    // One the connect did not wake is woken by its service's tombstone, and parks.
    if (ran_woken < 2u) srv_proc_exit_notify(corvus);
    TEST_KTHREAD_JOIN(worker, &g_da_exited);
    s64 ret = g_da_ret;

    // The accepted endpoint names the connection the client opened.
    bool installed = false;
    struct SrvConn *cn_srv = NULL, *cn_cli = NULL;
    if (ret >= 0) {
        struct Handle ch;
        installed = handle_get(corvus, (hidx_t)ret, &ch) == 0;
        if (installed) {
            cn_srv = (struct SrvConn *)((struct Spoor *)ch.obj)->aux;
            handle_put(&ch);
        }
    }
    if (cs) cn_cli = devsrv_conn_of(cs);
    if (cs && client_h < 0) spoor_clunk(cs);   // no handle took it
    srv_registry_reset();
    drop_test_proc(client);
    drop_test_proc(corvus);

    TEST_EXPECT_EQ(ran_asleep, 1u, "the worker ran once before blocking");
    TEST_ASSERT(sleeping, "the worker is SLEEPING inside the accept");
    TEST_ASSERT(waiter, "the worker is the accept-rendez waiter");
    TEST_ASSERT(cs != NULL, "client open=connect to /srv/corvus");
    TEST_ASSERT(client_h >= 0, "the client connects");
    TEST_EXPECT_EQ(ran_woken, 2u, "the worker resumed past the accept");
    TEST_ASSERT(ret >= 0, "the accept returned a connection handle");
    TEST_ASSERT(installed, "the accepted handle is installed");
    TEST_EXPECT_EQ(cn_srv, cn_cli,
        "the accept woke onto the client's connection");
}

// ---------------------------------------------------------------------------
// devsrv.conn_io
// ---------------------------------------------------------------------------

void test_devsrv_conn_io(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    struct Proc *client = make_test_proc();
    TEST_ASSERT(client != NULL, "client proc");

    struct Spoor *cs = connect_byte(client, "corvus");
    TEST_ASSERT(cs != NULL, "client open=connect to /srv/corvus");
    int client_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(client_h >= 0, "the client connects");
    struct SrvConn *cn = devsrv_conn_of(cs);
    TEST_ASSERT(cn != NULL, "the client handle names a SrvConn");

    int conn_h = sys_srv_accept_for_proc(corvus, (hidx_t)svc_h);
    TEST_ASSERT(conn_h >= 0, "corvus accepts");

    // The client side queues bytes on c2s; the server reads them off its
    // accepted endpoint via SYS_READ -> devsrv_read -> srvconn_server_recv*.
    // This is a byte-mode service, so the server read is the BLOCKING
    // variant (srvconn_server_recv_blocking) -- the test only reads with
    // data already present. The 9P-mode non-blocking "empty reads 0"
    // (srvconn_server_recv) is corvus's pattern, exercised end-to-end at boot
    // (a 9P conn cannot be minted here -- open=connect drives a handshake
    // that needs a live server thread).
    u8 msg[16];
    for (int i = 0; i < 16; i++) msg[i] = (u8)(0x40 + i);
    TEST_EXPECT_EQ(srvconn_client_send(cn, msg, 16), 16L,
        "the client side queues 16 bytes toward the server");
    u8 got[16];
    TEST_EXPECT_EQ(sys_read_for_proc(corvus, (hidx_t)conn_h, got, 16), 16,
        "the server reads the 16 bytes off its accepted endpoint");
    bool ok = true;
    for (int i = 0; i < 16; i++) if (got[i] != (u8)(0x40 + i)) ok = false;
    TEST_ASSERT(ok, "the request bytes round-tripped intact");

    // The server writes a reply frame; the client side reads it off s2c.
    u8 reply[8];
    for (int i = 0; i < 8; i++) reply[i] = (u8)(0x90 + i);
    TEST_EXPECT_EQ(sys_write_for_proc(corvus, (hidx_t)conn_h, reply, 8), 8,
        "corvus writes 8 bytes toward the client");
    u8 cli[8];
    TEST_EXPECT_EQ(srvconn_client_recv(cn, cli, 8), 8L,
        "the kernel-client side reads corvus's 8 bytes");
    ok = true;
    for (int i = 0; i < 8; i++) if (cli[i] != (u8)(0x90 + i)) ok = false;
    TEST_ASSERT(ok, "the reply bytes round-tripped intact");

    // Closing corvus's endpoint tears the connection down.
    TEST_EXPECT_EQ(handle_close(corvus, (hidx_t)conn_h), 0,
        "corvus closes its endpoint");
    TEST_ASSERT(srvconn_is_live(cn) == false,
        "closing the endpoint tore the connection down");

    srv_registry_reset();
    drop_test_proc(client);
    drop_test_proc(corvus);
}

// ---------------------------------------------------------------------------
// devsrv.conn_release
// ---------------------------------------------------------------------------

void test_devsrv_conn_release(void) {
    srv_registry_reset();
    u64 created0 = srvconn_total_created();
    u64 freed0   = srvconn_total_freed();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    struct Proc *client = make_test_proc();
    TEST_ASSERT(client != NULL, "client proc");

    struct Spoor *cs = connect_byte(client, "corvus");
    TEST_ASSERT(cs != NULL, "client open=connect to /srv/corvus");
    int client_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(client_h >= 0, "the client connects");
    TEST_EXPECT_EQ(srvconn_total_created(), created0 + 1,
        "the connect minted one SrvConn");

    int conn_h = sys_srv_accept_for_proc(corvus, (hidx_t)svc_h);
    TEST_ASSERT(conn_h >= 0, "corvus accepts");
    struct SrvConn *cn = devsrv_conn_of(cs);
    TEST_EXPECT_EQ(cn->ref, 2,
        "the connection is held by the client handle and corvus's endpoint");

    // Closing the client handle is one connection close: teardown + one
    // unref. corvus still holds the endpoint, so the SrvConn is not freed.
    TEST_EXPECT_EQ(handle_close(client, (hidx_t)client_h), 0,
        "the client closes its connection handle");
    TEST_EXPECT_EQ(srvconn_total_freed(), freed0,
        "the SrvConn is not freed while corvus holds the endpoint");
    TEST_ASSERT(srvconn_is_live(cn) == false,
        "the connection close tore the transport down");
    TEST_EXPECT_EQ(cn->ref, 1, "one reference remains (corvus's endpoint)");

    // Closing corvus's endpoint drops the last reference → free.
    TEST_EXPECT_EQ(handle_close(corvus, (hidx_t)conn_h), 0,
        "corvus closes its endpoint");
    TEST_EXPECT_EQ(srvconn_total_freed(), freed0 + 1,
        "the last close frees the SrvConn");

    srv_registry_reset();
    drop_test_proc(client);
    drop_test_proc(corvus);
}

// ---------------------------------------------------------------------------
// devsrv.poster_exit_drains_backlog
// ---------------------------------------------------------------------------

void test_devsrv_poster_exit_drains_backlog(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    TEST_ASSERT(post_svc_byte(corvus, "corvus", 6) >= 0,
        "post \"corvus\"");
    struct SrvService *svc = srv_lookup_in(srv_boot_registry(), "corvus", 6);
    TEST_ASSERT(svc != NULL, "the service is registered");

    struct Proc *client = make_test_proc();
    TEST_ASSERT(client != NULL, "client proc");

    struct Spoor *cs = connect_byte(client, "corvus");
    TEST_ASSERT(cs != NULL, "client open=connect to /srv/corvus");
    int client_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(client_h >= 0, "the client connects");
    TEST_EXPECT_EQ(srv_backlog_depth(svc), 1, "one connection backlogged");
    struct SrvConn *cn = devsrv_conn_of(cs);
    TEST_ASSERT(srvconn_is_live(cn),
        "the connection is live before the poster exits");

    // The poster exits before accepting — the backlogged connection has no
    // server. srv_proc_exit_notify tombstones the name AND tears down +
    // drains the pending connection.
    srv_proc_exit_notify(corvus);
    TEST_EXPECT_EQ((int)svc->state, (int)SRV_STATE_TOMBSTONED,
        "the poster exit tombstoned the service");
    TEST_EXPECT_EQ(srv_backlog_depth(svc), 0,
        "the poster exit drained the accept backlog");
    TEST_ASSERT(srvconn_is_live(cn) == false,
        "the drained connection was torn down (its client wakes with EOF)");

    // The client still holds its handle, so the SrvConn is not yet freed;
    // closing the (now-dead) handle drops the last reference.
    TEST_EXPECT_EQ(handle_close(client, (hidx_t)client_h), 0,
        "the client closes its now-dead connection handle");

    srv_registry_reset();
    drop_test_proc(client);
    drop_test_proc(corvus);
}

// ---------------------------------------------------------------------------
// devsrv.srv_peer_identity — SYS_SRV_PEER returns the kernel-stamped peer
// identity; the caps read is live.
// ---------------------------------------------------------------------------

void test_devsrv_srv_peer_identity(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    // A console-attached client with a known capability set, spliced into
    // the process table so the live-caps scan can find it.
    struct Proc *client = make_linked_test_proc();
    TEST_ASSERT(client != NULL, "client proc");
    proc_mark_console_attached(client);
    client->caps = CAP_CSPRNG_READ;

    struct Spoor *cs = connect_byte(client, "corvus");
    TEST_ASSERT(cs != NULL, "client open=connect to /srv/corvus");
    int client_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(client_h >= 0, "the client connects");
    int conn_h = sys_srv_accept_for_proc(corvus, (hidx_t)svc_h);
    TEST_ASSERT(conn_h >= 0, "corvus accepts");

    // corvus reads the connection's kernel-stamped peer identity.
    struct srv_peer_info info = {0};
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(corvus, (hidx_t)conn_h, &info), 0,
        "SYS_SRV_PEER succeeds for the service poster");
    TEST_EXPECT_EQ(info.stripes, proc_stripes(client),
        "the peer stripes is the client's kernel identity");
    TEST_EXPECT_EQ((u64)info.caps, (u64)CAP_CSPRNG_READ,
        "the peer caps is the client's live capability set");
    TEST_EXPECT_EQ(info.console, 1u, "the peer console bit is set");
    TEST_EXPECT_EQ(info.alive, 1u, "an ALIVE peer reports alive");

    // The caps read is LIVE — a mutation of the client's caps is visible
    // on the next call, never a stale capture on the connection.
    client->caps = CAP_CSPRNG_READ | CAP_LOCK_PAGES;
    struct srv_peer_info info2 = {0};
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(corvus, (hidx_t)conn_h, &info2), 0,
        "SYS_SRV_PEER succeeds on the re-query");
    TEST_EXPECT_EQ((u64)info2.caps, (u64)(CAP_CSPRNG_READ | CAP_LOCK_PAGES),
        "the re-query reflects the client's mutated caps (a live read)");

    handle_close(corvus, (hidx_t)conn_h);
    srv_registry_reset();
    drop_linked_test_proc(client);
    drop_test_proc(corvus);
}

// ---------------------------------------------------------------------------
// devsrv.srv_peer_dead_peer — the dead-Proc guard: a zombie / reaped peer
// fail-closes caps + alive while the immutable identity survives.
// ---------------------------------------------------------------------------

void test_devsrv_srv_peer_dead_peer(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    struct Proc *client = make_linked_test_proc();
    TEST_ASSERT(client != NULL, "client proc");
    client->caps = CAP_CSPRNG_READ;
    u64 client_stripes = proc_stripes(client);

    struct Spoor *cs = connect_byte(client, "corvus");
    TEST_ASSERT(cs != NULL, "client open=connect to /srv/corvus");
    int client_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(client_h >= 0, "the client connects");
    int conn_h = sys_srv_accept_for_proc(corvus, (hidx_t)svc_h);
    TEST_ASSERT(conn_h >= 0, "corvus accepts");

    // Baseline: the peer is ALIVE.
    struct srv_peer_info info = {0};
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(corvus, (hidx_t)conn_h, &info), 0,
        "SYS_SRV_PEER succeeds");
    TEST_EXPECT_EQ(info.alive, 1u, "the ALIVE peer reports alive");

    // A ZOMBIE peer — the dead-Proc guard fail-closes caps + alive, but
    // the immutable identity (captured at mint) still reads truthfully.
    client->state = PROC_STATE_ZOMBIE;
    struct srv_peer_info zinfo = {0};
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(corvus, (hidx_t)conn_h, &zinfo), 0,
        "SYS_SRV_PEER still returns 0 for a dead peer");
    TEST_EXPECT_EQ(zinfo.alive, 0u, "a zombie peer reports not-alive");
    TEST_EXPECT_EQ((u64)zinfo.caps, 0ull,
        "a zombie peer's caps fail-close to 0 (never a stale snapshot)");
    TEST_EXPECT_EQ(zinfo.stripes, client_stripes,
        "the immutable peer stripes survives the peer's death");

    // A reaped peer — gone from the process table entirely. Same result.
    proc_test_unlink(client);
    struct srv_peer_info rinfo = {0};
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(corvus, (hidx_t)conn_h, &rinfo), 0,
        "SYS_SRV_PEER returns 0 for a reaped peer");
    TEST_EXPECT_EQ(rinfo.alive, 0u, "a reaped peer reports not-alive");
    TEST_EXPECT_EQ((u64)rinfo.caps, 0ull, "a reaped peer's caps are 0");

    handle_close(corvus, (hidx_t)conn_h);
    srv_registry_reset();
    drop_linked_test_proc(client);          // proc_test_unlink is idempotent
    drop_test_proc(corvus);
}

// ---------------------------------------------------------------------------
// devsrv.srv_peer_renderer_flag — cfg-3: the console-renderer role stamp in
// srv_peer_info.flags is LIVE (claim -> present, release -> absent) and
// fail-closes with the peer's death (the tapestryd apply-authority gate's
// revocation-correctness rests on both properties).
// ---------------------------------------------------------------------------

void test_devsrv_srv_peer_renderer_flag(void) {
    srv_registry_reset();
    proc_test_clear_console_renderer();   // defensive: start role-free

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    struct Proc *client = make_linked_test_proc();
    TEST_ASSERT(client != NULL, "client proc");

    struct Spoor *cs = connect_byte(client, "corvus");
    TEST_ASSERT(cs != NULL, "client open=connect to /srv/corvus");
    int client_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(client_h >= 0, "the client connects");
    int conn_h = sys_srv_accept_for_proc(corvus, (hidx_t)svc_h);
    TEST_ASSERT(conn_h >= 0, "corvus accepts");

    // Baseline: no renderer bound anywhere — the flag is absent.
    struct srv_peer_info info = {0};
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(corvus, (hidx_t)conn_h, &info), 0,
        "SYS_SRV_PEER succeeds pre-claim");
    TEST_EXPECT_EQ(info.flags, 0u, "no role bound -> flags absent");

    // The peer claims the console-renderer role: the NEXT query stamps it
    // (live resolution — nothing was captured at conn mint).
    TEST_EXPECT_EQ(proc_set_console_renderer(client), 0, "client claims the role");
    struct srv_peer_info rinfo = {0};
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(corvus, (hidx_t)conn_h, &rinfo), 0,
        "SYS_SRV_PEER succeeds post-claim");
    TEST_EXPECT_EQ(rinfo.flags, (u32)SRV_PEER_FLAG_CONSOLE_RENDERER,
        "the live role holder carries the renderer stamp");
    TEST_EXPECT_EQ(rinfo.alive, 1u, "the role holder is alive");

    // Release: the stamp vanishes on the next query — the gate's
    // revocation-correctness (a stale conn loses authority with the role).
    proc_test_clear_console_renderer();
    struct srv_peer_info cinfo = {0};
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(corvus, (hidx_t)conn_h, &cinfo), 0,
        "SYS_SRV_PEER succeeds post-release");
    TEST_EXPECT_EQ(cinfo.flags, 0u, "a released role stamps nothing");

    // Dead-peer fail-close: re-claim, then kill the peer synthetically
    // (bypassing proc_become_zombie_locked's clear, so the role pointer
    // still names the corpse). The alive-gated walk must refuse the stamp
    // — a dead renderer grants nothing.
    TEST_EXPECT_EQ(proc_set_console_renderer(client), 0, "client re-claims");
    client->state = PROC_STATE_ZOMBIE;
    struct srv_peer_info zinfo = {0};
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(corvus, (hidx_t)conn_h, &zinfo), 0,
        "SYS_SRV_PEER still returns 0 for a dead peer");
    TEST_EXPECT_EQ(zinfo.alive, 0u, "the dead peer reports not-alive");
    TEST_EXPECT_EQ(zinfo.flags, 0u,
        "a dead role holder's stamp fail-closes to 0");

    proc_test_clear_console_renderer();   // release the dangling role pre-free
    handle_close(corvus, (hidx_t)conn_h);
    srv_registry_reset();
    drop_linked_test_proc(client);
    drop_test_proc(corvus);
}

// ---------------------------------------------------------------------------
// devsrv.srv_peer_gate — only the service poster may query a connection's
// peer; the connection endpoint must be a KObj_Spoor.
// ---------------------------------------------------------------------------

void test_devsrv_srv_peer_gate(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    struct Proc *client = make_linked_test_proc();
    TEST_ASSERT(client != NULL, "client proc");
    struct Spoor *cs = connect_byte(client, "corvus");
    TEST_ASSERT(cs != NULL, "client open=connect to /srv/corvus");
    int client_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(client_h >= 0, "the client connects");
    int conn_h = sys_srv_accept_for_proc(corvus, (hidx_t)svc_h);
    TEST_ASSERT(conn_h >= 0, "corvus accepts");

    // Baseline: the poster may query.
    struct srv_peer_info info = {0};
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(corvus, (hidx_t)conn_h, &info), 0,
        "the poster may query its connection's peer");

    // A stranger that does NOT hold the connection handle cannot query —
    // conn_h indexes the stranger's (empty) handle table.
    struct Proc *stranger = make_test_proc();
    TEST_ASSERT(stranger != NULL, "stranger proc");
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(stranger, (hidx_t)conn_h, &info),
        -1, "a Proc without the connection handle cannot query");

    // The poster gate proper: a Proc that DOES hold a handle resolving to
    // the connection endpoint — but is not the service poster — is still
    // refused. Install the same endpoint Spoor in the stranger's table;
    // a spoor_ref balances the extra handle slot's release.
    struct Handle eh;
    handle_get(corvus, (hidx_t)conn_h, &eh);
    struct Spoor *endpoint = (struct Spoor *)eh.obj;
    handle_put(&eh);
    spoor_ref(endpoint);
    hidx_t shared = handle_alloc(stranger, KOBJ_SPOOR,
                                 RIGHT_READ | RIGHT_WRITE, endpoint);
    TEST_ASSERT(shared >= 0, "the endpoint Spoor installs in the stranger");
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(stranger, shared, &info), -1,
        "a non-poster holding the connection endpoint is still refused");
    handle_close(stranger, shared);             // drops the spoor_ref above

    // The client's own conn endpoint (a CSRVCLIENT KOBJ_SPOOR conn Spoor)
    // is refused: SYS_SRV_PEER is the accept-side query (the poster reading
    // its accepted peer), so the CSRVCLIENT direction gate rejects a client
    // endpoint outright -- and the poster gate would reject it regardless
    // (the client is not the service poster).
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(client, (hidx_t)client_h, &info),
        -1, "the client's CSRVCLIENT conn endpoint is refused (not accept-side)");

    handle_close(corvus, (hidx_t)conn_h);
    srv_registry_reset();
    drop_test_proc(stranger);
    drop_linked_test_proc(client);
    drop_test_proc(corvus);
}

// ---------------------------------------------------------------------------
// devsrv.srv_peer_child — the peer's living direct child, and nobody else.
// devsrv.srv_peer_child_gate — for the service's poster only, arguments whole.
// devsrv.srv_peer_record_whole — the store of either call's record.
// ---------------------------------------------------------------------------

#define CHILD_CHECK(cond, text) do { if (!(cond)) { why = (text); goto out; } } while (0)

// A service, a connection to it, and the family around its peer. Everything is taken
// down by family_down whatever a check said, so a red run leaves nothing in the table.
struct peer_family {
    struct Proc *service, *peer, *child, *grandchild, *sibling, *nephew;
    int          conn;
};

static bool family_up(struct peer_family *f) {
    srv_registry_reset();
    f->conn    = -1;
    f->service = make_marked_test_proc();
    f->peer = make_linked_test_proc();
    f->sibling = make_linked_test_proc();
    f->child = proc_alloc();
    f->grandchild = proc_alloc();
    f->nephew = proc_alloc();
    if (!f->service || !f->peer || !f->sibling || !f->child || !f->grandchild || !f->nephew)
        return false;
    proc_test_link_child(f->peer, f->child);
    proc_test_link_child(f->child, f->grandchild);
    proc_test_link_child(f->sibling, f->nephew);
    f->service->caps |= CAP_GRANT_CLEARANCE;
    int svc = post_svc_byte(f->service, "corvus", 6);
    struct Spoor *cs = svc >= 0 ? connect_byte(f->peer, "corvus") : NULL;
    if (!cs || handle_alloc(f->peer, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs) < 0) return false;
    f->conn = sys_srv_accept_for_proc(f->service, (hidx_t)svc);
    return f->conn >= 0;
}

static void family_down(struct peer_family *f) {
    if (f->conn >= 0) handle_close(f->service, (hidx_t)f->conn);
    srv_registry_reset();
    if (f->grandchild) drop_linked_test_proc(f->grandchild);
    if (f->nephew)     drop_linked_test_proc(f->nephew);
    if (f->child)      drop_linked_test_proc(f->child);
    if (f->peer)       drop_linked_test_proc(f->peer);
    if (f->sibling)    drop_linked_test_proc(f->sibling);
    if (f->service)    drop_test_proc(f->service);
}

void test_devsrv_srv_peer_child(void) {
    struct peer_family f = {0};
    const char *why = NULL;
    struct srv_peer_info info = {0};
    CHILD_CHECK(family_up(&f), "the service, its connection and the family stand");
    hidx_t conn = (hidx_t)f.conn;

    proc_apply_identity(f.child, 4711u, 815u, NULL, 0);
    f.child->caps = CAP_LOCK_PAGES;
    f.peer->caps = CAP_CSPRNG_READ;
    CHILD_CHECK(sys_srv_peer_child_for_proc(f.service, conn, (u64)f.child->pid, &info) == 0,
        "the peer's living child is answered for");
    CHILD_CHECK(info.stripes == proc_stripes(f.child) && info.stripes != proc_stripes(f.peer),
        "the stripes are the child's, not the peer's");
    CHILD_CHECK(info.pid == (u32)f.child->pid && info.alive == 1u, "its pid, and it is alive");
    CHILD_CHECK(info.principal_id == 4711u && info.primary_gid == 815u, "the identity is the child's");
    CHILD_CHECK((caps_t)info.caps == CAP_LOCK_PAGES, "the caps are the child's");
    CHILD_CHECK(info.console == 0u, "a child without the console mark");
    proc_mark_console_attached(f.child);
    CHILD_CHECK(sys_srv_peer_child_for_proc(f.service, conn, (u64)f.child->pid, &info) == 0 &&
                info.console == 1u, "and one with it: read now, not at the mint");
    proc_test_clear_console_renderer();
    CHILD_CHECK(proc_set_console_renderer(f.peer) == 0 &&
                sys_srv_peer_child_for_proc(f.service, conn, (u64)f.child->pid, &info) == 0 &&
                info.flags == 0u, "the peer's role is not the child's");
    proc_test_clear_console_renderer();
    CHILD_CHECK(proc_set_console_renderer(f.child) == 0 &&
                sys_srv_peer_child_for_proc(f.service, conn, (u64)f.child->pid, &info) == 0 &&
                info.flags == (u32)SRV_PEER_FLAG_CONSOLE_RENDERER, "the child's own is");

    // One answer for everybody who is not the peer's own living child, and no word of
    // whether there is such a process.
    info.stripes = 0x5A5Au;
    CHILD_CHECK(sys_srv_peer_child_for_proc(f.service, conn, (u64)f.grandchild->pid, &info) == -T_E_SRCH,
        "a grandchild is not the peer's child");
    CHILD_CHECK(sys_srv_peer_child_for_proc(f.service, conn, (u64)f.nephew->pid, &info) == -T_E_SRCH,
        "another process's child is not the peer's");
    CHILD_CHECK(sys_srv_peer_child_for_proc(f.service, conn, (u64)f.sibling->pid, &info) == -T_E_SRCH,
        "a sibling is not the peer's child");
    CHILD_CHECK(sys_srv_peer_child_for_proc(f.service, conn, (u64)f.peer->pid, &info) == -T_E_SRCH,
        "the peer is not its own child");
    CHILD_CHECK(sys_srv_peer_child_for_proc(f.service, conn, 0x7FFFFFFFu, &info) == -T_E_SRCH,
        "a pid that is nobody's");
    f.child->state = PROC_STATE_ZOMBIE;
    s64 dead = sys_srv_peer_child_for_proc(f.service, conn, (u64)f.child->pid, &info);
    f.child->state = PROC_STATE_ALIVE;
    CHILD_CHECK(dead == -T_E_SRCH, "a dead child is answered as none");
    f.peer->state = PROC_STATE_ZOMBIE;
    dead = sys_srv_peer_child_for_proc(f.service, conn, (u64)f.child->pid, &info);
    f.peer->state = PROC_STATE_ALIVE;
    CHILD_CHECK(dead == -T_E_SRCH, "a peer that is gone has no child to ask for");
    CHILD_CHECK(info.stripes == 0x5A5Au, "a refusal leaves the record alone");
out:
    proc_test_clear_console_renderer();
    family_down(&f);
    TEST_ASSERT(why == NULL, why);
}

void test_devsrv_srv_peer_child_gate(void) {
    struct peer_family f = {0};
    const char *why = NULL;
    struct srv_peer_info info = {0};
    struct Spoor *endpoint = NULL;
    hidx_t shared = -1, own = -1;
    CHILD_CHECK(family_up(&f), "the service, its connection and the family stand");
    hidx_t conn = (hidx_t)f.conn;
    u64 pid = (u64)f.child->pid;

    // The capability first; then each who holds it is refused for its own reason.
    f.service->caps &= ~(caps_t)CAP_GRANT_CLEARANCE;
    s64 without = sys_srv_peer_child_for_proc(f.service, conn, pid, &info);
    f.service->caps |= CAP_GRANT_CLEARANCE;
    f.sibling->caps |= CAP_GRANT_CLEARANCE;
    f.peer->caps |= CAP_GRANT_CLEARANCE;
    CHILD_CHECK(without == -T_E_ACCES, "the poster of a service that makes out no clearances");
    CHILD_CHECK(sys_srv_peer_child_for_proc(f.sibling, conn, pid, &info) == -T_E_BADF,
        "a process without the connection asks nothing");
    struct Handle eh;
    CHILD_CHECK(handle_get(f.service, conn, &eh) == 0, "the endpoint's handle");
    endpoint = (struct Spoor *)eh.obj;
    spoor_ref(endpoint);
    handle_put(&eh);
    shared = handle_alloc(f.sibling, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, endpoint);
    if (shared < 0) spoor_clunk(endpoint);
    CHILD_CHECK(shared >= 0, "the endpoint stands in another process's table");
    CHILD_CHECK(sys_srv_peer_child_for_proc(f.sibling, shared, pid, &info) == -T_E_BADF,
        "one that holds the connection and did not post the service");
    CHILD_CHECK(sys_srv_peer_child_for_proc(f.peer, 0, pid, &info) == -T_E_BADF,
        "the peer asks nothing on its own end");
    // The poster on the client's end of a connection it made to itself: the one caller
    // that the comparison with the poster lets through.
    struct Spoor *cs = connect_byte(f.service, "corvus");
    own = cs ? handle_alloc(f.service, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs) : -1;
    CHILD_CHECK(own >= 0, "the service is a client of its own");
    CHILD_CHECK(sys_srv_peer_child_for_proc(f.service, own, pid, &info) == -T_E_BADF,
        "it asks of a child on the accepted end only");
    CHILD_CHECK(sys_srv_peer_for_proc(f.service, own, &info) == -1, "and of a peer");
    CHILD_CHECK(sys_srv_peer_child_for_proc(f.service, conn, 0, &info) == -T_E_INVAL, "pid 0");
    CHILD_CHECK(sys_srv_peer_child_for_proc(f.service, conn, 0x80000000u, &info) == -T_E_INVAL,
        "a pid that would be negative");
    CHILD_CHECK(sys_srv_peer_child_for_proc(f.service, conn, (1ull << 32) + pid, &info) == -T_E_INVAL,
        "a pid is never cut to the child's");
    CHILD_CHECK(sys_srv_peer_child_for_proc(NULL, conn, pid, &info) == -T_E_INVAL &&
                sys_srv_peer_child_for_proc(f.service, conn, pid, NULL) == -T_E_INVAL, "no caller, no record");
    CHILD_CHECK(info.stripes == 0u && info.alive == 0u, "a refusal says nothing");
    CHILD_CHECK(sys_srv_peer_child_for_proc(f.service, conn, pid, &info) == 0,
        "and the poster is answered, on the same connection");
out:
    if (shared >= 0) handle_close(f.sibling, shared);
    if (own >= 0) handle_close(f.service, own);
    family_down(&f);
    TEST_ASSERT(why == NULL, why);
}

// The last bytes of the page that the record is to go into, and how much of it fits.
#define RECORD_FITS  20u
static struct {
    u64  va;
    bool there, stored, same, scrubbed;
    int  cut;
} g_rec;

static long record_legs(void *arg) {
    (void)arg;
    struct srv_peer_info info;
    u8 got[sizeof(info)];
    for (size_t i = 0; i < sizeof(info); i++) ((u8 *)&info)[i] = (u8)(0xA0u + i);
    g_rec.there  = test_user_pages_in(g_rec.va, PAGE_SIZE);
    g_rec.stored = srv_peer_info_store(g_rec.va, &info) == 0 &&
                   uaccess_copy_in(got, g_rec.va, sizeof(got)) == 0;
    g_rec.same = true;
    for (size_t i = 0; i < sizeof(got); i++) g_rec.same &= got[i] == (u8)(0xA0u + i);

    const u64 at = g_rec.va + PAGE_SIZE - RECORD_FITS;
    for (u32 i = 0; i < RECORD_FITS; i++) got[i] = 0x77;
    g_rec.there &= uaccess_copy_out(at, got, RECORD_FITS) == 0;
    g_rec.cut    = srv_peer_info_store(at, &info);
    g_rec.there &= uaccess_copy_in(got, at, RECORD_FITS) == 0;
    g_rec.scrubbed = true;
    for (u32 i = 0; i < RECORD_FITS; i++) g_rec.scrubbed &= got[i] == 0;
    return 0;
}

void test_devsrv_srv_peer_record_whole(void) {
    for (size_t i = 0; i < sizeof(g_rec); i++) ((u8 *)&g_rec)[i] = 0;
    struct Proc *p = test_caught_proc(/*linux_pheno=*/false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    bool pages = (g_rec.va = test_user_pages(p, PAGE_SIZE)) != 0;
    struct test_caught_leg leg = test_caught_run(pages ? p : NULL, record_legs, NULL, NULL, NULL, false);
    test_caught_proc_free(p, &leg);
    TEST_ASSERT(pages && leg.joined && g_rec.there, "a thread of the Proc's own on a page of its own");
    TEST_ASSERT(g_rec.stored && g_rec.same, "control: a record with room arrives as it is");
    TEST_EXPECT_EQ(g_rec.cut, -1, "one that runs over the page's end is refused");
    TEST_ASSERT(g_rec.scrubbed, "and the part that fitted is wiped");
}

// ---------------------------------------------------------------------------
// devsrv.srv_peer_bad_args — SYS_SRV_PEER argument validation.
// ---------------------------------------------------------------------------

void test_devsrv_srv_peer_bad_args(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    struct srv_peer_info info = {0};
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(NULL, 0, &info), -1,
        "a NULL Proc → -1");
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(corvus, 0, NULL), -1,
        "a NULL out pointer → -1");
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(corvus, -1, &info), -1,
        "a negative handle index → -1");
    TEST_EXPECT_EQ(sys_srv_peer_for_proc(corvus, (hidx_t)svc_h, &info), -1,
        "the KObj_Srv service handle is not a SYS_SRV_PEER argument");

    srv_registry_reset();
    drop_test_proc(corvus);
}

// ---------------------------------------------------------------------------
// devsrv.seat_import_gates — SYS_SEAT_IMPORT, the ONE kernel-mediated
// exception to I-5: a second KObj_DMA handle minted in the boot-designated
// seat service over a buffer its accepted connection PEER shared. Every
// refusal arm, that an identity refusal consumes nothing, the confused-deputy
// arm (a share is importable only through its OWNER's connection), and the
// import as a lifetime pin rather than a transfer.
// ---------------------------------------------------------------------------

#define SEAT_IMPORT_VA   0x13000000ull
#define SEAT_IMPORT_VA2  0x13400000ull

// Mint a DMA Burrow of `pages` mapped whole into `owner` with the construction
// handle dropped ({h:0, m:1}) -- the SYS_DMA_CREATE + SYS_DMA_MAP shape.
static struct Burrow *seat_import_mint(struct Proc *owner, u64 va, u32 pages,
                                       bool weave) {
    struct KObj_DMA *k = weave ? kobj_dma_create_weave((u64)pages * PAGE_SIZE, NULL)
                               : kobj_dma_create((u64)pages * PAGE_SIZE, NULL);
    if (!k) return NULL;
    struct Burrow *v = burrow_create_dma(k);
    kobj_dma_unref(k);                  // the Burrow's kobj ref is the sole holder
    if (!v) return NULL;
    spin_lock(&owner->as->lock);
    int rc = burrow_map(owner, v, va, (u64)pages * PAGE_SIZE, VMA_PROT_RW);
    spin_unlock(&owner->as->lock);
    burrow_unref(v);                    // {h:0, m:1} on success; frees on failure
    return rc == 0 ? v : NULL;
}

// A failed leg must still tear down: the peers are LINKED into the process
// table, and leaving them there wedges the next test that spawns and waits
// (measured: a sabotaged run stopped dead at sys_spawn.happy_path and hid
// every verdict after it).
#define IMPORT_CHECK(cond, why) do { if (!(cond)) { err = (why); goto cleanup; } } while (0)
#define IMPORT_CHECK_EQ(a, b, why) IMPORT_CHECK((a) == (b), why)
void test_devsrv_seat_import_gates(void) {
    const char *err = NULL;
    struct Proc *service = NULL, *peer = NULL, *stranger = NULL;
    struct Spoor *ps = NULL, *ss = NULL;
    struct Burrow *weave = NULL, *anon = NULL, *plain = NULL, *sweave = NULL, *big = NULL;
    struct Burrow *raced_w = NULL, *kept_w = NULL;
    struct Proc *armed = NULL, *left = NULL;
    struct Vma *avma = NULL;
    struct Handle got;
    int svc_h = -1, peer_h = -1, conn_peer = -1, stranger_h = -1, conn_stranger = -1;
    int anon_h = 0;
    s64 id = 0, anon_va = 0, anon_id = 0, sid = 0, fd = -1, big_id = 0, raced_id = 0, kept_id = 0;
    u64 live0 = 0, plain_id = 0;
    u32 pays = 0;
    bool shape = false;
    struct MemoryAccount *sa = account_child(account_root()), *pa = account_child(account_root());

    srv_registry_reset();
    proc_test_seat_reset();

    service  = make_marked_test_proc();     // lictor's role
    peer     = make_linked_test_proc();     // the compositor's role
    stranger = make_linked_test_proc();     // a second client
    IMPORT_CHECK(service && peer && stranger && sa && pa, "procs");
    test_proc_adopt(service, sa);
    test_proc_adopt(peer, pa);
    service->caps = CAP_HW_CREATE;
    peer->caps = CAP_HW_CREATE;                          // SYS_WEFT_SHARE's gate
    stranger->caps = CAP_HW_CREATE;

    svc_h = post_svc_byte(service, "lictor", 6);
    IMPORT_CHECK(svc_h >= 0, "post \"lictor\"");
    ps = connect_byte(peer, "lictor");
    IMPORT_CHECK(ps != NULL, "the peer connects");
    peer_h = handle_alloc(peer, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, ps);
    IMPORT_CHECK(peer_h >= 0, "the peer's connection handle");
    conn_peer = sys_srv_accept_for_proc(service, (hidx_t)svc_h);
    IMPORT_CHECK(conn_peer >= 0, "the service accepts the peer");
    ss = connect_byte(stranger, "lictor");
    IMPORT_CHECK(ss != NULL, "the stranger connects");
    stranger_h = handle_alloc(stranger, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, ss);
    IMPORT_CHECK(stranger_h >= 0, "the stranger's connection handle");
    conn_stranger = sys_srv_accept_for_proc(service, (hidx_t)svc_h);
    IMPORT_CHECK(conn_stranger >= 0, "the service accepts the stranger");

    live0 = kobj_dma_live_count();
    weave = seat_import_mint(peer, SEAT_IMPORT_VA, 2, true);
    IMPORT_CHECK(weave != NULL, "the peer mints + maps a weave");
    id = sys_weft_share_for_proc(peer, SEAT_IMPORT_VA, 2u * PAGE_SIZE);
    IMPORT_CHECK(id > 0, "the peer shares its weave");
    IMPORT_CHECK_EQ(burrow_handle_count(weave), 1, "the registration pin is held");

    // Identity gates. Each holds a valid connection and a valid share, so only
    // the gate under test can refuse -- and none of them may CONSUME the share
    // (a stranger that could burn a share would deny the real import).
    IMPORT_CHECK_EQ(sys_seat_import_for_proc(service, (u64)conn_peer, (u64)id), -T_E_ACCES,
        "a Proc that is not the designated seat service is refused");
    IMPORT_CHECK_EQ(burrow_handle_count(weave), 1, "undesignated: share not consumed");
    IMPORT_CHECK_EQ(proc_set_seat_service(service), 0, "designate the seat service");
    service->caps = 0;
    IMPORT_CHECK_EQ(sys_seat_import_for_proc(service, (u64)conn_peer, (u64)id), -T_E_ACCES,
        "the seat service without CAP_HW_CREATE is refused EACCES");
    IMPORT_CHECK_EQ(burrow_handle_count(weave), 1, "cap-less: share not consumed");
    service->caps = CAP_HW_CREATE;
    IMPORT_CHECK_EQ(sys_seat_import_for_proc(service, (u64)svc_h, (u64)id), -T_E_BADF,
        "a listener handle is not a connection");
    IMPORT_CHECK_EQ(sys_seat_import_for_proc(service, HANDLE_TEST_LIMIT, (u64)id), -T_E_BADF,
        "an out-of-range connection index is refused");
    IMPORT_CHECK_EQ(burrow_handle_count(weave), 1, "bad connection: share not consumed");

    // The confused deputy: the stranger names the PEER's share over its own
    // connection. The owner check is the whole boundary -- without it any seat
    // client could have the service pin (and then present) another's pixels.
    IMPORT_CHECK_EQ(sys_seat_import_for_proc(service, (u64)conn_stranger, (u64)id), -T_E_NOENT,
        "a share is importable only through its owner's connection");
    IMPORT_CHECK_EQ(burrow_handle_count(weave), 1, "wrong owner: share not consumed");
    IMPORT_CHECK_EQ(sys_seat_import_for_proc(service, (u64)conn_peer, (u64)id + 1000u), -T_E_NOENT,
        "an unregistered share id is refused");

    // Inadmissible kinds reach the claim, so the refusal must drop the pin it
    // took. ANON rides the production share path; a plain (queue-class) DMA
    // region cannot be registered through it at all, so the import's own kind
    // check is reached by registering one directly.
    anon_va = sys_burrow_attach_for_proc(peer, PAGE_SIZE);
    IMPORT_CHECK(anon_va > 0, "the peer attaches an ANON region");
    avma = vma_lookup(peer, (u64)anon_va);
    IMPORT_CHECK(avma != NULL && avma->burrow != NULL, "the ANON VMA");
    anon = avma->burrow;
    anon_h = burrow_handle_count(anon);
    anon_id = sys_weft_share_for_proc(peer, (u64)anon_va, PAGE_SIZE);
    IMPORT_CHECK(anon_id > 0, "the peer shares the ANON region");
    IMPORT_CHECK_EQ(sys_seat_import_for_proc(service, (u64)conn_peer, (u64)anon_id), -T_E_INVAL,
        "an ANON share is never importable");
    IMPORT_CHECK_EQ(burrow_handle_count(anon), anon_h, "ANON refusal drops the claimed pin");
    pays = peer->as->page_count - peer->as->pgtable_pages;       // its tables come and go
    anon_va = sys_burrow_attach_for_proc(peer, PAGE_SIZE);
    anon_id = anon_va > 0 ? sys_weft_share_for_proc(peer, (u64)anon_va, PAGE_SIZE) : -1;
    IMPORT_CHECK(anon_id > 0 && sys_burrow_detach_for_proc(peer, (u64)anon_va, PAGE_SIZE) == 0,
        "another, which the peer unmaps");
    IMPORT_CHECK_EQ(sys_seat_import_for_proc(service, (u64)conn_peer, (u64)anon_id), -T_E_INVAL,
        "is refused too");
    IMPORT_CHECK_EQ(peer->as->page_count - peer->as->pgtable_pages, pays, "and the peer pays for it no more");

    plain = seat_import_mint(peer, SEAT_IMPORT_VA2, 1, false);
    IMPORT_CHECK(plain != NULL, "the peer mints + maps a plain DMA region");
    plain_id = weft_share_register(peer, plain);
    IMPORT_CHECK(plain_id != 0, "register the plain region directly");
    IMPORT_CHECK_EQ(sys_seat_import_for_proc(service, (u64)conn_peer, plain_id), -T_E_INVAL,
        "a plain (non-weave, non-BO) DMA region is never importable");
    IMPORT_CHECK_EQ(burrow_handle_count(plain), 0, "plain refusal drops the claimed pin");
    IMPORT_CHECK_EQ(account_used(sa, CLASS_RETAIN), 0u, "and the service pays for neither");
    IMPORT_CHECK_EQ(account_used(pa, CLASS_RETAIN), 2u, "nor the peer, but for the share it has left");

    // A dead peer imports nothing, and its share survives for the owner GC.
    sweave = seat_import_mint(stranger, SEAT_IMPORT_VA, 1, true);
    IMPORT_CHECK(sweave != NULL, "the stranger mints + maps a weave");
    sid = sys_weft_share_for_proc(stranger, SEAT_IMPORT_VA, PAGE_SIZE);
    IMPORT_CHECK(sid > 0, "the stranger shares its weave");
    stranger->state = PROC_STATE_ZOMBIE;
    IMPORT_CHECK_EQ(sys_seat_import_for_proc(service, (u64)conn_stranger, (u64)sid), -T_E_NOENT,
        "a dead peer's share is refused");
    IMPORT_CHECK_EQ(burrow_handle_count(sweave), 1, "dead peer: share not consumed");
    stranger->state = PROC_STATE_ALIVE;
    IMPORT_CHECK_EQ(weft_share_unregister(stranger, (u64)sid), 0, "the stranger disarms");
    vma_drain(stranger);

    // The import. A NEW handle on the SAME kobj: KObj_DMA, R|W|MAP, and as
    // non-duplicable as any hardware handle (I-5 still binds the import).
    fd = sys_seat_import_for_proc(service, (u64)conn_peer, (u64)id);
    IMPORT_CHECK(fd >= 0, "the designated service imports its peer's weave");
    IMPORT_CHECK_EQ(burrow_handle_count(weave), 0, "the registration pin was consumed");
    IMPORT_CHECK_EQ(account_used(sa, CLASS_RETAIN), 2u, "the service pays to keep the weave");
    IMPORT_CHECK_EQ(account_used(pa, CLASS_RETAIN), 0u, "and its peer no longer does");
    IMPORT_CHECK_EQ(handle_get(service, (hidx_t)fd, &got), 0, "the imported handle resolves");
    shape = got.kind == KOBJ_DMA &&
                 got.rights == (RIGHT_READ | RIGHT_WRITE | RIGHT_MAP) &&
                 got.obj == (void *)weave->kobj_dma;
    handle_put(&got);
    IMPORT_CHECK(shape, "KObj_DMA, R|W|MAP, over the peer's own kobj");
    IMPORT_CHECK(handle_dup(service, (hidx_t)fd, RIGHT_READ) < 0,
        "the imported handle is not duplicable");
    IMPORT_CHECK_EQ(sys_seat_import_for_proc(service, (u64)conn_peer, (u64)id), -T_E_NOENT,
        "a share imports exactly once");

    // A pin, not a transfer: the peer tears its whole side down and the pixels
    // outlive it for exactly as long as the service holds the handle.
    vma_drain(peer);
    IMPORT_CHECK_EQ(kobj_dma_live_count(), live0 + 1,
        "the import alone keeps the weave's chunk alive");
    IMPORT_CHECK_EQ(handle_close(service, (hidx_t)fd), 0, "the service closes the import");
    fd = -1;
    IMPORT_CHECK_EQ(kobj_dma_live_count(), live0, "closing the import frees the chunk");
    IMPORT_CHECK_EQ(account_used(sa, CLASS_RETAIN), 0u, "and what it cost");

    // I-34 still binds the exception: a NARROWED seat service imports nothing
    // larger than its DMA allowance.
    big = seat_import_mint(peer, SEAT_IMPORT_VA, 2, true);
    IMPORT_CHECK(big != NULL, "the peer mints a second weave");
    big_id = sys_weft_share_for_proc(peer, SEAT_IMPORT_VA, 2u * PAGE_SIZE);
    IMPORT_CHECK(big_id > 0, "the peer shares it");
    IMPORT_CHECK_EQ(proc_confer_allowance(service, NULL, 0, NULL, 0, PAGE_SIZE, NULL, 0), 0,
        "narrow the service to a one-page DMA allowance");
    IMPORT_CHECK_EQ(sys_seat_import_for_proc(service, (u64)conn_peer, (u64)big_id), -T_E_ACCES,
        "an import over the service's DMA allowance is refused EACCES");
    IMPORT_CHECK_EQ(burrow_handle_count(big), 0, "allowance refusal drops the claimed pin");
    IMPORT_CHECK_EQ(account_used(sa, CLASS_RETAIN) + account_used(pa, CLASS_RETAIN), 0u,
        "and nobody pays for it");
    vma_drain(peer);
    IMPORT_CHECK_EQ(kobj_dma_live_count(), live0, "every chunk freed");

    // A revoke that wins the race to the commit is refused as the allowance
    // gate refuses, EACCES, and drops the pin it claimed. One variable away, the
    // same import under the same allowance with no revoke armed commits.
    raced_w = seat_import_mint(peer, SEAT_IMPORT_VA, 1, true);
    IMPORT_CHECK(raced_w != NULL, "the peer mints a one-page weave");
    raced_id = sys_weft_share_for_proc(peer, SEAT_IMPORT_VA, PAGE_SIZE);
    IMPORT_CHECK(raced_id > 0, "the peer shares it");
    armed = allowance_revoke_at_commit_for_test(service);
    if (armed == NULL) fd = sys_seat_import_for_proc(service, (u64)conn_peer, (u64)raced_id);
    left = allowance_revoke_at_commit_for_test(armed);
    IMPORT_CHECK(armed == NULL, "premise: no revoke was armed before");
    IMPORT_CHECK(left == NULL, "the armed revoke met the commit");
    IMPORT_CHECK_EQ(fd, -T_E_ACCES, "a revoke that wins the race to the commit is refused EACCES");
    fd = -1;
    IMPORT_CHECK_EQ(burrow_handle_count(raced_w), 0, "the race's refusal drops the claimed pin");
    vma_drain(peer);
    IMPORT_CHECK_EQ(kobj_dma_live_count(), live0, "the raced import freed its chunk");
    allowance_free(service);
    IMPORT_CHECK_EQ(proc_confer_allowance(service, NULL, 0, NULL, 0, PAGE_SIZE, NULL, 0), 0,
        "narrow the service to the one-page DMA allowance again");
    kept_w = seat_import_mint(peer, SEAT_IMPORT_VA, 1, true);
    IMPORT_CHECK(kept_w != NULL, "the peer mints another one-page weave");
    kept_id = sys_weft_share_for_proc(peer, SEAT_IMPORT_VA, PAGE_SIZE);
    IMPORT_CHECK(kept_id > 0, "the peer shares it");
    fd = sys_seat_import_for_proc(service, (u64)conn_peer, (u64)kept_id);
    IMPORT_CHECK(fd >= 0, "control: the same import commits with no revoke armed");
    IMPORT_CHECK_EQ(handle_close(service, (hidx_t)fd), 0, "the service closes it");
    fd = -1;
    vma_drain(peer);
    IMPORT_CHECK_EQ(kobj_dma_live_count(), live0, "every chunk freed after the race");

cleanup:
    // Shares first (a registration pin outlives its Proc otherwise), then the
    // mappings, then the handles; every step tolerates a leg that never ran.
    if (peer) { weft_share_release_owner(peer); vma_drain(peer); }
    if (stranger) {
        stranger->state = PROC_STATE_ALIVE;
        weft_share_release_owner(stranger);
        vma_drain(stranger);
    }
    if (service && fd >= 0) handle_close(service, (hidx_t)fd);
    if (service && conn_peer >= 0) handle_close(service, (hidx_t)conn_peer);
    if (service && conn_stranger >= 0) handle_close(service, (hidx_t)conn_stranger);
    if (peer && peer_h >= 0) handle_close(peer, (hidx_t)peer_h);
    else if (ps) spoor_clunk(ps);
    if (stranger && stranger_h >= 0) handle_close(stranger, (hidx_t)stranger_h);
    else if (ss) spoor_clunk(ss);
    proc_test_seat_reset();
    srv_registry_reset();
    drop_linked_test_proc(stranger);
    drop_linked_test_proc(peer);
    drop_test_proc(service);
    if (!err && account_used(sa, CLASS_RETAIN) + account_used(pa, CLASS_RETAIN) != 0u)
        err = "a claim outlives the service and its peer";
    if (sa) account_unref(sa);
    if (pa) account_unref(pa);
    (void)big; (void)sweave; (void)plain; (void)svc_h;
    TEST_ASSERT(err == NULL, err ? err : "seat import gates");
}
#undef IMPORT_CHECK
#undef IMPORT_CHECK_EQ

// ---------------------------------------------------------------------------
// Vouchers (SHARED-MEMORY-ACCOUNTING.md section 13): a client sets memory aside at its end of
// a connection, and the Proc that serves the other end allocates from it.
// ---------------------------------------------------------------------------

#define VE_USED(a) account_used((a), CLASS_ALLOC)
#define VE_HELD(a) account_reserved_for_test((a), CLASS_ALLOC)
#define VE(c, msg) do { if (!(c)) { err = (msg); goto cleanup; } } while (0)

struct voucher_ends {
    struct MemoryAccount *sa, *ca;              // the server's account and the client's
    struct Proc          *service, *client, *stranger;
    hidx_t                client_h, stranger_h; // their ends
    hidx_t                conn, conn_stranger;  // the server's
    struct SrvConn       *cn;                   // the client's connection, held
    hidx_t                svc_h;
    u64                   live, vouchers, makers, conns;
};
// Client i's connection to the service, both ends of it.
static bool voucher_ends_join(struct voucher_ends *f, u32 i) {
    struct Proc *who = i ? f->stranger : f->client;
    hidx_t *end = i ? &f->stranger_h : &f->client_h, *conn = i ? &f->conn_stranger : &f->conn;
    struct Spoor *s = connect_byte(who, "voucher");
    if (!s) return false;
    *end = handle_alloc(who, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, s);
    if (*end < 0) { spoor_clunk(s); return false; }
    if (i == 0) { f->cn = devsrv_conn_of(s); if (f->cn) srvconn_ref(f->cn); }
    *conn = (hidx_t)sys_srv_accept_for_proc(f->service, f->svc_h);
    return *conn >= 0;
}
static bool voucher_ends_make(struct voucher_ends *f) {
    *f = (struct voucher_ends){ .client_h = -1, .stranger_h = -1, .conn = -1, .conn_stranger = -1, .svc_h = -1,
                                .live = kobj_dma_live_count(), .vouchers = voucher_live_for_test(),
                                .makers = voucher_makers_live_for_test(),
                                .conns = srvconn_total_created() - srvconn_total_freed() };
    srv_registry_reset();
    f->sa = account_child(account_root());
    f->ca = account_child(account_root());
    f->service  = make_marked_test_proc();
    f->client   = make_linked_test_proc();
    f->stranger = make_linked_test_proc();
    if (!f->sa || !f->ca || !f->service || !f->client || !f->stranger) return false;
    test_proc_adopt(f->service, f->sa);
    test_proc_adopt(f->client, f->ca);
    f->service->caps = CAP_HW_CREATE;
    f->svc_h = post_svc_byte(f->service, "voucher", 7);
    if (f->svc_h < 0) return false;
    return voucher_ends_join(f, 0) && voucher_ends_join(f, 1) && f->cn != NULL;
}
static const char *voucher_ends_drop(struct voucher_ends *f, const char *err) {
    if (f->service && f->conn >= 0)          (void)handle_close(f->service, f->conn);
    if (f->service && f->conn_stranger >= 0) (void)handle_close(f->service, f->conn_stranger);
    if (f->client && f->client_h >= 0)       (void)handle_close(f->client, f->client_h);
    if (f->stranger && f->stranger_h >= 0)   (void)handle_close(f->stranger, f->stranger_h);
    if (f->cn) srvconn_unref(f->cn);
    srv_registry_reset();
    if (f->stranger) proc_vouchers_end(f->stranger);
    if (f->client) proc_vouchers_end(f->client);
    drop_linked_test_proc(f->stranger);
    drop_linked_test_proc(f->client);
    drop_test_proc(f->service);
    if (!err && f->ca && (VE_USED(f->ca) || VE_HELD(f->ca))) err = "the client pays for nothing any more";
    if (!err && f->sa && account_used(f->sa, CLASS_RETAIN))  err = "nor does the server";
    if (f->sa) account_unref(f->sa);
    if (f->ca) account_unref(f->ca);
    if (!err && kobj_dma_live_count() != f->live)            err = "every buffer is gone";
    if (!err && voucher_live_for_test() != f->vouchers)      err = "and every voucher";
    if (!err && voucher_makers_live_for_test() != f->makers) err = "and what counted them";
    if (!err && srvconn_total_created() - srvconn_total_freed() != f->conns) err = "and both connections";
    return err;
}
static s64 voucher_fund(struct Proc *p, hidx_t conn, u32 kind, u64 id, u64 size, struct account_outcome *out) {
    struct account_fund_rec r = { .conn = conn, .kind = kind, .rights = RIGHT_READ | RIGHT_WRITE | RIGHT_MAP,
                                  .id = id, .size = size };
    s64 rc = sys_allocate_funded_for_proc(p, &r);
    *out = r.out;
    return rc;
}

// Who may do what at which end, and who pays.
void test_devsrv_vouchers_cross_a_connection(void) {
    const char *err = NULL;
    struct voucher_ends f;
    struct account_outcome out;
    u64 id = 0, no = 0;
    hidx_t fd = -1, gpu = -1, copy = -1;
    const u32 all = RIGHT_READ | RIGHT_WRITE | RIGHT_MAP;
    VE(voucher_ends_make(&f), "a service and two clients");
    struct Proc *s = f.service, *c = f.client;

    VE(sys_voucher_create_for_proc(c, f.ca, f.client_h, CLASS_DEVICE, PAGE_SIZE, &no) == -T_E_INVAL, "one class only");
    VE(sys_voucher_create_for_proc(c, f.ca, f.client_h, CLASS_ALLOC, 0, &no) == -T_E_INVAL, "of something");
    VE(sys_voucher_create_for_proc(c, f.ca, 900, CLASS_ALLOC, PAGE_SIZE, &no) == -T_E_BADF, "on a descriptor");
    VE(sys_voucher_create_for_proc(s, f.sa, f.svc_h, CLASS_ALLOC, PAGE_SIZE, &no) == -T_E_BADF, "of a connection");
    VE(sys_voucher_create_for_proc(s, f.sa, f.conn, CLASS_ALLOC, PAGE_SIZE, &no) == -T_E_BADF, "at the client's end");
    VE(!c->voucher_maker && voucher_live_for_test() == f.vouchers, "no refusal leaves one");
    // Three pages of bytes are a block of four.
    VE(sys_voucher_create_for_proc(c, f.ca, f.client_h, CLASS_ALLOC, 2u * PAGE_SIZE + 1u, &id) == 0 && id != 0u,
       "a voucher for one object");
    VE(VE_HELD(f.ca) == 4u && VE_USED(f.ca) == 0u && c->voucher_maker, "sets its whole block aside");
    // Who was confined is confined in this too.
    const u32 budget = c->page_budget, who = c->principal_id;
    c->page_budget = 6;
    c->principal_id = PRINCIPAL_INVALID;
    s64 wide = sys_voucher_create_for_proc(c, f.ca, f.client_h, CLASS_ALLOC, 4u * PAGE_SIZE, &no);
    s64 fits = sys_voucher_create_for_proc(c, f.ca, f.client_h, CLASS_ALLOC, 2u * PAGE_SIZE, &no);
    s64 back = fits == 0 ? sys_voucher_close_for_proc(c, f.ca, f.client_h, no) : fits;
    // The system's own programs are not, by this or by a full pool.
    c->principal_id = PRINCIPAL_SYSTEM;
    s64 theirs = sys_voucher_create_for_proc(c, f.ca, f.client_h, CLASS_ALLOC, 4u * PAGE_SIZE, &no);
    if (theirs == 0) theirs = sys_voucher_close_for_proc(c, f.ca, f.client_h, no);
    c->page_budget = budget;
    c->principal_id = who;
    VE(wide == -T_E_NOMEM && fits == 0 && back == 0 && VE_HELD(f.ca) == 4u, "within its page budget, with the first");
    VE(theirs == 0, "which binds nobody of the system's");

    VE(voucher_fund(c, f.client_h, FUND_WEAVE, id, PAGE_SIZE, &out) == -T_E_ACCES &&
       out.reason == REASON_PERMISSION_DENIED, "who may not make hardware memory may not make it here");
    c->caps = CAP_HW_CREATE;
    VE(voucher_fund(c, f.client_h, FUND_WEAVE, id, PAGE_SIZE, &out) == -T_E_BADF, "nor may the client's own end");
    // The server's end in the hands of a Proc that does not serve it.
    struct Handle hh;
    VE(handle_get(s, f.conn, &hh) == 0, "the server's end");
    spoor_ref((struct Spoor *)hh.obj);
    copy = handle_alloc(c, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, hh.obj);
    if (copy < 0) spoor_clunk((struct Spoor *)hh.obj);
    handle_put(&hh);
    VE(copy >= 0, "in another Proc");
    VE(voucher_fund(c, copy, FUND_WEAVE, id, PAGE_SIZE, &out) == -T_E_ACCES &&
       out.reason == REASON_PERMISSION_DENIED, "is not the server's");
    // A tag of 0 names nobody, on either side.
    const u64 tag = c->stripes, owner = f.cn->server_stripes;
    c->stripes = f.cn->server_stripes = 0;
    s64 nobody = voucher_fund(c, copy, FUND_WEAVE, id, PAGE_SIZE, &out);
    c->stripes = tag;
    f.cn->server_stripes = owner;
    if (nobody >= 0) (void)handle_close(c, (hidx_t)nobody);
    VE(nobody == -T_E_ACCES, "nor anybody's when neither has a name");
    VE(voucher_fund(s, f.conn_stranger, FUND_WEAVE, id, PAGE_SIZE, &out) == -T_E_STALE &&
       out.reason == REASON_STALE_GRANT, "nor is the number good on another connection");
    VE(voucher_fund(s, f.conn, 3, id, PAGE_SIZE, &out) == -T_E_INVAL && out.reason == REASON_UNSUPPORTED_LAYOUT,
       "nor is there a third kind");
    VE(voucher_fund(s, f.conn, FUND_WEAVE, id, 0, &out) == -T_E_INVAL && out.reason == REASON_UNSUPPORTED_LAYOUT &&
       voucher_fund(s, f.conn, FUND_GPU_BO, id, KOBJ_DMA_GPU_BO_MAX_SIZE + 1u, &out) == -T_E_INVAL &&
       out.reason == REASON_UNSUPPORTED_LAYOUT, "nor an object of no size, or of more than the kind may have");
    VE(voucher_fund(s, f.conn, FUND_WEAVE, id, 5u * PAGE_SIZE, &out) == -T_E_NOMEM &&
       out.reason == REASON_ACCOUNT_LIMIT && out.requested == 8u * PAGE_SIZE && out.available == 4u * PAGE_SIZE,
       "what is not covered is refused with the two sums");
    struct account_fund_rec bad = { .conn = f.conn, .kind = FUND_WEAVE, .id = id, .size = PAGE_SIZE };
    VE(sys_allocate_funded_for_proc(s, &bad) == -T_E_INVAL, "a handle has rights");
    bad.rights = all; bad.pad = 1;
    VE(sys_allocate_funded_for_proc(s, &bad) == -T_E_INVAL, "and a pad is zero");
    bad.rights = all | (RIGHT_ALL + 1u); bad.pad = 0;
    VE(sys_allocate_funded_for_proc(s, &bad) == -T_E_INVAL, "and none but the rights there are");

    // Refused past the draw: the voucher has everything back.
    handle_table_limit_for_test(s, 1);
    s64 full = voucher_fund(s, f.conn, FUND_WEAVE, id, 3u * PAGE_SIZE, &out);
    handle_table_limit_for_test(s, 0);
    VE(full == -T_E_MFILE && out.reason == REASON_METADATA_LIMIT, "no number for the handle");
    u64 limit[ACCOUNT_CLASSES];
    for (u32 i = 0; i < ACCOUNT_CLASSES; i++) limit[i] = ACCOUNT_LIMIT_NONE;
    limit[CLASS_RETAIN] = 3u * PAGE_SIZE;
    VE(account_set_limits(f.sa, limit) == 0, "a server that may keep three pages");
    full = voucher_fund(s, f.conn, FUND_WEAVE, id, 3u * PAGE_SIZE, &out);
    limit[CLASS_RETAIN] = ACCOUNT_LIMIT_NONE;
    VE(account_set_limits(f.sa, limit) == 0, "and then any number");
    VE(full == -T_E_NOMEM && out.reason == REASON_RETENTION_LIMIT, "makes no block of four, and says whose limit it was");
    u64 told = f.ca->refused, untold = f.sa->refused;
    (void)hw_create_fault_arm_for_test(HW_FAULT_OOM, current_thread()->proc);
    s64 dry = voucher_fund(s, f.conn, FUND_GPU_BO, id, 3u * PAGE_SIZE, &out);
    VE(!hw_create_fault_arm_for_test(HW_FAULT_OOM, NULL) && dry == -T_E_NOMEM && out.reason == REASON_CONTIGUOUS_UNAVAILABLE,
       "no block, though there is memory enough");
    VE(fund_shortage(4, 4) == REASON_CONTIGUOUS_UNAVAILABLE && fund_shortage(4, 3) == REASON_PHYSICAL_PRESSURE,
       "which is told from having too little");
    VE(f.ca->refused == told + 1u && f.sa->refused == untold, "which the one who pays can poll for");
    VE(VE_HELD(f.ca) == 4u && VE_USED(f.ca) == 0u && kobj_dma_live_count() == f.live, "and nothing was spent");

    fd = (hidx_t)voucher_fund(s, f.conn, FUND_WEAVE, id, 3u * PAGE_SIZE, &out);
    VE(fd >= 0 && handle_get(s, fd, &hh) == 0, "the server allocates");
    bool shape = hh.kind == KOBJ_DMA && hh.rights == all && ((struct KObj_DMA *)hh.obj)->weave;
    handle_put(&hh);
    VE(shape, "a weave, with the rights it asked for");
    VE(VE_USED(f.ca) == 4u && VE_HELD(f.ca) == 0u && VE_USED(f.sa) == 0u, "the client pays for the pages");
    VE(account_used(f.sa, CLASS_RETAIN) == 4u && account_used(f.ca, CLASS_RETAIN) == 0u, "the server for keeping them");
    VE(voucher_fund(s, f.conn, FUND_WEAVE, id, PAGE_SIZE, &out) == -T_E_NOMEM && out.available == 0u, "once");
    VE(sys_voucher_close_for_proc(c, f.sa, f.client_h, id) == -T_E_STALE, "another account cannot close it");
    VE(sys_voucher_close_for_proc(c, f.ca, f.client_h, id) == 0 && VE_USED(f.ca) == 4u, "closed, the buffer stands");
    VE(voucher_fund(s, f.conn, FUND_WEAVE, id, PAGE_SIZE, &out) == -T_E_STALE, "and the number is dead");
    VE(handle_close(s, fd) == 0 && VE_USED(f.ca) == 0u, "until the server lets it go");
    fd = -1;

    // The maker's end, on whichever connections it made them, and the connection's.
    VE(handle_get(f.stranger, f.stranger_h, &hh) == 0, "the other client's end");
    spoor_ref((struct Spoor *)hh.obj);
    hidx_t both = handle_alloc(c, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, hh.obj);
    if (both < 0) spoor_clunk((struct Spoor *)hh.obj);
    handle_put(&hh);
    VE(both >= 0, "in this one's hands too");
    s64 two = sys_voucher_create_for_proc(c, f.ca, both, CLASS_ALLOC, PAGE_SIZE, &no);
    (void)handle_close(c, both);
    VE(two == 0, "a voucher there");
    VE(sys_voucher_create_for_proc(c, f.ca, f.client_h, CLASS_ALLOC, PAGE_SIZE, &id) == 0 &&
       sys_voucher_create_for_proc(f.stranger, f.ca, f.stranger_h, CLASS_ALLOC, PAGE_SIZE, &no) == 0 &&
       VE_HELD(f.ca) == 3u, "and one each on their own");
    proc_vouchers_end(c);
    VE(VE_HELD(f.ca) == 1u && !c->voucher_maker, "a maker's end takes both of its own");
    VE(sys_voucher_create_for_proc(c, f.ca, f.client_h, CLASS_ALLOC, PAGE_SIZE, &id) == 0, "another");
    VE(handle_close(s, f.conn) == 0, "the server hangs up");
    f.conn = -1;
    if (copy >= 0) { (void)handle_close(c, copy); copy = -1; }
    VE(VE_HELD(f.ca) == 1u, "the connection's end takes what was left on it");
    VE(sys_voucher_create_for_proc(c, f.ca, f.client_h, CLASS_ALLOC, PAGE_SIZE, &id) == -T_E_PIPE, "for good");

    VE(sys_voucher_close_for_proc(f.stranger, f.ca, f.stranger_h, no) == 0 && VE_HELD(f.ca) == 0u, "the stranger's, still there on its own");

    // A narrowed server makes nothing larger than it may.
    VE(sys_voucher_create_for_proc(f.stranger, f.ca, f.stranger_h, CLASS_ALLOC, 2u * PAGE_SIZE, &id) == 0, "two pages");
    VE(proc_confer_allowance(s, NULL, 0, NULL, 0, PAGE_SIZE, NULL, 0) == 0, "a one-page allowance");
    VE(voucher_fund(s, f.conn_stranger, FUND_WEAVE, id, 2u * PAGE_SIZE, &out) == -T_E_ACCES &&
       out.reason == REASON_PERMISSION_DENIED, "binds what others pay for too");
    fd = (hidx_t)voucher_fund(s, f.conn_stranger, FUND_WEAVE, id, PAGE_SIZE, &out);
    VE(fd >= 0 && VE_USED(f.ca) == 1u, "control: one page is allowed");
    gpu = (hidx_t)voucher_fund(s, f.conn_stranger, FUND_GPU_BO, id, PAGE_SIZE, &out);
    VE(gpu >= 0 && handle_get(s, gpu, &hh) == 0, "and another");
    shape = hh.kind == KOBJ_DMA && ((struct KObj_DMA *)hh.obj)->gpu_bo && !((struct KObj_DMA *)hh.obj)->weave;
    handle_put(&hh);
    VE(shape && VE_USED(f.ca) == 2u && VE_HELD(f.ca) == 0u, "a GPU buffer, from the same voucher");

    // Between the gate and the handle the allowance may go, and between the handle and the
    // spending a sibling may close it.
    VE(sys_voucher_create_for_proc(f.stranger, f.ca, f.stranger_h, CLASS_ALLOC, PAGE_SIZE, &id) == 0, "one page more");
    struct Proc *was = allowance_revoke_at_commit_for_test(s);
    s64 raced = voucher_fund(s, f.conn_stranger, FUND_WEAVE, id, PAGE_SIZE, &out);
    struct Proc *left = allowance_revoke_at_commit_for_test(was);
    if (raced >= 0) (void)handle_close(s, (hidx_t)raced);
    VE(!left && raced == -T_E_ACCES && out.reason == REASON_PERMISSION_DENIED, "a revoke on the way to the handle refuses it");
    VE(VE_HELD(f.ca) == 1u && VE_USED(f.ca) == 2u && kobj_dma_live_count() == f.live + 2u, "and the voucher has its page back");
    proc_revoke_allowance(s);
    allowance_free(s);
    was = fund_closed_at_once_for_test(s);
    raced = voucher_fund(s, f.conn_stranger, FUND_WEAVE, id, PAGE_SIZE, &out);
    left = fund_closed_at_once_for_test(was);
    VE(!left && raced >= 0, "a handle that is closed as soon as it stands");
    VE(VE_HELD(f.ca) == 0u && VE_USED(f.ca) == 2u && kobj_dma_live_count() == f.live + 2u, "was paid for and is gone");
cleanup:
    if (copy >= 0) (void)handle_close(f.client, copy);
    if (fd >= 0) (void)handle_close(f.service, fd);
    if (gpu >= 0) (void)handle_close(f.service, gpu);
    err = voucher_ends_drop(&f, err);
    TEST_ASSERT(err == NULL, err);
}

#define VE_KEPT(a) account_used((a), CLASS_RETAIN)

// One buffer and three who hold it: the server that made it, a client's mapping and the display
// driver's import. In whatever order they go, each pays for keeping it until it has gone, and who
// paid for the pages pays until the last has.
void test_devsrv_a_buffer_is_paid_for_until_its_last_holder_goes(void) {
    static const u8 order[6][3] = { { 0, 1, 2 }, { 0, 2, 1 }, { 1, 0, 2 }, { 1, 2, 0 }, { 2, 0, 1 }, { 2, 1, 0 } };
    static const char *const early[3] = { "the server has gone", "the client has gone", "the driver has gone" };
    const char *err = NULL;
    struct voucher_ends f;
    struct account_outcome out;
    const u32 all = RIGHT_READ | RIGHT_WRITE | RIGHT_MAP;
    hidx_t fd = -1, pin = -1;
    struct MemoryAccount *da = NULL;
    VE(voucher_ends_make(&f), "a service and two clients");
    struct Proc *s = f.service, *c = f.client, *d = f.stranger;
    da = account_child(account_root());
    VE(da, "the driver's account");
    test_proc_adopt(d, da);
    for (u32 i = 0; i < 6u; i++) {
        u64 id = 0;
        struct Handle hh;
        VE(sys_voucher_create_for_proc(c, f.ca, f.client_h, CLASS_ALLOC, 3u * PAGE_SIZE, &id) == 0, "a voucher");
        fd = (hidx_t)voucher_fund(s, f.conn, FUND_WEAVE, id, 3u * PAGE_SIZE, &out);
        VE(fd >= 0 && sys_voucher_close_for_proc(c, f.ca, f.client_h, id) == 0, "spent on a buffer, and closed");
        VE(handle_get(s, fd, &hh) == 0, "the server's handle");
        struct KObj_DMA *k = hh.obj;
        struct Burrow *v = burrow_create_dma(k);
        struct retain_hold *mapped = NULL;
        bool stands = v && retain_hold_new(burrow_retainee(v), c->account, &mapped);
        if (stands) {
            spin_lock(&c->as->lock);
            stands = burrow_share_into(c, v, SEAT_IMPORT_VA, VMA_PROT_RW) == 0;
            if (stands) vma_retain_in(c->as, SEAT_IMPORT_VA, v, mapped);
            spin_unlock(&c->as->lock);
            if (!stands) retain_hold_put(mapped);
        }
        if (v) burrow_unref(v);
        kobj_dma_ref(k);
        pin = handle_alloc(d, KOBJ_DMA, all, k);
        if (pin < 0) kobj_dma_unref(k);
        handle_put(&hh);
        VE(stands, "the client maps it");
        VE(pin >= 0, "and the driver imports it");
        VE(VE_KEPT(f.sa) == 4u && VE_KEPT(f.ca) == 4u && VE_KEPT(da) == 4u, "all three pay for keeping it");
        VE(VE_USED(f.ca) == 4u && VE_USED(f.sa) == 0u && VE_USED(da) == 0u, "and one for the pages");
        for (u32 n = 0; n < 3u; n++) {
            u32 who = order[i][n];
            if (who == 0u)      { (void)handle_close(s, fd); fd = -1; }
            else if (who == 1u) vma_drain(c);
            else                { (void)handle_close(d, pin); pin = -1; }
            VE(VE_KEPT(who == 0u ? f.sa : who == 1u ? f.ca : da) == 0u, early[who]);
            VE(VE_USED(f.ca) == (n < 2u ? 4u : 0u) && kobj_dma_live_count() == f.live + (n < 2u),
               "the pages are there and paid for until the last has gone");
        }
    }
cleanup:
    if (fd >= 0) (void)handle_close(f.service, fd);
    if (pin >= 0) (void)handle_close(f.stranger, pin);
    if (f.client) vma_drain(f.client);
    err = voucher_ends_drop(&f, err);
    if (!err && da && VE_KEPT(da)) err = "nor does the driver";
    if (da) account_unref(da);
    TEST_ASSERT(err == NULL, err);
}

// A buffer given up before it was made, had, refused and had at the second try, asked for twice,
// and cut off by a server that hangs up: a thousand rounds of it, and nothing is left of any.
void test_devsrv_a_thousand_rounds_leave_nothing(void) {
    const char *err = NULL;
    struct voucher_ends f;
    struct account_outcome out;
    hidx_t fd = -1;
    u32 made = 0;
    VE(voucher_ends_make(&f), "a service and two clients");
    struct Proc *s = f.service, *c = f.client;
    for (u32 i = 0; i < 1000u; i++) {
        const u32 how = i % 5u;
        const u64 size = (1u + i % 7u) * PAGE_SIZE, block = kobj_dma_plan_pages(size);
        u64 id = 0, beside = 0;
        VE(sys_voucher_create_for_proc(c, f.ca, f.client_h, CLASS_ALLOC, size, &id) == 0, "a voucher");
        VE(VE_HELD(f.ca) == block && VE_USED(f.ca) == 0u, "is all there is");
        if (how == 2u) {
            (void)hw_create_fault_arm_for_test(HW_FAULT_OOM, current_thread()->proc);
            s64 dry = voucher_fund(s, f.conn, FUND_WEAVE, id, size, &out);
            VE(!hw_create_fault_arm_for_test(HW_FAULT_OOM, NULL) && dry == -T_E_NOMEM, "refused");
            VE(VE_HELD(f.ca) == block, "which costs the voucher nothing");
        }
        if (how != 0u) {
            fd = (hidx_t)voucher_fund(s, f.conn, how & 1u ? FUND_WEAVE : FUND_GPU_BO, id, size, &out);
            VE(fd >= 0, "a buffer");
            VE(VE_USED(f.ca) == block && VE_HELD(f.ca) == 0u && VE_KEPT(f.sa) == block, "paid for once");
            made++;
        }
        if (how == 3u)
            VE(voucher_fund(s, f.conn, FUND_WEAVE, id, size, &out) == -T_E_NOMEM, "nothing is left for another");
        if (how == 4u) {
            VE(sys_voucher_create_for_proc(c, f.ca, f.client_h, CLASS_ALLOC, size, &beside) == 0, "one more voucher");
            VE(handle_close(s, f.conn) == 0 && handle_close(c, f.client_h) == 0, "both ends hang up");
            f.conn = f.client_h = -1;
            srvconn_unref(f.cn);
            f.cn = NULL;
            VE(VE_HELD(f.ca) == 0u && VE_USED(f.ca) == block, "the voucher ends with that, and the buffer does not");
            VE(voucher_ends_join(&f, 0) && f.cn, "the client connects anew");
            VE(sys_voucher_close_for_proc(c, f.ca, f.client_h, beside) == -T_E_STALE, "with none of its old vouchers");
        } else {
            VE(sys_voucher_close_for_proc(c, f.ca, f.client_h, id) == 0, "closed");
        }
        if (fd >= 0) { VE(handle_close(s, fd) == 0, "and let go"); fd = -1; }
        VE(!VE_USED(f.ca) && !VE_HELD(f.ca) && !VE_KEPT(f.ca) && !VE_KEPT(f.sa) && !VE_USED(f.sa) &&
           kobj_dma_live_count() == f.live && voucher_live_for_test() == f.vouchers, "a round leaves nothing");
    }
    VE(made == 800u, "control: four rounds of five had their buffer");
cleanup:
    if (fd >= 0) (void)handle_close(f.service, fd);
    err = voucher_ends_drop(&f, err);
    TEST_ASSERT(err == NULL, err);
}

// Any file of a 9P session names the connection under it, and the program that made a voucher
// need not close it: its exit does.
static struct MemoryAccount *volatile g_ve_payer;
static struct Spoor *volatile g_ve_file;
static volatile s64 g_ve_made, g_ve_held;
static void *g_ve_client_slot;
static void voucher_exits(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    struct Spoor *file = g_ve_file;
    spoor_ref(file);
    hidx_t h = handle_alloc(self, KOBJ_SPOOR, RIGHT_READ, file);
    if (h < 0) { spoor_clunk(file); exits("handle"); }
    u64 id = 0;
    g_ve_made = sys_voucher_create_for_proc(self, g_ve_payer, h, CLASS_ALLOC, PAGE_SIZE, &id);
    (void)handle_close(self, h);
    g_ve_held = (s64)VE_HELD(g_ve_payer);
    exits("ok");
}
void test_devsrv_vouchers_end_with_their_maker(void) {
    const char *err = NULL;
    struct Proc *s = make_linked_test_proc();       // serves the connection
    const u64 vouchers = voucher_live_for_test(), makers = voucher_makers_live_for_test();
    const u64 conns = srvconn_total_created() - srvconn_total_freed();
    struct MemoryAccount *a = account_child(account_root());
    struct SrvConn *cn = !s ? NULL : srvconn_create(proc_stripes(s), s->pid, PRINCIPAL_INVALID, false,
                                                    proc_stripes(s), PRINCIPAL_INVALID, SRVCONN_MSIZE);
    struct p9_client *cl = test_fixture(&g_ve_client_slot, sizeof(*cl));
    static struct p9_srvconn_transport tr;
    tr = (struct p9_srvconn_transport){ 0 };
    bool ready = false;
    struct Spoor *file = a && cn && cl ? test_srv_file(cn, cl, &tr, &ready) : NULL;
    int status = -1, pid = -1;
    g_ve_payer = a; g_ve_file = file;
    g_ve_made = g_ve_held = -1;
    VE(file, "a file of a session over a connection");
    pid = rfork(RFPROC, voucher_exits, NULL);
    VE(pid > 0 && wait_pid(&status) == pid && status == 0, "a program that ends");
    VE(g_ve_made == 0 && g_ve_held == 1, "having made a voucher by that file, whose close left it");
    VE(VE_HELD(a) == 0u && voucher_live_for_test() == vouchers &&
       voucher_makers_live_for_test() == makers, "its exit gives it back");
    // Whoever serves the connection has an accepted end of it, and a file is not one.
    spoor_ref(file);
    hidx_t h = handle_alloc(s, KOBJ_SPOOR, RIGHT_READ, file);
    if (h < 0) spoor_clunk(file);
    s->caps = CAP_HW_CREATE;
    struct account_outcome out;
    s64 rc = h < 0 ? 0 : voucher_fund(s, h, FUND_WEAVE, 1, PAGE_SIZE, &out);
    if (h >= 0) (void)handle_close(s, h);
    VE(rc == -T_E_BADF, "a file is no server's end");
cleanup:
    if (file) spoor_clunk(file);
    if (ready) {
        (void)p9_client_close(cl);      // the transport's reference to the connection with it
        p9_client_destroy(cl);
    }
    p9_srvconn_transport_destroy(&tr);
    if (cn) { srvconn_teardown(cn); srvconn_unref(cn); }
    drop_linked_test_proc(s);
    if (a) account_unref(a);
    if (!err && srvconn_total_created() - srvconn_total_freed() != conns) err = "the connection is gone";
    TEST_ASSERT(err == NULL, err);
}
#undef VE
#undef VE_USED
#undef VE_HELD

// ---------------------------------------------------------------------------
// devsrv.srv_connect_gate_decides -- the (U) connect gate's DECISION, pure.
//
// devsrv_srv_connect_authorized is extracted from the connect path precisely so
// every arm is assertable without a Proc, a registry or a Spoor. All sixteen
// input combinations are enumerated rather than sampled: the point of the gate
// is that exactly ONE of them reaches the capability, so a table is the only
// honest way to show the other fifteen do not depend on it.
// STALK-DESIGN.md section 5.2 / D8.
// ---------------------------------------------------------------------------

void test_devsrv_srv_connect_gate_decides(void) {
    // 9P-mode is never gated: the kernel performs the Tattach itself and every
    // later message rides its own 9P client. Both cap words, all four flag
    // combinations below it.
    for (int cp = 0; cp < 2; cp++) {
        for (int sp = 0; sp < 2; sp++) {
            TEST_ASSERT(devsrv_srv_connect_authorized(false, cp != 0, sp != 0, CAP_NONE),
                "9P-mode admits a capless connect whatever the post authority");
            TEST_ASSERT(devsrv_srv_connect_authorized(false, cp != 0, sp != 0, CAP_TCB_DIAL),
                "9P-mode admits a cap holder likewise");
        }
    }

    // A user's own scoped post (CAP_POST_SERVICE -- haul --post) is not a TCB
    // surface: its reach is already bounded by the imperium scope that posted it.
    TEST_ASSERT(devsrv_srv_connect_authorized(true, true, false, CAP_NONE),
        "byte + user-posted admits a capless connect");

    // The poster IS the server -- dialling itself conveys nothing new.
    TEST_ASSERT(devsrv_srv_connect_authorized(true, false, true, CAP_NONE),
        "byte + TCB-posted admits the POSTER itself with no cap");

    // The one gated combination, both ways. This is the hole (U) closed.
    TEST_ASSERT(!devsrv_srv_connect_authorized(true, false, false, CAP_NONE),
        "byte + TCB-posted + not the poster + no cap -> REFUSED");
    TEST_ASSERT(devsrv_srv_connect_authorized(true, false, false, CAP_TCB_DIAL),
        "byte + TCB-posted + not the poster + CAP_TCB_DIAL -> admitted");

    // The refusal must key on THIS capability, not on holding any capability at
    // all -- a Proc rich in unrelated authority is still refused. Without this
    // leg a gate that tested `caps != 0` would pass every assertion above.
    TEST_ASSERT(!devsrv_srv_connect_authorized(true, false, false,
                    CAP_HW_CREATE | CAP_LOCK_PAGES | CAP_CSPRNG_READ |
                    CAP_SET_IDENTITY | CAP_HOSTOWNER | CAP_DAC_OVERRIDE),
        "every OTHER capability, including DAC_OVERRIDE, still does not admit it");

    // And it must be the bit, not the whole word: CAP_ALL contains it.
    TEST_ASSERT(devsrv_srv_connect_authorized(true, false, false, CAP_ALL),
        "CAP_ALL admits it (the bit is fork-grantable, so joey holds it)");
}

// ---------------------------------------------------------------------------
// devsrv.srv_connect_gate -- the (U) gate on the real connect path.
//
// The integration half: a capless Proc is refused on a TCB-posted byte service
// and the refusal reaches the caller as EACCES rather than the generic EIO; the
// same Proc is admitted once it holds CAP_TCB_DIAL; the POSTER is admitted with
// no cap; and a user-posted (CAP_POST_SERVICE) byte service still admits a
// capless dialer. The 9P-mode arm lives in the pure test above -- a 9P connect
// blocks on a Tversion/Tattach that a unit test has no server thread to answer.
//
// The admitted legs are the POSITIVE CONTROLS: without them a gate that refused
// unconditionally would satisfy the refusal assertion.
// ---------------------------------------------------------------------------

// AS-2 native two-phase admission. Intentionally no server responder: capture,
// prepare, abort and publication MUST return without handshake/peer progress.
static void test_private_service_admission(void) {
    struct Proc *poster = make_marked_test_proc();
    struct Proc *client = make_test_proc();
    struct SrvRegistry *reg = srv_registry_create();
    TEST_ASSERT(poster && client && reg, "private admission fixtures");
    struct Spoor *root = devsrv_attach_registry(reg);
    TEST_ASSERT(root != NULL, "native navigation root");
    root->flag |= CWALKONLY;
    int listener = devsrv_post_listener(poster, root, "async", 5, SRV_MODE_9P,
                                       false, false, false);
    TEST_ASSERT(listener >= 0, "strict native post");
    struct SrvService *svc = srv_lookup_in(reg, "async", 5);
    struct SrvServiceTarget target;
    TEST_EXPECT_EQ(devsrv_service_target_init(root, "async", 5, &target), 0,
                   "capture exact target");
    TEST_ASSERT(target.view == reg && target.service == svc, "exact registry and slot");
    struct ProcServiceIdentity id;
    TEST_ASSERT(proc_service_identity_snapshot(client, &id), "actual client values");
    struct SrvConnectAdmission a;
    struct ProcServiceIdentity shut = id;
    shut.confined = true;
    u64 freed = srvconn_total_freed(), made = srvconn_total_created();
    TEST_EXPECT_EQ(devsrv_service_prepare(&target, &shut, &a), -T_E_ACCES, "a confined Proc starts no session by a ring either");
    TEST_EXPECT_EQ(srvconn_total_created(), made, "and none is made for it");
    TEST_EXPECT_EQ(devsrv_service_prepare(&target, &id, &a), 0, "prepare without peer");
    TEST_EXPECT_EQ(srv_backlog_depth(svc), 0, "prepare is invisible to server");
    TEST_ASSERT(a.conn->peer_stripes == client->stripes && a.conn->peer_pid == client->pid,
                "connection captures caller, not kernel worker");
    devsrv_connect_release(&a); // cancellation wins before publication
    TEST_EXPECT_EQ(srv_backlog_depth(svc), 0, "cancelled prepare leaves no backlog");
    TEST_EXPECT_EQ(srvconn_total_freed(), freed + 1, "unpublished storage refunds");
    TEST_EXPECT_EQ(devsrv_service_prepare(&target, &id, &a), 0, "prepare publish case");
    TEST_EXPECT_EQ(devsrv_connect_publish(&a), 0, "publish once");
    TEST_EXPECT_EQ(devsrv_connect_publish(&a), -T_E_INVAL, "duplicate publication refused");
    devsrv_connect_wake(&a);
    struct SrvConn *accepted = srv_accept_blocking(svc, poster->stripes);
    TEST_ASSERT(accepted == a.conn, "accept receives exact prepared connection");
    devsrv_connect_release(&a);
    TEST_EXPECT_EQ(srvconn_total_freed(), freed + 1, "server ref retains real storage");
    srvconn_teardown(accepted); srvconn_unref(accepted);
    TEST_EXPECT_EQ(srvconn_total_freed(), freed + 2, "final endpoint frees storage");

    TEST_EXPECT_EQ(devsrv_service_prepare(&target, &id, &a), 0, "prepare rebind race");
    handle_close(poster, (hidx_t)listener);
    TEST_EXPECT_EQ(svc->state, SRV_STATE_LIVE,
                   "listener close alone does not unpost a live service");
    drop_test_proc(poster); // real death path tombstones and drains the post
    poster = make_marked_test_proc();
    TEST_ASSERT(poster != NULL, "replacement poster");
    listener = devsrv_post_listener(poster, root, "async", 5, SRV_MODE_9P,
                                    false, false, false);
    TEST_ASSERT(listener >= 0, "repost exact name");
    TEST_EXPECT_EQ(devsrv_connect_publish(&a), -T_E_NOENT, "old admission refuses repost");
    devsrv_connect_release(&a);
    TEST_EXPECT_EQ(devsrv_service_prepare(&target, &id, &a), -T_E_NOENT,
                   "old target refuses replacement incarnation");
    devsrv_service_target_clear(&target);
    TEST_EXPECT_EQ(devsrv_service_target_init(root, "async", 5, &target), 0,
                   "explicit recapture admits replacement");
    devsrv_service_target_clear(&target);
    TEST_ASSERT(devsrv_post_listener(poster, root, "raw", 3, SRV_MODE_BYTE,
                                     false, false, false) >= 0, "byte fixture");
    TEST_EXPECT_EQ(devsrv_service_target_init(root, "raw", 3, &target), -T_E_OPNOTSUPP,
                   "private target cannot expose raw byte endpoint");
    TEST_ASSERT(devsrv_post_listener(poster, root, "remote", 6, SRV_MODE_9P,
                                     false, false, true) >= 0, "remote fixture");
    TEST_EXPECT_EQ(devsrv_service_target_init(root, "remote", 6, &target), -T_E_OPNOTSUPP,
                   "private target refuses remote-marked native service");
    char long_name[33]; for (u32 i = 0; i < sizeof(long_name); i++) long_name[i] = 'x';
    TEST_EXPECT_EQ(devsrv_service_target_init(root, long_name, sizeof(long_name), &target),
                   -T_E_NOENT, "long valid basename never truncates");
    root->flag &= ~CWALKONLY;
    TEST_EXPECT_EQ(devsrv_service_target_init(root, "async", 5, &target), -T_E_OPNOTSUPP,
                   "plain descriptor is not navigation registration");
    spoor_clunk(root); drop_test_proc(client); drop_test_proc(poster);
    srv_registry_unref(reg);
}

// A 9P-mode open is a session, and the opener pays for it. With nothing left in the pool he is
// told so, not of an I/O error, and before the server hears of a connection.
void test_devsrv_open_says_no_memory(void) {
    srv_registry_reset();
    struct Proc *poster = make_marked_test_proc(), *opener = make_test_proc();
    TEST_ASSERT(poster != NULL && opener != NULL, "procs");
    opener->principal_id = 0x1234u;
    struct Spoor *root = devsrv.attach(NULL);
    bool posted = root && devsrv_post_listener(poster, root, "small", 5, SRV_MODE_9P,
                                               false, false, false) >= 0;
    struct SrvService *svc = posted ? srv_lookup_in(srv_boot_registry(), "small", 5) : NULL;
    struct Spoor *sref = svc ? spoor_clone(root) : NULL;
    const char *names[1] = { "small" };
    struct Walkqid *w = sref ? devsrv.walk(root, sref, names, 1) : NULL;
    bool walked = w != NULL;
    if (w) walkqid_free(w);
    (void)image_cache_evict_idle_for_test();
    u32 was = test_pool_own(), park = test_pool_room();
    capacity_pool_park_for_test(park);
    struct Spoor *got = walked ? devsrv_open_connect(opener, sref, /*ORDWR*/ 2) : NULL;
    capacity_pool_unpark_for_test(park);
    s64 why  = walked ? spoor_open_errno(sref) : 0;
    int made = svc ? srv_backlog_depth(svc) : -1;
    u32 left = test_pool_own() - was;
    if (got)  spoor_clunk(got);
    if (sref) spoor_clunk(sref);
    if (root) spoor_clunk(root);
    drop_test_proc(opener);
    drop_test_proc(poster);
    srv_registry_reset();
    TEST_ASSERT(walked, "premise: a walk to the 9P-mode service");
    TEST_ASSERT(got == NULL, "the open is refused");
    TEST_EXPECT_EQ(made, 0, "before its connection goes to the server");
    TEST_EXPECT_EQ(why, -(s64)T_E_NOMEM, "with the cause");
    TEST_EXPECT_EQ(left, 0u, "and costs nothing");
}

void test_devsrv_srv_connect_gate(void) {
    test_private_service_admission();
    srv_registry_reset();

    // A TCB poster (the MAY_POST_SERVICE mark) posts a byte service -- the
    // /srv/stratum-fs shape exactly.
    struct Proc *tcb = make_marked_test_proc();
    TEST_ASSERT(tcb != NULL, "TCB poster proc");
    TEST_ASSERT(post_svc_byte(tcb, "stratum-fs", 10) >= 0,
        "TCB posts byte-mode \"stratum-fs\"");
    struct SrvService *svc = srv_lookup_in(srv_boot_registry(), "stratum-fs", 10);
    TEST_ASSERT(svc != NULL, "the byte service is registered");
    TEST_ASSERT(!svc->cap_posted,
        "it is TCB-posted (cap_posted == false) -- the gated class");

    // Walk /srv/stratum-fs to a service-ref Spoor, as the resolver would.
    struct Spoor *root = devsrv.attach(NULL);
    TEST_ASSERT(root != NULL, "devsrv root");
    struct Spoor *sref = spoor_clone(root);
    TEST_ASSERT(sref != NULL, "spoor_clone for the service-ref");
    const char *names[1] = { "stratum-fs" };
    struct Walkqid *w = devsrv.walk(root, sref, names, 1);
    TEST_ASSERT(w != NULL && w->spoor == sref, "walk /srv/stratum-fs");
    walkqid_free(w);

    // --- the hole: an ordinary capless Proc (the user's shell) is REFUSED.
    struct Proc *shell = make_test_proc();
    TEST_ASSERT(shell != NULL, "capless client proc");
    TEST_EXPECT_EQ((int)(shell->caps & CAP_TCB_DIAL), 0,
        "the shell holds no CAP_TCB_DIAL");
    TEST_ASSERT(devsrv_open_connect(shell, sref, /*ORDWR*/ 2) == NULL,
        "a capless connect to a TCB byte service is REFUSED");
    TEST_EXPECT_EQ(srv_backlog_depth(svc), 0,
        "the refused connect left NOTHING on the poster's accept backlog");
    // The cause, not just the refusal: a permission denial must reach userspace
    // as EACCES. A bare NULL renders as the generic EIO, which would tell the
    // operator nothing -- and would make the device gate's "permission denied"
    // assertion unfalsifiable.
    TEST_EXPECT_EQ((int)spoor_open_errno(sref), -(int)T_E_ACCES,
        "the refusal records EACCES for the open call sites");

    // --- the same Proc, now holding the capability, is ADMITTED.
    shell->caps |= CAP_TCB_DIAL;
    struct Spoor *cs = devsrv_open_connect(shell, sref, /*ORDWR*/ 2);
    TEST_ASSERT(cs != NULL, "with CAP_TCB_DIAL the SAME Proc is admitted");
    TEST_EXPECT_EQ(srv_backlog_depth(svc), 1, "and its connection is enqueued");
    spoor_clunk(cs);

    // --- the POSTER dials its own service with no cap (the pouch-sock-demo
    // shape: one Proc binds, then connects to itself).
    TEST_EXPECT_EQ((int)(tcb->caps & CAP_TCB_DIAL), 0,
        "the poster holds no CAP_TCB_DIAL either");
    struct Spoor *self = devsrv_open_connect(tcb, sref, /*ORDWR*/ 2);
    TEST_ASSERT(self != NULL,
        "the POSTER is admitted to its own service with no capability");
    spoor_clunk(self);
    spoor_clunk(sref);
    spoor_clunk(root);

    // --- a USER-posted byte service (CAP_POST_SERVICE -- the haul --post shape)
    // still admits a capless dialer: it is not a TCB surface.
    struct Proc *user_poster = make_test_proc();
    TEST_ASSERT(user_poster != NULL, "user poster proc");
    user_poster->caps |= CAP_POST_SERVICE;     // unmarked -> cap_posted = true
    TEST_ASSERT(post_svc_byte(user_poster, "hauled", 6) >= 0,
        "a user posts byte-mode \"hauled\" under CAP_POST_SERVICE");
    struct SrvService *usvc = srv_lookup_in(srv_boot_registry(), "hauled", 6);
    TEST_ASSERT(usvc != NULL && usvc->cap_posted,
        "it is user-posted (cap_posted == true) -- NOT the gated class");

    struct Spoor *uroot = devsrv.attach(NULL);
    TEST_ASSERT(uroot != NULL, "devsrv root");
    struct Spoor *usref = spoor_clone(uroot);
    TEST_ASSERT(usref != NULL, "spoor_clone");
    const char *unames[1] = { "hauled" };
    struct Walkqid *uw = devsrv.walk(uroot, usref, unames, 1);
    TEST_ASSERT(uw != NULL, "walk /srv/hauled");
    walkqid_free(uw);

    struct Proc *mounter = make_test_proc();
    TEST_ASSERT(mounter != NULL, "capless mounter proc");
    struct Spoor *ucs = devsrv_open_connect(mounter, usref, /*ORDWR*/ 2);
    TEST_ASSERT(ucs != NULL,
        "a capless connect to a USER-posted byte service is admitted "
        "(haul --post keeps working)");
    spoor_clunk(ucs);
    spoor_clunk(usref);
    spoor_clunk(uroot);

    drop_test_proc(mounter);
    drop_test_proc(user_poster);
    drop_test_proc(shell);
    drop_test_proc(tcb);
    srv_registry_reset();
}

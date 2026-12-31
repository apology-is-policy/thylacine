// 9P byte-mode-SrvConn transport adapter tests (P6-pouch-stratumd-boot
// 16c).
//
// Tests:
//
//   9p_srvconn_transport.init_destroy
//     Init populates magic + cn + takes 1 srvconn_ref; is_open returns
//     true. Destroy clobbers magic; is_open returns false. (close drops
//     the ref; tested separately.)
//
//   9p_srvconn_transport.init_null_rejected
//     init with NULL adapter / NULL cn returns -1 + no ref taken.
//
//   9p_srvconn_transport.send_routes_to_c2s_ring
//     Adapter.send writes bytes through srvconn_client_send -> the
//     server side (srvconn_server_recv) drains them in order.
//
//   9p_srvconn_transport.recv_routes_from_s2c_ring
//     Bytes server-written via srvconn_server_send are returned by
//     adapter.recv. Uses a deadline so the test does not block
//     indefinitely on a missing producer (set 1s deadline; server
//     produces bytes before adapter.recv).
//
//   9p_srvconn_transport.close_drops_srvconn_ref
//     The adapter holds 1 ref; close drops it. Verified by the
//     srvconn_total_freed counter incrementing when the adapter is
//     the LAST holder (no userspace handle keeps the SrvConn alive).

#include "test.h"

#include <thylacine/9p_attach.h>
#include <thylacine/9p_client.h>
#include <thylacine/9p_session.h>
#include <thylacine/9p_spoor_transport.h>
#include <thylacine/9p_srvconn_transport.h>
#include <thylacine/9p_transport.h>
#include <thylacine/9p_wire.h>
#include <thylacine/caps.h>
#include <thylacine/dev.h>
#include <thylacine/burrow.h>
#include <thylacine/devsrv.h>
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/loom.h>
#include <thylacine/dev9p.h>
#include <thylacine/memaccount.h>
#include <thylacine/path.h>
#include <thylacine/pipe.h>
#include <thylacine/poll.h>
#include <thylacine/proc.h>
#include <thylacine/territory.h>
#include <thylacine/pts.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/seat.h>
#include <thylacine/spoor.h>
#include <thylacine/srvconn.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vma.h>
#include <thylacine/weft.h>
#include "../../arch/arm64/uart.h"
#include "../../arch/arm64/timer.h"
#include "../../mm/phys.h"             // the user pool
#include "../../mm/slub.h"             // kzalloc (the back-pressure buffers)

// =============================================================================
// Helpers (mirror test_srv_client.c's pattern).
// =============================================================================

static struct Proc *make_marked_test_proc(void) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    proc_mark_may_post_service(p);
    return p;
}

static struct Proc *make_test_proc(void) {
    return proc_alloc();
}

static void drop_test_proc(struct Proc *p) {
    if (!p) return;
    test_proc_free_drained(p);
}

// Post a byte-mode service (create=post) + open one connection (open=connect)
// via the production /srv path, and install the client conn-endpoint Spoor as
// a KOBJ_SPOOR handle. Returns the (server, client, srv_handle, conn_handle,
// cn) tuple via out-params; cn is recovered from the conn Spoor via
// devsrv_conn_of. All test procs reset on cleanup -- test should call
// cleanup_byte_mode_pair on the way out. (stalk-3c retired the name-only
// SYS_POST_SERVICE_BYTE / SYS_SRV_CONNECT; this drives devsrv_post_listener +
// devsrv_open_connect, the same machinery stalk's SYS_WALK_CREATE / SYS_OPEN
// reach.)
// When set, the fixture names each connection it opens by this Path, as the
// stalk adoption arm names one opened by path (/srv/<name>), before the handle
// exists. NULL: the connection keeps the no-name it is born with.
static struct Path *g_sc_conn_name;

static bool g_sc_server_is_system;
static bool g_sc_bulk;              // the service asks for the bulk ring class
static struct SrvConn *open_byte_mode_pair_decl(struct Proc **out_server,
                                                 struct Proc **out_client,
                                                 int *out_svc_h, int *out_conn_h,
                                                 bool cape, bool remote) {
    struct Proc *server = make_marked_test_proc();
    if (!server) return NULL;
    if (g_sc_server_is_system) server->principal_id = PRINCIPAL_SYSTEM;

    // create=post (byte mode) on a transient boot /srv root.
    struct Spoor *proot = devsrv_attach_registry(srv_boot_registry());
    if (!proot) { drop_test_proc(server); return NULL; }
    int svc_h = devsrv_post_listener(server, proot, "btest", 5, SRV_MODE_BYTE, g_sc_bulk, cape, remote);
    spoor_clunk(proot);
    if (svc_h < 0) { drop_test_proc(server); return NULL; }

    struct Proc *client = make_test_proc();
    if (!client) { drop_test_proc(server); return NULL; }

    // open=connect: walk /srv/btest -> a service-ref Spoor, then
    // devsrv_open_connect -> a CSRVCLIENT byte-conn endpoint Spoor.
    struct Spoor *root = devsrv_attach_registry(srv_boot_registry());
    if (!root) { drop_test_proc(server); drop_test_proc(client); return NULL; }
    struct Spoor *sref = spoor_clone(root);
    if (!sref) {
        spoor_clunk(root);
        drop_test_proc(server); drop_test_proc(client); return NULL;
    }
    const char *names[1] = { "btest" };
    struct Walkqid *w = devsrv.walk(root, sref, names, 1);
    if (!w) {
        spoor_clunk(sref); spoor_clunk(root);
        drop_test_proc(server); drop_test_proc(client); return NULL;
    }
    walkqid_free(w);
    // (U) the connect gate: model a LEGITIMATE dialer (production: joey / login /
    // the home proxy, all CAP_TCB_DIAL holders). Restored straight after, so no
    // later assertion ABOUT client->caps sees the fixture's stamp (audit F2).
    caps_t saved_caps = client->caps;
    client->caps |= CAP_TCB_DIAL;
    struct Spoor *cs = devsrv_open_connect(client, sref, /*omode ORDWR*/ 2);
    client->caps = saved_caps;
    spoor_clunk(sref);                 // the spent quarry (open-returns-new)
    spoor_clunk(root);
    if (!cs) { drop_test_proc(server); drop_test_proc(client); return NULL; }
    if (g_sc_conn_name) {
        struct Path *old = cs->path;
        path_ref(g_sc_conn_name);
        cs->path = g_sc_conn_name;
        path_unref(old);
    }

    int conn_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    if (conn_h < 0) {
        spoor_clunk(cs);
        srv_registry_reset();
        drop_test_proc(server);
        drop_test_proc(client);
        return NULL;
    }
    struct SrvConn *cn = devsrv_conn_of(cs);

    *out_server = server;
    *out_client = client;
    *out_svc_h  = svc_h;
    *out_conn_h = conn_h;
    return cn;
}

static struct SrvConn *open_byte_mode_pair(struct Proc **out_server,
                                            struct Proc **out_client,
                                            int *out_svc_h, int *out_conn_h) {
    return open_byte_mode_pair_decl(out_server, out_client, out_svc_h, out_conn_h, false, false);
}

static void cleanup_byte_mode_pair(struct Proc *server, struct Proc *client,
                                    int conn_h) {
    (void)conn_h;
    // Reset the registry: tombstones the service + drains the backlog;
    // pending SrvConns get the EOF treatment. handle_close on the
    // client's conn_h drops its hold; if the adapter test already
    // closed the adapter and dropped its hold, the SrvConn frees here.
    if (conn_h >= 0) handle_close(client, (hidx_t)conn_h);
    srv_registry_reset();
    drop_test_proc(server);
    drop_test_proc(client);
}

// =============================================================================
// 9p_srvconn_transport.init_destroy
// =============================================================================

void test_9p_srvconn_transport_init_destroy(void) {
    srv_registry_reset();

    struct Proc *server = NULL;
    struct Proc *client = NULL;
    int svc_h = -1, conn_h = -1;
    struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
    TEST_ASSERT(cn != NULL, "open_byte_mode_pair");

    // Pre-state: open=connect minted the SrvConn and handed one ref to the
    // client conn-endpoint Spoor (the KOBJ_SPOOR conn_h) and one to the
    // accept backlog -- cn->ref == 2 here. init below takes a third.

    struct p9_srvconn_transport st;
    int rc = p9_srvconn_transport_init(&st, cn);
    TEST_EXPECT_EQ(rc, 0, "init succeeds");
    TEST_EXPECT_EQ((int)p9_srvconn_transport_is_open(&st), 1,
        "adapter is_open after init");

    p9_srvconn_transport_destroy(&st);
    TEST_EXPECT_EQ((int)p9_srvconn_transport_is_open(&st), 0,
        "adapter is_open == false after destroy");

    // Destroy does NOT drop the srvconn_ref the init took; the close
    // op does that. For this test we manually drop the leaked ref so
    // the cleanup path doesn't extinct on a ref leak when the client's
    // KObj_Srv drops its hold. (In production, the close vtable op
    // runs before destroy -- p9_attached_destroy calls
    // transport_ops.close.)
    srvconn_unref(cn);

    cleanup_byte_mode_pair(server, client, conn_h);
}

// =============================================================================
// 9p_srvconn_transport.init_null_rejected
// =============================================================================

void test_9p_srvconn_transport_init_null_rejected(void) {
    struct p9_srvconn_transport st = { 0 };
    TEST_EXPECT_EQ(p9_srvconn_transport_init(NULL, NULL), -1,
        "init(NULL, NULL) returns -1");

    // With a non-NULL adapter slot but NULL cn -> -1, no state mutation.
    int rc = p9_srvconn_transport_init(&st, NULL);
    TEST_EXPECT_EQ(rc, -1, "init(&st, NULL) returns -1");
    TEST_EXPECT_EQ((int)st.magic, 0, "magic stays zero on rejected init");
    TEST_EXPECT_EQ((long)(unsigned long)st.cn, 0L,
        "cn stays NULL on rejected init");
}

// =============================================================================
// 9p_srvconn_transport.send_routes_to_c2s_ring
// =============================================================================

void test_9p_srvconn_transport_send_routes_to_c2s_ring(void) {
    srv_registry_reset();

    struct Proc *server = NULL;
    struct Proc *client = NULL;
    int svc_h = -1, conn_h = -1;
    struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
    TEST_ASSERT(cn != NULL, "open_byte_mode_pair");

    struct p9_srvconn_transport st;
    TEST_EXPECT_EQ(p9_srvconn_transport_init(&st, cn), 0, "init");

    struct p9_transport_ops ops = p9_srvconn_transport_ops(&st);

    static const u8 payload[] = { 0xCA, 0xFE, 0xBA, 0xBE,
                                   0xDE, 0xAD, 0xBE, 0xEF };
    int n = ops.send(ops.ctx, payload, sizeof(payload));
    TEST_EXPECT_EQ(n, (int)sizeof(payload),
        "adapter.send writes the full buffer");

    // Server-side drain via srvconn_server_recv (non-blocking).
    u8 rxbuf[sizeof(payload)];
    long got = srvconn_server_recv(cn, rxbuf, (long)sizeof(rxbuf));
    TEST_EXPECT_EQ((int)got, (int)sizeof(payload),
        "server side reads the same number of bytes");
    for (size_t i = 0; i < sizeof(payload); i++) {
        TEST_EXPECT_EQ((int)rxbuf[i], (int)payload[i],
            "c2s byte preserved");
    }

    (void)ops.close(ops.ctx);   // drops the adapter's srvconn_ref
    p9_srvconn_transport_destroy(&st);
    cleanup_byte_mode_pair(server, client, conn_h);
}

// =============================================================================
// 9p_srvconn_transport.large_frame_roundtrip
//
// A-1b regression: corvus's first LARGE 9P write frame (>~128 B) over this
// byte-mode SrvConn fails at runtime while tiny frames work. Drives a 2048-byte
// payload through adapter.send -> c2s -> srvconn_server_recv_blocking (the path
// stratumd's serve loop uses), AT A WRAPPED RING POSITION (warm-up cycles
// advance head/tail near SRVCONN_RING_CAP so the big frame straddles the
// wraparound). Byte integrity + counts checked piecewise (header-then-body,
// like read_full).
// =============================================================================

void test_9p_srvconn_transport_large_frame_roundtrip(void) {
    srv_registry_reset();

    struct Proc *server = NULL;
    struct Proc *client = NULL;
    int svc_h = -1, conn_h = -1;
    struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
    TEST_ASSERT(cn != NULL, "open_byte_mode_pair");

    struct p9_srvconn_transport st;
    TEST_EXPECT_EQ(p9_srvconn_transport_init(&st, cn), 0, "init");
    struct p9_transport_ops ops = p9_srvconn_transport_ops(&st);

    static u8 big[2048];
    for (int i = 0; i < 2048; i++) big[i] = (u8)((i * 7 + 3) & 0xff);

    // Warm-up: cycle 400-byte frames to advance the ring head/tail to within
    // ~1 KiB of the SRVCONN_RING_CAP boundary so the subsequent 2048-byte frame
    // straddles the wraparound. The cycle count is DERIVED from SRVCONN_RING_CAP
    // so the wrap is exercised regardless of the ring size (Weft-0 raised it
    // 8 KiB -> 64 KiB; the prior fixed count of 20 stopped reaching the boundary
    // and silently turned this into a non-wrapping test).
    static u8 warm[512];
    unsigned warm_cycles = (SRVCONN_RING_CAP - 1024) / 400;
    for (unsigned cyc = 0; cyc < warm_cycles; cyc++) {
        int sn = ops.send(ops.ctx, big, 400);
        TEST_EXPECT_EQ(sn, 400, "warmup send full");
        long gn = srvconn_server_recv_blocking(cn, warm, 400);
        TEST_EXPECT_EQ((int)gn, 400, "warmup recv full");
    }

    // The large frame -- likely straddling the wraparound now.
    int sn = ops.send(ops.ctx, big, 2048);
    TEST_EXPECT_EQ(sn, 2048, "large adapter.send writes full 2048");

    // Drain server-side in pieces (4-byte header sim, then the rest) exactly
    // as stratumd's read_full would, accumulating until 2048.
    static u8 rx[2048];
    long off = 0;
    while (off < 2048) {
        long want = (off == 0) ? 4 : (2048 - off);
        long g = srvconn_server_recv_blocking(cn, rx + off, want);
        TEST_ASSERT(g > 0, "server recv piece > 0");
        off += g;
    }
    TEST_EXPECT_EQ((int)off, 2048, "server reassembles full 2048");
    int mism = 0;
    for (int i = 0; i < 2048; i++) {
        if (rx[i] != (u8)((i * 7 + 3) & 0xff)) { mism = i + 1; break; }
    }
    TEST_EXPECT_EQ(mism, 0, "every byte preserved across the wraparound");

    (void)ops.close(ops.ctx);
    p9_srvconn_transport_destroy(&st);
    cleanup_byte_mode_pair(server, client, conn_h);
}

// =============================================================================
// 9p_srvconn_transport.send_preserves_caller_deadline
//
// #841: srvconn_transport_send no longer arms a per-op deadline. The deadline
// is caller-set -- srvconn_attach_dev9p_root arms HANDSHAKE_DEADLINE for the
// serial handshake, then resets it to 0 ("block until reply / EOF / death") for
// steady-state ops. A per-op arm whose expiry abandons one in-flight op desyncs
// the pipelined client's shared byte stream (the stalk-3c bug ARCH 21.10
// restores 21 to fix), so the send MUST leave client_deadline_ns exactly as the
// caller set it. (Supersedes the A-1b fsync-starvation "arm at send" fix: the
// no-timeout steady state removes the shared-window starvation by construction.)
// =============================================================================

void test_9p_srvconn_transport_send_preserves_caller_deadline(void) {
    srv_registry_reset();

    struct Proc *server = NULL;
    struct Proc *client = NULL;
    int svc_h = -1, conn_h = -1;
    struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
    TEST_ASSERT(cn != NULL, "open_byte_mode_pair");

    struct p9_srvconn_transport st;
    TEST_EXPECT_EQ(p9_srvconn_transport_init(&st, cn), 0, "init");
    struct p9_transport_ops ops = p9_srvconn_transport_ops(&st);

    u8 frame[8] = { 8, 0, 0, 0, 0, 0, 0, 0 };

    // A caller-set deadline (the handshake case) survives the send UNCHANGED.
    u64 set = timer_now_ns() + SRVCONN_HANDSHAKE_DEADLINE_NS;
    srvconn_set_client_deadline(cn, set);
    int n = ops.send(ops.ctx, frame, sizeof(frame));
    TEST_EXPECT_EQ(n, (int)sizeof(frame), "send writes full buffer");
    TEST_ASSERT(cn->client_deadline_ns == set,
                "send leaves the caller-set deadline untouched");

    // The steady-state case: deadline 0 (no timeout) stays 0 across the send,
    // so the elected reader blocks until reply / EOF / death.
    srvconn_set_client_deadline(cn, 0);
    int n2 = ops.send(ops.ctx, frame, sizeof(frame));
    TEST_EXPECT_EQ(n2, (int)sizeof(frame), "second send writes full buffer");
    TEST_ASSERT(cn->client_deadline_ns == 0u,
                "send does not re-arm a deadline (steady-state blocks)");

    (void)ops.close(ops.ctx);
    p9_srvconn_transport_destroy(&st);
    cleanup_byte_mode_pair(server, client, conn_h);
}

// =============================================================================
// 9p_srvconn_transport.recv_ready_tracks_s2c (LOOM.md 8.6)
//
// The production readiness op: an empty s2c is not ready and files the hook on
// the connection's poll list with the sample; the server's reply wakes it and
// reads as ready; the teardown's EOF is ready too.
// =============================================================================

void test_9p_srvconn_transport_recv_ready_tracks_s2c(void) {
    srv_registry_reset();

    struct Proc *server = NULL;
    struct Proc *client = NULL;
    int svc_h = -1, conn_h = -1;
    struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
    TEST_ASSERT(cn != NULL, "open_byte_mode_pair");

    struct p9_srvconn_transport st;
    TEST_EXPECT_EQ(p9_srvconn_transport_init(&st, cn), 0, "init");
    struct p9_transport_ops ops = p9_srvconn_transport_ops(&st);
    TEST_ASSERT(ops.recv_ready != NULL, "recv_ready wired");

    u8 rbuf[64];
    struct p9_transport t;
    TEST_EXPECT_EQ(p9_transport_init(&t, ops, rbuf, sizeof(rbuf)), 0, "transport init");
    struct Rendez r;
    rendez_init(&r);
    struct poll_waiter pw;
    poll_waiter_init(&pw, &r);

    bool empty   = p9_transport_recv_ready(&t, &pw);
    bool filed   = (pw.list != NULL);
    bool quiet   = !pw.ready;
    const u8 frame[P9_HDR_LEN] = { P9_HDR_LEN, 0, 0, 0, P9_RCLUNK, 1, 0 };
    long sent    = srvconn_server_send(cn, frame, (long)sizeof(frame));
    bool woken   = pw.ready;
    poll_waiter_list_unregister(&pw);
    bool ready   = p9_transport_recv_ready(&t, NULL);
    u8 buf[16];
    int n        = t.ops.recv(t.ops.ctx, buf, sizeof(buf));
    bool drained = !p9_transport_recv_ready(&t, NULL);
    srvconn_teardown(cn);
    bool eof     = p9_transport_recv_ready(&t, NULL);
    pw.magic = 0;

    TEST_ASSERT(!empty && filed && quiet, "empty s2c: not ready, the hook filed with the sample");
    TEST_ASSERT(sent == (long)sizeof(frame) && woken, "the server's reply wakes the hook");
    TEST_ASSERT(ready, "bytes on s2c are ready");
    TEST_EXPECT_EQ(n, (int)sizeof(frame), "and the recv reads them");
    TEST_ASSERT(drained, "drained: not ready again");
    TEST_ASSERT(eof, "the teardown's EOF is ready");

    (void)ops.close(ops.ctx);
    p9_transport_destroy(&t);
    p9_srvconn_transport_destroy(&st);
    cleanup_byte_mode_pair(server, client, conn_h);
}

// =============================================================================
// 9p_srvconn_transport.gone_when_the_server_goes
//
// The connection of a server that exits is torn down under a client that is neither sending
// nor reading. The transport says so at once, an unread reply or not, and sends nothing to
// find out. A c2s with no room is not that: its server is slow, and there.
// =============================================================================

void test_9p_srvconn_transport_gone_when_the_server_goes(void) {
    srv_registry_reset();

    struct Proc *server = NULL;
    struct Proc *client = NULL;
    int svc_h = -1, conn_h = -1;
    struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
    TEST_ASSERT(cn != NULL, "open_byte_mode_pair");

    struct p9_srvconn_transport st;
    TEST_EXPECT_EQ(p9_srvconn_transport_init(&st, cn), 0, "init");
    struct p9_transport_ops ops = p9_srvconn_transport_ops(&st);
    u8 rbuf[64];
    struct p9_transport t;
    TEST_EXPECT_EQ(p9_transport_init(&t, ops, rbuf, sizeof(rbuf)), 0, "transport init");

    static const u8 frame[P9_HDR_LEN] = { P9_HDR_LEN, 0, 0, 0, P9_RCLUNK, 1, 0 };
    bool fresh = p9_transport_gone(&t);
    long put = 1;
    for (u32 i = 0; put > 0 && i < cn->c2s.cap; i++)
        put = srvconn_client_send_frame(cn, frame, (long)sizeof(frame));
    bool full  = p9_transport_gone(&t);
    long reply = srvconn_server_send(cn, frame, (long)sizeof(frame));
    srvconn_teardown(cn);
    bool torn  = p9_transport_gone(&t);
    int  sent  = p9_transport_send(&t, frame, sizeof(frame));

    (void)ops.close(ops.ctx);
    p9_transport_destroy(&t);
    p9_srvconn_transport_destroy(&st);
    cleanup_byte_mode_pair(server, client, conn_h);

    TEST_ASSERT(!fresh, "control: a server that is there");
    TEST_EXPECT_EQ((u64)(s64)put, 0ull, "premise: no room is left for a frame");
    TEST_ASSERT(!full, "which does not make the server gone");
    TEST_EXPECT_EQ((u64)(s64)reply, (u64)sizeof(frame), "premise: a reply that nobody reads");
    TEST_ASSERT(torn, "the torn connection is gone, whatever is left to read");
    TEST_EXPECT_EQ((u64)(s64)sent, (u64)(s64)P9_TRANSPORT_HUNGUP, "as a send would have found");
}

// =============================================================================
// 9p_srvconn_transport.recv_routes_from_s2c_ring
// =============================================================================

void test_9p_srvconn_transport_recv_routes_from_s2c_ring(void) {
    srv_registry_reset();

    struct Proc *server = NULL;
    struct Proc *client = NULL;
    int svc_h = -1, conn_h = -1;
    struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
    TEST_ASSERT(cn != NULL, "open_byte_mode_pair");

    struct p9_srvconn_transport st;
    TEST_EXPECT_EQ(p9_srvconn_transport_init(&st, cn), 0, "init");

    // Server pre-fills s2c via srvconn_server_send. The kernel client
    // adapter then drains via blocking recv -- since data is already
    // present, the recv returns immediately without hitting the
    // deadline.
    static const u8 reply[] = { 0x11, 0x22, 0x33, 0x44,
                                 0x55, 0x66, 0x77, 0x88 };
    long sent = srvconn_server_send(cn, reply, (long)sizeof(reply));
    TEST_EXPECT_EQ((int)sent, (int)sizeof(reply),
        "server-side send accepts the full buffer");

    // Pre-set the client deadline -- adapter.recv's underlying
    // srvconn_client_recv consults cn->client_deadline_ns. Without it
    // and with the bytes already in s2c, recv returns immediately;
    // setting a deadline is defense-in-depth so the test cannot hang
    // forever if the helper changes.
    srvconn_set_client_deadline(cn, 0);   // no deadline (data is present)

    struct p9_transport_ops ops = p9_srvconn_transport_ops(&st);
    u8 rxbuf[sizeof(reply)];
    int n = ops.recv(ops.ctx, rxbuf, sizeof(rxbuf));
    TEST_EXPECT_EQ(n, (int)sizeof(reply),
        "adapter.recv pulls the full buffer");
    for (size_t i = 0; i < sizeof(reply); i++) {
        TEST_EXPECT_EQ((int)rxbuf[i], (int)reply[i],
            "s2c byte preserved");
    }

    (void)ops.close(ops.ctx);
    p9_srvconn_transport_destroy(&st);
    cleanup_byte_mode_pair(server, client, conn_h);
}

// =============================================================================
// 9p_srvconn_transport.close_drops_srvconn_ref
// =============================================================================

void test_9p_srvconn_transport_close_drops_srvconn_ref(void) {
    srv_registry_reset();

    u64 freed_before = srvconn_total_freed();

    struct Proc *server = NULL;
    struct Proc *client = NULL;
    int svc_h = -1, conn_h = -1;
    struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
    TEST_ASSERT(cn != NULL, "open_byte_mode_pair");

    struct p9_srvconn_transport st;
    TEST_EXPECT_EQ(p9_srvconn_transport_init(&st, cn), 0,
        "init takes +1 srvconn_ref");

    struct p9_transport_ops ops = p9_srvconn_transport_ops(&st);

    // A freshly-minted SrvConn from open=connect has THREE holders pre-test:
    //   (a) the client's KOBJ_SPOOR conn-endpoint handle slot,
    //   (b) the service's accept backlog (server hasn't called accept),
    //   (c) the adapter we just init'd.
    // To isolate "adapter is the last holder" we must drop (a) and (b)
    // before close + observe the freed counter.

    TEST_EXPECT_EQ(srvconn_total_freed(), freed_before,
        "no freed-counter advance pre-close (multiple holders)");

    // (a) Drop the client's KObj_Srv hold.
    handle_close(client, (hidx_t)conn_h);

    // (b) Reset the service registry: tombstones the service, drains
    // the accept backlog, releases the backlog-side ref. Now only the
    // adapter's ref remains.
    srv_registry_reset();

    TEST_EXPECT_EQ(srvconn_total_freed(), freed_before,
        "SrvConn alive after client handle + backlog refs dropped -- "
        "adapter's ref keeps it");

    // Now close drops the adapter's ref -- last ref -> SrvConn frees.
    int crc = ops.close(ops.ctx);
    TEST_EXPECT_EQ(crc, 0, "close returns 0");
    TEST_EXPECT_EQ(srvconn_total_freed(), freed_before + 1,
        "adapter.close was the last unref; SrvConn frees");

    // Idempotent re-close: the inner pointer is NULL now.
    int crc2 = ops.close(ops.ctx);
    TEST_EXPECT_EQ(crc2, 0, "second close is a no-op success");

    p9_srvconn_transport_destroy(&st);
    drop_test_proc(server);
    drop_test_proc(client);
}

// =============================================================================
// 9p_srvconn_transport.kernel_attached_skips_teardown_on_handle_close
//
// F-16c-attach-srv close: with srvconn_set_kernel_attached(cn), the
// userspace handle_close on the KOBJ_SRV slot must skip srvconn_teardown
// (so the c2s/s2c rings stay live for the kernel 9P client). The pre-fix
// behavior tore down the rings, breaking the first Twalk send after
// SYS_ATTACH_9P_SRV when joey closed its now-redundant client handle.
// =============================================================================

void test_9p_srvconn_transport_kernel_attached_skips_teardown_on_handle_close(void) {
    // Part 1: control (no kernel_attached). Default handle_close path
    // tears down both rings.
    {
        srv_registry_reset();
        struct Proc *server = NULL, *client = NULL;
        int svc_h = -1, conn_h = -1;
        struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
        TEST_ASSERT(cn != NULL, "control: open_byte_mode_pair");
        srvconn_ref(cn);   // probe-ref so we can read AFTER handle_close

        handle_close(client, (hidx_t)conn_h);

        u8 probe;
        long control_recv = srvconn_server_recv(cn, &probe, 1);
        TEST_EXPECT_EQ(control_recv, -1,
            "control: default close tears down rings (server_recv = -1 = EOF)");

        srvconn_unref(cn);
        srv_registry_reset();
        drop_test_proc(server);
        drop_test_proc(client);
    }

    // Part 2: kernel_attached=true. handle_close MUST NOT tear down --
    // the rings stay live for the kernel 9P client.
    {
        srv_registry_reset();
        struct Proc *server = NULL, *client = NULL;
        int svc_h = -1, conn_h = -1;
        struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
        TEST_ASSERT(cn != NULL, "attached: open_byte_mode_pair");
        srvconn_ref(cn);

        // Sanity: rings live pre-close.
        u8 probe;
        long pre_recv = srvconn_server_recv(cn, &probe, 1);
        TEST_EXPECT_EQ(pre_recv, 0,
            "attached: c2s ring empty-but-live pre-close (server_recv = 0)");

        srvconn_set_kernel_attached(cn);
        TEST_EXPECT_EQ(srvconn_is_kernel_attached(cn), true,
            "kernel_attached flag set");

        handle_close(client, (hidx_t)conn_h);

        long post_recv = srvconn_server_recv(cn, &probe, 1);
        TEST_EXPECT_EQ(post_recv, 0,
            "attached: handle_close skipped teardown (server_recv = 0 = no data, not -1 = EOF)");

        srvconn_unref(cn);
        srv_registry_reset();
        drop_test_proc(server);
        drop_test_proc(client);
    }

    // Part 3 (R1 F8 close): verify the adapter's transport.close DOES
    // migrate the teardown. With kernel_attached=true, handle_close
    // skipped teardown; the rings stayed live. The adapter's
    // transport.close hook is now the SOLE teardown trigger. This
    // catches a future regression where the adapter's close drops the
    // teardown call (which would otherwise leave a kernel-attached
    // SrvConn permanently live after the FS unmount).
    {
        srv_registry_reset();
        struct Proc *server = NULL, *client = NULL;
        int svc_h = -1, conn_h = -1;
        struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
        TEST_ASSERT(cn != NULL, "adapter-close: open_byte_mode_pair");
        srvconn_ref(cn);

        struct p9_srvconn_transport st;
        TEST_EXPECT_EQ(p9_srvconn_transport_init(&st, cn), 0,
            "adapter-close: init takes +1 srvconn_ref");
        struct p9_transport_ops ops = p9_srvconn_transport_ops(&st);

        srvconn_set_kernel_attached(cn);
        handle_close(client, (hidx_t)conn_h);   // skip teardown (gated)

        u8 probe;
        long mid_recv = srvconn_server_recv(cn, &probe, 1);
        TEST_EXPECT_EQ(mid_recv, 0,
            "adapter-close: rings live after handle_close (kernel_attached gate)");

        // Call the adapter's transport.close -- this is the migrated
        // teardown path. Post-call the rings MUST be EOF'd.
        int crc = ops.close(ops.ctx);
        TEST_EXPECT_EQ(crc, 0, "adapter-close: ops.close returns 0");

        long post_recv = srvconn_server_recv(cn, &probe, 1);
        TEST_EXPECT_EQ(post_recv, -1,
            "adapter-close: transport.close completed the migrated teardown "
            "(server_recv = -1 = EOF)");

        srvconn_unref(cn);   // drop the probe ref we took
        srv_registry_reset();
        drop_test_proc(server);
        drop_test_proc(client);
    }
}

// =============================================================================
// 9p_srvconn_transport.devgone_posts_nodev_cqe       (Menagerie 5e-3)
// 9p_srvconn_transport.transport_err_posts_eio_cqe
//
// Step-4 (#162-165) threaded the death REASON through the async (Loom) 9P
// completion path: a clean peer-gone EOF (recv 0) completes an in-flight async
// op with the device-gone -P9_E_NODEV CQE; a transport error (recv -1) keeps
// the generic -P9_E_IO. Until now that distinction was proven only over the
// single-slot loopback test transport, where force_eof SYNTHESIZES the recv-0.
// These two tests prove it END-TO-END over the PRODUCTION p9_srvconn_transport:
// a real srvconn_teardown (the path a DeviceRemoved drives) latches s2c EOF, so
// the kernel client's recv returns 0 -> -ENODEV reaches a real Loom consumer,
// while a transport error (here a malformed frame) is -1 -> -EIO. The load-bearing claim
// is that the production SrvConn ACTUALLY produces recv-0-on-teardown (not -1),
// so the device-gone reason reaches the CQE consumer over the wire a driver's
// Loom rides -- the gap the loopback's synthetic force_eof cannot close.
// =============================================================================

struct sc_async_op {
    struct p9_rpc rpc;          // MUST be first: on_complete casts rpc -> op
    struct Loom  *loom;
    u64           user_data;
    s32           last_result;
    bool          completed;
};
_Static_assert(__builtin_offsetof(struct sc_async_op, rpc) == 0,
               "rpc must be first for the on_complete container cast");

static void *fx_sc_client_slot;
static struct p9_client *fx_sc_client(void) {
    return test_fixture(&fx_sc_client_slot, sizeof(struct p9_client));
}

#define SC_FRAME 8192u
static u8 *fx_sc_recv_buf(void) {
    static void *slot;
    return test_fixture(&slot, SC_FRAME);
}
static struct sc_async_op  g_sc_async;

static void sc_async_on_complete(struct p9_rpc *rpc, int status,
                                 struct p9_dispatch_result *dr) {
    struct sc_async_op *op = (struct sc_async_op *)rpc;   // rpc is first
    (void)dr;
    op->last_result = (s32)status;
    op->completed   = true;
    (void)loom_post_cqe(op->loom, op->user_data, (s32)status, 0);
}

// Build thunk: a Tfsync on the fid passed via ctx. send_fsync permits the
// attach-bound root fid (unlike send_clunk), so the test needs no walk -- one
// fewer pre-staged reply.
static int sc_build_fsync(struct p9_session *s, u8 *out, size_t cap, void *ctx) {
    u32 fid = *(u32 *)ctx;
    return p9_session_send_fsync(s, out, cap, fid, /*datasync=*/0);
}

// Build the canonical reply for a request of `type` + `tag` and stage it into
// the SrvConn's s2c ring (server -> kernel client). A unit test has no live
// server thread to produce replies, so the handshake replies are pre-positioned
// here; do_recv is framed (size-prefixed) so each phase consumes exactly one.
static int sc_stage_reply(struct SrvConn *cn, u8 type, u16 tag) {
    u8 req[P9_HDR_LEN];
    req[0] = P9_HDR_LEN; req[1] = 0; req[2] = 0; req[3] = 0;   // size = header-only
    req[4] = type;
    req[5] = (u8)(tag & 0xff); req[6] = (u8)((tag >> 8) & 0xff);
    u8 resp[64];
    int rlen = canonical_responder(NULL, req, sizeof(req), resp, sizeof(resp));
    if (rlen <= 0) return -1;
    long n = srvconn_server_send(cn, resp, (long)rlen);
    return (n == (long)rlen) ? 0 : -1;
}

// Stand up an OPEN 9P client (fx_sc_client()) over a real byte-mode SrvConn: wrap
// the client end in the production adapter, pre-stage Rversion (NOTAG) then
// Rattach (tag 0 -- the first alloc_tag on a fresh session; Tversion is NOTAG +
// reserves no slot), and run the real handshake to OPEN (binding root fid 0).
// *out_st is the adapter storage the caller keeps live until cleanup; *out_ops
// is its vtable (for the close that drops the adapter's srvconn_ref).
static int sc_open_handshaked(struct SrvConn *cn,
                              struct p9_srvconn_transport *out_st,
                              struct p9_transport_ops *out_ops) {
    if (p9_srvconn_transport_init(out_st, cn) != 0) return -1;
    *out_ops = p9_srvconn_transport_ops(out_st);

    srvconn_set_client_deadline(cn, 0);   // present data -> recv returns at once
    if (sc_stage_reply(cn, P9_TVERSION, P9_NOTAG) != 0) return -1;
    if (sc_stage_reply(cn, P9_TATTACH, 0) != 0)         return -1;

    if (p9_client_init(fx_sc_client(), /*root_fid=*/0, /*msize=*/8192, *out_ops,
                       fx_sc_recv_buf(), SC_FRAME) != 0)
        return -1;
    const u8 uname[] = { 'r','o','o','t' };
    const u8 aname[] = { '/' };
    return p9_client_handshake(fx_sc_client(), uname, sizeof(uname),
                               aname, sizeof(aname), 0);
}

void test_9p_srvconn_transport_devgone_posts_nodev_cqe(void) {
    srv_registry_reset();

    struct Proc *server = NULL, *client = NULL;
    int svc_h = -1, conn_h = -1;
    struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
    TEST_ASSERT(cn != NULL, "open_byte_mode_pair");

    struct p9_srvconn_transport st;
    struct p9_transport_ops ops;
    TEST_EXPECT_EQ(sc_open_handshaked(cn, &st, &ops), 0,
        "handshake -> OPEN over the real srvconn");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    // In-flight async op over the real transport: a Tfsync on the attach-bound
    // root fid 0. No reply is staged, so it stays registered on its tag until
    // device-gone completes it.
    g_sc_async.loom        = l;
    g_sc_async.user_data   = 0x5E3D00DFEEDULL;
    g_sc_async.last_result = 0x7fffffff;
    g_sc_async.completed   = false;
    g_sc_async.rpc.on_complete = sc_async_on_complete;
    u32 fid = 0;
    int rc = p9_client_submit_async(fx_sc_client(), &g_sc_async.rpc, sc_build_fsync, &fid);
    TEST_EXPECT_EQ(rc, 0, "submit_async(fsync) over srvconn -- op in flight");
    TEST_ASSERT(!g_sc_async.completed, "not completed before device-gone");

    // DEVICE GONE: tear down the real SrvConn (the production path a
    // DeviceRemoved drives). This latches s2c EOF, so the kernel client's next
    // recv returns 0 -- a CLEAN peer-gone EOF, NOT a -1 transport error. THE
    // LOAD-BEARING DISTINCTION: a real srvconn_teardown yields recv-0, which the
    // reader classifies device-gone -> -ENODEV. The loopback peer-gone test only
    // SYNTHESIZES the recv-0 (force_eof); this proves the production transport
    // actually produces it over the wire a driver's Loom rides.
    srvconn_teardown(cn);

    int pumped = p9_client_reader_pump_ready(fx_sc_client());
    TEST_EXPECT_EQ(pumped, (int)P9_PUMP_DEAD, "pump returns DEAD (a control signal)");
    TEST_ASSERT(g_sc_async.completed, "async op completed on the device-gone EOF");
    TEST_EXPECT_EQ((u64)(s64)g_sc_async.last_result, (u64)(s64)(-P9_E_NODEV),
        "device-gone CQE = -ENODEV (NOT -EIO) over the real srvconn");
    TEST_EXPECT_EQ((u64)h->cq_tail, (u64)1, "exactly one CQE reached the consumer");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)(s64)(-P9_E_NODEV),
        "the consumer's CQE carries -ENODEV");
    TEST_EXPECT_EQ(cqes[0].user_data, 0x5E3D00DFEEDULL,
        "CQE user_data echoed to the consumer");

    p9_client_destroy(fx_sc_client());
    (void)ops.close(ops.ctx);            // teardown (idempotent) + drop adapter ref
    p9_srvconn_transport_destroy(&st);
    loom_unref(l);
    cleanup_byte_mode_pair(server, client, conn_h);
}

void test_9p_srvconn_transport_transport_err_posts_eio_cqe(void) {
    srv_registry_reset();

    struct Proc *server = NULL, *client = NULL;
    int svc_h = -1, conn_h = -1;
    struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
    TEST_ASSERT(cn != NULL, "open_byte_mode_pair");

    struct p9_srvconn_transport st;
    struct p9_transport_ops ops;
    TEST_EXPECT_EQ(sc_open_handshaked(cn, &st, &ops), 0,
        "handshake -> OPEN over the real srvconn");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    g_sc_async.loom        = l;
    g_sc_async.user_data   = 0x5E3E10C0DEULL;
    g_sc_async.last_result = 0x7fffffff;
    g_sc_async.completed   = false;
    g_sc_async.rpc.on_complete = sc_async_on_complete;
    u32 fid = 0;
    int rc = p9_client_submit_async(fx_sc_client(), &g_sc_async.rpc, sc_build_fsync, &fid);
    TEST_EXPECT_EQ(rc, 0, "submit_async(fsync) over srvconn -- op in flight");

    // TRANSPORT ERROR (not device-gone): the server sends a frame whose size is
    // below the header's, on an s2c that is NOT torn. The stream is ready, the
    // pump reads it, and the assembler rejects it with -1 (an error), NOT 0 (a
    // clean EOF). The reader classifies this transport, not device-gone -> the
    // in-flight op gets the generic -EIO. The contrast proves the reason rides
    // the real wire: the -ENODEV companion above is not an accident of the
    // transport always returning 0.
    const u8 bad[P9_HDR_LEN] = { 3, 0, 0, 0, P9_RFSYNC, 0, 0 };   // size 3 < header
    TEST_EXPECT_EQ(srvconn_server_send(cn, bad, (long)sizeof(bad)), (long)sizeof(bad),
                   "the malformed frame is on s2c");
    int pumped = p9_client_reader_pump_ready(fx_sc_client());
    TEST_EXPECT_EQ(pumped, (int)P9_PUMP_DEAD, "pump returns DEAD");
    TEST_ASSERT(g_sc_async.completed, "async op completed on the transport error");
    TEST_EXPECT_EQ((u64)(s64)g_sc_async.last_result, (u64)(s64)(-P9_E_IO),
        "transport-error CQE = -EIO (NOT device-gone) over the real srvconn");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)(s64)(-P9_E_IO),
        "the consumer's CQE carries -EIO");

    p9_client_destroy(fx_sc_client());
    (void)ops.close(ops.ctx);
    p9_srvconn_transport_destroy(&st);
    loom_unref(l);
    cleanup_byte_mode_pair(server, client, conn_h);
}

// I-29: the death's reason does not depend on who meets it. A server's going
// tears both rings at once, so a send can take the client's lock before the
// reader reads the EOF; whichever does, every op in flight completes with
// -ENODEV. Nothing here pumps the reader after the teardown: the send is the
// first to meet the death.
struct sc_met {
    bool first_done;        // the op in flight before the death completed
    s32  first, second;     // its result, and the later async op's
    int  send_rc;           // what the meeting call itself returned
    u32  cqes;
};

static struct sc_async_op g_sc_async2;

static int sc_submit_fsync(struct sc_async_op *op, struct Loom *l, u64 user_data) {
    static u32 root_fid;    // 0, the attach-bound fid
    op->loom        = l;
    op->user_data   = user_data;
    op->last_result = 0x7fffffff;
    op->completed   = false;
    op->rpc.on_complete = sc_async_on_complete;
    return p9_client_submit_async(fx_sc_client(), &op->rpc, sc_build_fsync, &root_fid);
}

// -1 when the rig did not come up. Everything is released before it returns.
static int sc_meet_a_torn_conn(bool async, struct sc_met *m) {
    srv_registry_reset();
    struct Proc *server = NULL, *client = NULL;
    int svc_h = -1, conn_h = -1;
    struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
    if (!cn) return -1;
    struct p9_srvconn_transport st;
    struct p9_transport_ops ops;
    int up = sc_open_handshaked(cn, &st, &ops);
    struct Loom *l = loom_create(8, 16, false);
    if (up == 0 && l) {
        struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
        up = sc_submit_fsync(&g_sc_async, l, 0xF1F1ULL);
        srvconn_teardown(cn);
        g_sc_async2.last_result = 0x7fffffff;
        m->send_rc = async ? sc_submit_fsync(&g_sc_async2, l, 0xF2F2ULL)
                           : p9_client_fsync(fx_sc_client(), 0, 0);
        m->first_done = g_sc_async.completed;
        m->first      = g_sc_async.last_result;
        m->second     = g_sc_async2.last_result;
        m->cqes       = h->cq_tail;
    }
    p9_client_destroy(fx_sc_client());
    (void)ops.close(ops.ctx);
    p9_srvconn_transport_destroy(&st);
    if (l) loom_unref(l); else up = -1;
    cleanup_byte_mode_pair(server, client, conn_h);
    return up;
}

void test_9p_srvconn_transport_sender_meets_the_gone_server_async(void) {
    struct sc_met m = { 0 };
    TEST_EXPECT_EQ(sc_meet_a_torn_conn(true, &m), 0, "a session with an op in flight, then torn");
    TEST_ASSERT(m.first_done, "the send that met the death ended the op in flight");
    TEST_EXPECT_EQ((u64)(s64)m.first, (u64)(s64)(-P9_E_NODEV),
        "a death an async send meets first is device-gone");
    TEST_EXPECT_EQ((u64)(s64)m.second, (u64)(s64)(-P9_E_NODEV), "and the send's own op says so too");
    TEST_EXPECT_EQ((u64)m.cqes, 2ULL, "one completion each");
}

void test_9p_srvconn_transport_sender_meets_the_gone_server_sync(void) {
    struct sc_met m = { 0 };
    TEST_EXPECT_EQ(sc_meet_a_torn_conn(false, &m), 0, "a session with an op in flight, then torn");
    TEST_ASSERT(m.first_done, "the call that met the death ended the op in flight");
    TEST_EXPECT_EQ((u64)(s64)m.first, (u64)(s64)(-P9_E_NODEV),
        "a death a synchronous call meets first is device-gone");
    TEST_EXPECT_EQ((u64)(s64)m.send_rc, (u64)(s64)(-P9_E_IO), "the call itself returns -EIO, as ever");
    TEST_EXPECT_EQ((u64)m.cqes, 1ULL, "one completion");
}

// An op submitted after the death answers with the death's reason, so a ring
// that had nothing in flight still learns it. The stream's own fault is the
// control, and a second death does not rename the first.
void test_9p_srvconn_transport_late_submit_answers_the_reason(void) {
    s32 late[2] = { 0, 0 }, renamed = 0;
    int up[2] = { -1, -1 };
    for (int broke = 0; broke < 2; broke++) {
        srv_registry_reset();
        struct Proc *server = NULL, *client = NULL;
        int svc_h = -1, conn_h = -1;
        struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
        if (!cn) break;
        struct p9_srvconn_transport st;
        struct p9_transport_ops ops;
        int rc = sc_open_handshaked(cn, &st, &ops);
        struct Loom *l = loom_create(8, 16, false);
        if (rc == 0 && l) {
            const u8 bad[P9_HDR_LEN] = { 3, 0, 0, 0, P9_RFSYNC, 0, 0 };   // size 3 < header
            if (broke) (void)srvconn_server_send(cn, bad, (long)sizeof(bad));
            else       srvconn_teardown(cn);
            rc = p9_client_reader_pump_ready(fx_sc_client()) == (int)P9_PUMP_DEAD ? 0 : -1;
            (void)sc_submit_fsync(&g_sc_async, l, 0xF3F3ULL);
            late[broke] = g_sc_async.last_result;
            if (broke) {
                p9_client_mark_devgone(fx_sc_client());
                (void)sc_submit_fsync(&g_sc_async, l, 0xF4F4ULL);
                renamed = g_sc_async.last_result;
            }
        }
        up[broke] = l ? rc : -1;
        p9_client_destroy(fx_sc_client());
        (void)ops.close(ops.ctx);
        p9_srvconn_transport_destroy(&st);
        if (l) loom_unref(l);
        cleanup_byte_mode_pair(server, client, conn_h);
    }
    TEST_EXPECT_EQ(up[0], 0, "a session whose server went, with nothing in flight");
    TEST_EXPECT_EQ(up[1], 0, "a session whose stream broke");
    TEST_EXPECT_EQ((u64)(s64)late[0], (u64)(s64)(-P9_E_NODEV), "an op after the server went is device-gone");
    TEST_EXPECT_EQ((u64)(s64)late[1], (u64)(s64)(-P9_E_IO), "control: an op after a broken stream is -EIO");
    TEST_EXPECT_EQ((u64)(s64)renamed, (u64)(s64)(-P9_E_IO), "a second death leaves the first's reason");
}

// ARCH 21.10, "A death hangs up": over a /srv connection the hangup is the
// conn's teardown, so the server learns of the death now, not at the mount's
// last close. The death is the explicit one -- no transport traffic decides
// it -- and the control is the same conn while the session lives.
void test_9p_srvconn_transport_death_tears_down_the_conn(void) {
    srv_registry_reset();

    struct Proc *server = NULL, *client = NULL;
    int svc_h = -1, conn_h = -1;
    struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
    TEST_ASSERT(cn != NULL, "open_byte_mode_pair");

    struct p9_srvconn_transport st;
    struct p9_transport_ops ops;
    int open_rc = sc_open_handshaked(cn, &st, &ops);
    bool live = srvconn_is_live(cn);
    p9_client_mark_devgone(fx_sc_client());
    bool after = srvconn_is_live(cn);

    p9_client_destroy(fx_sc_client());
    (void)ops.close(ops.ctx);            // teardown (idempotent) + drop adapter ref
    p9_srvconn_transport_destroy(&st);
    cleanup_byte_mode_pair(server, client, conn_h);

    TEST_EXPECT_EQ(open_rc, 0, "handshake -> OPEN over the real srvconn");
    TEST_ASSERT(live, "control: the conn is live while the session is");
    TEST_ASSERT(!after, "the session's death tore the conn down");
}

// =============================================================================
// 9p_srvconn_transport.reader_unwinds_mid_frame_{death,stop} -- ARCH 8.8.1.1
// (the seam-90 close). A blocking reader whose server has stopped inside a
// frame unwinds at once for a death or a stop; the client keeps what the
// reader read (c->rx_got), and the next reader resumes the frame byte-exact.
// The test is the server: it sends the first MF_SPLIT bytes of a 160-byte
// Rgetattr and stops, as any process serving a mount over pipes can. RED on
// the superseded rule (block-through): killed, the reader did not return;
// stopped, it did not park. RED on a reader that discards its partial frame
// when it unwinds: rx_got reads 0, and the survivor reads the frame's tail as
// a header, which kills the session. Every leg releases its reader before it
// asserts: a reader the old rule holds is freed by the frame's tail.
// =============================================================================

#define MF_SPLIT 20u   // the header (7) + 13 bytes of the Rgetattr body

static struct Proc   *g_mf_proc;
static volatile u32   g_mf_run;      // 1 = calling, 2 = the call returned
static volatile int   g_mf_rc;
static struct p9_attr g_mf_attr;
static volatile bool  g_mf_exited;

static void mf_reader_entry(void) {
    g_mf_run = 1;
    g_mf_rc  = p9_client_getattr(fx_sc_client(), 0, P9_GETATTR_BASIC, &g_mf_attr);
    g_mf_run = 2;
    test_thread_park_terminal(&g_mf_exited);
}

struct mf_async {
    struct p9_rpc rpc;            // MUST be first: on_complete casts rpc -> op
    volatile bool done;
    volatile int  status;
};
_Static_assert(__builtin_offsetof(struct mf_async, rpc) == 0,
               "rpc must be first for the on_complete container cast");
static struct mf_async g_mf_async;

static void mf_async_complete(struct p9_rpc *rpc, int status,
                              struct p9_dispatch_result *dr) {
    struct mf_async *a = (struct mf_async *)rpc;
    (void)dr;
    a->status = status;
    a->done   = true;
}

struct mf_rig {
    struct Proc            *server, *client;
    int                     svc_h, conn_h;
    struct SrvConn         *cn;
    struct p9_srvconn_transport st;
    struct p9_transport_ops ops;
    struct Thread          *reader;      // a started flag only: freed at its last switch-out
    int                     reader_tid;  // what names it (test_thread_view)
    u8                      reply[256];
    int                     reply_len;
    bool                    open, midframe, tail_sent;
    u32                     stage;          // setup stages completed (MF_STAGES = all)
    u32                     d_run, d_state; // the midframe premise's evidence
    int                     d_rc;
    bool                    d_active, d_ready, d_on_debug, d_on_any;
};

#define MF_STAGES 7u
// The premise each stage establishes, named so a failing setup says which.
static const char *const mf_premise[MF_STAGES] = {
    "premise: a byte-mode SrvConn pair",
    "premise: the client handshakes to OPEN over the real SrvConn",
    "premise: the reader thread, in a Proc of its own",
    "premise: the server took the reader's Tgetattr",
    "premise: the canonical Rgetattr is longer than MF_SPLIT",
    "premise: the server sent MF_SPLIT bytes of the reply",
    "premise: the reader slept inside the frame, MF_SPLIT bytes read",
};

// One line of evidence when the reader was not found asleep mid-frame.
static void mf_premise_evidence(const struct mf_rig *r) {
    if (r->stage != MF_STAGES - 1u) return;
    uart_puts("    [mf] run="); uart_putdec(r->d_run);
    uart_puts(" rc="); uart_putdec((u64)(s64)r->d_rc);
    uart_puts(" state="); uart_putdec(r->d_state);
    uart_puts(" reader_active="); uart_putdec(r->d_active);
    uart_puts(" recv_ready="); uart_putdec(r->d_ready);
    uart_puts(" on_debug="); uart_putdec(r->d_on_debug);
    uart_puts(" on_any="); uart_putdec(r->d_on_any);
    uart_puts(" dead="); uart_putdec(fx_sc_client()->dead);
    uart_puts("\n");
}

// Take one whole request off c2s, as the server reads it. Returns its length,
// or -1 if none arrives within the yield budget.
static int mf_take_request(struct SrvConn *cn, u8 *buf, size_t cap) {
    size_t got = 0, want = P9_HDR_LEN;
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (got < want) {
        long n = srvconn_server_recv(cn, buf + got, (long)(want - got));
        if (n < 0) return -1;
        got += (size_t)n;
        if (want == P9_HDR_LEN && got == P9_HDR_LEN) {
            u32 size = (u32)buf[0] | ((u32)buf[1] << 8) |
                       ((u32)buf[2] << 16) | ((u32)buf[3] << 24);
            if (size < P9_HDR_LEN || size > cap) return -1;
            want = size;
        }
        if (got < want) {
            if (!test_limit_left(&dl)) return -1;
            sched();
        }
    }
    return (int)got;
}

static void mf_wake(int tid) {
    test_thread_wake(g_mf_proc, tid, false);
}

// Parked for a stop: asleep on its own debug_rendez.
static bool mf_stop_parked(int tid) {
    struct test_thread_view v = test_thread_view(g_mf_proc, tid);
    return v.present && v.state == THREAD_SLEEPING && v.on_debug_rendez;
}

// Asleep mid-frame: in some wait other than the stop park.
static bool mf_in_transport(int tid) {
    struct test_thread_view v = test_thread_view(g_mf_proc, tid);
    return v.present && v.state == THREAD_SLEEPING && v.blocked_on && !v.on_debug_rendez;
}

// The rig: an OPEN client over a real SrvConn, a reader thread of its own Proc
// in a sync getattr, and the server's first MF_SPLIT bytes of the reply read,
// with the reader asleep in the transport recv for the rest.
static void mf_setup(struct mf_rig *r) {
    for (size_t i = 0; i < sizeof(*r); i++) ((u8 *)r)[i] = 0;
    r->svc_h = r->conn_h = -1;
    g_mf_run = 0; g_mf_rc = 0x7fffffff; g_mf_exited = false;
    for (size_t i = 0; i < sizeof(g_mf_attr); i++) ((u8 *)&g_mf_attr)[i] = 0;
    srv_registry_reset();
    r->cn = open_byte_mode_pair(&r->server, &r->client, &r->svc_h, &r->conn_h);
    if (!r->cn) return;
    r->stage = 1;
    r->open = sc_open_handshaked(r->cn, &r->st, &r->ops) == 0;
    if (!r->open) return;
    // The handshake's Tversion and Tattach are still in c2s (their replies
    // were staged ahead): drain them, so the next request read is the reader's.
    u8 hs[128];
    while (srvconn_server_recv(r->cn, hs, (long)sizeof(hs)) > 0) {}
    r->stage = 2;

    g_mf_proc = proc_alloc();
    if (!g_mf_proc) return;
    r->reader = thread_create(g_mf_proc, mf_reader_entry);
    if (!r->reader) return;
    r->reader_tid = r->reader->tid;
    ready(r->reader);
    r->stage = 3;

    u8 req[64];
    int len = mf_take_request(r->cn, req, sizeof(req));
    if (len <= 0 || req[4] != P9_TGETATTR) return;
    r->stage = 4;
    r->reply_len = canonical_responder(NULL, req, (size_t)len, r->reply, sizeof(r->reply));
    if (r->reply_len <= (int)MF_SPLIT) return;
    r->stage = 5;
    if (srvconn_server_send(r->cn, r->reply, (long)MF_SPLIT) != (long)MF_SPLIT) return;
    r->stage = 6;
    // c->rx_got is written when the frame reader returns, so mid-frame shows
    // as the reader asleep in the transport with the ring drained.
    TEST_YIELD_UNTIL_SOFT(g_mf_run == 1u && mf_in_transport(r->reader_tid) &&
                          !p9_transport_recv_ready(&fx_sc_client()->transport, NULL));
    struct test_thread_view v = test_thread_view(g_mf_proc, r->reader_tid);
    r->d_run      = g_mf_run;
    r->d_rc       = g_mf_rc;
    r->d_state    = v.present ? (u32)v.state : 0u;
    r->d_active   = fx_sc_client()->reader_active;
    r->d_ready    = p9_transport_recv_ready(&fx_sc_client()->transport, NULL);
    r->d_on_debug = v.on_debug_rendez;
    r->d_on_any   = v.blocked_on != NULL;
    r->midframe = r->d_run == 1u && r->d_active && r->d_state == THREAD_SLEEPING &&
                  r->d_on_any && !r->d_on_debug && !r->d_ready;
    if (r->midframe) r->stage = MF_STAGES;
}

static void mf_send_tail(struct mf_rig *r) {
    if (r->tail_sent || r->reply_len <= (int)MF_SPLIT) return;
    (void)srvconn_server_send(r->cn, r->reply + MF_SPLIT,
                              (long)(r->reply_len - (int)MF_SPLIT));
    r->tail_sent = true;
}

// A fresh async op round-trips: the stream is in step after the resume.
static void mf_fsync_roundtrip(struct mf_rig *r, bool *done, int *status) {
    for (size_t i = 0; i < sizeof(g_mf_async); i++) ((u8 *)&g_mf_async)[i] = 0;
    g_mf_async.status = 0x7fffffff;
    g_mf_async.rpc.on_complete = mf_async_complete;
    u32 fid = 0;
    if (p9_client_submit_async(fx_sc_client(), &g_mf_async.rpc, sc_build_fsync, &fid) != 0)
        return;
    u8 req[64], resp[64];
    int len = mf_take_request(r->cn, req, sizeof(req));
    int rl  = len > 0 ? canonical_responder(NULL, req, (size_t)len, resp, sizeof(resp)) : -1;
    if (rl > 0) (void)srvconn_server_send(r->cn, resp, (long)rl);
    (void)p9_client_reader_pump_ready(fx_sc_client());
    *done   = g_mf_async.done;
    *status = g_mf_async.status;
    // Not completed: take it back before the client goes away.
    if (!g_mf_async.done) p9_client_abandon_async(fx_sc_client(), &g_mf_async.rpc);
}

// Release a reader the old rule still holds inside the frame (the frame's tail
// frees it; a dead session, failing that), join it, and take the rig down. A
// reader that never returns is left with its Proc and client rather than freed
// under it.
static void mf_teardown(struct mf_rig *r) {
    if (r->reader && g_mf_run < 2u) {
        mf_send_tail(r);
        if (g_mf_proc) __atomic_store_n(&g_mf_proc->job_stop_req, 0, __ATOMIC_RELEASE);
        test_thread_wake(g_mf_proc, r->reader_tid, true);
        TEST_YIELD_UNTIL_SOFT(g_mf_run >= 2u);
        if (g_mf_run < 2u) {
            p9_client_mark_devgone(fx_sc_client());
            TEST_YIELD_UNTIL_SOFT(g_mf_run >= 2u);
        }
    }
    if (r->reader && g_mf_run >= 2u) {
        test_thread_join_last(g_mf_proc, &g_mf_exited);
        if (test_proc_threads_freed(g_mf_proc)) r->reader = NULL;
    }
    if (r->reader) return;   // wedged: leak rather than free under it
    if (g_mf_proc) {
        test_proc_free_drained(g_mf_proc);
        g_mf_proc = NULL;
    }
    if (!r->cn) return;
    p9_client_destroy(fx_sc_client());
    (void)r->ops.close(r->ops.ctx);
    p9_srvconn_transport_destroy(&r->st);
    cleanup_byte_mode_pair(r->server, r->client, r->conn_h);
}

void test_9p_srvconn_transport_reader_unwinds_mid_frame_death(void) {
    struct mf_rig r;
    mf_setup(&r);
    bool premise   = r.stage == MF_STAGES;
    mf_premise_evidence(&r);
    bool returned  = false, role_free = false, live = false, fs_done = false;
    int  rc = 0x7fffffff, pump_tail = -99, pump_flush = -99, fs_status = 0x7fffffff;
    int  ftype = -1;
    u16  foldtag = 0xffff, gtag = (u16)((u16)r.reply[5] | ((u16)r.reply[6] << 8));
    u32  rx_unwound = 0xffffffffu, rx_end = 0xffffffffu;
    if (premise) {
        // The death, as the group-termination cascade delivers it.
        __atomic_store_n(&g_mf_proc->group_exit_msg, "killed", __ATOMIC_RELEASE);
        mf_wake(r.reader_tid);
        TEST_YIELD_UNTIL_SOFT(g_mf_run >= 2u);
        returned = g_mf_run >= 2u;
    }
    if (returned) {
        rc         = g_mf_rc;
        rx_unwound = fx_sc_client()->rx_got;
        role_free  = !fx_sc_client()->reader_active;
        // The dying op's abandon: a Tflush for its tag (I-10: the tag stays
        // reserved until the Rflush).
        u8 freq[64];
        int flen = mf_take_request(r.cn, freq, sizeof(freq));
        if (flen >= (int)P9_HDR_LEN + 2) {
            ftype   = freq[4];
            foldtag = (u16)((u16)freq[7] | ((u16)freq[8] << 8));
        }
        // The server answers late: the rest of the original reply, then the
        // Rflush. The waiters' pump resumes the partial frame (the late reply
        // drains ownerless), then reads the Rflush, which frees both tags.
        mf_send_tail(&r);
        u8 rflush[16];
        int rl = flen > 0 ? canonical_responder(NULL, freq, (size_t)flen, rflush, sizeof(rflush)) : -1;
        if (rl > 0) (void)srvconn_server_send(r.cn, rflush, (long)rl);
        pump_tail  = p9_client_reader_pump_ready(fx_sc_client());
        pump_flush = p9_client_reader_pump_ready(fx_sc_client());
        rx_end     = fx_sc_client()->rx_got;
        mf_fsync_roundtrip(&r, &fs_done, &fs_status);
        live = !fx_sc_client()->dead;
    }
    mf_teardown(&r);

    TEST_ASSERT(premise, mf_premise[r.stage < MF_STAGES ? r.stage : 0]);
    TEST_ASSERT(returned,
        "a death unwinds a reader whose server stopped inside a frame (ARCH "
        "8.8.1.1) -- it does not wait for the rest of the frame");
    TEST_EXPECT_EQ((u64)(s64)rc, (u64)(s64)(-P9_E_IO), "the killed op returns -EIO (#845 abandon)");
    TEST_EXPECT_EQ((u64)rx_unwound, (u64)MF_SPLIT,
        "the client kept the partial frame: rx_got is the bytes the reader read");
    TEST_ASSERT(role_free, "the departing reader released the role");
    TEST_EXPECT_EQ((u64)ftype, (u64)P9_TFLUSH, "the abandon sent a Tflush");
    TEST_EXPECT_EQ((u64)foldtag, (u64)gtag, "the Tflush names the killed op's tag");
    TEST_EXPECT_EQ((u64)(s64)pump_tail, (u64)(s64)P9_PUMP_PROGRESS,
        "the next reader resumed the partial frame and completed it");
    TEST_EXPECT_EQ((u64)(s64)pump_flush, (u64)(s64)P9_PUMP_PROGRESS,
        "the Rflush that follows parsed as a frame of its own (the stream in step)");
    TEST_EXPECT_EQ((u64)rx_end, 0ull, "the frame boundary: nothing held");
    TEST_ASSERT(fs_done, "a fresh op round-tripped after the resume");
    TEST_EXPECT_EQ((u64)(s64)fs_status, 0ull, "and succeeded");
    TEST_ASSERT(live, "the session lives");
}

void test_9p_srvconn_transport_reader_unwinds_mid_frame_stop(void) {
    struct mf_rig r;
    mf_setup(&r);
    bool premise  = r.stage == MF_STAGES;
    mf_premise_evidence(&r);
    bool parked   = false, role_free = false, returned = false, live = false;
    int  pump = -99, rc = 0x7fffffff;
    u32  rx_parked = 0xffffffffu, rx_end = 0xffffffffu;
    u64  qpath = 0, size = 0;
    if (premise) {
        // A job stop (^Z), as the tty fan delivers it to a sleeper.
        __atomic_store_n(&g_mf_proc->job_stop_req, 1, __ATOMIC_RELEASE);
        mf_wake(r.reader_tid);
        TEST_YIELD_UNTIL_SOFT(g_mf_run >= 2u ||
                              mf_stop_parked(r.reader_tid));
        parked    = mf_stop_parked(r.reader_tid);
        rx_parked = fx_sc_client()->rx_got;
        role_free = !fx_sc_client()->reader_active;
        // The server finishes the frame while the reader is stopped; the
        // waiters' pump resumes it and stores the reply into the stopped op.
        mf_send_tail(&r);
        pump   = p9_client_reader_pump_ready(fx_sc_client());
        rx_end = fx_sc_client()->rx_got;
        // The resume: the op returns the reply the pump stored.
        __atomic_store_n(&g_mf_proc->job_stop_req, 0, __ATOMIC_RELEASE);
        test_thread_wake(g_mf_proc, r.reader_tid, true);
        TEST_YIELD_UNTIL_SOFT(g_mf_run >= 2u);
        returned = g_mf_run >= 2u;
        rc       = g_mf_rc;
        qpath    = g_mf_attr.qid.path;
        size     = g_mf_attr.size;
        live     = !fx_sc_client()->dead;
    }
    mf_teardown(&r);

    TEST_ASSERT(premise, mf_premise[r.stage < MF_STAGES ? r.stage : 0]);
    TEST_ASSERT(parked,
        "a stop unwinds a reader whose server stopped inside a frame and parks "
        "it role-free (ARCH 8.8.1.1) -- it does not wait for the rest of the frame");
    TEST_EXPECT_EQ((u64)rx_parked, (u64)MF_SPLIT,
        "the client kept the partial frame while the reader is stopped");
    TEST_ASSERT(role_free, "the stopped reader released the role");
    TEST_EXPECT_EQ((u64)(s64)pump, (u64)(s64)P9_PUMP_PROGRESS,
        "a survivor resumed the partial frame and completed it");
    TEST_EXPECT_EQ((u64)rx_end, 0ull, "the frame boundary: nothing held");
    TEST_ASSERT(returned, "the resumed reader returned");
    TEST_EXPECT_EQ((u64)(s64)rc, 0ull, "with the reply the survivor stored");
    TEST_EXPECT_EQ(qpath, 55ull, "the reply byte-exact: the server's qid path");
    TEST_EXPECT_EQ(size, 128ull, "the reply byte-exact: the server's size");
    TEST_ASSERT(live, "the session lives");
}

// =============================================================================
// The 9P client's back-pressure, over a real SrvConn and over two pipes (votes
// M65, M66): 9p_srvconn_transport.backpressured_send_wakes_on_room[_self_pump,
// _observe_park, _observe_pump] and their pipe twins,
// spoor_transport.backpressured_send_wakes_on_room[...] -- one rig, two
// backends, so the twins live here beside it.
//
// A server that reads requests and holds their replies frees c2s room that no
// reply announces (the Mac line's relay to a stopped app: ls-mac-line legs 4
// and 7 filled the line only when enough writes found room at their one try).
// The client fills c2s with Twrites the server leaves unread; one frame more is
// back-pressured; the server drains c2s and answers nothing; that frame must
// then reach c2s. Each backend's frames leave a gap smaller than a Twrite and
// larger than a Tfsync, so a peer's small frame can still go out.
//  - The park leg: the back-pressured sender parks while another sender holds
//    the reader role. Its room hook waits on the transport's room list, and it
//    sleeps through a peer frame pushed into the gap (vote M66); a reply's
//    progress, one variable away, does wake it, and it parks again.
//  - The self-pump leg: c2s holds async Twrites only, so no reader is elected
//    and the back-pressured sender takes the role itself and waits for a reply
//    or room. A reply arriving with c2s still full must be read (the reply
//    hook: on pipes the replies and the room are two rings); then the drain.
//  - The observe legs: there is room, and the sender's first look does not see
//    it, as when the server drains c2s between that look and the wait. The
//    drain's walk ran before the wait's hook existed, and nothing walks again;
//    only the look that files the hook can see that room (park and pump).
// RED before M65 in the park and room steps: the park waited for a reply and
// the self-pump blocked in recv.
// =============================================================================

#define BP_MAX     17u   // the frames c2s holds + 2, for either backend
#define BP_PREFIX  32u   // a Twrite's header + fid + offset + count: what an answer reads
#define BP_GAP     128u  // what the Twrites leave free in c2s: under a Twrite, over a Tfsync, and
                         // over the 105 bytes that a Twrite asks for beyond its size (ARCH 21.13)
#define BP_PUSHES  4u    // the Tfsyncs (15 bytes) that gap holds
_Static_assert(BP_PUSHES * 15u <= BP_GAP, "every push of a park leg fits the gap");
#define BP_PIPE_MSIZE 4096u          // a pipe mount's msize: the ring's whole size
#define BP_QUIET_NS (100ull * 1000ull * 1000ull)   // how long a parked sender must sleep on

// How the SrvConn's server reads c2s: devsrv's three arms, each walking the
// room list on its own (a 9P-mode read, a byte-mode blocking read, an
// O_NONBLOCK read), so each drains one park leg.
enum { BP_DRAIN_RECV, BP_DRAIN_BLOCKING, BP_DRAIN_NONBLOCK };

struct bp_async {
    struct p9_rpc rpc;            // MUST be first: on_complete casts rpc -> op
    volatile bool done;
    volatile int  status;
};
_Static_assert(__builtin_offsetof(struct bp_async, rpc) == 0,
               "rpc must be first for the on_complete container cast");

static struct Proc    *g_bp_proc;
// SRVCONN_MSIZE bytes each, on the heap, allocated once and never freed: every static
// counts against the kernel's window (ARCH 6.2; the image with the tests sits near it), and a writer
// thread that outlives a failed test still reads g_bp_data, so test_scratch will not do.
static u8             *g_bp_data;
static u8             *g_bp_req;
static u32             g_bp_count;               // each Twrite's payload
static volatile u32    g_bp_returned;
static volatile int    g_bp_rc[BP_MAX];
static volatile bool   g_bp_exited[BP_MAX];
static volatile int    g_bp_tids[BP_MAX];       // each writer's slot: its tid's index
static volatile u32    g_bp_nthreads;
static struct bp_async g_bp_async[BP_MAX];
static u8              g_bp_held[BP_MAX][BP_PREFIX];   // drained, unanswered
static u32             g_bp_nheld;
static u32             g_bp_nanswered;           // held prefixes answered already, from the front

static void bp_writer_entry(void) {
    int me = current_thread()->tid;
    u32 i = 0;
    while (i + 1u < BP_MAX && g_bp_tids[i] != me) i++;
    u32 acc = 0;
    g_bp_rc[i] = p9_client_write(fx_sc_client(), 0, 0, g_bp_count, g_bp_data, &acc);
    __atomic_fetch_add(&g_bp_returned, 1u, __ATOMIC_ACQ_REL);
    test_thread_park_terminal(&g_bp_exited[i]);
}

static void bp_async_complete(struct p9_rpc *rpc, int status,
                              struct p9_dispatch_result *dr) {
    struct bp_async *a = (struct bp_async *)rpc;
    (void)dr;
    a->status = status;
    a->done   = true;
}

static int bp_build_write(struct p9_session *s, u8 *out, size_t cap, void *ctx) {
    (void)ctx;
    return p9_session_send_write(s, out, cap, 0, 0, g_bp_count, g_bp_data);
}

struct bp_rig {
    bool                        pipe;       // the backend: two pipes, or a real SrvConn
    struct Proc                *server, *client;
    int                         svc_h, conn_h;
    struct SrvConn             *cn;
    struct p9_srvconn_transport st;
    struct Spoor               *trd, *twr;  // the pipes: c2s (the client's tx) ...
    struct Spoor               *rrd, *rwr;  // ... and s2c (its rx)
    struct p9_spoor_transport   pst;
    struct p9_transport_ops     ops;
    u32                         cap;        // c2s's size
    u32                         frame;      // each Twrite's whole frame
    u32                         fit;        // Twrites c2s holds
    u32                         nthreads;   // writer threads readied
    u32                         nasync;     // async ops submitted
    int                         drain;      // the SrvConn server's read (BP_DRAIN_*)
    bool                        inited;     // the client initialised (pipe)
    bool                        open;
};

// Bytes in c2s, under its lock.
static u32 bp_c2s_used(const struct bp_rig *r) {
    if (r->pipe) return r->trd ? pipe_bytes_for_test(r->trd) : 0u;
    spin_lock(&r->cn->c2s.lock);
    u32 n = r->cn->c2s.count;
    spin_unlock(&r->cn->c2s.lock);
    return n;
}

// No room in c2s for one more Twrite.
static bool bp_c2s_full(const struct bp_rig *r) {
    return r->cap - bp_c2s_used(r) < r->frame;
}

// Bytes in c2s for the server to read.
static bool bp_c2s_has(const struct bp_rig *r) {
    if (r->pipe) return r->trd && (r->trd->dev->poll(r->trd, POLLIN, NULL) & POLLIN) != 0;
    return (srvconn_poll(r->cn, /*client=*/false, POLLIN, NULL) & POLLIN) != 0;
}

// Hooks on the transport's room list.
static u32 bp_room_hooks(const struct bp_rig *r) {
    if (r->pipe) return pipe_room_hooks_for_test(r->twr);
    return poll_waiter_list_count_for_test(&r->cn->room_list);
}

// Some of c2s, as the server reads it: bytes, 0 for none yet, -1 at EOF. The
// blocking read runs only with bytes there, so it never sleeps.
static long bp_read_some(const struct bp_rig *r, u8 *buf, long n) {
    long got;
    if (r->pipe) {
        if (!r->trd) return -1;
        got = pipe_read_now(r->trd, buf, n);
        return got == -(long)T_E_AGAIN ? 0 : (got > 0 ? got : -1);
    }
    switch (r->drain) {
    case BP_DRAIN_BLOCKING:
        if (!bp_c2s_has(r)) return 0;
        got = srvconn_server_recv_blocking(r->cn, buf, n);
        return got > 0 ? got : -1;
    case BP_DRAIN_NONBLOCK:
        got = srvconn_io_nonblock(r->cn, /*server=*/true, /*writing=*/false, buf, n);
        return got == -(long)T_E_AGAIN ? 0 : (got > 0 ? got : -1);
    default:
        return srvconn_server_recv(r->cn, buf, n);
    }
}

// One whole request off c2s, as a server reads it: -1 on EOF or after the
// yield budget with no whole frame.
static int bp_take_request(const struct bp_rig *r, u8 *buf, size_t cap) {
    size_t got = 0, want = P9_HDR_LEN;
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (got < want) {
        long n = bp_read_some(r, buf + got, (long)(want - got));
        if (n < 0) return -1;
        got += (size_t)n;
        if (want == P9_HDR_LEN && got == P9_HDR_LEN) {
            u32 size = (u32)buf[0] | ((u32)buf[1] << 8) |
                       ((u32)buf[2] << 16) | ((u32)buf[3] << 24);
            if (size < P9_HDR_LEN || size > cap) return -1;
            want = size;
        }
        if (got < want) {
            if (!test_limit_left(&dl)) return -1;
            sched();
        }
    }
    return (int)got;
}

static void bp_reply(const struct bp_rig *r, const u8 *resp, int len) {
    if (r->pipe) { if (r->rwr) (void)r->rwr->dev->write(r->rwr, resp, (long)len, 0); }
    else         (void)srvconn_server_send(r->cn, resp, (long)len);
}

static void bp_answer(const struct bp_rig *r, const u8 *req) {
    u8 resp[64];
    int rl = canonical_responder(NULL, req, BP_PREFIX, resp, sizeof(resp));
    if (rl > 0) bp_reply(r, resp, rl);
}

static bool bp_all_asleep(const struct bp_rig *r) {
    for (u32 i = 0; i < r->nthreads; i++) {
        struct test_thread_view v = test_thread_view(g_bp_proc, g_bp_tids[i]);
        if (!v.present || v.state != THREAD_SLEEPING) return false;
    }
    return true;
}

static bool bp_spawn(struct bp_rig *r) {
    if (r->nthreads >= BP_MAX) return false;
    struct Thread *t = thread_create(g_bp_proc, bp_writer_entry);
    if (!t) return false;
    g_bp_tids[r->nthreads] = t->tid;   // before ready: the writer reads it first
    r->nthreads++;
    g_bp_nthreads = r->nthreads;
    ready(t);
    return true;
}

static bool bp_submit_write(struct bp_rig *r) {
    if (r->nasync >= BP_MAX) return false;
    struct bp_async *a = &g_bp_async[r->nasync];
    a->status = 0x7fffffff;
    a->rpc.on_complete = bp_async_complete;
    if (p9_client_submit_async(fx_sc_client(), &a->rpc, bp_build_write, NULL) != 0)
        return false;
    r->nasync++;
    return true;
}

// A whole Twrite taken off c2s, its prefix kept to answer later.
static bool bp_take_held(struct bp_rig *r) {
    int len = bp_take_request(r, g_bp_req, SRVCONN_MSIZE);
    if (len <= 0 || g_bp_req[4] != P9_TWRITE) return false;
    if ((u32)len != r->frame) return false;
    if (g_bp_nheld >= BP_MAX) return false;
    for (u32 i = 0; i < BP_PREFIX; i++) g_bp_held[g_bp_nheld][i] = g_bp_req[i];
    g_bp_nheld++;
    return true;
}

// A pipe mount's OPEN client: Rversion (msize 8192, which the proposal clamps
// to BP_PIPE_MSIZE) then Rattach (tag 0) staged in s2c, as sc_open_handshaked
// does over a SrvConn.
static bool bp_pipe_open(struct bp_rig *r) {
    if (pipe_create(&r->trd, &r->twr) != 0) return false;
    if (pipe_create(&r->rrd, &r->rwr) != 0) return false;
    if (p9_spoor_transport_init(&r->pst, r->twr, r->rrd, false) != 0) return false;
    r->ops = p9_spoor_transport_ops(&r->pst);
    const u8 types[2] = { P9_TVERSION, P9_TATTACH };
    const u16 tags[2] = { P9_NOTAG, 0 };
    for (u32 i = 0; i < 2u; i++) {
        u8 req[P9_HDR_LEN] = { P9_HDR_LEN, 0, 0, 0, types[i],
                               (u8)(tags[i] & 0xff), (u8)(tags[i] >> 8) };
        u8 resp[64];
        int rl = canonical_responder(NULL, req, sizeof(req), resp, sizeof(resp));
        if (rl <= 0) return false;
        bp_reply(r, resp, rl);
    }
    if (p9_client_init(fx_sc_client(), /*root_fid=*/0, BP_PIPE_MSIZE, r->ops,
                       fx_sc_recv_buf(), SC_FRAME) != 0)
        return false;
    r->inited = true;
    const u8 uname[] = { 'r','o','o','t' };
    const u8 aname[] = { '/' };
    return p9_client_handshake(fx_sc_client(), uname, sizeof(uname),
                               aname, sizeof(aname), 0) == 0;
}

static bool bp_buffers(void) {
    if (!g_bp_data) g_bp_data = kzalloc(SRVCONN_MSIZE, 0);
    if (!g_bp_req)  g_bp_req  = kzalloc(SRVCONN_MSIZE, 0);
    return g_bp_data && g_bp_req;
}

// An OPEN client over the backend, the handshake drained. The Twrites are
// sized so c2s holds `fit` of them -- one more than whole-msize frames would --
// and leaves under BP_GAP + a Twrite free.
static void bp_setup(struct bp_rig *r, bool pipe) {
    for (size_t i = 0; i < sizeof(*r); i++) ((u8 *)r)[i] = 0;
    r->pipe  = pipe;
    r->svc_h = r->conn_h = -1;
    g_bp_returned  = 0;
    g_bp_nthreads  = 0;
    g_bp_nheld     = 0;
    g_bp_nanswered = 0;
    g_bp_proc      = NULL;
    for (u32 i = 0; i < BP_MAX; i++) {
        g_bp_rc[i] = 0x7fffffff; g_bp_exited[i] = false; g_bp_tids[i] = -1;
    }
    for (size_t i = 0; i < sizeof(g_bp_async); i++) ((u8 *)g_bp_async)[i] = 0;
    if (!bp_buffers()) return;   // r->open stays false: every caller's premise fails
    for (u32 i = 0; i < SRVCONN_MSIZE; i++) g_bp_data[i] = (u8)('a' + i % 26u);
    if (pipe) {
        r->open = bp_pipe_open(r);
        r->cap  = PIPE_BUF_SIZE;
    } else {
        srv_registry_reset();
        r->cn = open_byte_mode_pair(&r->server, &r->client, &r->svc_h, &r->conn_h);
        if (!r->cn) return;
        r->open = sc_open_handshaked(r->cn, &r->st, &r->ops) == 0;
        r->cap  = r->cn->c2s.cap;
    }
    if (!r->open) return;
    u8 hs[128];
    while (bp_c2s_has(r))
        if (bp_take_request(r, hs, sizeof(hs)) <= 0) return;
    u32 ms = fx_sc_client()->session.negotiated_msize ? fx_sc_client()->session.negotiated_msize
                                                  : fx_sc_client()->session.msize;
    if (ms == 0 || ms > SRVCONN_MSIZE) return;
    u32 fit   = r->cap / ms + 1u;
    u32 frame = (r->cap - BP_GAP) / fit;
    if (frame > ms || frame <= P9_HDR_LEN + 16u || r->cap / frame != fit) return;
    r->frame   = frame;
    r->fit     = fit;
    g_bp_count = frame - (P9_HDR_LEN + 16u);
    g_bp_proc  = proc_alloc();
}

static bool bp_premise(const struct bp_rig *r) {
    return r->open && g_bp_proc && r->frame > 0 && r->fit >= 2u &&
           r->fit + 2u <= BP_MAX && r->cap - r->fit * r->frame >= BP_GAP;
}

// Answer every request -- the drained ones not yet answered, then whatever
// arrives -- until each writer returned and each async op completed; a dead
// session releases the rest. Then join, and take the rig down; a writer that
// never returns is left with its Proc and client rather than freed under it.
static void bp_teardown(struct bp_rig *r) {
    if (r->open) {
        for (u32 i = g_bp_nanswered; i < g_bp_nheld; i++) bp_answer(r, g_bp_held[i]);
        struct test_limit dl = test_limit(2ull * TEST_YIELD_BUDGET_NS);
        for (;;) {
            bool async_done = true;
            for (u32 i = 0; i < r->nasync; i++)
                if (!g_bp_async[i].done) async_done = false;
            if (g_bp_returned == r->nthreads && async_done) break;
            if (!test_limit_left(&dl)) break;
            if (bp_c2s_has(r)) {
                int len = bp_take_request(r, g_bp_req, SRVCONN_MSIZE);
                if (len >= (int)P9_HDR_LEN) bp_answer(r, g_bp_req);
            }
            (void)p9_client_reader_pump_ready(fx_sc_client());
            sched();
        }
        if (g_bp_returned < r->nthreads) {
            p9_client_mark_devgone(fx_sc_client());
            TEST_YIELD_UNTIL_SOFT(g_bp_returned >= r->nthreads);
        }
        for (u32 i = 0; i < r->nasync; i++)
            if (!g_bp_async[i].done) p9_client_abandon_async(fx_sc_client(), &g_bp_async[i].rpc);
    }
    bool joined = true;
    if (g_bp_proc && r->nthreads) {
        if (g_bp_returned >= r->nthreads)
            for (u32 i = 0; i < r->nthreads; i++)
                test_thread_join_reaped(g_bp_proc, g_bp_tids[i], &g_bp_exited[i]);
        joined = test_proc_threads_freed(g_bp_proc);
    }
    if (!joined) return;   // wedged: leak rather than free under it
    if (g_bp_proc) { test_proc_free_drained(g_bp_proc); g_bp_proc = NULL; }
    if (r->pipe) {
        if (r->inited) p9_client_destroy(fx_sc_client());
        if (r->ops.close) (void)r->ops.close(r->ops.ctx);
        p9_spoor_transport_destroy(&r->pst);
        struct Spoor *ends[4] = { r->trd, r->twr, r->rrd, r->rwr };
        for (u32 i = 0; i < 4u; i++) if (ends[i]) spoor_clunk(ends[i]);
        return;
    }
    if (!r->cn) return;
    if (r->open) p9_client_destroy(fx_sc_client());
    (void)r->ops.close(r->ops.ctx);
    p9_srvconn_transport_destroy(&r->st);
    cleanup_byte_mode_pair(r->server, r->client, r->conn_h);
}

// The room verdict: drain the Twrites c2s holds (answering nothing), then the
// back-pressured frame must arrive.
static bool bp_drain_then_frame(struct bp_rig *r) {
    for (u32 i = 0; i < r->fit; i++)
        if (!bp_take_held(r)) return false;
    TEST_YIELD_UNTIL_SOFT(bp_c2s_has(r));
    if (!bp_c2s_has(r)) return false;
    return bp_take_held(r);
}

static u32 g_bp_fsync_fid;   // the attach-bound root fid

// The park leg, either backend; `drain` is the SrvConn server's read.
static void bp_park_leg(bool pipe, int drain) {
    struct bp_rig r;
    bp_setup(&r, pipe);
    r.drain = drain;
    bool premise = bp_premise(&r);
    bool spawned = premise;
    for (u32 i = 0; spawned && i < r.fit + 1u; i++) spawned = bp_spawn(&r);
    // Every writer asleep, c2s full, one of them the reader, one parked on
    // progress: the back-pressured sender's park.
    if (spawned)
        TEST_YIELD_UNTIL_SOFT(bp_all_asleep(&r) && bp_c2s_full(&r) &&
                              fx_sc_client()->reader_active && fx_sc_client()->send_waiters == 1u);
    bool parked = spawned && bp_all_asleep(&r) && bp_c2s_full(&r) &&
                  fx_sc_client()->reader_active && fx_sc_client()->send_waiters == 1u &&
                  g_bp_returned == 0u;
    // Vote M66: its room hook waits on the room list ...
    u32 room_hooks = parked ? bp_room_hooks(&r) : 0u;
    // ... and a peer's frame pushed into the gap, a write that frees no room,
    // leaves it asleep. The control, one variable away: the peer's reply is
    // reader progress, which wakes the parked sender; it retries into the full
    // ring and parks again. Its wake latency bounds the quiet window from below;
    // a CPU that stood still over that wake makes it say nothing, and the two are
    // taken again: each leaves its Tfsync in the gap, which holds BP_PUSHES.
    bool pushed = false, slept_through = false, woke = false;
    u64  lat = ~0ull;
    u32  pushes = 0;
    while (parked && pushes < BP_PUSHES && lat > BP_QUIET_NS / 4u) {
        u64 parks0 = fx_sc_client()->send_parks;
        struct bp_async *a = &g_bp_async[pushes];
        slept_through = woke = false;
        a->status = 0x7fffffff;
        a->rpc.on_complete = bp_async_complete;
        g_bp_fsync_fid = 0;
        pushed = p9_client_submit_async(fx_sc_client(), &a->rpc, sc_build_fsync,
                                        &g_bp_fsync_fid) == 0;
        if (!pushed) break;
        r.nasync = ++pushes;
        u64 t0 = timer_now_ns();
        while (fx_sc_client()->send_parks == parks0 && timer_now_ns() - t0 < BP_QUIET_NS)
            sched();
        slept_through = fx_sc_client()->send_parks == parks0 && bp_all_asleep(&r) &&
                        fx_sc_client()->send_waiters == 1u && bp_c2s_full(&r);
        if (!slept_through) break;
        u64 parks1 = fx_sc_client()->send_parks;
        u16 tag = a->rpc.tag;
        u8 req[BP_PREFIX] = { 15, 0, 0, 0, P9_TFSYNC, (u8)(tag & 0xff), (u8)(tag >> 8) };
        bp_answer(&r, req);
        u64 t1 = timer_now_ns();
        TEST_YIELD_UNTIL_SOFT(a->done && fx_sc_client()->send_parks > parks1 &&
                              bp_all_asleep(&r) && fx_sc_client()->send_waiters == 1u);
        lat = timer_now_ns() - t1;
        woke = a->done && fx_sc_client()->send_parks > parks1 &&
               bp_all_asleep(&r) && fx_sc_client()->send_waiters == 1u;
        if (!woke) break;
    }
    // The room: drain the Twrites, then the peer's Tfsyncs (answered already).
    bool arrived = woke;
    for (u32 i = 0; arrived && i < r.fit; i++) arrived = bp_take_held(&r);
    for (u32 i = 0; arrived && i < pushes; i++) {
        int len = bp_take_request(&r, g_bp_req, SRVCONN_MSIZE);
        arrived = len == 15 && g_bp_req[4] == P9_TFSYNC;
    }
    if (arrived) TEST_YIELD_UNTIL_SOFT(bp_c2s_has(&r));
    arrived = arrived && bp_c2s_has(&r) && bp_take_held(&r);
    u32 nheld = g_bp_nheld;
    bp_teardown(&r);
    TEST_ASSERT(premise, "premise: an OPEN client whose c2s holds >= 2 Twrites and a Tfsync more");
    TEST_ASSERT(spawned, "premise: one writer thread per Twrite c2s holds, and one more");
    TEST_ASSERT(parked, "premise: c2s full, every writer asleep, one the reader, one parked for progress");
    TEST_EXPECT_EQ((u64)room_hooks, 1ull, "the parked sender's room hook waits on the room list");
    TEST_ASSERT(pushed, "premise: a peer's Tfsync fits the gap");
    TEST_ASSERT(slept_through, "the parked sender slept through a peer frame's push (it frees no room)");
    TEST_ASSERT(woke, "control: a reply's progress woke it, and it parked again");
    TEST_ASSERT(lat <= BP_QUIET_NS / 4u, "control: the quiet window outlasts that wake four times over");
    TEST_EXPECT_EQ((u64)nheld, (u64)(r.fit + 1u),
        "every Twrite drained, and the back-pressured one");
    TEST_ASSERT(arrived, "the back-pressured frame reached c2s once the server drained it, no reply sent");
}

// The self-pump leg, either backend; `drain` is the SrvConn server's read.
static void bp_pump_leg(bool pipe, int drain) {
    struct bp_rig r;
    bp_setup(&r, pipe);
    r.drain = drain;
    bool premise = bp_premise(&r);
    // c2s full of async Twrites -- no thread waits for their replies, so no
    // reader -- the first taken off and held (its reply can go without a drain)
    // and c2s filled again.
    bool submitted = premise;
    for (u32 i = 0; submitted && i < r.fit; i++) submitted = bp_submit_write(&r);
    submitted = submitted && bp_take_held(&r) && bp_submit_write(&r);
    bool no_reader = submitted && bp_c2s_full(&r) && !fx_sc_client()->reader_active;
    bool spawned = no_reader && bp_spawn(&r);
    // The one writer asleep holding the role it took: the self-pump.
    if (spawned)
        TEST_YIELD_UNTIL_SOFT(bp_all_asleep(&r) && fx_sc_client()->reader_active &&
                              fx_sc_client()->send_waiters == 1u);
    bool pumping = spawned && bp_all_asleep(&r) && bp_c2s_full(&r) &&
                   fx_sc_client()->reader_active && fx_sc_client()->send_waiters == 1u &&
                   g_bp_returned == 0u;
    u32 room_hooks = pumping ? bp_room_hooks(&r) : 0u;   // vote M66
    // The reply arm: a reply with c2s still full must be read.
    bool replied = false;
    if (pumping) {
        bp_answer(&r, g_bp_held[0]);
        g_bp_nanswered = 1;
        TEST_YIELD_UNTIL_SOFT(g_bp_async[0].done && bp_all_asleep(&r) &&
                              fx_sc_client()->reader_active);
        replied = g_bp_async[0].done && bp_all_asleep(&r) && fx_sc_client()->reader_active &&
                  bp_c2s_full(&r) && g_bp_returned == 0u;
    }
    // The room arm.
    bool arrived = replied && bp_drain_then_frame(&r);
    u32 nheld = g_bp_nheld;
    bp_teardown(&r);
    TEST_ASSERT(premise, "premise: an OPEN client whose c2s holds >= 2 Twrites and a Tfsync more");
    TEST_ASSERT(no_reader, "premise: c2s full of async Twrites, one held off it, and no reader elected");
    TEST_ASSERT(pumping, "premise: the sync writer asleep holding the reader role it took");
    TEST_EXPECT_EQ((u64)room_hooks, 1ull, "the self-pump's room hook waits on the room list");
    TEST_ASSERT(replied, "a reply that came while c2s stayed full was read: the async op completed");
    TEST_EXPECT_EQ((u64)nheld, (u64)(r.fit + 2u),
        "every Twrite drained, and the back-pressured one");
    TEST_ASSERT(arrived, "the self-pumping sender's frame reached c2s once the server drained it, no reply sent");
}

// The observe legs' transport: its first look for room says no, over a ring that has
// room. Every later look is the transport's own.
static bool (*g_bp_look)(void *ctx, size_t need, struct poll_waiter *pw);
static volatile u32  g_bp_looks;        // all of them
static volatile bool g_bp_first_bare;   // the first filed no hook ...
static volatile bool g_bp_first_room;   // ... and there was room
static volatile bool g_bp_first_reader; // with a reader elected

static bool bp_look_misses_once(void *ctx, size_t need, struct poll_waiter *pw) {
    if (__atomic_fetch_add(&g_bp_looks, 1u, __ATOMIC_ACQ_REL) != 0) return g_bp_look(ctx, need, pw);
    g_bp_first_bare   = pw == NULL;
    g_bp_first_room   = g_bp_look(ctx, need, NULL);
    g_bp_first_reader = fx_sc_client()->reader_active;
    return false;
}

// An observe leg, either backend: `park` -- a reader elected, so the sender
// would park; else none, so it would pump.
static void bp_observe_leg(bool pipe, bool park) {
    struct bp_rig r;
    bp_setup(&r, pipe);
    g_bp_looks = 0;
    g_bp_first_bare = g_bp_first_room = g_bp_first_reader = false;
    bool premise = bp_premise(&r);
    bool ready = premise && (!park || bp_spawn(&r));
    if (ready && park)
        TEST_YIELD_UNTIL_SOFT(bp_all_asleep(&r) && bp_c2s_used(&r) == r.frame &&
                              fx_sc_client()->reader_active);
    ready = ready && fx_sc_client()->reader_active == park &&
            bp_c2s_used(&r) == (park ? r.frame : 0u) && !bp_c2s_full(&r);
    u64  parks0 = fx_sc_client()->send_parks;
    u32  before = bp_c2s_used(&r);
    bool spawned = false;
    if (ready) {
        g_bp_look = fx_sc_client()->transport.ops.send_ready;
        fx_sc_client()->transport.ops.send_ready = bp_look_misses_once;
        spawned = bp_spawn(&r);
    }
    if (spawned) TEST_YIELD_UNTIL_SOFT(bp_c2s_used(&r) == before + r.frame);
    bool arrived = spawned && bp_c2s_used(&r) == before + r.frame;
    bool never_parked = fx_sc_client()->send_parks == parks0;
    u32  looks = g_bp_looks;
    if (ready) fx_sc_client()->transport.ops.send_ready = g_bp_look;
    bp_teardown(&r);
    TEST_ASSERT(premise, "premise: an OPEN client whose c2s holds >= 2 Twrites and a Tfsync more");
    TEST_ASSERT(ready, park ? "premise: room in c2s, and a sync writer asleep as the reader"
                            : "premise: c2s empty and no reader elected");
    TEST_ASSERT(g_bp_first_bare && g_bp_first_room, "premise: the sender's first look missed the room");
    TEST_ASSERT(g_bp_first_reader == park, "premise: with a reader elected, or with none");
    TEST_ASSERT(looks >= 3u, "it looked again, and once more before it built");
    TEST_ASSERT(arrived, "the frame reached c2s with no walk after the first look: the second saw the room");
    TEST_ASSERT(never_parked, "the sender never parked");
}

void test_9p_srvconn_transport_backpressured_send_wakes_on_room(void) {
    bp_park_leg(false, BP_DRAIN_RECV);
}

void test_9p_srvconn_transport_backpressured_send_wakes_on_room_blocking_drain(void) {
    bp_park_leg(false, BP_DRAIN_BLOCKING);
}

void test_9p_srvconn_transport_backpressured_send_wakes_on_room_nonblock_drain(void) {
    bp_park_leg(false, BP_DRAIN_NONBLOCK);
}

// Over a SrvConn the self-pump's reply hook rides poll_list, which every c2s
// drain walks too, so it would wake on a drain that skipped the room list:
// only the park legs, one per server read, witness those walks.
void test_9p_srvconn_transport_backpressured_send_wakes_on_room_self_pump(void) {
    bp_pump_leg(false, BP_DRAIN_RECV);
}

// An OPEN session's room wait takes no deadline (vote M70, #841): a lapse would
// abandon a shared session's in-flight ops. A deadline set on the conn after
// the handshake passes while the self-pumping sender waits for room; it waits
// on, the session live, and its frame reaches c2s once the server drains it.
#define BP_DEADLINE_NS (20ull * 1000ull * 1000ull)

void test_9p_srvconn_transport_backpressured_open_session_takes_no_deadline(void) {
    struct bp_rig r;
    bp_setup(&r, false);
    r.drain = BP_DRAIN_RECV;
    bool premise = bp_premise(&r);
    bool submitted = premise;
    for (u32 i = 0; submitted && i < r.fit; i++) submitted = bp_submit_write(&r);
    bool no_reader = submitted && bp_c2s_full(&r) && !fx_sc_client()->reader_active;
    u64 dl = 0;
    if (no_reader) {
        dl = timer_now_ns() + BP_DEADLINE_NS;
        srvconn_set_client_deadline(r.cn, dl);
    }
    bool spawned = no_reader && bp_spawn(&r);
    if (spawned)
        TEST_YIELD_UNTIL_SOFT(bp_all_asleep(&r) && fx_sc_client()->reader_active &&
                              fx_sc_client()->send_waiters == 1u);
    bool pumping = spawned && bp_all_asleep(&r) && bp_c2s_full(&r) &&
                   fx_sc_client()->reader_active && fx_sc_client()->send_waiters == 1u &&
                   g_bp_returned == 0u;
    u32 room_hooks = pumping ? bp_room_hooks(&r) : 0u;
    bool waited = false;
    if (pumping) {
        while (timer_now_ns() < dl + BP_QUIET_NS) sched();
        waited = bp_all_asleep(&r) && fx_sc_client()->reader_active && !fx_sc_client()->dead &&
                 bp_c2s_full(&r) && g_bp_returned == 0u;
    }
    // The replies the teardown answers are read with no deadline.
    if (r.cn) srvconn_set_client_deadline(r.cn, 0);
    bool arrived = waited && bp_drain_then_frame(&r);
    u32 nheld = g_bp_nheld;
    bp_teardown(&r);
    TEST_ASSERT(premise, "premise: an OPEN client whose c2s holds >= 2 Twrites and a Tfsync more");
    TEST_ASSERT(no_reader, "premise: c2s full of async Twrites and no reader elected");
    TEST_ASSERT(pumping, "premise: the sync writer asleep holding the reader role it took");
    TEST_EXPECT_EQ((u64)room_hooks, 1ull, "premise: its room hook waits on the room list");
    TEST_ASSERT(waited, "it slept on past the conn's deadline, the session live");
    TEST_EXPECT_EQ((u64)nheld, (u64)(r.fit + 1u),
        "every Twrite drained, and the back-pressured one");
    TEST_ASSERT(arrived, "its frame reached c2s once the server drained it");
}

// A sync op that waits for room holds no tag, so a reply on the tag it will take
// answers nobody (I-10): the pumping writer reads it, drops it and waits on, the
// session live. Once there is room its frame goes out on that tag and has an answer
// of its own. Applied to the writer, the first would end its write with the frame
// still to go out. The server guesses the lowest free tag, beside the async Twrites
// that fill c2s.
void test_9p_srvconn_transport_backpressured_guessed_reply_answers_nobody(void) {
    struct bp_rig r;
    bp_setup(&r, false);
    r.drain = BP_DRAIN_RECV;
    bool premise = bp_premise(&r);
    bool submitted = premise;
    for (u32 i = 0; submitted && i < r.fit; i++) submitted = bp_submit_write(&r);
    bool no_reader = submitted && bp_c2s_full(&r) && !fx_sc_client()->reader_active;
    bool spawned = no_reader && bp_spawn(&r);
    if (spawned)
        TEST_YIELD_UNTIL_SOFT(bp_all_asleep(&r) && fx_sc_client()->reader_active &&
                              fx_sc_client()->send_waiters == 1u);
    // c2s holds the async Twrites alone: the writer's frame is nowhere.
    bool pumping = spawned && bp_all_asleep(&r) && fx_sc_client()->reader_active &&
                   fx_sc_client()->send_waiters == 1u && g_bp_returned == 0u &&
                   bp_c2s_used(&r) == r.fit * r.frame;
    u32 owned = 0;
    bool holds = pumping && p9_session_next_sync_owned(&fx_sc_client()->session, &owned) != NULL;
    u64 held = p9_session_inflight(&fx_sc_client()->session);
    u32 tag = 0;
    struct p9_outstanding *e;
    while ((e = p9_session_entry(&fx_sc_client()->session, (u16)tag)) != NULL && e->active) tag++;
    bool dropped = false;
    if (pumping && e) {
        // An Rwrite for that tag, accepting the writer's count.
        u8 req[BP_PREFIX];
        for (u32 i = 0; i < BP_PREFIX; i++) req[i] = 0;
        for (u32 i = 0; i < 4u; i++) {
            req[i] = (u8)(r.frame >> (8u * i));
            req[P9_HDR_LEN + 4u + 8u + i] = (u8)(g_bp_count >> (8u * i));
        }
        req[4] = P9_TWRITE;
        req[5] = (u8)(tag & 0xffu);
        req[6] = (u8)(tag >> 8);
        bp_answer(&r, req);
        TEST_YIELD_UNTIL_SOFT(fx_sc_client()->demux_orphan == 1u && bp_all_asleep(&r) &&
                              fx_sc_client()->reader_active);
        dropped = fx_sc_client()->demux_orphan == 1u && bp_all_asleep(&r) &&
                  g_bp_returned == 0u && !fx_sc_client()->dead;
    }
    bool arrived = dropped && bp_drain_then_frame(&r);
    u16  took = arrived ? (u16)(g_bp_req[5] | ((u16)g_bp_req[6] << 8)) : P9_NOTAG;
    bp_teardown(&r);
    int  wrc = g_bp_rc[0];
    TEST_ASSERT(premise, "premise: an OPEN client whose c2s holds >= 2 Twrites and a Tfsync more");
    TEST_ASSERT(no_reader, "premise: c2s full of async Twrites and no reader elected");
    TEST_ASSERT(pumping, "premise: the sync writer asleep holding the reader role, its frame not in c2s");
    TEST_ASSERT(!holds, "it holds no tag");
    TEST_EXPECT_EQ(held, (u64)r.fit, "the async Twrites hold theirs");
    TEST_ASSERT(dropped, "a reply on the tag it will take is dropped, and it waits on");
    TEST_ASSERT(arrived, "its frame reached c2s once the server drained it");
    TEST_EXPECT_EQ((u64)took, (u64)tag, "premise: on the tag that was guessed");
    TEST_EXPECT_EQ(wrc, 0, "and its own answer completes it");
}

// The torn leg: the pump leg with a server that writes the first bytes of a reply and
// then reads c2s with the rest still to come. The reader takes what is there and waits
// for more of it OR for room. One that went on to the end of the frame would sleep in
// the transport with its room there, and here for ever, since the rest of the reply
// comes only after its frame (ARCH 21.13 part 3).
#define BP_TORN 5u   // inside the header

static bool bp_s2c_empty(const struct bp_rig *r) {
    if (r->pipe) return (r->rrd->dev->poll(r->rrd, POLLIN, NULL) & POLLIN) == 0;
    spin_lock(&r->cn->s2c.lock);
    bool empty = r->cn->s2c.count == 0;
    spin_unlock(&r->cn->s2c.lock);
    return empty;
}

static void bp_torn_leg(bool pipe) {
    struct bp_rig r;
    bp_setup(&r, pipe);
    r.drain = BP_DRAIN_RECV;
    bool premise = bp_premise(&r);
    bool submitted = premise;
    for (u32 i = 0; submitted && i < r.fit; i++) submitted = bp_submit_write(&r);
    submitted = submitted && bp_take_held(&r) && bp_submit_write(&r);
    bool no_reader = submitted && bp_c2s_full(&r) && !fx_sc_client()->reader_active;
    bool spawned = no_reader && bp_spawn(&r);
    if (spawned)
        TEST_YIELD_UNTIL_SOFT(bp_all_asleep(&r) && fx_sc_client()->reader_active &&
                              fx_sc_client()->send_waiters == 1u);
    bool pumping = spawned && bp_all_asleep(&r) && bp_c2s_full(&r) &&
                   fx_sc_client()->reader_active && g_bp_returned == 0u;
    u8  resp[64];
    int rl = pumping ? canonical_responder(NULL, g_bp_held[0], BP_PREFIX, resp, sizeof(resp)) : 0;
    bool torn = pumping && rl > (int)BP_TORN;
    if (torn) {
        bp_reply(&r, resp, (int)BP_TORN);
        TEST_YIELD_UNTIL_SOFT(bp_s2c_empty(&r) && bp_all_asleep(&r));
        torn = bp_s2c_empty(&r) && bp_all_asleep(&r) && bp_c2s_full(&r) &&
               !g_bp_async[0].done && g_bp_returned == 0u;
    }
    bool arrived = torn && bp_drain_then_frame(&r);
    bool early = g_bp_async[0].done;
    if (torn) {
        bp_reply(&r, resp + BP_TORN, rl - (int)BP_TORN);
        g_bp_nanswered = 1;
        TEST_YIELD_UNTIL_SOFT(g_bp_async[0].done);
    }
    bool whole = torn && !early && g_bp_async[0].done && !fx_sc_client()->dead;
    s32  status = g_bp_async[0].status;
    bp_teardown(&r);
    TEST_ASSERT(premise, "premise: an OPEN client whose c2s holds >= 2 Twrites and a Tfsync more");
    TEST_ASSERT(no_reader, "premise: c2s full of async Twrites, one held off it, and no reader elected");
    TEST_ASSERT(pumping, "premise: the sync writer asleep holding the reader role it took");
    TEST_ASSERT(torn, "premise: it took the first bytes of a reply, and sleeps");
    TEST_ASSERT(arrived, "its frame reached c2s once the server drained it, the reply still torn");
    TEST_ASSERT(whole, "the rest of the reply completes the op it answers, the session live");
    TEST_ASSERT(status >= 0, "with its own answer");
}

// What another thread gives back makes no room, so a waiter that reads and lacks room
// sleeps through it: its leaving would wake every parked sender once more, for each
// walk and clunk another program sends. A second sender, parked beside it, hears the
// signal and parks again: that shows the walk of the list has been and gone. A reader
// that left has signalled too. Then room wakes it (ARCH 21.13 part 3).
void test_9p_srvconn_transport_progress_leaves_a_reader_that_lacks_room(void) {
    struct bp_rig r;
    bp_setup(&r, false);
    r.drain = BP_DRAIN_RECV;
    struct p9_client *c = fx_sc_client();
    bool premise = bp_premise(&r);
    bool submitted = premise;
    for (u32 i = 0; submitted && i < r.fit; i++) submitted = bp_submit_write(&r);
    bool no_reader = submitted && bp_c2s_full(&r) && !c->reader_active;
    bool spawned = no_reader && bp_spawn(&r);
    if (spawned)
        TEST_YIELD_UNTIL_SOFT(bp_all_asleep(&r) && c->reader_active && c->send_waiters == 1u);
    bool pumping = spawned && bp_all_asleep(&r) && c->reader_active && c->send_waiters == 1u;
    bool second = pumping && bp_spawn(&r);
    if (second) TEST_YIELD_UNTIL_SOFT(bp_all_asleep(&r) && c->send_waiters == 2u);
    bool both = second && bp_all_asleep(&r) && bp_c2s_full(&r) && c->send_waiters == 2u &&
                g_bp_returned == 0u;
    struct p9_walk_hold h = { .fid = P9_NOFID };
    bool held = both && p9_client_walk_hold(c, &h) == 0;
    u64 progress = c->send_progress, parks = c->send_parks;
    if (held) {
        p9_client_walk_unhold(c, &h);
        TEST_YIELD_UNTIL_SOFT(c->send_parks > parks && bp_all_asleep(&r));
    }
    bool heard = held && c->send_parks > parks && bp_all_asleep(&r) && c->reader_active &&
                 c->send_waiters == 2u && bp_c2s_full(&r);
    u64 signals = c->send_progress - progress;
    bool arrived = heard && bp_drain_then_frame(&r);
    bp_teardown(&r);
    TEST_ASSERT(premise, "premise: an OPEN client whose c2s holds >= 2 Twrites and a Tfsync more");
    TEST_ASSERT(no_reader, "premise: c2s full of async Twrites, and no reader elected");
    TEST_ASSERT(pumping, "premise: a sync writer asleep holding the reader role it took");
    TEST_ASSERT(both, "premise: and one parked behind it");
    TEST_ASSERT(held, "premise: a fid slot held, to be given back");
    TEST_ASSERT(heard, "the parked one woke at the slot given back, and parked again");
    TEST_EXPECT_EQ(signals, 1ull, "the reader slept on: nobody signalled but who gave the slot back");
    TEST_ASSERT(arrived, "room wakes them: a frame of theirs reached c2s once the server drained it");
}

void test_9p_srvconn_transport_room_wakes_a_reader_inside_a_frame(void) {
    bp_torn_leg(false);
}

void test_spoor_transport_room_wakes_a_reader_inside_a_frame(void) {
    bp_torn_leg(true);
}

void test_9p_srvconn_transport_backpressured_send_wakes_on_room_observe_park(void) {
    bp_observe_leg(false, true);
}

void test_9p_srvconn_transport_backpressured_send_wakes_on_room_observe_pump(void) {
    bp_observe_leg(false, false);
}

void test_spoor_transport_backpressured_send_wakes_on_room(void) {
    bp_park_leg(true, BP_DRAIN_RECV);
}

void test_spoor_transport_backpressured_send_wakes_on_room_self_pump(void) {
    bp_pump_leg(true, BP_DRAIN_RECV);
}

void test_spoor_transport_backpressured_send_wakes_on_room_observe_park(void) {
    bp_observe_leg(true, true);
}

void test_spoor_transport_backpressured_send_wakes_on_room_observe_pump(void) {
    bp_observe_leg(true, false);
}

// A death while the self-pump sleeps, with no drain and no reply. The pump's
// hooks are a reply hook on the rx ring's wait list and a room hook on the tx
// ring's room list, and it is on the client's list of waiting senders;
// p9_client_mark_devgone hangs the tx up, whose walk of the room list wakes it,
// and walks the senders. It must return, its write failed, c2s as it was.
void test_spoor_transport_backpressured_self_pump_ends_at_a_death(void) {
    struct bp_rig r;
    bp_setup(&r, true);
    bool premise = bp_premise(&r);
    bool submitted = premise;
    for (u32 i = 0; submitted && i < r.fit; i++) submitted = bp_submit_write(&r);
    bool no_reader = submitted && bp_c2s_full(&r) && !fx_sc_client()->reader_active;
    bool spawned = no_reader && bp_spawn(&r);
    if (spawned)
        TEST_YIELD_UNTIL_SOFT(bp_all_asleep(&r) && fx_sc_client()->reader_active &&
                              fx_sc_client()->send_waiters == 1u);
    bool pumping = spawned && bp_all_asleep(&r) && bp_c2s_full(&r) &&
                   fx_sc_client()->reader_active && fx_sc_client()->send_waiters == 1u &&
                   g_bp_returned == 0u;
    u32 room_hooks = pumping ? bp_room_hooks(&r) : 0u;
    u32 used = pumping ? bp_c2s_used(&r) : 0u;
    bool ended = false;
    int rc = 0;
    u32 used_after = ~0u;
    if (pumping) {
        p9_client_mark_devgone(fx_sc_client());
        TEST_YIELD_UNTIL_SOFT(g_bp_returned >= 1u);
        ended = g_bp_returned == 1u;
        rc = g_bp_rc[0];
        used_after = bp_c2s_used(&r);
    }
    bp_teardown(&r);
    TEST_ASSERT(premise, "premise: an OPEN client whose c2s holds >= 2 Twrites and a Tfsync more");
    TEST_ASSERT(no_reader, "premise: c2s full of async Twrites, and no reader elected");
    TEST_ASSERT(pumping, "premise: the sync writer asleep holding the reader role it took");
    TEST_EXPECT_EQ((u64)room_hooks, 1ull, "premise: the self-pump's room hook waits on the room list");
    TEST_ASSERT(ended, "the session's death ended the self-pump, with no drain and no reply");
    TEST_ASSERT(rc < 0, "its write failed");
    TEST_EXPECT_EQ(used_after, used, "c2s as it was: nothing drained, nothing more sent");
}

// A pipe server that stops reading -- closes its read end of c2s, holding s2c
// -- frees no room and sends no reply, but the next write fails at once
// (read_eof): the close walks the room list, so the parked sender retries,
// fails, and the session dies, releasing the writers waiting for replies. RED
// before M65 (the park waited for progress alone) and without the close's room
// walk. Then the server closes s2c too, as one that exits does, so the reader
// reads EOF.
void test_spoor_transport_backpressured_send_fails_once_the_server_stops_reading(void) {
    struct bp_rig r;
    bp_setup(&r, true);
    bool premise = bp_premise(&r);
    bool spawned = premise;
    for (u32 i = 0; spawned && i < r.fit + 1u; i++) spawned = bp_spawn(&r);
    if (spawned)
        TEST_YIELD_UNTIL_SOFT(bp_all_asleep(&r) && bp_c2s_full(&r) &&
                              fx_sc_client()->reader_active && fx_sc_client()->send_waiters == 1u);
    bool parked = spawned && bp_all_asleep(&r) && bp_c2s_full(&r) &&
                  fx_sc_client()->reader_active && fx_sc_client()->send_waiters == 1u &&
                  g_bp_returned == 0u;
    bool failed = false;
    if (parked) {
        spoor_clunk(r.trd);
        r.trd = NULL;
        // Every writer but the reader, blocked in its recv on s2c.
        TEST_YIELD_UNTIL_SOFT(g_bp_returned >= r.fit);
        u32 errs = 0;
        for (u32 i = 0; i < r.nthreads; i++)
            if (g_bp_rc[i] < 0) errs++;
        failed = g_bp_returned >= r.fit && errs == g_bp_returned && fx_sc_client()->dead;
    }
    if (r.rwr) { spoor_clunk(r.rwr); r.rwr = NULL; }
    bp_teardown(&r);
    TEST_ASSERT(premise, "premise: an OPEN client whose c2s holds >= 2 Twrites and a Tfsync more");
    TEST_ASSERT(spawned, "premise: one writer thread per Twrite c2s holds, and one more");
    TEST_ASSERT(parked, "premise: c2s full, every writer asleep, one the reader, one parked for progress");
    TEST_ASSERT(failed, "the parked sender failed once the server closed its read end, and the session died");
}

// A pipe holds one frame of its mount's message size and no more, and a request asks
// for more room than it takes, though never for more than that size. So the longest
// write waits until the pipe is empty, and then goes. One that asked for 105 bytes
// more, as every other request does, would wait for ever.
void test_spoor_transport_longest_write_waits_for_an_empty_pipe(void) {
    struct bp_rig r;
    bp_setup(&r, true);
    bool premise = bp_premise(&r) && r.cap == BP_PIPE_MSIZE;
    g_bp_count = SRVCONN_MSIZE;                  // the client clamps it to the message size
    struct bp_async *a = &g_bp_async[0];
    a->status = 0x7fffffff;
    a->rpc.on_complete = bp_async_complete;
    g_bp_fsync_fid = 0;
    bool small = premise && p9_client_submit_async(fx_sc_client(), &a->rpc, sc_build_fsync,
                                                   &g_bp_fsync_fid) == 0;
    if (small) r.nasync = 1;
    bool spawned = small && bp_spawn(&r);
    if (spawned) TEST_YIELD_UNTIL_SOFT(bp_all_asleep(&r) && fx_sc_client()->reader_active);
    bool waits = spawned && bp_all_asleep(&r) && bp_c2s_used(&r) == 15u && g_bp_returned == 0u;
    int  first = waits ? bp_take_request(&r, g_bp_req, SRVCONN_MSIZE) : -1;
    if (first == 15) bp_answer(&r, g_bp_req);
    int  len = first == 15 ? bp_take_request(&r, g_bp_req, SRVCONN_MSIZE) : -1;
    if (len > 0) bp_answer(&r, g_bp_req);
    if (len > 0) TEST_YIELD_UNTIL_SOFT(g_bp_returned == 1u);
    bool returned = g_bp_returned == 1u;
    int  wrc = g_bp_rc[0];
    bp_teardown(&r);
    TEST_ASSERT(premise, "premise: an OPEN client over a pipe of its message size");
    TEST_ASSERT(small && waits, "with 15 bytes in the pipe the longest write waits");
    TEST_EXPECT_EQ(len, (int)BP_PIPE_MSIZE, "with none it goes out, as long as the pipe");
    TEST_ASSERT(returned && wrc == 0, "and is answered");
}

// =============================================================================
// 9p_srvconn_transport.pts_slave_spoor_classifies_t (H-4d-2a; the H-arc
// round-1 C-F2). The SYS_FD_DEVCLASS 't' arm's unit POSITIVE: test_devdev's
// arms are all negatives (cons 'c', null 'd', devsrv 's' -- never 't'), so a
// regression answering '9' for a real slave passed every unit assertion and
// was caught only by the ls-gfx-session E2E (a tile shell's armed line). This
// composes the two fixtures that already exist -- the pts registry over a
// real SrvConn (test_pts) and an OPEN dev9p client over the same conn (the
// devgone test's handshake) -- into a dev9p Spoor whose (conn, qid) the
// registry knows, and walks every arm one variable apart: the slave 't', the
// master '9', an unbound qid '9', and the slave again after pts_free '9'
// (the stale-pts fail-closed arm).
// =============================================================================

void test_9p_srvconn_transport_pts_slave_spoor_classifies_t(void) {
    srv_registry_reset();

    struct Proc *server = NULL, *client = NULL;
    int svc_h = -1, conn_h = -1;
    struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
    TEST_ASSERT(cn != NULL, "open_byte_mode_pair");

    // The registry half, as ptyfs does it: the server mints a pts on THIS
    // conn (the master qid) and binds the slave qid at the slave's open.
    const u64 master_qid = 7, slave_qid = 8, other_qid = 999;
    s64 id = pts_mint(server, cn, master_qid);
    TEST_ASSERT(id > 0, "pts_mint on the real conn");
    TEST_EXPECT_EQ(pts_bind_slave(server, cn, slave_qid, (u64)id), 0, "slave bind");

    // The Spoor half: an OPEN kernel 9P client over the SAME conn, and a
    // dev9p Spoor on it (the test-path constructor: fid not owned, so its
    // clunk sends no RPC).
    struct p9_srvconn_transport st;
    struct p9_transport_ops ops;
    TEST_EXPECT_EQ(sc_open_handshaked(cn, &st, &ops), 0,
        "handshake -> OPEN over the real srvconn");
    struct Spoor *sp = dev9p_attach_client(fx_sc_client(), /*root_fid=*/0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    TEST_EXPECT_EQ((long)sp->dc, (long)DEV9P_DC, "a dev9p Spoor carries '9'");
    TEST_EXPECT_EQ((long)spoor_devclass(sp), (long)'9',
        "the attach root (qid 0, never a pts) is a plain 9P file");

    // The positive: the registered SLAVE qid on the bound conn answers 't'.
    sp->qid.path = slave_qid;
    TEST_EXPECT_EQ((long)spoor_devclass(sp), (long)'t',
        "a registered pts SLAVE answers 't'");
    // One variable apart, each: the master; an unbound qid on the same conn.
    sp->qid.path = master_qid;
    TEST_EXPECT_EQ((long)spoor_devclass(sp), (long)'9',
        "the pts MASTER stays '9' (writing it is typing, not printing)");
    sp->qid.path = other_qid;
    TEST_EXPECT_EQ((long)spoor_devclass(sp), (long)'9',
        "an unbound qid on the same conn is '9'");
    // The stale-pts arm: free the pts and the slave qid falls closed again.
    sp->qid.path = slave_qid;
    TEST_EXPECT_EQ(pts_free(server, (u64)id), 0, "pts_free");
    TEST_EXPECT_EQ((long)spoor_devclass(sp), (long)'9',
        "a freed pts's slave qid answers '9' (fail closed, no stale 't')");

    spoor_clunk(sp);                     // fid_owned=false: no Tclunk RPC
    p9_client_destroy(fx_sc_client());
    (void)ops.close(ops.ctx);            // teardown (idempotent) + drop adapter ref
    p9_srvconn_transport_destroy(&st);
    cleanup_byte_mode_pair(server, client, conn_h);
}

// =============================================================================
// 9p_srvconn_transport.weft_maps_the_servers_share -- SYS_WEFT_MAP claims a share
// only for the Proc that made it, or for the seat's compositor what the seat
// service made. Through the real attach, a real Rweft and the syscall's body.
// In every leg the session's server names a live share's id; the legs differ in
// who registered the share and in who holds the seat, and in nothing else.
// =============================================================================

enum wc_seat {
    WC_NO_SEAT,
    WC_SERVER_RELAYS,        // the server is the compositor, the sharer the service
    WC_SERVER_IS_SERVICE,    // the server is the service, the sharer the compositor
    WC_SHARER_UNSEATED,      // the server is the compositor of another service
    WC_SERVER_UNSEATED,      // the sharer is the service, of another compositor
};

enum wc_end {
    WC_UNMAPS,               // the client unmaps it, asks again, and closes the file
    WC_CLOSES,               // it closes the file
    WC_ANOTHER_CLOSES,       // another Proc makes the last close
};

struct wc_seen {
    bool ready;              // a live share's id was in the session's Rweft
    s64  va, again;          // SYS_WEFT_MAP, and again if it mapped
    s64  after;              // and when the client has unmapped it
    int  pins;               // the share's Burrow after the first
    bool kept;               // the sharer's own claim still finds it
    bool stands;             // the client has it still, with the file closed
    bool freed;
};

static struct wc_seen wc_map_until(bool server_shares, enum wc_seat seat, rights_t rights,
                                   bool confined, enum wc_end end) {
    struct wc_seen r = { false, 0, 0, 0, 0, false, false, false };
    srv_registry_reset();
    proc_test_seat_reset();
    struct Proc *server = NULL, *client = NULL;
    struct Proc *other = make_test_proc(), *third = make_test_proc();
    int svc_h = -1, conn_h = -1;
    struct SrvConn *cn = open_byte_mode_pair(&server, &client, &svc_h, &conn_h);
    struct Burrow *v = burrow_create_anon(PAGE_SIZE, false);
    u64 freed0 = burrow_total_destroyed();
    if (cn && other && third && v) {
        struct Proc *sharer  = server_shares ? server : other;
        struct Proc *service = seat == WC_SERVER_IS_SERVICE ? server
                             : seat == WC_SHARER_UNSEATED ? third : other;
        struct Proc *compositor = seat == WC_SERVER_IS_SERVICE ? other
                                : seat == WC_SERVER_UNSEATED ? third : server;
        bool seated = seat == WC_NO_SEAT ||
                      (proc_set_seat_service(service) == 0 && proc_set_seat_client(compositor) == 0);
        struct p9_weft_geom geom = { weft_share_register(sharer, v), (u32)PAGE_SIZE, 8 };
        struct Spoor *root = NULL;
        int err = 0;
        if (seated && geom.share_id != 0 &&
            sc_stage_reply(cn, P9_TVERSION, P9_NOTAG) == 0 &&
            sc_stage_reply(cn, P9_TATTACH, 0) == 0)
            root = srvconn_attach_dev9p_root(cn, NULL, 0, client, 0, &err);
        int root_h = root ? handle_alloc(client, KOBJ_SPOOR, rights, root) : -1;
        if (confined && !client->territory) client->territory = territory_alloc();
        if (confined) proc_confine(client);
        u8 rweft[64];
        int n = p9_build_rweft(rweft, sizeof(rweft), 0, &geom);   // tag 0: the only op
        r.ready = root_h >= 0 && n > 0 && srvconn_server_send(cn, rweft, n) == (long)n;
        if (r.ready) {
            r.va = sys_weft_map_for_proc(client, (hidx_t)root_h, 0);
            r.pins = burrow_handle_count(v);
            if (r.va > 0) r.again = sys_weft_map_for_proc(client, (hidx_t)root_h, 0);
            if (r.va > 0 && end == WC_UNMAPS && sys_burrow_detach_for_proc(client, (u64)r.va, PAGE_SIZE) == 0)
                r.after = sys_weft_map_for_proc(client, (hidx_t)root_h, 0);
        }
        struct Burrow *left = weft_share_claim_from(geom.share_id, proc_stripes(sharer), NULL);
        r.kept = left == v;
        if (left) burrow_unref(left);
        srvconn_teardown(cn);          // the root's Tclunk then fails fast
        if (root_h >= 0 && end == WC_CLOSES) {
            struct test_lent l = test_lend(client);
            handle_close(client, (hidx_t)root_h);
            test_back(l);
        } else if (root_h >= 0) {
            handle_close(client, (hidx_t)root_h);
        } else if (root) {
            spoor_clunk(root);
        }
        r.stands = r.va > 0 && vma_lookup(client, (u64)r.va) != NULL;
    }
    proc_test_seat_reset();
    if (cn) cleanup_byte_mode_pair(server, client, conn_h);
    drop_test_proc(other);
    drop_test_proc(third);
    if (v) burrow_unref(v);
    r.freed = burrow_total_destroyed() == freed0 + 1;
    return r;
}

static struct wc_seen wc_map_as(bool server_shares, enum wc_seat seat, rights_t rights,
                                bool confined) {
    return wc_map_until(server_shares, seat, rights, confined, WC_UNMAPS);
}

static struct wc_seen wc_map(bool server_shares, enum wc_seat seat) {
    return wc_map_as(server_shares, seat, RIGHT_READ | RIGHT_WRITE, false);
}

// Two references while it is mapped, the test's and the binding's; two while it
// is refused, the test's and the registry's.
#define WC_MAPS(leg, what) do {                                                  \
    struct wc_seen w_ = (leg);                                                   \
    TEST_ASSERT(w_.ready, "premise, a live share is offered: " what);            \
    TEST_ASSERT(w_.va > 0, "maps: " what);                                       \
    TEST_EXPECT_EQ(w_.again, w_.va, "a second call answers the same address: " what); \
    TEST_EXPECT_EQ(w_.after, -1, "and none when it is unmapped: " what);         \
    TEST_EXPECT_EQ(w_.pins, 2, "the binding holds the share's pin: " what);      \
    TEST_ASSERT(!w_.kept, "the claim consumed the share: " what);                \
    TEST_ASSERT(w_.freed, "nothing is left of it: " what);                       \
} while (0)
#define WC_REFUSED(leg, what) WC_REFUSED_WITH(leg, -1, what)
#define WC_REFUSED_WITH(leg, errno_, what) do {                                  \
    struct wc_seen w_ = (leg);                                                   \
    TEST_ASSERT(w_.ready, "premise, a live share is offered: " what);            \
    TEST_EXPECT_EQ(w_.va, (errno_), "refused: " what);                           \
    TEST_EXPECT_EQ(w_.pins, 2, "the registry still holds the pin: " what);       \
    TEST_ASSERT(w_.kept, "the share is still its sharer's: " what);              \
    TEST_ASSERT(w_.freed, "nothing is left of it: " what);                       \
} while (0)

void test_9p_srvconn_transport_weft_maps_the_servers_share(void) {
    WC_MAPS(wc_map(true, WC_NO_SEAT), "the server's own share");
    WC_REFUSED(wc_map(false, WC_NO_SEAT), "another program's share");
    WC_MAPS(wc_map(false, WC_SERVER_RELAYS), "the seat service's, through its compositor");
    WC_REFUSED(wc_map(false, WC_SERVER_IS_SERVICE), "the compositor's, through the seat service");
    WC_REFUSED(wc_map(false, WC_SHARER_UNSEATED), "a third program's, through the compositor");
    WC_REFUSED(wc_map(false, WC_SERVER_UNSEATED), "the seat service's, through any other server");
}

// The mapping can be written. The programs that draw open its file for reading, so it asks
// no right of them; a confined one may do no more with a file than its rights say.
void test_9p_srvconn_transport_weft_map_of_a_confined(void) {
    WC_MAPS(wc_map_as(true, WC_NO_SEAT, RIGHT_READ, false), "opened for reading, to a plain Proc");
    WC_REFUSED_WITH(wc_map_as(true, WC_NO_SEAT, RIGHT_READ, true), -T_E_ACCES,
                    "opened for reading, to a confined one");
    WC_REFUSED_WITH(wc_map_as(true, WC_NO_SEAT, RIGHT_WRITE, true), -T_E_ACCES,
                    "opened for writing, to a confined one");
    WC_MAPS(wc_map_as(true, WC_NO_SEAT, RIGHT_READ | RIGHT_WRITE, true),
            "opened for both, to a confined one");
}

// The last close of the file takes the mapping out when the Proc that mapped it makes that close.
// Another's leaves it to the space it is in.
void test_9p_srvconn_transport_weft_goes_with_the_close(void) {
    for (u32 another = 0; another < 2u; another++) {
        struct wc_seen w = wc_map_until(true, WC_NO_SEAT, RIGHT_READ | RIGHT_WRITE, false,
                                        another ? WC_ANOTHER_CLOSES : WC_CLOSES);
        TEST_ASSERT(w.ready && w.va > 0 && w.again == w.va, "premise, a file of a live share, mapped");
        TEST_EXPECT_EQ(w.stands, another != 0u, "it is mapped after the close only if another Proc's was the last");
        TEST_ASSERT(w.freed, "and nothing is left of it with the space gone");
    }
}

// =============================================================================
// 9p_srvconn_transport.cape_attach -- the identity cape (IDENTITY-DESIGN 3.2)
// through srvconn_attach_dev9p_root, the helper both /srv attach paths share.
// A conn from a DMSRVCAPE service capes the attach, and nothing else does. The
// helper validates its own word (audit F5), so the cape bit is REFUSED here
// rather than merely ignored, and SYS_ATTACH_9P_SRV refuses it a second time
// (cape_attach_srv, a separate test so that a failure in one half cannot hide
// the other's). That leaves {0, LOOSE} as the whole admissible domain, and both
// members are asserted not to cape -- so "no flag word capes a /srv session" is
// covered over the entire domain rather than sampled. A caped Tattach names no
// user. The control leg (plain service, no flag) asserts the attacher's
// principal and leaves the session uncaped. Replies are pre-staged.
// =============================================================================

static u32 sc_le32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

// The n_uname of the Tattach the client sent (the c2s ring holds Tversion, then
// Tattach); a 0xBADx sentinel when the frames are not there.
static u32 sc_sent_n_uname(struct SrvConn *cn) {
    u8 buf[256];
    long n = srvconn_server_recv(cn, buf, (long)sizeof(buf));
    if (n < (long)P9_HDR_LEN) return 0xBAD0u;
    u32 vsz = sc_le32(buf);
    if ((long)vsz + (long)P9_HDR_LEN + 12 > n) return 0xBAD1u;
    const u8 *t = buf + vsz;
    if (t[4] != P9_TATTACH) return 0xBAD2u;
    size_t o = P9_HDR_LEN + 8;                          // fid, afid
    o += 2 + ((u32)t[o] | ((u32)t[o + 1] << 8));        // uname
    if ((long)(vsz + o + 2) > n) return 0xBAD3u;
    o += 2 + ((u32)t[o] | ((u32)t[o + 1] << 8));        // aname
    if ((long)(vsz + o + 4) > n) return 0xBAD4u;
    return sc_le32(t + o);
}

// A refusal must be distinguishable from a fixture that never reached the call:
// `attached == false` alone is satisfied by an unopenable pair, so the err the
// helper returned is carried out too, and SC_ERR_UNSET means the call never ran.
enum { SC_ERR_UNSET = 0x7F };

struct sc_cape_seen {
    bool attached, cape, loose, remote;
    u32  uid, gid, n_uname;
    int  err;
    bool origin, origin_is_conn_name;   // the root's /proc/<pid>/ns name
    char origin_dc;
    bool pooled;                 // its cache and its tables are user memory
    u32  cost, left;             // pages the pool counts for it: open, and closed (the syscall fixture)
};
static u32 g_sc_principal = 0x1234u;

static struct sc_cape_seen sc_decl_attach(bool service_cape, bool service_remote, u32 flags) {
    struct sc_cape_seen r = { false, false, false, false, 0, 0, 0, SC_ERR_UNSET, false, false, 0, false, 0, 0 };
    srv_registry_reset();
    struct Proc *server = NULL, *client = NULL;
    int svc_h = -1, conn_h = -1;
    struct SrvConn *cn = open_byte_mode_pair_decl(&server, &client, &svc_h, &conn_h,
                                                  service_cape, service_remote);
    if (!cn) return r;
    client->principal_id = 0x1234u;
    client->primary_gid  = 0x5678u;
    if (sc_stage_reply(cn, P9_TVERSION, P9_NOTAG) == 0 &&
        sc_stage_reply(cn, P9_TATTACH, 0) == 0) {
        int err = 0;
        struct Spoor *root = srvconn_attach_dev9p_root(cn, NULL, 0, client, flags, &err);
        r.err = err;
        if (root) {
            struct dev9p_priv *rp = dev9p_priv_of(root);
            r.attached = rp != NULL;
            if (rp) {
                r.cape   = rp->client->cape;
                r.loose  = rp->client->loose;
                r.remote = rp->client->remote;
                r.uid    = rp->client->cape_uid;
                r.gid    = rp->client->cape_gid;
            }
            r.n_uname = sc_sent_n_uname(cn);
            srvconn_teardown(cn);      // the root's Tclunk then fails fast
            spoor_clunk(root);
        }
    }
    cleanup_byte_mode_pair(server, client, conn_h);
    return r;
}

static struct sc_cape_seen sc_cape_attach(bool service_cape, u32 flags) {
    return sc_decl_attach(service_cape, false, flags);
}

// An attach over a raw 9P-mode conn marked by hand. A cape mark capes nothing:
// the /srv post refuses DMSRVCAPE without DMSRVBYTE, so no service mints such a
// conn, and this pins the helper's own byte-mode gate. A remote mark does take:
// a 9P-mode service may be declared remote, and the label grants nothing.
// `attached` stays false unless every requested mark took, so no leg can pass
// on an unmarked conn.
static struct sc_cape_seen sc_attach_marked_9p_conn(bool mark_cape, bool mark_remote) {
    struct sc_cape_seen r = { false, false, false, false, 0, 0, 0, SC_ERR_UNSET, false, false, 0, false, 0, 0 };
    struct Proc *client = make_test_proc();
    if (!client) return r;
    client->principal_id = 0x1234u;
    client->primary_gid  = 0x5678u;
    struct SrvConn *cn = srvconn_create(0, client->pid, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    if (cn) {
        if (mark_cape)   srvconn_set_cape(cn);
        if (mark_remote) srvconn_set_remote(cn);
        if (srvconn_cape(cn) == mark_cape && srvconn_remote(cn) == mark_remote &&
            sc_stage_reply(cn, P9_TVERSION, P9_NOTAG) == 0 &&
            sc_stage_reply(cn, P9_TATTACH, 0) == 0) {
            int err = 0;
            struct Spoor *root = srvconn_attach_dev9p_root(cn, NULL, 0, client, 0, &err);
            if (root) {
                struct dev9p_priv *rp = dev9p_priv_of(root);
                r.attached = rp != NULL;
                if (rp) {
                    r.cape   = rp->client->cape;
                    r.remote = rp->client->remote;
                }
                r.n_uname = sc_sent_n_uname(cn);
                srvconn_teardown(cn);
                spoor_clunk(root);
            }
        }
        srvconn_unref(cn);
    }
    drop_test_proc(client);
    return r;
}

// A second attach on a conn the kernel already took is refused (bare -1)
// before it writes a byte or the deadline: two kernel clients on one session
// would share its tag space and its server's fid table, and the second
// Tversion abandons the first mount's fids. The first mount is left as it was, and
// its attacher pays for the one session.
void test_9p_srvconn_transport_second_attach_refused(void) {
    struct Proc *client = make_test_proc();
    struct MemoryAccount *mine = account_child(account_root());
    TEST_ASSERT(client != NULL && mine != NULL, "premise: proc and account");
    client->principal_id = 4242u;
    test_proc_adopt(client, mine);
    u64 paid = 0, paid2 = 1;
    struct SrvConn *cn = srvconn_create(0, client->pid, PRINCIPAL_INVALID, false, 0,
                                        PRINCIPAL_INVALID, SRVCONN_MSIZE);
    bool staged = cn && sc_stage_reply(cn, P9_TVERSION, P9_NOTAG) == 0 &&
                  sc_stage_reply(cn, P9_TATTACH, 0) == 0;
    int err1 = 0, err2 = 99;
    struct Spoor *root1 = staged ? srvconn_attach_dev9p_root(cn, NULL, 0, client, 0, &err1) : NULL;
    struct Spoor *root2 = NULL;
    u64 produced = 0, produced2 = 1, deadline = 0, deadline2 = 1;
    int ref = 0, ref2 = -1;
    bool live = false, c1_live = false;
    if (root1) {
        paid = account_used(mine, CLASS_META);
        produced = cn->c2s.produced;
        deadline = cn->client_deadline_ns;
        ref = __atomic_load_n(&cn->ref, __ATOMIC_RELAXED);
        root2 = srvconn_attach_dev9p_root(cn, NULL, 0, client, 0, &err2);
        paid2 = account_used(mine, CLASS_META);
        produced2 = cn->c2s.produced;
        deadline2 = cn->client_deadline_ns;
        ref2 = __atomic_load_n(&cn->ref, __ATOMIC_RELAXED);
        live = srvconn_is_live(cn);
        struct dev9p_priv *rp = dev9p_priv_of(root1);
        c1_live = rp && rp->client && !rp->client->dead;
    }
    if (root2) spoor_clunk(root2);
    if (cn) srvconn_teardown(cn);
    if (root1) spoor_clunk(root1);
    if (cn) srvconn_unref(cn);
    drop_test_proc(client);
    const u64 owed = account_used(mine, CLASS_META);
    account_unref(mine);
    TEST_ASSERT(staged, "premise: srvconn_create, Rversion and Rattach staged");
    TEST_ASSERT(root1 != NULL, "premise: the first attach");
    TEST_ASSERT(paid > 0, "which its attacher pays for");
    TEST_ASSERT(root2 == NULL, "the second attach on the taken conn was refused");
    TEST_EXPECT_EQ(paid2, paid, "and paid for by nobody");
    TEST_EXPECT_EQ(owed, 0ull, "with the first mount gone nothing is owed");
    TEST_EXPECT_EQ(err2, 0, "with no errno: the bare -1");
    TEST_EXPECT_EQ(produced2, produced, "before it wrote a byte to c2s");
    TEST_EXPECT_EQ(deadline2, deadline, "or the deadline");
    TEST_EXPECT_EQ(ref2, ref, "and it dropped its adapter's reference");
    TEST_ASSERT(live && c1_live, "the first mount's conn and client live on");
}

// The handshake's wait for room ends at its deadline (vote M70). A
// server that answers Tversion before it reads c2s and then goes quiet: here
// Rversion is staged, and c2s holds an EL0 client's bytes from before the
// take, leaving room for the Tversion and not the Tattach, which waits for
// room. That wait ends at the deadline: the attach fails -EIO and tears the
// conn down, as a slow Rversion does. A wait still going HS_SLACK_NS past the
// deadline is ended by the test's teardown, which answers the same -EIO, so
// the verdict is that the attach returned before that rescue.
#define HS_ROOM_LEFT  8u    // c2s's room once the Tversion is in: under a Tattach
#define HS_SLACK_NS   TEST_YIELD_BUDGET_NS

static struct SrvConn *volatile g_hs_cn;
static struct Proc    *volatile g_hs_who;
static volatile u32            g_hs_ran;
static volatile int            g_hs_err;
static volatile u64            g_hs_t0, g_hs_t1;
static struct Spoor   *volatile g_hs_root;
static volatile bool           g_hs_exited;
static u8                      g_hs_fill[512];
static struct p9_session *fx_hs_session(void) {
    static void *slot;
    return test_fixture(&slot, sizeof(struct p9_session));
}

static void hs_attacher(void) {
    int err = 0x7BAD;
    g_hs_t0 = timer_now_ns();
    __atomic_store_n(&g_hs_ran, 1u, __ATOMIC_RELEASE);
    struct Spoor *root = srvconn_attach_dev9p_root(g_hs_cn, NULL, 0, g_hs_who, 0, &err);
    g_hs_t1   = timer_now_ns();
    g_hs_err  = err;
    g_hs_root = root;
    __atomic_store_n(&g_hs_ran, 2u, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_hs_exited);
}

// c2s filled to leave `left` bytes free, as an EL0 client's writes would.
static bool hs_fill_c2s(struct SrvConn *cn, u32 left) {
    for (u32 i = 0; i < sizeof(g_hs_fill); i++) g_hs_fill[i] = 'E';
    if (cn->c2s.count != 0u || cn->c2s.cap <= left) return false;
    u32 want = cn->c2s.cap - left;
    while (cn->c2s.count < want) {
        u32 n = want - cn->c2s.count;
        if (n > (u32)sizeof(g_hs_fill)) n = (u32)sizeof(g_hs_fill);
        if (srvconn_client_send(cn, g_hs_fill, (long)n) <= 0) return false;
    }
    return cn->c2s.count == want;
}

void test_9p_srvconn_transport_handshake_room_wait_ends_at_the_deadline(void) {
    g_hs_ran = 0u; g_hs_err = 0x7BAD; g_hs_root = NULL; g_hs_exited = false;
    g_hs_t0 = g_hs_t1 = 0;
    struct Proc *who = make_test_proc();
    struct SrvConn *cn = who ? srvconn_create(0, who->pid, PRINCIPAL_INVALID, false, 0,
                                              PRINCIPAL_INVALID, SRVCONN_MSIZE) : NULL;
    // The Tversion the attach sends, built as it builds it.
    int tvlen = -1;
    if (cn) {
        u8 tv[64];
        if (p9_session_init(fx_hs_session(), 0, srvconn_msize(cn)) == 0) {
            tvlen = p9_session_send_version(fx_hs_session(), tv, sizeof(tv), NULL, 0);
            p9_session_destroy(fx_hs_session());
        }
    }
    u32 cap = cn ? cn->c2s.cap : 0u;
    bool premise = cn && tvlen > 0 && hs_fill_c2s(cn, (u32)tvlen + HS_ROOM_LEFT) &&
                   sc_stage_reply(cn, P9_TVERSION, P9_NOTAG) == 0;
    struct Thread *t = NULL;
    if (premise) {
        g_hs_cn  = cn;
        g_hs_who = who;
        t = test_kthread_create(hs_attacher);
        if (t) ready(t);
    }
    // The Tversion went in and its Rversion was read; the Tattach waits for
    // room, its hook on the room list.
    if (t)
        TEST_YIELD_UNTIL_SOFT(t->state == THREAD_SLEEPING && g_hs_ran == 1u &&
                              cn->c2s.count == cap - HS_ROOM_LEFT && cn->s2c.count == 0u &&
                              poll_waiter_list_count_for_test(&cn->room_list) == 1u);
    bool waiting = t && t->state == THREAD_SLEEPING && g_hs_ran == 1u &&
                   cn->c2s.count == cap - HS_ROOM_LEFT && cn->s2c.count == 0u &&
                   poll_waiter_list_count_for_test(&cn->room_list) == 1u;
    bool on_its_own = false;
    if (waiting) {
        struct test_limit rescue_at = test_limit(SRVCONN_HANDSHAKE_DEADLINE_NS + HS_SLACK_NS);
        while (__atomic_load_n(&g_hs_ran, __ATOMIC_ACQUIRE) < 2u && test_limit_left(&rescue_at))
            sched();
        on_its_own = __atomic_load_n(&g_hs_ran, __ATOMIC_ACQUIRE) >= 2u;
    }
    bool live = cn && srvconn_is_live(cn);
    if (cn) srvconn_teardown(cn);   // the rescue, when it is one: the send fails at once
    bool exited = true;
    if (t) {
        TEST_YIELD_UNTIL_SOFT(g_hs_exited);
        exited = g_hs_exited;
        if (exited) exited = test_kthread_join_free(t, &g_hs_exited);
    }
    u64 took = g_hs_t1 > g_hs_t0 ? g_hs_t1 - g_hs_t0 : 0;
    if (g_hs_root) spoor_clunk(g_hs_root);
    if (exited) {             // a thread that never exited keeps what it may touch
        if (cn) srvconn_unref(cn);
        drop_test_proc(who);
    }
    TEST_ASSERT(premise, "premise: a conn whose c2s has room for the Tversion and not the Tattach, Rversion staged");
    TEST_ASSERT(t != NULL, "premise: the attaching thread");
    TEST_ASSERT(waiting, "premise: the Tversion went in, its Rversion was read, and the Tattach waits for room");
    TEST_ASSERT(on_its_own, "the Tattach's room wait ended at the handshake's deadline, before the rescue");
    TEST_ASSERT(g_hs_root == NULL, "the attach failed");
    TEST_EXPECT_EQ(g_hs_err, -T_E_IO, "with -EIO, as a slow Rversion fails it");
    TEST_ASSERT(took >= SRVCONN_HANDSHAKE_DEADLINE_NS, "after waiting out the deadline");
    TEST_ASSERT(!live, "and tore the conn down");
    TEST_ASSERT(exited, "the attaching thread exited");
}

// As above, but the server stages Rattach after Rversion, still reading
// nothing: a reply to a Tattach that is not built yet, on the tag it will take.
// It answers nobody, and the Tattach's wait goes on to the deadline, where the
// attach fails -EIO. Applied, the Rattach would make the session OPEN, and the
// wait would then take no deadline: the attach would wait for the rescue.
void test_9p_srvconn_transport_handshake_early_rattach_is_no_attach(void) {
    g_hs_ran = 0u; g_hs_err = 0x7BAD; g_hs_root = NULL; g_hs_exited = false;
    g_hs_t0 = g_hs_t1 = 0;
    struct Proc *who = make_test_proc();
    struct SrvConn *cn = who ? srvconn_create(0, who->pid, PRINCIPAL_INVALID, false, 0,
                                              PRINCIPAL_INVALID, SRVCONN_MSIZE) : NULL;
    int tvlen = -1;
    if (cn) {
        u8 tv[64];
        if (p9_session_init(fx_hs_session(), 0, srvconn_msize(cn)) == 0) {
            tvlen = p9_session_send_version(fx_hs_session(), tv, sizeof(tv), NULL, 0);
            p9_session_destroy(fx_hs_session());
        }
    }
    u32 cap = cn ? cn->c2s.cap : 0u;
    bool premise = cn && tvlen > 0 && hs_fill_c2s(cn, (u32)tvlen + HS_ROOM_LEFT) &&
                   sc_stage_reply(cn, P9_TVERSION, P9_NOTAG) == 0 &&
                   sc_stage_reply(cn, P9_TATTACH, 0) == 0;
    struct Thread *t = NULL;
    struct test_limit rescue_at = test_limit(SRVCONN_HANDSHAKE_DEADLINE_NS + HS_SLACK_NS);
    if (premise) {
        g_hs_cn  = cn;
        g_hs_who = who;
        t = test_kthread_create(hs_attacher);
        if (t) ready(t);
    }
    bool on_its_own = false;
    if (t) {
        while (__atomic_load_n(&g_hs_ran, __ATOMIC_ACQUIRE) < 2u && test_limit_left(&rescue_at))
            sched();
        on_its_own = __atomic_load_n(&g_hs_ran, __ATOMIC_ACQUIRE) >= 2u;
    }
    // Teardown sets EOF and leaves the counts: the Tversion went in and the
    // Tattach did not, and both replies were read.
    u32 c2s_left = cn ? cn->c2s.count : 0u;
    u32 s2c_left = cn ? cn->s2c.count : ~0u;
    bool live = cn && srvconn_is_live(cn);
    if (cn) srvconn_teardown(cn);   // the rescue, when it is one
    bool exited = true;
    if (t) {
        TEST_YIELD_UNTIL_SOFT(g_hs_exited);
        exited = g_hs_exited;
        if (exited) exited = test_kthread_join_free(t, &g_hs_exited);
    }
    u64 took = g_hs_t1 > g_hs_t0 ? g_hs_t1 - g_hs_t0 : 0;
    if (g_hs_root) spoor_clunk(g_hs_root);
    if (exited) {
        if (cn) srvconn_unref(cn);
        drop_test_proc(who);
    }
    TEST_ASSERT(premise, "premise: a conn whose c2s has room for the Tversion and not the Tattach, Rversion and Rattach staged");
    TEST_ASSERT(t != NULL, "premise: the attaching thread");
    TEST_ASSERT(on_its_own, "the attach returned before the rescue");
    TEST_ASSERT(took >= SRVCONN_HANDSHAKE_DEADLINE_NS, "at the handshake's deadline, not by the Rattach");
    TEST_EXPECT_EQ((u64)c2s_left, (u64)(cap - HS_ROOM_LEFT), "the Tversion went in and the Tattach did not");
    TEST_EXPECT_EQ((u64)s2c_left, 0ull, "both replies were read");
    TEST_ASSERT(g_hs_root == NULL, "the attach failed");
    TEST_EXPECT_EQ(g_hs_err, -T_E_IO, "with -EIO");
    TEST_ASSERT(!live, "and tore the conn down");
    TEST_ASSERT(exited, "the attaching thread exited");
}

// M7 (IDENTITY-DESIGN 9.7): an attach over a /srv conn stamps the conn's two
// ends -- its opener and its poster -- and not the attaching Proc, who may hold
// a conn handle passed on to it; the server stamps creates with the opener.
void test_9p_srvconn_transport_attach_stamps_conn_ends(void) {
    struct Proc *client = make_test_proc();
    TEST_ASSERT(client != NULL, "proc");
    client->principal_id = 0x1234u;   // the attacher: at neither end
    client->primary_gid  = 0x5678u;
    bool attached = false, opener = false, poster = false, attacher = true;
    u32  ce = 0xBADu, se = 0xBADu;
    struct SrvConn *cn = srvconn_create(0, client->pid, 0x2222u, false, 0, 0x3333u,
                                        SRVCONN_MSIZE);
    if (cn) {
        if (sc_stage_reply(cn, P9_TVERSION, P9_NOTAG) == 0 &&
            sc_stage_reply(cn, P9_TATTACH, 0) == 0) {
            int err = 0;
            struct Spoor *root = srvconn_attach_dev9p_root(cn, NULL, 0, client, 0, &err);
            if (root) {
                struct dev9p_priv *rp = dev9p_priv_of(root);
                attached = rp != NULL && rp->client != NULL;
                if (attached) {
                    ce = rp->client->client_end;
                    se = rp->client->server_end;
                }
                opener   = dev9p_create_admits(root, 0x2222u, 0);
                poster   = dev9p_create_admits(root, 0x3333u, 0);
                attacher = dev9p_create_admits(root, 0x1234u, CAP_DAC_OVERRIDE);
                srvconn_teardown(cn);
                spoor_clunk(root);
            }
        }
        srvconn_unref(cn);
    }
    drop_test_proc(client);
    TEST_ASSERT(attached, "the attach attached");
    TEST_EXPECT_EQ((u64)ce, 0x2222ull, "client end = the conn's opener");
    TEST_EXPECT_EQ((u64)se, 0x3333ull, "server end = the conn's poster");
    TEST_ASSERT(opener && poster, "both ends may create");
    TEST_ASSERT(!attacher, "the attacher, at neither end, may not");
}


// =============================================================================
// A server's answers are always read (docs/SRV-DRAIN-DESIGN.md; the model is
// specs/srv_drain.tla). Each session here is a real attach over a SrvConn, and
// its server one thread that answers in order with the blocking send, as ptyfs
// and corvus do. Nobody waits for the answers, which are more than s2c holds:
// before the starved mark that thread slept for ever, and with it every other
// client of the service.
// =============================================================================

#define SD_READS   20u          // answers of a whole msize: over twice what s2c holds
#define SD_ROUNDS  20u

struct sd_async {
    struct p9_rpc rpc;          // MUST be first: on_complete casts rpc -> op
    volatile bool done;
};
_Static_assert(__builtin_offsetof(struct sd_async, rpc) == 0,
               "rpc must be first for the on_complete container cast");

static struct SrvConn *volatile g_sd_cn;
static u8             *g_sd_frame;       // SRVCONN_MSIZE bytes, allocated once
static u32             g_sd_count;       // each read's length
static volatile u32    g_sd_want;        // answers owed
static u32             g_sd_cut;         // of the last one only so many bytes are sent; 0: all
static volatile u32    g_sd_sent;        // answers delivered whole
static volatile bool   g_sd_done, g_sd_exited;
static struct sd_async g_sd_async[SD_READS];

struct sd_rig {
    struct Proc      *who;
    struct SrvConn   *cn;
    struct Spoor     *root;
    struct p9_client *client;
    struct Thread    *server;
    u32               fid;               // the session's root
    u32               submitted;
};

static void sd_complete(struct p9_rpc *rpc, int status, struct p9_dispatch_result *dr) {
    (void)status; (void)dr;
    ((struct sd_async *)rpc)->done = true;
}

static int sd_build_read(struct p9_session *s, u8 *out, size_t cap, void *ctx) {
    return p9_session_send_read(s, out, cap, *(const u32 *)ctx, 0, g_sd_count);
}

// The server ended: what it counted is there to read.
static bool sd_done(void) { return __atomic_load_n(&g_sd_done, __ATOMIC_ACQUIRE); }

// `n` bytes of c2s, or false at its EOF.
static bool sd_take(struct SrvConn *cn, u8 *buf, u32 n) {
    for (u32 got = 0; got < n;) {
        long k = srvconn_server_recv(cn, buf + got, (long)(n - got));
        if (k < 0) return false;
        got += (u32)k;
        if (k == 0) sched();
    }
    return true;
}

static void sd_server(void) {
    struct SrvConn *cn = g_sd_cn;
    u8 rq[256];
    while (g_sd_sent < g_sd_want) {
        if (!sd_take(cn, rq, P9_HDR_LEN)) break;
        u32 size = (u32)rq[0] | ((u32)rq[1] << 8) | ((u32)rq[2] << 16) | ((u32)rq[3] << 24);
        if (size < P9_HDR_LEN || size > sizeof(rq)) break;
        if (!sd_take(cn, rq + P9_HDR_LEN, size - P9_HDR_LEN)) break;
        u32 len;
        if (rq[4] == P9_TREAD) {
            len = P9_HDR_LEN + 4u + g_sd_count;
            for (u32 i = 0; i < 4u; i++) g_sd_frame[P9_HDR_LEN + i] = (u8)(g_sd_count >> (8u * i));
            g_sd_frame[4] = P9_RREAD;
        } else if (rq[4] == P9_TFLUSH) {
            len = P9_HDR_LEN;
            g_sd_frame[4] = P9_RFLUSH;
        } else {
            continue;                    // the handshake's, answered by the staging
        }
        for (u32 i = 0; i < 4u; i++) g_sd_frame[i] = (u8)(len >> (8u * i));
        g_sd_frame[5] = rq[5];
        g_sd_frame[6] = rq[6];
        if (g_sd_cut && g_sd_sent + 1u == g_sd_want) len = g_sd_cut;
        if (srvconn_server_send_blocking(cn, g_sd_frame, (long)len) != (long)len) break;
        g_sd_sent++;
    }
    __atomic_store_n(&g_sd_done, true, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_sd_exited);
}

// The client's own half of a rig: whom to send on, and how much one read asks for.
static bool sd_client_is(struct sd_rig *r, struct p9_client *c, u32 fid) {
    u32 ms = c->session.negotiated_msize ? c->session.negotiated_msize : c->session.msize;
    if (ms < 64u || ms > SRVCONN_MSIZE) return false;
    r->client  = c;
    r->fid     = fid;
    g_sd_count = ms - 24u;
    g_sd_cn    = r->cn;
    // More than the ring and the reader's own buffer hold, or nothing is shown.
    return SD_READS * g_sd_count > r->cn->s2c.cap + 2u * ms;
}

static bool sd_setup(struct sd_rig *r) {
    *r = (struct sd_rig){ 0 };
    if (!g_sd_frame) g_sd_frame = kzalloc(SRVCONN_MSIZE, 0);
    if (!g_sd_frame) return false;
    for (size_t i = 0; i < sizeof(g_sd_async); i++) ((u8 *)g_sd_async)[i] = 0;
    g_sd_want = g_sd_sent = g_sd_cut = 0;
    g_sd_done = g_sd_exited = false;
    r->who = make_test_proc();
    if (!r->who) return false;
    r->cn = srvconn_create(0, r->who->pid, 0x2222u, false, 0, 0x3333u, SRVCONN_MSIZE);
    if (!r->cn) return false;
    if (sc_stage_reply(r->cn, P9_TVERSION, P9_NOTAG) != 0 ||
        sc_stage_reply(r->cn, P9_TATTACH, 0) != 0) return false;
    int err = 0;
    r->root = srvconn_attach_dev9p_root(r->cn, NULL, 0, r->who, 0, &err);
    struct dev9p_priv *rp = r->root ? dev9p_priv_of(r->root) : NULL;
    return rp && rp->client && sd_client_is(r, rp->client, rp->fid);
}

static bool sd_submit(struct sd_rig *r, u32 reads) {
    for (; r->submitted < reads; r->submitted++) {
        struct sd_async *a = &g_sd_async[r->submitted];
        a->rpc.on_complete = sd_complete;
        if (p9_client_submit_async(r->client, &a->rpc, sd_build_read, &r->fid) != 0) return false;
    }
    return true;
}

// As a thread that is killed inside its call: a Tflush goes out, and nobody is
// there for its answer or for the read's.
static void sd_abandon(struct sd_rig *r) {
    for (u32 i = 0; i < r->submitted; i++)
        p9_client_abandon_async(r->client, &g_sd_async[i].rpc);
    r->submitted = 0;
}

static bool sd_serve(struct sd_rig *r, u32 answers) {
    g_sd_want = answers;
    r->server = test_kthread_create(sd_server);
    if (r->server) ready(r->server);
    return r->server != NULL;
}

// The reader's role, held by a reader that is not reading.
static void sd_role_hold(struct sd_rig *r) {
    spin_lock(&r->client->lock);
    r->client->reader_active = true;
    spin_unlock(&r->client->lock);
}

static void sd_role_leave(struct sd_rig *r) {
    spin_lock(&r->client->lock);
    r->client->reader_active = false;
    spin_unlock(&r->client->lock);
    p9_client_handoff_reader(r->client);
}

// The server has asked, and the pump thread sleeps on the role held above.
static bool sd_role_awaited(struct sd_rig *r) {
    return srvconn_server_starved(r->cn) && dev9p_poll_parked_for_test() &&
           __atomic_load_n(&r->client->poll_hook.place, __ATOMIC_ACQUIRE) == P9_HOOK_ROLE;
}

// The server has asked, its bell has rung (it sleeps again), and the pump thread has
// been round since.
static bool sd_asked_and_heard(struct sd_rig *r) {
    return srvconn_server_starved(r->cn) &&
           __atomic_load_n(&r->server->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING &&
           dev9p_poll_parked_for_test();
}

// `n` bytes of s2c by hand, as a reader takes them; 0: until the server is done and
// the ring is empty.
static bool sd_by_hand(struct sd_rig *r, u32 n) {
    u8  b[256];
    struct test_limit until = test_limit(TEST_YIELD_BUDGET_NS);
    for (u32 got = 0; n ? got < n : !sd_done() || r->cn->s2c.count != 0;) {
        u32  ask = n && n - got < sizeof(b) ? n - got : (u32)sizeof(b);
        long k   = srvconn_client_recv_now(r->cn, b, (long)ask);
        if (k > 0)                               got += (u32)k;
        else if (n || !test_limit_left(&until))    return false;
        else                                     sched();
    }
    return true;
}

// The session's last file closed. Every read is off the session by then.
static void sd_close(struct sd_rig *r) {
    if (r->root && r->client) sd_abandon(r);
    if (r->root) spoor_clunk(r->root);
    r->root   = NULL;
    r->client = NULL;
}

// Ends what is left, a stuck server included, and says whether all of it went.
static bool sd_teardown(struct sd_rig *r) {
    if (r->cn) srvconn_teardown(r->cn);
    sd_close(r);
    bool exited = true;
    if (r->server) {
        TEST_YIELD_UNTIL_SOFT(g_sd_exited);
        exited = g_sd_exited && test_kthread_join_free(r->server, &g_sd_exited);
    }
    if (!exited) return false;           // it keeps what it may still touch
    if (r->cn)  srvconn_unref(r->cn);
    if (r->who) drop_test_proc(r->who);
    return true;
}

// Reads in flight that nobody waits for, as a Loom ring's whose owner never
// enters again.
void test_9p_srvconn_transport_unread_answers_free_the_server(void) {
    struct sd_rig r;
    bool premise = sd_setup(&r) && sd_submit(&r, SD_READS) && sd_serve(&r, SD_READS);
    if (premise) TEST_YIELD_UNTIL_SOFT(sd_done());
    u32  sent = g_sd_sent, landed = 0;
    for (u32 i = 0; i < SD_READS; i++) landed += g_sd_async[i].done ? 1u : 0u;
    bool gone = sd_teardown(&r);
    TEST_ASSERT(premise, "premise: a session with more answers in flight than its ring holds");
    TEST_EXPECT_EQ((u64)sent, (u64)SD_READS, "the server delivered every answer");
    TEST_ASSERT(landed > 0u, "the reads they answer completed");
    TEST_ASSERT(gone, "the server thread exited");
    TEST_ASSERT(!srvconn_any_starved(), "no mark is left behind");
}

// The answers of threads that were killed inside their calls.
void test_9p_srvconn_transport_orphaned_answers_free_the_server(void) {
    struct sd_rig r;
    bool premise = sd_setup(&r) && sd_submit(&r, SD_READS);
    if (premise) {
        sd_abandon(&r);
        premise = sd_serve(&r, 2u * SD_READS);
    }
    if (premise) TEST_YIELD_UNTIL_SOFT(sd_done());
    u32  sent = g_sd_sent;
    bool gone = sd_teardown(&r);
    TEST_ASSERT(premise, "premise: a session with more orphans in flight than its ring holds");
    TEST_EXPECT_EQ((u64)sent, 2ull * SD_READS, "the server delivered every answer and every flush's");
    TEST_ASSERT(gone, "the server thread exited");
    TEST_ASSERT(!srvconn_any_starved(), "no mark is left behind");
}

// The pump thread holds a reference on a session it reads for, and must let it
// go by itself once it has emptied the ring. The last answer here ends half-way,
// so no byte ever comes that would wake a thread parked over the empty ring. The
// last close wakes a parked one, by the Tclunk it pushes; one that comes between
// the thread's read and its hook does not, and the session would outlive its last
// user. So the thread stands there while the test closes. One whole answer is
// taken by hand before the thread may read: the server's wait ends, and the mark
// stands over what is left, or the thread would drop the session with its ring
// unread.
void test_9p_srvconn_transport_emptied_session_is_let_go(void) {
    struct sd_rig r;
    bool premise = sd_setup(&r), awaited = false, done = false, stands = false;
    bool empty = false, held = false, went = false;
    u32 marks = srvconn_marks_for_test();
    if (premise) {
        u32 len = P9_HDR_LEN + 4u + g_sd_count, cap = r.cn->s2c.cap;
        u32 whole = cap / len, room = cap % len;
        g_sd_cut = room + (len - room) / 2u;
        sd_role_hold(&r);
        premise = whole < SD_READS && sd_submit(&r, whole + 1u) && sd_serve(&r, whole + 1u);
        if (premise) TEST_YIELD_UNTIL_SOFT(sd_role_awaited(&r));
        awaited = sd_role_awaited(&r) && !sd_done();
        awaited = awaited && sd_by_hand(&r, len);
        if (awaited) TEST_YIELD_UNTIL_SOFT(sd_done());
        done   = sd_done();
        stands = srvconn_server_starved(r.cn);
        marks  = srvconn_marks_for_test() - marks;
        dev9p_poll_test_gc(DEV9P_POLL_HOOK_HOLD);
        sd_role_leave(&r);
        TEST_YIELD_UNTIL_SOFT(dev9p_poll_gc_held_for_test());
        held  = dev9p_poll_gc_held_for_test();
        empty = r.cn->s2c.count == 0;
        sd_close(&r);
        dev9p_poll_test_gc(DEV9P_POLL_GC_RUN);
        TEST_YIELD_UNTIL_SOFT(!srvconn_is_live(r.cn));
        went = !srvconn_is_live(r.cn);
    }
    bool gone = sd_teardown(&r);
    TEST_ASSERT(premise, "premise: a session with half an answer more than its ring holds");
    TEST_ASSERT(awaited, "premise: the pump thread sleeps on the held role, and one answer is taken");
    TEST_ASSERT(done, "that let the server deliver the rest");
    TEST_ASSERT(stands, "the mark stands over what is left");
    TEST_EXPECT_EQ((u64)marks, 1ull, "the server asked once");
    TEST_ASSERT(empty, "the ring was read to its end");
    TEST_ASSERT(held, "and the thread stood before its hook when the session was closed");
    TEST_ASSERT(went, "the session was torn down at its last close");
    TEST_ASSERT(gone, "the rig went");
}

// The same, with the mark standing when the thread comes to its hook and falling
// before it is in place: the thread has to look at the mark after it hooked. Somebody
// holds the role, so the pass reads nothing; what falls the mark is a reader's doing.
void test_9p_srvconn_transport_mark_that_falls_at_the_hook(void) {
    struct sd_rig r;
    bool premise = sd_setup(&r), awaited = false, held = false, taken = false, went = false;
    if (premise) {
        u32 whole = r.cn->s2c.cap / (P9_HDR_LEN + 4u + g_sd_count);
        sd_role_hold(&r);
        premise = whole < SD_READS && sd_submit(&r, whole + 1u) && sd_serve(&r, whole + 1u);
        if (premise) TEST_YIELD_UNTIL_SOFT(sd_role_awaited(&r));
        awaited = sd_role_awaited(&r) && !sd_done();
        dev9p_poll_test_gc(DEV9P_POLL_MARK_HOLD);
        srvconn_ring_bell();                     // another look, with the role still held
        TEST_YIELD_UNTIL_SOFT(dev9p_poll_gc_held_for_test());
        held  = dev9p_poll_gc_held_for_test() && srvconn_server_starved(r.cn);
        taken = held && sd_by_hand(&r, 0) && !srvconn_server_starved(r.cn);
        sd_role_leave(&r);
        sd_close(&r);
        dev9p_poll_test_gc(DEV9P_POLL_GC_RUN);
        TEST_YIELD_UNTIL_SOFT(!srvconn_is_live(r.cn));
        went = !srvconn_is_live(r.cn);
    }
    bool gone = sd_teardown(&r);
    TEST_ASSERT(premise, "premise: a session with one answer more than its ring holds");
    TEST_ASSERT(awaited, "premise: the pump thread sleeps on the held role");
    TEST_ASSERT(held, "premise: it stands before its hook over the mark");
    TEST_ASSERT(taken, "premise: the ring is emptied by hand, and the mark fell");
    TEST_ASSERT(went, "the session was torn down at its last close");
    TEST_ASSERT(gone, "the rig went");
}

static void sd_pusher(void);

// A teardown says TORN first and takes the mark down later. The pump thread that
// looks in between, over a client that died of what it read, is hooked nowhere: only
// the teardown's bell has it look again and let the session go. The teardown's own
// thread is played by the test here, which stops it between the two.
void test_9p_srvconn_transport_torn_session_is_let_go(void) {
    struct sd_rig r;
    bool premise = sd_setup(&r), awaited = false, dead = false, kept = false, went = false;
    if (premise) {
        for (u32 i = 0; i < SRVCONN_MSIZE; i++) g_sd_frame[i] = 0;   // a frame of no length: malformed
        sd_role_hold(&r);
        r.server = test_kthread_create(sd_pusher);
        premise  = r.server != NULL;
        if (r.server) ready(r.server);
        if (premise) TEST_YIELD_UNTIL_SOFT(sd_role_awaited(&r));
        awaited = sd_role_awaited(&r);
        spin_lock(&r.cn->lock);
        r.cn->state = SRVCONN_STATE_TORN;
        spin_unlock(&r.cn->lock);
        sd_role_leave(&r);
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&r.client->dead, __ATOMIC_ACQUIRE) && sd_asked_and_heard(&r));
        dead = __atomic_load_n(&r.client->dead, __ATOMIC_ACQUIRE) && sd_asked_and_heard(&r);
        sd_close(&r);
        kept = __atomic_load_n(&r.cn->ref, __ATOMIC_ACQUIRE) == 2;
        spin_lock(&r.cn->lock);
        r.cn->state = SRVCONN_STATE_LIVE;
        spin_unlock(&r.cn->lock);
        srvconn_teardown(r.cn);
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&r.cn->ref, __ATOMIC_ACQUIRE) == 1);
        went = __atomic_load_n(&r.cn->ref, __ATOMIC_ACQUIRE) == 1;
    }
    bool gone = sd_teardown(&r);
    TEST_ASSERT(premise, "premise: a session whose server sends no 9P");
    TEST_ASSERT(awaited, "premise: the pump thread sleeps on the held role");
    TEST_ASSERT(dead, "premise: it read, the client died, and it sleeps with the mark still up");
    TEST_ASSERT(kept, "premise: it alone holds the session after the last close");
    TEST_ASSERT(went, "the end of the teardown has it let the session go");
    TEST_ASSERT(gone, "the server thread exited");
    TEST_ASSERT(!srvconn_any_starved(), "no mark is left behind");
}

// A server that asks for a reader before the session is listed: the pump thread
// finds nobody at that bell, and nobody rings for the mark again but the attach.
static struct sd_rig *g_sd_early;
static bool           g_sd_early_asked;

static void sd_unlisted(struct p9_client *c, u32 root_fid) {
    struct sd_rig *r = g_sd_early;
    if (!r || !sd_client_is(r, c, root_fid) || !sd_submit(r, SD_READS) || !sd_serve(r, SD_READS))
        return;
    TEST_YIELD_UNTIL_SOFT(sd_asked_and_heard(r));
    g_sd_early_asked = sd_asked_and_heard(r) && !sd_done();
}

void test_9p_srvconn_transport_server_that_asked_early_is_read(void) {
    struct sd_rig r;
    g_sd_early       = &r;
    g_sd_early_asked = false;
    p9_attached_test_set_unlisted(sd_unlisted);
    bool premise = sd_setup(&r);
    p9_attached_test_set_unlisted(NULL);
    if (premise && g_sd_early_asked) TEST_YIELD_UNTIL_SOFT(sd_done());
    u32  sent = g_sd_sent;
    bool gone = sd_teardown(&r);
    TEST_ASSERT(premise, "premise: a session");
    TEST_ASSERT(g_sd_early_asked, "premise: its server asked before it was listed, and nobody was found");
    TEST_EXPECT_EQ((u64)sent, (u64)SD_READS, "the server delivered every answer");
    TEST_ASSERT(gone, "the server thread exited");
    TEST_ASSERT(!srvconn_any_starved(), "no mark is left behind");
}

// What one wait of the grace buys: the whole ring, not one answer. The answers
// are small and late ones, to a read that was given up, whose flush is never
// answered; the client takes any number of them. With a grace for each, one ring
// that is never entered would hold the server up for seconds at a time.
#define SD_LATE  12000u          // Rreads of no bytes, 11 each: twice what s2c holds

static void sd_late_server(void) {
    struct SrvConn *cn = g_sd_cn;
    u8 rq[256], late[P9_HDR_LEN + 4u] = { P9_HDR_LEN + 4u, 0, 0, 0, P9_RREAD };
    for (;;) {                   // the read's tag
        if (!sd_take(cn, rq, P9_HDR_LEN)) break;
        u32 size = (u32)rq[0] | ((u32)rq[1] << 8);
        if (size < P9_HDR_LEN || size > sizeof(rq) ||
            !sd_take(cn, rq + P9_HDR_LEN, size - P9_HDR_LEN)) break;
        if (rq[4] != P9_TREAD) continue;
        late[5] = rq[5];
        late[6] = rq[6];
        while (g_sd_sent < g_sd_want &&
               srvconn_server_send_blocking(cn, late, (long)sizeof(late)) == (long)sizeof(late))
            g_sd_sent++;
        break;
    }
    __atomic_store_n(&g_sd_done, true, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_sd_exited);
}

void test_9p_srvconn_transport_one_mark_buys_a_ring(void) {
    struct sd_rig r;
    bool premise = sd_setup(&r) && sd_submit(&r, 1u);
    u32 marks = srvconn_marks_for_test(), most = 0;
    if (premise) {
        sd_abandon(&r);
        most      = SD_LATE * (P9_HDR_LEN + 4u) / r.cn->s2c.cap + 1u;
        g_sd_want = SD_LATE;
        r.server  = test_kthread_create(sd_late_server);
        premise   = r.server != NULL;
        if (r.server) ready(r.server);
    }
    if (premise) TEST_YIELD_UNTIL_SOFT(sd_done());
    marks = srvconn_marks_for_test() - marks;
    u32  sent = g_sd_sent;
    bool gone = sd_teardown(&r);
    TEST_ASSERT(premise, "premise: a session with a read that was given up");
    TEST_EXPECT_EQ((u64)sent, (u64)SD_LATE, "the server delivered every late answer");
    TEST_ASSERT(marks >= 1u, "premise: the ring was full");
    TEST_ASSERT(marks <= most, "it asked once for each ring of them");
    TEST_ASSERT(gone, "the server thread exited");
}

// Somebody holds the reader's role when the server asks, and leaves over a full
// ring: the pump thread waits for the role, not only for bytes.
void test_9p_srvconn_transport_starved_server_waits_out_a_held_role(void) {
    struct sd_rig r;
    bool premise = sd_setup(&r) && sd_submit(&r, SD_READS), hooked = false, held = false;
    if (premise) {
        sd_role_hold(&r);
        premise = sd_serve(&r, SD_READS);
        TEST_YIELD_UNTIL_SOFT(sd_role_awaited(&r));
        hooked = sd_role_awaited(&r);
        held   = !sd_done();
        sd_role_leave(&r);
        TEST_YIELD_UNTIL_SOFT(sd_done());
    }
    u32  sent = g_sd_sent;
    bool gone = sd_teardown(&r);
    TEST_ASSERT(premise, "premise: a session with more answers in flight than its ring holds");
    TEST_ASSERT(hooked, "premise: the pump thread sleeps on the held role");
    TEST_ASSERT(held, "premise: the server waits meanwhile");
    TEST_EXPECT_EQ((u64)sent, (u64)SD_READS, "the server delivered every answer");
    TEST_ASSERT(gone, "the server thread exited");
}

// Its last file closes while the server is held up: whoever drops the last
// reference, the server's wait ends and the connection goes. (The close alone
// frees the server; this is about the references, not about who reads.)
void test_9p_srvconn_transport_starved_session_may_go(void) {
    bool premise = true, ended = true, went = true, gone = true;
    for (u32 round = 0; round < SD_ROUNDS && premise && ended && went && gone; round++) {
        struct sd_rig r;
        premise = sd_setup(&r) && sd_submit(&r, SD_READS) && sd_serve(&r, 2u * SD_READS);
        if (premise) {
            // The close meets the server at another answer each time.
            TEST_YIELD_UNTIL_SOFT(g_sd_sent >= round || sd_done());
            sd_close(&r);
            TEST_YIELD_UNTIL_SOFT(sd_done() && !srvconn_is_live(r.cn));
            ended = sd_done();
            went  = !srvconn_is_live(r.cn);
        }
        gone = sd_teardown(&r);
    }
    TEST_ASSERT(premise, "premise: a session whose server is at work");
    TEST_ASSERT(ended, "the server's wait ended");
    TEST_ASSERT(went, "the connection was torn down");
    TEST_ASSERT(gone, "the server thread exited");
    TEST_ASSERT(!srvconn_any_starved(), "no mark is left behind");
}

static void sd_pusher(void) {
    long n = 1;
    while (n > 0) n = srvconn_server_send_blocking(g_sd_cn, g_sd_frame, (long)SRVCONN_MSIZE);
    g_sd_done = true;
    test_kthread_park_terminal(&g_sd_exited);
}

// A byte connection's reader is a program: nobody reads in its place, so its
// server asks for no one.
void test_9p_srvconn_transport_byte_conn_is_never_starved(void) {
    struct sd_rig r = { 0 };
    if (!g_sd_frame) g_sd_frame = kzalloc(SRVCONN_MSIZE, 0);
    g_sd_done = g_sd_exited = false;
    r.who = make_test_proc();
    r.cn  = r.who ? srvconn_create(0, r.who->pid, 0x2222u, false, 0, 0x3333u, SRVCONN_MSIZE) : NULL;
    bool premise = g_sd_frame && r.cn, full = false, marked = true;
    if (premise) {
        g_sd_cn  = r.cn;
        r.server = test_kthread_create(sd_pusher);
        premise  = r.server != NULL;
        if (r.server) ready(r.server);
    }
    if (premise) {
        TEST_YIELD_UNTIL_SOFT(r.cn->s2c.count == r.cn->s2c.cap);
        full = r.cn->s2c.count == r.cn->s2c.cap;
        struct test_limit until = test_limit(20ull * SRVCONN_STARVED_GRACE_NS);
        marked = false;
        while (test_limit_left(&until)) {
            if (srvconn_server_starved(r.cn)) marked = true;
            sched();
        }
    }
    bool gone = sd_teardown(&r);
    TEST_ASSERT(premise, "premise: a byte connection and its server");
    TEST_ASSERT(full, "premise: its ring is full");
    TEST_ASSERT(!marked, "the server asked for no reader");
    TEST_ASSERT(gone, "the server thread exited");
}

// SYS_ATTACH_9P_SRV's own half, through its inner: the flags word reaches the
// helper, and a refused word sends nothing (n_uname stays the 0xBAD0 no-frame
// sentinel). *ret is the syscall's answer.
static struct sc_cape_seen sc_srv_syscall_decl_attach(bool service_cape, bool service_remote,
                                                      u64 flags, s64 *ret) {
    struct sc_cape_seen r = { false, false, false, false, 0, 0, 0, SC_ERR_UNSET, false, false, 0, false, 0, 0 };
    *ret = 0x7BAD;
    srv_registry_reset();
    struct Proc *server = NULL, *client = NULL;
    int svc_h = -1, conn_h = -1;
    struct SrvConn *cn = open_byte_mode_pair_decl(&server, &client, &svc_h, &conn_h,
                                                  service_cape, service_remote);
    if (!cn) return r;
    client->principal_id = g_sc_principal;
    client->primary_gid  = 0x5678u;
    if (sc_stage_reply(cn, P9_TVERSION, P9_NOTAG) == 0 &&
        sc_stage_reply(cn, P9_TATTACH, 0) == 0) {
        u32 was = capacity_pool_charged();
        *ret = sys_attach_9p_srv_for_proc(client, (u64)conn_h, NULL, 0, 0, flags);
        r.cost = capacity_pool_charged() - was;
        struct Handle h;
        if (*ret >= 0 && handle_get(client, (hidx_t)*ret, &h) == 0) {
            struct dev9p_priv *rp = h.kind == KOBJ_SPOOR
                                        ? dev9p_priv_of((struct Spoor *)h.obj) : NULL;
            r.attached = rp != NULL;
            if (rp) {
                r.cape   = rp->client->cape;
                r.loose  = rp->client->loose;
                r.remote = rp->client->remote;
                r.uid    = rp->client->cape_uid;
                r.gid    = rp->client->cape_gid;
                r.pooled = rp->client->larder.pooled && rp->client->session.pooled;
                const struct Path *on = NULL;
                r.origin = dev9p_spoor_origin((struct Spoor *)h.obj, &on, &r.origin_dc);
                r.origin_is_conn_name = on != NULL && on == g_sc_conn_name;
            }
            handle_put(&h);
        }
        r.n_uname = sc_sent_n_uname(cn);
        srvconn_teardown(cn);          // the root's Tclunk then fails fast
        if (*ret >= 0) handle_close(client, (hidx_t)*ret);
        r.left = capacity_pool_charged() - was;
    }
    cleanup_byte_mode_pair(server, client, conn_h);
    return r;
}

static struct sc_cape_seen sc_srv_syscall_attach(bool service_cape, u64 flags, s64 *ret) {
    return sc_srv_syscall_decl_attach(service_cape, false, flags, ret);
}

// Operator vote 2026-09-28 (ARCH 9.6.9): SYS_ATTACH_9P_SRV names the root it
// mints, on /proc/<pid>/ns, by the connection its session came over -- the
// connection's own name, shared -- and a connection with no name by its
// device spec. Both references drop with their Spoors.
void test_9p_srvconn_transport_srv_attach_names_root(void) {
    struct Path *r0 = path_make_root();
    struct Path *r1 = r0 ? path_addelem(r0, "srv", 3) : NULL;
    g_sc_conn_name = r1 ? path_addelem(r1, "btest", 5) : NULL;
    path_unref(r1);
    path_unref(r0);
    s64 ret = 0;
    struct sc_cape_seen r = sc_srv_syscall_attach(false, 0, &ret);
    // Taken back before any assertion can return, so no later fixture
    // connection inherits the name.
    struct Path *name = g_sc_conn_name;
    g_sc_conn_name = NULL;
    int left = name ? name->ref : -1;
    path_unref(name);
    TEST_ASSERT(name != NULL, "the name /srv/btest");
    TEST_ASSERT(ret >= 0 && r.attached, "an attach over a named connection");
    TEST_ASSERT(r.origin && r.origin_is_conn_name, "the root carries the connection's own name");
    TEST_EXPECT_EQ((u64)left, (u64)1, "the connection and the root released it");
    r = sc_srv_syscall_attach(false, 0, &ret);
    TEST_ASSERT(ret >= 0 && r.attached, "an attach over a connection with no name");
    TEST_ASSERT(r.origin && !r.origin_is_conn_name && r.origin_dc == 's',
                "a connection with no name gives its device spec, #s");
}

// As sys_attach_9p.session_is_paid_for, over a connection: the receive buffer is the ring
// class's frame, and a bulk session has a send buffer of that size beside it.
static u32 block_pages_of(size_t bytes) {
    u32 n = 1;
    while ((size_t)n * PAGE_SIZE < bytes) n *= 2u;
    return n;
}
void test_9p_srvconn_transport_session_is_paid_for(void) {
    s64 ret[3];
    struct sc_cape_seen user = sc_srv_syscall_attach(false, 0, &ret[0]);
    g_sc_bulk = true;
    struct sc_cape_seen bulk = sc_srv_syscall_attach(false, 0, &ret[1]);
    g_sc_bulk = false;
    g_sc_principal = PRINCIPAL_SYSTEM;
    struct sc_cape_seen system = sc_srv_syscall_attach(false, 0, &ret[2]);
    g_sc_principal = 0x1234u;
    TEST_ASSERT(ret[0] >= 0 && ret[1] >= 0 && ret[2] >= 0, "each attaches");
    TEST_EXPECT_EQ(user.cost, block_pages_of(sizeof(struct p9_client)) + block_pages_of(SRVCONN_MSIZE) +
                   THREAD_POOL_PAGES, "the pool counts the client, its buffer and a closer's thread");
    TEST_EXPECT_EQ(bulk.cost - user.cost, (2u * SRVCONN_BULK_MSIZE - SRVCONN_MSIZE) / (u32)PAGE_SIZE,
                   "and both of a bulk session's");
    TEST_EXPECT_EQ(user.left, 0u, "and has them back when the session ends");
    TEST_EXPECT_EQ(bulk.left, 0u, "a bulk one's too");
    TEST_EXPECT_EQ(system.cost, 0u, "control: the system's is the reserve's");
}

// As sys_attach_9p.whose_cache, over a connection, whose server the kernel knows: login
// attaches a user's home, and a proxy that runs as the user serves it.
void test_9p_srvconn_transport_whose_cache(void) {
    s64 ret[4];
    struct sc_cape_seen r[4];
    for (int i = 0; i < 4; i++) {
        g_sc_principal        = (i & 1) ? PRINCIPAL_SYSTEM : 0x1234u;
        g_sc_server_is_system = (i & 2) != 0;
        r[i] = sc_srv_syscall_attach(false, 0, &ret[i]);
    }
    s64 foreign_ret[2];                         // the system at both ends still
    struct sc_cape_seen caped  = sc_srv_syscall_decl_attach(true, false, 0, &foreign_ret[0]);
    struct sc_cape_seen remote = sc_srv_syscall_decl_attach(false, true, 0, &foreign_ret[1]);
    g_sc_principal        = 0x1234u;
    g_sc_server_is_system = false;
    for (int i = 0; i < 4; i++) TEST_ASSERT(ret[i] >= 0 && r[i].attached, "each attaches");
    TEST_ASSERT(foreign_ret[0] >= 0 && caped.attached && foreign_ret[1] >= 0 && remote.attached,
                "so do the two with a relay");
    TEST_ASSERT(caped.pooled && remote.pooled, "a relay of a foreign server's words caches in the pool");
    TEST_ASSERT(r[0].pooled, "a user's session caches in the user pool");
    TEST_ASSERT(r[1].pooled, "so does the system's session with a user's server");
    TEST_ASSERT(r[2].pooled, "and a user's with the system's server");
    TEST_ASSERT(!r[3].pooled, "control: with the system at both ends, in the reserve");
}

void test_9p_srvconn_transport_cape_attach(void) {
    struct sc_cape_seen r = sc_cape_attach(/*service_cape=*/true, 0);
    TEST_ASSERT(r.attached, "attach over a DMSRVCAPE service");
    TEST_ASSERT(r.cape, "a DMSRVCAPE service capes the attach without a flag");
    TEST_EXPECT_EQ((u64)r.uid, (u64)0x1234u, "the cape's owner is the attacher");
    TEST_EXPECT_EQ((u64)r.gid, (u64)0x5678u, "the cape's group is the attacher's primary");
    TEST_EXPECT_EQ((u64)r.n_uname, (u64)PRINCIPAL_NONE, "a caped Tattach names no user");

    // The helper validates its own word (F5): the cape bit is the other attach
    // handler's, so /srv refuses it outright. Asserted by ERRNO, not by absence
    // -- a broken fixture would satisfy !attached on its own, and SC_ERR_UNSET
    // would then say the helper was never reached at all.
    r = sc_cape_attach(false, SYS_ATTACH_9P_CAPE);
    TEST_ASSERT(!r.attached, "the helper refuses the cape flag: /srv capes by mark alone");
    TEST_EXPECT_EQ((u64)(s64)r.err, (u64)(s64)-T_E_INVAL, "refused as invalid, and the call did run");

    // An unknown bit is refused by the same gate -- the case F5 exists for, a
    // future caller handing the helper a word it never validated.
    r = sc_cape_attach(false, 0x8u);
    TEST_ASSERT(!r.attached, "the helper refuses an unknown flag bit");
    TEST_EXPECT_EQ((u64)(s64)r.err, (u64)(s64)-T_E_INVAL, "unknown bit: refused as invalid");

    r = sc_cape_attach(false, 0);
    TEST_ASSERT(r.attached, "plain attach (control)");
    TEST_EXPECT_EQ((u64)(s64)r.err, (u64)0, "the admitted control returns no error");
    TEST_ASSERT(!r.cape, "no flag, plain service: uncaped");
    TEST_EXPECT_EQ((u64)r.n_uname, (u64)0x1234u, "uncaped: the attacher's principal (A-3 M4)");

    r = sc_cape_attach(false, SYS_ATTACH_9P_LOOSE);
    TEST_ASSERT(r.attached && r.loose && !r.cape, "LOOSE alone is not the cape");

    r = sc_attach_marked_9p_conn(/*mark_cape=*/true, /*mark_remote=*/false);
    TEST_ASSERT(r.attached, "attach over a cape-marked 9P-mode conn");
    TEST_ASSERT(!r.cape, "a cape mark on a 9P-mode conn capes nothing");
    TEST_EXPECT_EQ((u64)r.n_uname, (u64)0x1234u, "9P-mode conn: the attacher's principal");
}

void test_9p_srvconn_transport_cape_attach_srv(void) {
    s64 ret = 0;
    struct sc_cape_seen r = sc_srv_syscall_attach(/*service_cape=*/true, 0, &ret);
    TEST_ASSERT(ret >= 0 && r.attached, "SYS_ATTACH_9P_SRV over a DMSRVCAPE service attaches");
    TEST_ASSERT(r.cape, "SYS_ATTACH_9P_SRV: the poster's mark capes with no flag");
    TEST_EXPECT_EQ((u64)r.uid, (u64)0x1234u, "SYS_ATTACH_9P_SRV cape: the attacher owns it");
    TEST_EXPECT_EQ((u64)r.n_uname, (u64)PRINCIPAL_NONE, "SYS_ATTACH_9P_SRV cape: no user named");
    r = sc_srv_syscall_attach(false, SYS_ATTACH_9P_CAPE, &ret);
    TEST_EXPECT_EQ((u64)ret, (u64)(s64)-1, "SYS_ATTACH_9P_SRV refuses the cape flag");
    TEST_EXPECT_EQ((u64)r.n_uname, (u64)0xBAD0u, "the refused caped attach sent nothing");
    r = sc_srv_syscall_attach(false, SYS_ATTACH_9P_LOOSE, &ret);
    TEST_ASSERT(ret >= 0 && r.attached && r.loose && !r.cape,
                "SYS_ATTACH_9P_SRV: LOOSE reaches the helper, uncaped");
    r = sc_srv_syscall_attach(false, 0, &ret);
    TEST_ASSERT(ret >= 0 && r.attached && !r.cape, "SYS_ATTACH_9P_SRV, no flag: uncaped (control)");
    TEST_EXPECT_EQ((u64)r.n_uname, (u64)0x1234u, "SYS_ATTACH_9P_SRV, uncaped: the attacher's principal");
    r = sc_srv_syscall_attach(false, 0x8u, &ret);
    TEST_EXPECT_EQ((u64)ret, (u64)(s64)-1, "SYS_ATTACH_9P_SRV refuses an unknown flag bit");
    TEST_EXPECT_EQ((u64)r.n_uname, (u64)0xBAD0u, "the refused attach sent nothing");
}

// =============================================================================
// 9p_srvconn_transport.remote_attach -- the remote declaration (HAUL-DESIGN 4.8)
// through srvconn_attach_dev9p_root, the helper both /srv attach paths share. A
// conn from a DMSRVREMOTE service marks the session, in either service mode,
// and nothing else does; the flag word cannot ask for it over /srv, because
// there the poster declares. Each marked leg sits beside a plain control.
// =============================================================================

void test_9p_srvconn_transport_remote_attach(void) {
    struct sc_cape_seen r = sc_decl_attach(/*cape=*/false, /*remote=*/true, 0);
    TEST_ASSERT(r.attached, "attach over a DMSRVREMOTE byte service");
    TEST_ASSERT(r.remote, "a DMSRVREMOTE service marks the attach without a flag");
    TEST_ASSERT(!r.cape, "the remote mark is not the cape");
    TEST_EXPECT_EQ((u64)r.n_uname, (u64)0x1234u, "remote, uncaped: the attacher's principal");

    r = sc_decl_attach(false, false, 0);
    TEST_ASSERT(r.attached, "plain service (control)");
    TEST_ASSERT(!r.remote, "a plain service leaves the session unmarked");

    r = sc_decl_attach(true, true, 0);
    TEST_ASSERT(r.attached && r.remote && r.cape, "a caped remote service: both marks (Haul's post)");
    TEST_EXPECT_EQ((u64)r.n_uname, (u64)PRINCIPAL_NONE, "caped and remote: no user named");

    r = sc_decl_attach(false, true, SYS_ATTACH_9P_LOOSE);
    TEST_ASSERT(r.attached && r.remote && r.loose, "LOOSE over a remote service: loose and remote");

    // The flag word cannot ask for the mark over /srv: refused by errno, and the
    // call did run (SC_ERR_UNSET would say it never did).
    r = sc_decl_attach(false, false, SYS_ATTACH_9P_REMOTE);
    TEST_ASSERT(!r.attached, "the helper refuses the REMOTE flag: /srv marks by the poster alone");
    TEST_EXPECT_EQ((u64)(s64)r.err, (u64)(s64)-T_E_INVAL, "refused as invalid, and the call did run");

    r = sc_attach_marked_9p_conn(/*mark_cape=*/false, /*mark_remote=*/true);
    TEST_ASSERT(r.attached, "attach over a remote-marked 9P-mode conn");
    TEST_ASSERT(r.remote, "a remote mark on a 9P-mode conn marks the session");
    r = sc_attach_marked_9p_conn(false, false);
    TEST_ASSERT(r.attached && !r.remote, "an unmarked 9P-mode conn: unmarked (control)");
    r = sc_attach_marked_9p_conn(true, true);
    TEST_ASSERT(r.attached && r.remote && !r.cape,
                "a 9P-mode conn marked both ways: remote, and still uncaped");
}

void test_9p_srvconn_transport_remote_attach_srv(void) {
    s64 ret = 0;
    struct sc_cape_seen r = sc_srv_syscall_decl_attach(false, /*remote=*/true, 0, &ret);
    TEST_ASSERT(ret >= 0 && r.attached, "SYS_ATTACH_9P_SRV over a DMSRVREMOTE service attaches");
    TEST_ASSERT(r.remote, "SYS_ATTACH_9P_SRV: the poster's declaration marks with no flag");
    r = sc_srv_syscall_decl_attach(false, false, 0, &ret);
    TEST_ASSERT(ret >= 0 && r.attached && !r.remote, "SYS_ATTACH_9P_SRV over a plain service: unmarked");
    r = sc_srv_syscall_decl_attach(false, false, SYS_ATTACH_9P_REMOTE, &ret);
    TEST_EXPECT_EQ((u64)ret, (u64)(s64)-1, "SYS_ATTACH_9P_SRV refuses the REMOTE flag");
    TEST_EXPECT_EQ((u64)r.n_uname, (u64)0xBAD0u, "the refused remote attach sent nothing");
    r = sc_srv_syscall_decl_attach(false, true, SYS_ATTACH_9P_REMOTE, &ret);
    TEST_EXPECT_EQ((u64)ret, (u64)(s64)-1,
                   "the flag is refused even over a service already declared remote");
}

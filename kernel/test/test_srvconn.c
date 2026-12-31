// P5-corvus-srv-impl-a3a — kernel-internal tests for the SrvConn
// connection object and its bidirectional tsleep-bounded transport.
//
// Coverage:
//
//   srvconn.create_destroy
//     srvconn_create stamps the peer identity BY VALUE (CORVUS-DESIGN
//     §6.3); the connection is born LIVE with refcount 1; the stamped
//     identity survives the peer Proc being freed (no use-after-free);
//     the last srvconn_unref frees it.
//
//   srvconn.roundtrip
//     Bytes written by the kernel client (c2s) are read back by the
//     server side and vice versa (s2c); a server recv on an empty live
//     ring reads 0 (poll again); a client recv with data already
//     buffered returns at once without blocking.
//
//   srvconn.ring_capacity
//     A ring holds SRVCONN_RING_CAP bytes; a write into a full ring is
//     refused (0 accepted, never blocks); the ring wraps correctly
//     across a second fill/drain cycle.
//
//   srvconn.recv_blocks_then_wakes
//     A client recv on an empty ring blocks (THREAD_SLEEPING, the
//     connection's rendez waiter); a server send wakes it and it reads
//     the bytes.
//
//   srvconn.recv_deadline_timeout
//     A client recv past its deadline returns -1 with the timed-out
//     signal set; setting a fresh deadline clears the signal.
//
//   srvconn.teardown_eofs
//     After srvconn_teardown the connection is not live, residual bytes
//     still drain, then client recv reads EOF (0), server recv reads
//     EOF (-1), and every send is refused.
//
//   srvconn.teardown_wakes_blocked
//     srvconn_teardown wakes a client recv that is blocked on an empty
//     ring; it returns EOF (0) — a corvus crash never wedges a client.

#include "test.h"
#include "../../mm/slub.h"

#include <thylacine/proc.h>
#include <thylacine/errno.h>
#include <thylacine/dev.h>
#include <thylacine/devsrv.h>
#include <thylacine/spoor.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/srvconn.h>
#include <thylacine/9p_srvconn_transport.h>
#include <thylacine/9p_session.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

// ---------------------------------------------------------------------------
// Helpers.
// ---------------------------------------------------------------------------

static void fill_pattern(u8 *buf, long n, u8 seed) {
    for (long i = 0; i < n; i++) buf[i] = (u8)(seed + (u8)i);
}

static bool check_pattern(const u8 *buf, long n, u8 seed) {
    for (long i = 0; i < n; i++) {
        if (buf[i] != (u8)(seed + (u8)i)) return false;
    }
    return true;
}

static void drop_test_proc(struct Proc *p) {
    if (!p) return;
    test_proc_free_drained(p);
}

// ---------------------------------------------------------------------------
// srvconn.create_destroy
// ---------------------------------------------------------------------------

void test_srvconn_create_destroy(void) {
    u64 created0 = srvconn_total_created();
    u64 freed0   = srvconn_total_freed();

    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 want_stripes = proc_stripes(p);
    int want_pid     = p->pid;

    struct SrvConn *cn = srvconn_create(want_stripes, want_pid, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");
    TEST_EXPECT_EQ(srvconn_total_created(), created0 + 1,
        "create bumps the created counter");
    TEST_ASSERT(srvconn_is_live(cn), "a fresh connection is LIVE");
    TEST_EXPECT_EQ(cn->peer_stripes, want_stripes,
        "peer stripes stamped by value at create");
    TEST_EXPECT_EQ(cn->peer_pid, want_pid,
        "peer pid stamped by value at create");
    TEST_ASSERT(cn->peer_console == false, "peer console bit stamped");
    TEST_EXPECT_EQ(cn->ref, 1, "a fresh connection has refcount 1");

    // The peer Proc is freed — the by-value identity must survive it
    // (CORVUS-DESIGN §6.3: the SrvConn holds no raw Proc*).
    drop_test_proc(p);
    TEST_EXPECT_EQ(cn->peer_stripes, want_stripes,
        "stamped stripes survive the peer Proc being freed (no UAF)");

    srvconn_unref(cn);
    TEST_EXPECT_EQ(srvconn_total_freed(), freed0 + 1,
        "the last unref frees the connection");

    // Boot runs this fixture before resident service users. Constructors and
    // torn-but-retained transports must consume the SAME bounded capacity.
    // Alternating classes proves admission is shared rather than per class.
    TEST_EXPECT_EQ(srvconn_total_created(), srvconn_total_freed(),
        "capacity fixture starts without retained connections");
    struct SrvConn *held[SRV_MAX_CONNS];
    u32 nheld = 0, used = 0;
    while (used < SRV_CREDITS_GLOBAL) {
        bool bulk = (nheld & 1u) && SRV_CREDITS_GLOBAL - used >= 4;
        held[nheld] = srvconn_create(1, 1, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID,
                                    bulk ? SRVCONN_BULK_MSIZE : SRVCONN_MSIZE);
        TEST_ASSERT(held[nheld] != NULL, "admit mixed classes up to credit limit");
        used += bulk ? 4 : 1; nheld++;
    }
    struct srv_admission_snapshot snapshot;
    srv_domain_snapshot(NULL, &snapshot);
    TEST_EXPECT_EQ(snapshot.global_credits, 256u, "mixed classes consume exact credits");
    TEST_EXPECT_EQ(snapshot.global_count, nheld, "connection counts remain distinct");
    u64 at_limit = srvconn_total_created();
    TEST_ASSERT(srvconn_create(1, 1, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE) == NULL,
                "reject constructor beyond global capacity");
    srvconn_ref(held[0]);
    srvconn_teardown(held[0]);
    srvconn_teardown(held[0]);
    srvconn_unref(held[0]);
    TEST_ASSERT(srvconn_create(1, 1, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_BULK_MSIZE) == NULL,
                "teardown and nonfinal unref do not return capacity");
    TEST_EXPECT_EQ(srvconn_total_created(), at_limit,
                   "refused constructors do not count as created");
    srvconn_unref(held[0]);
    TEST_ASSERT(srvconn_create(1, 1, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_BULK_MSIZE) == NULL,
                "one credit cannot admit bulk");
    held[0] = srvconn_create(1, 1, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(held[0] != NULL, "final unref returns one capacity slot");
    TEST_ASSERT(srvconn_create(1, 1, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE) == NULL,
                "final unref returns exactly one slot");
    for (u32 i = 0; i < nheld; i++) srvconn_unref(held[i]);
    TEST_EXPECT_EQ(srvconn_total_created(), srvconn_total_freed(),
                   "capacity fixture releases every object");
    // The production structures/allocator also exercise the composed budget.
    struct SrvDomain *domains[SRV_MAX_DOMAINS];
    int err = 0;
    for (u32 i = 0; i < SRV_MAX_DOMAINS; i++) {
        domains[i] = srv_domain_create(&err);
        TEST_ASSERT(domains[i] && err == 0, "admit domain up to bound");
    }
    TEST_ASSERT(srv_domain_create(&err) == NULL && err == -T_E_NOSPC, "domain limit");
    for (u32 i = 0; i < SRV_CREDITS_SESSIONS; i++) {
        held[i] = srvconn_create_in(domains[i / SRV_CREDITS_DOMAIN], &err,
                                    1, 1, PRINCIPAL_INVALID, false, 2, PRINCIPAL_INVALID, SRVCONN_MSIZE);
        TEST_ASSERT(held[i], "session partition capacity");
        if (i == SRV_CREDITS_DOMAIN - 1)
            TEST_ASSERT(srvconn_create_in(domains[0], &err, 1, 1, PRINCIPAL_INVALID, false, 2, PRINCIPAL_INVALID,
                        SRVCONN_MSIZE) == NULL && err == -T_E_NOSPC, "per-domain cap");
    }
    TEST_ASSERT(srvconn_create_in(domains[3], &err, 1, 1, PRINCIPAL_INVALID, false, 2, PRINCIPAL_INVALID,
                SRVCONN_MSIZE) == NULL && err == -T_E_NOSPC, "combined session cap");
    for (u32 i = SRV_CREDITS_SESSIONS; i < SRV_MAX_CONNS; i++) {
        held[i] = srvconn_create(1, 1, PRINCIPAL_INVALID, false, 2, PRINCIPAL_INVALID, SRVCONN_MSIZE);
        TEST_ASSERT(held[i], "boot retains 64 credits at guest saturation");
    }
    srv_domain_unref(domains[0]);
    TEST_ASSERT(srv_domain_create(&err) == NULL, "connections retain retired domain ticket");
    for (u32 i = 0; i < SRV_CREDITS_DOMAIN; i++) srvconn_unref(held[i]);
    domains[0] = srv_domain_create(&err);
    TEST_ASSERT(domains[0], "last connection returns domain ticket");
    for (u32 i = SRV_CREDITS_DOMAIN; i < SRV_MAX_CONNS; i++) srvconn_unref(held[i]);
    for (u32 i = 0; i < SRV_MAX_DOMAINS; i++) srv_domain_unref(domains[i]);
    u32 n = 99;
    srv_domain_counts(NULL, NULL, NULL, NULL, &n);
    TEST_EXPECT_EQ(n, 0u, "all domain tickets returned");
}

// ---------------------------------------------------------------------------
// srvconn.roundtrip
// ---------------------------------------------------------------------------

void test_srvconn_roundtrip(void) {
    struct SrvConn *cn = srvconn_create(0x1111u, 11, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");

    u8 out[64];
    u8 in[64];

    // c2s: the kernel client writes, the server reads it back.
    fill_pattern(out, 40, 0x20);
    TEST_EXPECT_EQ(srvconn_client_send(cn, out, 40), 40L,
        "client_send accepts all 40 bytes");
    TEST_EXPECT_EQ(srvconn_server_recv(cn, in, sizeof in), 40L,
        "server_recv drains all 40 bytes");
    TEST_ASSERT(check_pattern(in, 40, 0x20), "c2s bytes round-trip intact");
    TEST_EXPECT_EQ(srvconn_server_recv(cn, in, sizeof in), 0L,
        "server_recv on an empty live ring reads 0 (poll again)");

    // s2c: the server writes, the kernel client reads it — data is
    // already buffered, so the recv returns at once without blocking.
    fill_pattern(out, 33, 0x80);
    TEST_EXPECT_EQ(srvconn_server_send(cn, out, 33), 33L,
        "server_send accepts all 33 bytes");
    TEST_EXPECT_EQ(srvconn_client_recv(cn, in, sizeof in), 33L,
        "client_recv returns buffered bytes without blocking");
    TEST_ASSERT(check_pattern(in, 33, 0x80), "s2c bytes round-trip intact");

    srvconn_unref(cn);
}

// ---------------------------------------------------------------------------
// srvconn.ring_capacity
// ---------------------------------------------------------------------------
//
// A 1 KiB scratch reused for chunked send/recv so the test never holds
// a SRVCONN_RING_CAP-sized buffer (which would bloat the kernel image's
// .bss against the 2 MiB L3-block ceiling).

static u8 g_sc_chunk[1024];

// sc_send_chunked — client-side send of `total` pattern bytes, ≤1 KiB
// per call. Returns true iff every chunk was fully accepted.
static bool sc_send_chunked(struct SrvConn *cn, long total, u8 seed) {
    for (long off = 0; off < total; ) {
        long want = total - off;
        if (want > (long)sizeof g_sc_chunk) want = (long)sizeof g_sc_chunk;
        for (long j = 0; j < want; j++) {
            g_sc_chunk[j] = (u8)(seed + (u8)(off + j));
        }
        if (srvconn_client_send(cn, g_sc_chunk, want) != want) return false;
        off += want;
    }
    return true;
}

// sc_recv_verify_chunked — server-side drain of `total` bytes, ≤1 KiB
// per call, verifying each against the (seed + index) pattern.
static bool sc_recv_verify_chunked(struct SrvConn *cn, long total, u8 seed) {
    for (long off = 0; off < total; ) {
        long want = total - off;
        if (want > (long)sizeof g_sc_chunk) want = (long)sizeof g_sc_chunk;
        if (srvconn_server_recv(cn, g_sc_chunk, want) != want) return false;
        for (long j = 0; j < want; j++) {
            if (g_sc_chunk[j] != (u8)(seed + (u8)(off + j))) return false;
        }
        off += want;
    }
    return true;
}

void test_srvconn_ring_capacity(void) {
    struct SrvConn *cn = srvconn_create(0x2222u, 22, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");

    // Fill c2s to capacity; one further byte is refused (0 accepted —
    // a full ring never blocks the writer).
    TEST_ASSERT(sc_send_chunked(cn, SRVCONN_RING_CAP, 0x01),
        "client_send fills the ring to capacity");
    u8 one = 0xee;
    TEST_EXPECT_EQ(srvconn_client_send(cn, &one, 1), 0L,
        "a write into a full ring is refused (0), never blocked");
    TEST_ASSERT(sc_recv_verify_chunked(cn, SRVCONN_RING_CAP, 0x01),
        "server_recv drains the full ring, bytes intact");

    // The first 5 KiB fill/drain positions head + tail mid-ring; the
    // second then crosses the ring's end — exercising the two-segment
    // wrap in both chan_ring_write and chan_ring_read.
    TEST_ASSERT(sc_send_chunked(cn, 5000, 0x40), "pre-wrap fill accepted");
    TEST_ASSERT(sc_recv_verify_chunked(cn, 5000, 0x40),
        "pre-wrap drain intact");
    TEST_ASSERT(sc_send_chunked(cn, 5000, 0x90),
        "wrapping fill accepted");
    TEST_ASSERT(sc_recv_verify_chunked(cn, 5000, 0x90),
        "wrapping drain returns all bytes across the ring's end");

    srvconn_unref(cn);
}

// ---------------------------------------------------------------------------
// Threaded recv handoff — shared state.
// ---------------------------------------------------------------------------
//
//   g_sc_conn  — the connection under test.
//   g_sc_ran   — consumer increments: pre-recv → 1, post-recv → 2.
//   g_sc_ret   — the value srvconn_client_recv returned in the consumer.
//   g_sc_buf   — the consumer's recv destination.

static struct SrvConn   *g_sc_conn;
static volatile u32      g_sc_ran;
static volatile long     g_sc_ret;
static u8                g_sc_buf[64];

// The blocking helpers run in test_dying slots: threads of fresh Procs, so a
// kill ends one asleep in a conn (each wait returns on its own Proc's death,
// #811), and the runner's sweep kills and reaps one a failed test left.
static struct test_dying g_srv_slot[2];

// Waits for slot i's fn to return, then reaps it. False if it never returned --
// the slot is the sweep's then, and the helper may still use the conn, which
// must stay -- or if the reap failed (with its own message).
static bool srv_reap(u32 i) {
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_srv_slot[i]));
    if (!test_dying_done(&g_srv_slot[i])) return false;
    test_dying_reap(&g_srv_slot[i]);
    return g_srv_slot[i].proc == NULL;
}

static void sc_recv_consumer(void *arg) {
    (void)arg;
    g_sc_ran++;                                          // → 1: pre-recv
    g_sc_ret = srvconn_client_recv(g_sc_conn, g_sc_buf, sizeof g_sc_buf);
    g_sc_ran++;                                          // → 2: post-recv
}

// ---------------------------------------------------------------------------
// srvconn.recv_blocks_then_wakes
// ---------------------------------------------------------------------------

void test_srvconn_recv_blocks_then_wakes(void) {
    struct SrvConn *cn = srvconn_create(0x3333u, 33, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");

    g_sc_conn = cn;
    g_sc_ran  = 0;
    g_sc_ret  = -999;

    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");

    TEST_ASSERT(test_dying_start(&g_srv_slot[0], sc_recv_consumer, NULL, /*dead_now=*/false),
                "start the consumer");

    // Yield: consumer runs, increments to 1, blocks in client_recv on
    // the empty s2c ring (no deadline) → SLEEPING.
    TEST_YIELD_UNTIL(g_sc_ran >= 1u && test_dying_parked(&g_srv_slot[0]));
    TEST_EXPECT_EQ(g_sc_ran, 1u, "consumer ran once before blocking");
    TEST_ASSERT(test_dying_parked(&g_srv_slot[0]),
        "consumer is SLEEPING inside client_recv");
    TEST_ASSERT(test_dying_is(&g_srv_slot[0], cn->s2c.rendez.waiter),
        "consumer is the s2c rendez waiter");

    // The server writes — the wakeup releases the blocked consumer.
    u8 out[16];
    fill_pattern(out, 16, 0x55);
    TEST_EXPECT_EQ(srvconn_server_send(cn, out, 16), 16L,
        "server_send accepts the bytes");

    TEST_YIELD_UNTIL(g_sc_ran >= 2u);
    TEST_EXPECT_EQ(g_sc_ran, 2u, "consumer resumed past the recv");
    TEST_EXPECT_EQ(g_sc_ret, 16L, "client_recv returned the 16 bytes");
    TEST_ASSERT(check_pattern(g_sc_buf, 16, 0x55),
        "the woken consumer read the server's bytes intact");

    TEST_ASSERT(srv_reap(0), "the helper returned and was reaped");
    srvconn_unref(cn);
}

// ---------------------------------------------------------------------------
// srvconn.server_send_blocks_then_drain_wakes (#348)
// ---------------------------------------------------------------------------
//
// The s2c twin of recv_blocks_then_wakes. A blocking SERVER send into a
// FULL s2c ring must PARK on wrendez (the new #348 behavior) -- never
// return 0, which a 9P-server Proc's write_full treats as EPIPE and closes
// the kernel-attached mount on (the go-build EIO cascade). The kernel
// client's drain (srvconn_client_recv) must then WAKE the producer to
// deliver the whole payload. Non-vacuous: pre-fix srvconn_server_send
// returned 0 on a full ring (no wrendez, no park).

static struct SrvConn   *g_ss_conn;
static volatile u32      g_ss_ran;       // producer: pre-send → 1, post-send → 2
static volatile long     g_ss_ret;       // server_send_blocking's return value
static u8                g_ss_payload[256];

static void ss_send_producer(void *arg) {
    (void)arg;
    g_ss_ran++;                                          // → 1: pre-send
    g_ss_ret = srvconn_server_send_blocking(g_ss_conn, g_ss_payload,
                                            (long)sizeof g_ss_payload);
    g_ss_ran++;                                          // → 2: post-send
}

void test_srvconn_server_send_blocks_then_drain_wakes(void) {
    struct SrvConn *cn = srvconn_create(0x6666u, 66, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");

    g_ss_conn   = cn;
    g_ss_ran    = 0;
    g_ss_ret    = -999;
    fill_pattern(g_ss_payload, sizeof g_ss_payload, 0x55);

    // Fill s2c to capacity with a continuous 0xAA ramp via the non-blocking
    // server_send (≤1 KiB chunks — no SRVCONN_RING_CAP stack buffer). The
    // producer's first chan_produce then writes nothing and parks.
    long filled = 0;
    while (filled < (long)SRVCONN_RING_CAP) {
        long want = (long)SRVCONN_RING_CAP - filled;
        if (want > (long)sizeof g_sc_chunk) want = (long)sizeof g_sc_chunk;
        for (long j = 0; j < want; j++)
            g_sc_chunk[j] = (u8)(0xAA + (u8)(filled + j));
        TEST_EXPECT_EQ(srvconn_server_send(cn, g_sc_chunk, want), want,
            "s2c prefill chunk accepted");
        filled += want;
    }
    TEST_EXPECT_EQ(cn->s2c.count, SRVCONN_RING_CAP, "s2c filled to capacity");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty at test entry");

    TEST_ASSERT(test_dying_start(&g_srv_slot[0], ss_send_producer, NULL, /*dead_now=*/false),
                "start the producer");

    // Yield: producer runs, increments to 1, writes nothing (s2c is full),
    // and PARKS on wrendez -- the load-bearing #348 behavior. Pre-fix it
    // would have returned 0 here and incremented to 2.
    TEST_YIELD_UNTIL(g_ss_ran >= 1u && test_dying_parked(&g_srv_slot[0]));
    TEST_EXPECT_EQ(g_ss_ran, 1u, "producer ran once before blocking");
    TEST_ASSERT(test_dying_parked(&g_srv_slot[0]),
        "producer is SLEEPING inside server_send_blocking");
    TEST_ASSERT(test_dying_is(&g_srv_slot[0], cn->s2c.wrendez.waiter),
        "producer parked on the s2c WRENDEZ (the new #348 mechanism)");
    TEST_ASSERT(cn->s2c.rendez.waiter == NULL,
        "the reader rendez has NO waiter -- separate from wrendez");
    TEST_ASSERT(cn->s2c.writing == true,
        "the single-writer busy-guard is held across the park");
    TEST_EXPECT_EQ(g_ss_ret, -999L, "producer has NOT returned (still blocked)");

    // The kernel client drains s2c -> the drain-wake (wakeup wrendez)
    // releases the producer. One 256-byte drain frees enough room.
    u8 in[256];
    TEST_EXPECT_EQ(srvconn_client_recv(cn, in, sizeof in), 256L,
        "client_recv drains a chunk of the prefill");

    TEST_YIELD_UNTIL(g_ss_ran >= 2u);
    TEST_EXPECT_EQ(g_ss_ran, 2u, "producer resumed past the blocking send");
    TEST_EXPECT_EQ(g_ss_ret, (long)sizeof g_ss_payload,
        "server_send_blocking delivered the WHOLE payload");
    TEST_ASSERT(cn->s2c.writing == false,
        "the busy-guard is released after the send completes");

    // Verify the payload landed intact at the tail. After the 256-byte
    // drain + the producer's 256-byte write, s2c holds (CAP-256) prefill
    // (0xAA ramp from offset 256) then the 256-byte payload (0x55 ramp).
    long off = 256;
    long remain = (long)SRVCONN_RING_CAP - 256;
    while (remain > 0) {
        long want = remain;
        if (want > (long)sizeof in) want = (long)sizeof in;
        TEST_EXPECT_EQ(srvconn_client_recv(cn, in, want), want,
            "drain remaining prefill");
        for (long j = 0; j < want; j++)
            TEST_ASSERT(in[j] == (u8)(0xAA + (u8)(off + j)),
                "prefill byte intact");
        off += want;
        remain -= want;
    }
    TEST_EXPECT_EQ(srvconn_client_recv(cn, in, 256), 256L, "drain payload");
    TEST_ASSERT(check_pattern(in, 256, 0x55),
        "the producer's payload landed intact at the stream tail");

    TEST_ASSERT(srv_reap(0), "the helper returned and was reaped");
    srvconn_unref(cn);
}

// ---------------------------------------------------------------------------
// srvconn.recv_deadline_timeout
// ---------------------------------------------------------------------------

void test_srvconn_recv_deadline_timeout(void) {
    struct SrvConn *cn = srvconn_create(0x4444u, 44, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");

    // deadline_ns == 1 — a timestamp long in the past. The s2c ring is
    // empty, so client_recv must time out at once rather than block.
    srvconn_set_client_deadline(cn, 1);

    u8 in[16];
    TEST_EXPECT_EQ(srvconn_client_recv(cn, in, sizeof in), -1L,
        "client_recv past its deadline returns -1");

    srvconn_unref(cn);
}

// ---------------------------------------------------------------------------
// srvconn.teardown_eofs
// ---------------------------------------------------------------------------

void test_srvconn_teardown_eofs(void) {
    struct SrvConn *cn = srvconn_create(0x5555u, 55, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");

    // Buffer residual bytes in BOTH directions, then tear down. The
    // residual must still drain before EOF surfaces.
    u8 out[16];
    u8 in[16];
    fill_pattern(out, 8, 0x10);
    TEST_EXPECT_EQ(srvconn_client_send(cn, out, 8), 8L, "c2s residual queued");
    fill_pattern(out, 8, 0x90);
    TEST_EXPECT_EQ(srvconn_server_send(cn, out, 8), 8L, "s2c residual queued");

    srvconn_teardown(cn);
    TEST_ASSERT(srvconn_is_live(cn) == false,
        "the connection is no longer live after teardown");

    // Residual drains first.
    TEST_EXPECT_EQ(srvconn_server_recv(cn, in, sizeof in), 8L,
        "server_recv drains the c2s residual after teardown");
    TEST_ASSERT(check_pattern(in, 8, 0x10), "c2s residual intact");
    TEST_EXPECT_EQ(srvconn_client_recv(cn, in, sizeof in), 8L,
        "client_recv drains the s2c residual after teardown");
    TEST_ASSERT(check_pattern(in, 8, 0x90), "s2c residual intact");

    // Drained — now EOF surfaces on each side.
    TEST_EXPECT_EQ(srvconn_client_recv(cn, in, sizeof in), 0L,
        "client_recv reads EOF (0) once the ring is drained");
    TEST_EXPECT_EQ(srvconn_server_recv(cn, in, sizeof in), -1L,
        "server_recv reads EOF (-1) once the ring is drained");

    // Every send is refused after teardown.
    TEST_EXPECT_EQ(srvconn_client_send(cn, out, 8), -1L,
        "client_send is refused after teardown");
    TEST_EXPECT_EQ(srvconn_server_send(cn, out, 8), -1L,
        "server_send is refused after teardown");

    // Teardown is idempotent.
    srvconn_teardown(cn);
    TEST_ASSERT(srvconn_is_live(cn) == false, "teardown is idempotent");

    srvconn_unref(cn);
}

// ---------------------------------------------------------------------------
// srvconn.teardown_wakes_blocked
// ---------------------------------------------------------------------------

void test_srvconn_teardown_wakes_blocked(void) {
    struct SrvConn *cn = srvconn_create(0x6666u, 66, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");

    g_sc_conn = cn;
    g_sc_ran  = 0;
    g_sc_ret  = -999;

    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");

    TEST_ASSERT(test_dying_start(&g_srv_slot[0], sc_recv_consumer, NULL, /*dead_now=*/false),
                "start the consumer");

    // Yield: consumer blocks in client_recv on the empty s2c ring.
    TEST_YIELD_UNTIL(g_sc_ran >= 1u && test_dying_parked(&g_srv_slot[0]));
    TEST_EXPECT_EQ(g_sc_ran, 1u, "consumer ran once before blocking");
    TEST_ASSERT(test_dying_parked(&g_srv_slot[0]),
        "consumer is SLEEPING inside client_recv");

    // Teardown — modeling a corvus crash — must wake the blocked
    // consumer with EOF, never wedge it.
    srvconn_teardown(cn);

    TEST_YIELD_UNTIL(g_sc_ran >= 2u);
    TEST_EXPECT_EQ(g_sc_ran, 2u, "teardown released the blocked consumer");
    TEST_EXPECT_EQ(g_sc_ret, 0L, "the woken consumer read EOF (0)");

    TEST_ASSERT(srv_reap(0), "the helper returned and was reaped");
    srvconn_unref(cn);
}

// ---------------------------------------------------------------------------
// srvconn.bulk_ring_class (CF-3 B)
// ---------------------------------------------------------------------------
//
// A DMSRVBULK-class conn carries rings of 2 x SRVCONN_BULK_MSIZE and
// reports its msize; anything outside the two-point class policy is
// rejected. The >64 KiB stream round-trip is the load-bearing part:
// pre-CF-3-B the ring capacity was a compile-time 64 KiB, so buffering
// 96 KiB without a drain was impossible -- this proves the dynamic cap
// (and the word-wise chan_copy) end to end.

void test_srvconn_bulk_ring_class(void) {
    // The two-point policy: anything else is refused.
    TEST_ASSERT(srvconn_create(1, 1, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, 12345u) == NULL,
        "an arbitrary ring msize is rejected");
    TEST_ASSERT(srvconn_create(1, 1, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, 0u) == NULL,
        "a zero ring msize is rejected");

    struct SrvConn *cn = srvconn_create(0x7777u, 77, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID,
                                        SRVCONN_BULK_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create(bulk)");
    TEST_EXPECT_EQ(srvconn_msize(cn), SRVCONN_BULK_MSIZE,
        "bulk conn reports the bulk msize");
    TEST_EXPECT_EQ(cn->c2s.cap, 2u * SRVCONN_BULK_MSIZE,
        "c2s ring sized 2x the bulk msize");
    TEST_EXPECT_EQ(cn->s2c.cap, 2u * SRVCONN_BULK_MSIZE,
        "s2c ring sized 2x the bulk msize");

    // Buffer 96 KiB into c2s WITHOUT a drain (impossible at the old
    // 64 KiB cap), then drain + byte-verify the ramp.
    const long total = 96 * 1024;
    long put = 0;
    while (put < total) {
        long want = total - put;
        if (want > (long)sizeof g_sc_chunk) want = (long)sizeof g_sc_chunk;
        for (long j = 0; j < want; j++)
            g_sc_chunk[j] = (u8)(0x30 + (u8)(put + j));
        TEST_EXPECT_EQ(srvconn_client_send(cn, g_sc_chunk, want), want,
            "bulk c2s accepts the chunk whole (past the old 64 KiB cap)");
        put += want;
    }
    TEST_EXPECT_EQ(cn->c2s.count, (u32)total, "96 KiB buffered undrained");

    long got = 0;
    while (got < total) {
        long want = total - got;
        if (want > (long)sizeof g_sc_chunk) want = (long)sizeof g_sc_chunk;
        TEST_EXPECT_EQ(srvconn_server_recv(cn, g_sc_chunk, want), want,
            "bulk c2s drains the chunk whole");
        for (long j = 0; j < want; j++)
            TEST_ASSERT(g_sc_chunk[j] == (u8)(0x30 + (u8)(got + j)),
                "bulk stream byte intact (word-wise chan_copy)");
        got += want;
    }
    TEST_EXPECT_EQ(cn->c2s.count, 0u, "bulk ring fully drained");

    // The kernel client's ALL-OR-NOTHING frame send must accept a
    // bulk-class frame whole on the empty bulk ring -- the boot-wedge
    // regression: a stale default-cap `freeb` bound in
    // srvconn_client_send_frame made a 128 KiB Twrite frame "not fit"
    // (65536 - count vs n), so its sender EAGAIN-spun forever on
    // the FIRST bulk write (the fsbench hang). 96 KiB > the old 64 KiB
    // cap; must be accepted whole, frame-atomically, in ONE call.
    {
        const long bigframe_len = 96 * 1024;
        u8 *bigframe = kmalloc((size_t)bigframe_len, 0);   // not a static: the image's L3 window
        TEST_ASSERT(bigframe != NULL, "kmalloc the big frame");
        for (long j = 0; j < bigframe_len; j++)
            bigframe[j] = (u8)(0x51 + (u8)j);
        TEST_EXPECT_EQ(srvconn_client_send_frame(cn, bigframe,
                                                 bigframe_len),
                       bigframe_len,
            "a >default-cap frame is accepted WHOLE on the bulk ring "
            "(the fsbench-wedge regression)");
        long drained = 0;
        while (drained < bigframe_len) {
            long want = bigframe_len - drained;
            if (want > (long)sizeof g_sc_chunk) want = (long)sizeof g_sc_chunk;
            TEST_EXPECT_EQ(srvconn_server_recv(cn, g_sc_chunk, want), want,
                "drain the big frame");
            for (long j = 0; j < want; j++)
                TEST_ASSERT(g_sc_chunk[j] == (u8)(0x51 + (u8)(drained + j)),
                    "big-frame byte intact");
            drained += want;
        }
        kfree(bigframe);
    }

    // A default conn still reports the default class.
    struct SrvConn *dn = srvconn_create(0x7778u, 78, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(dn != NULL, "srvconn_create(default)");
    TEST_EXPECT_EQ(srvconn_msize(dn), SRVCONN_MSIZE,
        "default conn reports the default msize");
    TEST_EXPECT_EQ(dn->s2c.cap, SRVCONN_RING_CAP,
        "default ring cap unchanged (2x 32 KiB)");
    srvconn_unref(dn);
    srvconn_unref(cn);
}

// ---------------------------------------------------------------------------
// srvconn.role_park_second_writer (#354)
// ---------------------------------------------------------------------------
//
// TWO concurrent blocking producers on one s2c: the second must PARK on
// the role list until the first finishes, then deliver -- with the two
// payloads call-atomic (A's bytes fully precede B's). Pre-#354 the
// second writer was refused -1 the instant it contended, which a POSIX
// server's write_full treats as EPIPE -> mount close (the #348-audit F1
// latent, live once stratumd went threaded at CF-2). Non-vacuous: on
// pre-fix code g_rp_ret_b reads -1 after the first sched().

static struct SrvConn   *g_rp_conn;
static volatile u32      g_rp_ran_a, g_rp_ran_b;
static volatile long     g_rp_ret_a, g_rp_ret_b;
static u8                g_rp_payload_a[256];
static u8                g_rp_payload_b[256];

static void rp_send_producer_a(void *arg) {
    (void)arg;
    g_rp_ran_a++;
    g_rp_ret_a = srvconn_server_send_blocking(g_rp_conn, g_rp_payload_a,
                                              (long)sizeof g_rp_payload_a);
    g_rp_ran_a++;
}

static void rp_send_producer_b(void *arg) {
    (void)arg;
    g_rp_ran_b++;
    g_rp_ret_b = srvconn_server_send_blocking(g_rp_conn, g_rp_payload_b,
                                              (long)sizeof g_rp_payload_b);
    g_rp_ran_b++;
}

void test_srvconn_role_park_second_writer(void) {
    struct SrvConn *cn = srvconn_create(0x8888u, 88, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");

    g_rp_conn = cn;
    g_rp_ran_a = g_rp_ran_b = 0;
    g_rp_ret_a = g_rp_ret_b = -999;
    fill_pattern(g_rp_payload_a, sizeof g_rp_payload_a, 0x55);
    fill_pattern(g_rp_payload_b, sizeof g_rp_payload_b, 0x66);

    // Fill s2c to capacity so producer A parks mid-delivery holding the
    // writing role, and producer B then contends the ROLE itself.
    long filled = 0;
    while (filled < (long)cn->s2c.cap) {
        long want = (long)cn->s2c.cap - filled;
        if (want > (long)sizeof g_sc_chunk) want = (long)sizeof g_sc_chunk;
        for (long j = 0; j < want; j++)
            g_sc_chunk[j] = (u8)(0xAA + (u8)(filled + j));
        TEST_EXPECT_EQ(srvconn_server_send(cn, g_sc_chunk, want), want,
            "s2c prefill chunk accepted");
        filled += want;
    }
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty at test entry");

    TEST_ASSERT(test_dying_start(&g_srv_slot[0], rp_send_producer_a, NULL, /*dead_now=*/false),
                "start producer A");
    TEST_YIELD_UNTIL(g_rp_ran_a >= 1u && test_dying_parked(&g_srv_slot[0]));
    TEST_EXPECT_EQ(g_rp_ran_a, 1u, "producer A parked mid-send (ring full)");
    TEST_ASSERT(cn->s2c.writing == true, "A holds the writing role");

    TEST_ASSERT(test_dying_start(&g_srv_slot[1], rp_send_producer_b, NULL, /*dead_now=*/false),
                "start producer B");
    TEST_YIELD_UNTIL(g_rp_ran_b >= 1u && test_dying_parked(&g_srv_slot[1]));
    // THE #354 ASSERTION: B contended the held role and PARKED -- it did
    // NOT return -1. Pre-fix this reads g_rp_ret_b == -1 with ran_b == 2.
    TEST_EXPECT_EQ(g_rp_ran_b, 1u, "producer B parked on the ROLE");
    TEST_EXPECT_EQ(g_rp_ret_b, -999L,
        "producer B was NOT refused -1 (the pre-#354 behavior)");
    TEST_ASSERT(test_dying_parked(&g_srv_slot[1]),
        "producer B is SLEEPING in the role wait");

    // Drain the whole prefill; A completes + releases the role; B then
    // acquires, delivers, and both payloads sit in order at the tail.
    u8 in[256];
    long remain = (long)cn->s2c.cap;
    long off = 0;
    while (remain > 0) {
        long want = remain > (long)sizeof in ? (long)sizeof in : remain;
        TEST_EXPECT_EQ(srvconn_client_recv(cn, in, want), want,
            "drain prefill");
        for (long j = 0; j < want; j++)
            TEST_ASSERT(in[j] == (u8)(0xAA + (u8)(off + j)),
                "prefill byte intact");
        off += want;
        remain -= want;
        sched();   // let A (then B) resume as room frees
    }
    TEST_YIELD_UNTIL(g_rp_ran_a >= 2u && g_rp_ran_b >= 2u);
    TEST_EXPECT_EQ(g_rp_ran_a, 2u, "producer A completed");
    TEST_EXPECT_EQ(g_rp_ran_b, 2u, "producer B completed after the role park");
    TEST_EXPECT_EQ(g_rp_ret_a, (long)sizeof g_rp_payload_a, "A whole payload");
    TEST_EXPECT_EQ(g_rp_ret_b, (long)sizeof g_rp_payload_b, "B whole payload");
    TEST_ASSERT(cn->s2c.writing == false, "the role is released");

    // Call atomicity: A's 256 bytes fully precede B's (the role was held
    // across A's whole multi-chunk delivery).
    TEST_EXPECT_EQ(srvconn_client_recv(cn, in, 256), 256L, "drain A");
    TEST_ASSERT(check_pattern(in, 256, 0x55), "A's payload contiguous");
    TEST_EXPECT_EQ(srvconn_client_recv(cn, in, 256), 256L, "drain B");
    TEST_ASSERT(check_pattern(in, 256, 0x66), "B's payload after A's");

    TEST_ASSERT(srv_reap(0), "the helper returned and was reaped");
    TEST_ASSERT(srv_reap(1), "the helper returned and was reaped");
    srvconn_unref(cn);
}

// ---------------------------------------------------------------------------
// srvconn.role_park_second_reader (#354)
// ---------------------------------------------------------------------------
//
// TWO concurrent blocking consumers on one s2c: the second parks on the
// role list (pre-#354: refused -1 -- the RW-4 R2-F1 guard's contention
// shape) and reads once the first finishes.

static volatile long g_rr_ret_a, g_rr_ret_b;
static volatile u32  g_rr_ran_a, g_rr_ran_b;
static u8            g_rr_buf_a[64];
static u8            g_rr_buf_b[64];

static void rr_recv_consumer_a(void *arg) {
    (void)arg;
    g_rr_ran_a++;
    g_rr_ret_a = srvconn_client_recv(g_rp_conn, g_rr_buf_a,
                                     (long)sizeof g_rr_buf_a);
    g_rr_ran_a++;
}

static void rr_recv_consumer_b(void *arg) {
    (void)arg;
    g_rr_ran_b++;
    g_rr_ret_b = srvconn_client_recv(g_rp_conn, g_rr_buf_b,
                                     (long)sizeof g_rr_buf_b);
    g_rr_ran_b++;
}

void test_srvconn_role_park_second_reader(void) {
    struct SrvConn *cn = srvconn_create(0x9999u, 99, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");

    g_rp_conn = cn;
    g_rr_ran_a = g_rr_ran_b = 0;
    g_rr_ret_a = g_rr_ret_b = -999;

    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty at test entry");

    TEST_ASSERT(test_dying_start(&g_srv_slot[0], rr_recv_consumer_a, NULL, /*dead_now=*/false),
                "start consumer A");
    TEST_YIELD_UNTIL(g_rr_ran_a >= 1u && test_dying_parked(&g_srv_slot[0]));
    TEST_EXPECT_EQ(g_rr_ran_a, 1u, "consumer A parked on empty s2c");
    TEST_ASSERT(cn->s2c.reading == true, "A holds the reading role");

    TEST_ASSERT(test_dying_start(&g_srv_slot[1], rr_recv_consumer_b, NULL, /*dead_now=*/false),
                "start consumer B");
    TEST_YIELD_UNTIL(g_rr_ran_b >= 1u && test_dying_parked(&g_srv_slot[1]));
    // THE #354 ASSERTION: B parked on the role instead of returning -1.
    TEST_EXPECT_EQ(g_rr_ran_b, 1u, "consumer B parked on the ROLE");
    TEST_EXPECT_EQ(g_rr_ret_b, -999L,
        "consumer B was NOT refused -1 (the pre-#354 behavior)");

    // First 64-byte delivery: A (the data-parked role holder) consumes,
    // releases the role; B acquires and parks on data.
    fill_pattern(g_sc_chunk, 64, 0x21);
    TEST_EXPECT_EQ(srvconn_server_send(cn, g_sc_chunk, 64), 64L, "send #1");
    TEST_YIELD_UNTIL(g_rr_ran_a >= 2u);
    TEST_EXPECT_EQ(g_rr_ran_a, 2u, "consumer A completed");
    TEST_EXPECT_EQ(g_rr_ret_a, 64L, "A read the first chunk");
    TEST_ASSERT(check_pattern(g_rr_buf_a, 64, 0x21), "A's bytes intact");

    // B acquires the role A just released and parks on data. `reading` is the
    // observable: A's release (inside its recv, so already done once ran_a
    // reached 2) clears it, and B's acquire sets it again. B's STATE cannot
    // serve here -- it is SLEEPING both before and after the handoff.
    TEST_YIELD_UNTIL(cn->s2c.reading == true);
    fill_pattern(g_sc_chunk, 64, 0x42);
    TEST_EXPECT_EQ(srvconn_server_send(cn, g_sc_chunk, 64), 64L, "send #2");
    TEST_YIELD_UNTIL(g_rr_ran_b >= 2u);
    TEST_EXPECT_EQ(g_rr_ran_b, 2u, "consumer B completed after the role park");
    TEST_EXPECT_EQ(g_rr_ret_b, 64L, "B read the second chunk");
    TEST_ASSERT(check_pattern(g_rr_buf_b, 64, 0x42), "B's bytes intact");
    TEST_ASSERT(cn->s2c.reading == false, "the role is released");

    TEST_ASSERT(srv_reap(0), "the helper returned and was reaped");
    TEST_ASSERT(srv_reap(1), "the helper returned and was reaped");
    srvconn_unref(cn);
}

// ---------------------------------------------------------------------------
// srvconn.role_timeout_keeps_the_holders_role
// ---------------------------------------------------------------------------
//
// A contender whose deadline passes while it waits for the reader role leaves
// without it. tsleep's TSLEEP_TIMEDOUT is 0, which chan_role_acquire also
// answers for a role held: a timed-out contender that took it for "held" went
// on as the holder and released the role the sleeping holder still had, and a
// third reader could then sleep on s2c.rendez beside the first (the
// single-waiter extinction). Asserts after the teardown, so a red leaves no
// thread parked.

#define RT_DEADLINE_NS (20ull * 1000ull * 1000ull)

static struct SrvConn *volatile g_rt_conn;
static volatile long g_rt_ret;
static volatile u32  g_rt_ran;
static volatile bool g_rt_exited;
static u8            g_rt_buf[16];

static void rt_holder(void) {
    g_rt_ran++;
    g_rt_ret = srvconn_client_recv(g_rt_conn, g_rt_buf, (long)sizeof g_rt_buf);
    g_rt_ran++;
    test_kthread_park_terminal(&g_rt_exited);
}

void test_srvconn_role_timeout_keeps_the_holders_role(void) {
    struct SrvConn *cn = srvconn_create(0xBBBBu, 112, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "premise: srvconn_create");
    g_rt_conn   = cn;
    g_rt_ran    = 0;
    g_rt_ret    = -999;
    g_rt_exited = false;

    struct Thread *a = test_kthread_create(rt_holder);
    if (a) ready(a);
    if (a) TEST_YIELD_UNTIL_SOFT(a->state == THREAD_SLEEPING && cn->s2c.reading);
    bool parked = a && g_rt_ran == 1u && a->state == THREAD_SLEEPING && cn->s2c.reading;
    long rc = -999;
    u64 waited = 0;
    bool kept = false;
    if (parked) {
        u8 in[16];
        u64 t0 = timer_now_ns();
        srvconn_set_client_deadline(cn, t0 + RT_DEADLINE_NS);
        rc = srvconn_client_recv(cn, in, (long)sizeof in);
        waited = timer_now_ns() - t0;
        kept = cn->s2c.reading && g_rt_ran == 1u && a->state == THREAD_SLEEPING;
        srvconn_set_client_deadline(cn, 0);
    }
    bool ctl = false;
    if (parked) {
        u8 five[5] = { 1, 2, 3, 4, 5 };
        if (srvconn_server_send(cn, five, 5) == 5L) {
            TEST_YIELD_UNTIL_SOFT(g_rt_ran >= 2u);
            ctl = g_rt_ran >= 2u && g_rt_ret == 5L;
        }
    }
    srvconn_teardown(cn);
    bool clean = true;
    if (a) {
        TEST_YIELD_UNTIL_SOFT(g_rt_exited);
        if (!g_rt_exited || !test_kthread_join_free(a, &g_rt_exited)) clean = false;
    }
    if (clean) srvconn_unref(cn);
    TEST_ASSERT(a != NULL, "premise: thread_create");
    TEST_ASSERT(parked, "premise: the holder parked on an empty s2c, holding the reader role");
    TEST_EXPECT_EQ(rc, -1L, "the contender's recv timed out at the role wait");
    TEST_ASSERT(waited + 1000000ull >= RT_DEADLINE_NS, "control: it waited out its deadline, to a millisecond");
    TEST_ASSERT(kept, "and left the role with its holder, still asleep");
    TEST_ASSERT(ctl, "control: the holder read the server's next send");
    TEST_ASSERT(clean, "the holder exited");
}

// ---------------------------------------------------------------------------
// srvconn.client_send_blocking_backpressure (CF-3 B)
// ---------------------------------------------------------------------------
//
// The c2s twin of srvconn.server_send_blocks_then_drain_wakes: a blocking
// CLIENT send into a FULL c2s ring parks on c2s.wrendez (never returns 0
// -- the per-user stratumd proxy's write_full would EPIPE-close its
// upstream mount on a 0); the SERVER's drain (srvconn_server_recv) wakes
// it to deliver the whole payload. Non-vacuous: pre-CF-3-B the client arm
// was the non-blocking srvconn_client_send, which returns a short/0 count
// on a full ring and never parks.

static volatile u32  g_cs_ran;
static volatile long g_cs_ret;
static u8            g_cs_payload[256];

static void cs_send_producer(void *arg) {
    (void)arg;
    g_cs_ran++;
    g_cs_ret = srvconn_client_send_blocking(g_rp_conn, g_cs_payload,
                                            (long)sizeof g_cs_payload);
    g_cs_ran++;
}

void test_srvconn_client_send_blocking_backpressure(void) {
    struct SrvConn *cn = srvconn_create(0xAAAAu, 110, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");

    g_rp_conn  = cn;
    g_cs_ran    = 0;
    g_cs_ret    = -999;
    fill_pattern(g_cs_payload, sizeof g_cs_payload, 0x77);

    // Fill c2s to capacity via the non-blocking client send.
    long filled = 0;
    while (filled < (long)cn->c2s.cap) {
        long want = (long)cn->c2s.cap - filled;
        if (want > (long)sizeof g_sc_chunk) want = (long)sizeof g_sc_chunk;
        for (long j = 0; j < want; j++)
            g_sc_chunk[j] = (u8)(0x11 + (u8)(filled + j));
        TEST_EXPECT_EQ(srvconn_client_send(cn, g_sc_chunk, want), want,
            "c2s prefill chunk accepted");
        filled += want;
    }
    TEST_EXPECT_EQ(cn->c2s.count, cn->c2s.cap, "c2s filled to capacity");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty at test entry");

    TEST_ASSERT(test_dying_start(&g_srv_slot[0], cs_send_producer, NULL, /*dead_now=*/false),
                "start the producer");
    TEST_YIELD_UNTIL(g_cs_ran >= 1u && test_dying_parked(&g_srv_slot[0]));
    TEST_EXPECT_EQ(g_cs_ran, 1u, "producer parked (c2s full)");
    TEST_ASSERT(test_dying_parked(&g_srv_slot[0]),
        "producer is SLEEPING inside client_send_blocking");
    TEST_ASSERT(test_dying_is(&g_srv_slot[0], cn->c2s.wrendez.waiter),
        "producer parked on the c2s WRENDEZ");
    TEST_ASSERT(cn->c2s.writing == true, "the writing role is held");
    TEST_EXPECT_EQ(g_cs_ret, -999L, "producer has NOT returned");

    // The server drains a chunk -> the drain-wake releases the producer.
    u8 in[256];
    TEST_EXPECT_EQ(srvconn_server_recv(cn, in, sizeof in), 256L,
        "server_recv drains a chunk of the prefill");
    TEST_YIELD_UNTIL(g_cs_ran >= 2u);
    TEST_EXPECT_EQ(g_cs_ran, 2u, "producer resumed past the blocking send");
    TEST_EXPECT_EQ(g_cs_ret, (long)sizeof g_cs_payload,
        "client_send_blocking delivered the WHOLE payload");
    TEST_ASSERT(cn->c2s.writing == false, "the role is released");

    // Drain the rest + verify the payload landed at the stream tail.
    long off = 256;
    long remain = (long)cn->c2s.cap - 256;
    while (remain > 0) {
        long want = remain > (long)sizeof in ? (long)sizeof in : remain;
        TEST_EXPECT_EQ(srvconn_server_recv(cn, in, want), want,
            "drain remaining prefill");
        for (long j = 0; j < want; j++)
            TEST_ASSERT(in[j] == (u8)(0x11 + (u8)(off + j)),
                "prefill byte intact");
        off += want;
        remain -= want;
    }
    TEST_EXPECT_EQ(srvconn_server_recv(cn, in, 256), 256L, "drain payload");
    TEST_ASSERT(check_pattern(in, 256, 0x77),
        "the client payload landed intact at the stream tail");

    TEST_ASSERT(srv_reap(0), "the helper returned and was reaped");
    srvconn_unref(cn);
}

// The same with a server that reads as a POSIX one does, by the call that waits for data: that call
// makes room at a place of its own, and has to wake the client there.
void test_srvconn_a_blocking_read_wakes_a_blocked_client(void) {
    struct SrvConn *cn = srvconn_create(0xAAAAu, 111, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");
    g_rp_conn = cn;
    g_cs_ran  = 0;
    g_cs_ret  = -999;
    fill_pattern(g_cs_payload, sizeof g_cs_payload, 0x5a);
    long filled = 0, put = 1;
    while (put > 0) {
        put = srvconn_client_send(cn, g_sc_chunk, (long)sizeof g_sc_chunk);
        if (put > 0) filled += put;
    }
    const bool full = filled == (long)cn->c2s.cap && cn->c2s.count == cn->c2s.cap;

    const bool started = full && test_dying_start(&g_srv_slot[0], cs_send_producer, NULL, /*dead_now=*/false);
    if (started) TEST_YIELD_UNTIL_SOFT(g_cs_ran >= 1u && test_dying_parked(&g_srv_slot[0]));
    const bool parked = started && test_dying_parked(&g_srv_slot[0]) &&
                        test_dying_is(&g_srv_slot[0], cn->c2s.wrendez.waiter) && g_cs_ret == -999;
    u8 in[256];
    const long got = parked ? srvconn_server_recv_blocking(cn, in, sizeof in) : 0;
    if (parked) TEST_YIELD_UNTIL_SOFT(g_cs_ran >= 2u);
    const bool woke = g_cs_ran >= 2u;
    const long sent = g_cs_ret;
    // A client that nothing woke is let go by the end of the connection, on every path.
    if (started && !woke) { srvconn_teardown(cn); TEST_YIELD_UNTIL_SOFT(g_cs_ran >= 2u); }
    const bool reaped = !started || srv_reap(0);
    if (reaped) srvconn_unref(cn);

    TEST_ASSERT(full, "premise: the way to the server is full");
    TEST_ASSERT(parked, "premise: the client waits for room");
    TEST_EXPECT_EQ(got, (long)sizeof in, "the server's read has data at once");
    TEST_ASSERT(woke, "and wakes the client");
    TEST_EXPECT_EQ(sent, (long)sizeof g_cs_payload, "whose write went in whole");
    TEST_ASSERT(reaped, "the helper returned and was reaped");
}

// ---------------------------------------------------------------------------
// srvconn.client_send_blocking_poll_edge (CF-3 B audit F1)
// ---------------------------------------------------------------------------
//
// A poll-then-read byte server parked on the conn's poll list MUST see
// the POLLIN edge from EVERY chunk a blocking client send delivers --
// not only from the send's completion. Pre-fix the blocking send woke
// cn->poll_list once at end-of-delivery, so a server polling an empty
// c2s + a client writing > ring cap was a CIRCULAR WAIT: the client
// parked on wrendez waiting for the drain, the server parked in poll()
// waiting for an edge that only fired after the delivery it was
// supposed to enable. Non-vacuous: on pre-fix code the poller below
// never wakes (g_pe_ran_p stays 1) while the producer is parked.

static struct SrvConn   *g_pe_conn;
static volatile u32      g_pe_ran_p, g_pe_ran_w;
static volatile long     g_pe_ret_w, g_pe_drained;
#define PE_PAYLOAD_LEN (SRVCONN_RING_CAP + 256)
static void *fx_pe_payload_slot;
static u8 *fx_pe_payload(void) {
    return test_fixture(&fx_pe_payload_slot, PE_PAYLOAD_LEN);
}

static int pe_cond_c2s_readable(void *arg) {
    struct SrvConn *cn = (struct SrvConn *)arg;
    return cn->c2s.count > 0 || cn->c2s.eof;
}

static void pe_poller(void *arg) {
    (void)arg;
    g_pe_ran_p++;
    // The poll-then-read server shape: register the hook + sample under
    // the chan locks (srvconn_poll), then park on the hook's OWN rendez
    // until a producer's poll_waiter_list_wake fires (the 0015/0005
    // pouch poll path in miniature).
    struct Rendez      pr;
    struct poll_waiter pw;
    rendez_init(&pr);
    poll_waiter_init(&pw, &pr);
    short rv = srvconn_poll(g_pe_conn, false, POLLIN, &pw);
    if ((rv & POLLIN) == 0) {
        (void)sleep(&pr, pe_cond_c2s_readable, g_pe_conn);
    }
    poll_waiter_list_unregister(&pw);
    g_pe_ran_p++;                     // -> 2: the POLLIN edge arrived
    // ONE drain pass (everything buffered right now -- the full ring the
    // parked writer filled; its 256-byte tail lands only after this
    // drain frees room + the scheduler runs it, and is drained by the
    // main test thread). Each server_recv fires the drain-wake toward
    // the parked writer.
    static u8 in[1024];
    long total = 0;
    for (;;) {
        long got = srvconn_server_recv(g_pe_conn, in, sizeof in);
        if (got <= 0) break;
        total += got;
    }
    g_pe_drained = total;
    g_pe_ran_p++;                     // -> 3: drained
}

static void pe_writer(void *arg) {
    (void)arg;
    g_pe_ran_w++;
    g_pe_ret_w = srvconn_client_send_blocking(g_pe_conn, fx_pe_payload(),
                                              (long)PE_PAYLOAD_LEN);
    g_pe_ran_w++;
}

void test_srvconn_client_send_blocking_poll_edge(void) {
    struct SrvConn *cn = srvconn_create(0xBBBBu, 111, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");

    g_pe_conn = cn;
    g_pe_ran_p = g_pe_ran_w = 0;
    g_pe_ret_w = -999;
    g_pe_drained = 0;
    fill_pattern(fx_pe_payload(), PE_PAYLOAD_LEN, 0x3C);

    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty at test entry");


    // The poller registers + parks on the EMPTY c2s first.
    TEST_ASSERT(test_dying_start(&g_srv_slot[0], pe_poller, NULL, /*dead_now=*/false),
                "start the poller");
    TEST_YIELD_UNTIL(g_pe_ran_p >= 1u && test_dying_parked(&g_srv_slot[0]));
    TEST_EXPECT_EQ(g_pe_ran_p, 1u, "poller parked on the empty ring");
    TEST_ASSERT(test_dying_parked(&g_srv_slot[0]), "poller is SLEEPING in poll");

    // The writer fills the ring (payload > cap) and parks mid-delivery.
    // THE F1 ASSERTION: the first accepted chunk must fire the poll
    // edge -- the poller wakes, drains, and the writer completes. On
    // pre-fix code the poller stays SLEEPING here (ran_p == 1) and the
    // writer stays parked: the circular wait.
    TEST_ASSERT(test_dying_start(&g_srv_slot[1], pe_writer, NULL, /*dead_now=*/false),
                "start the writer");
    // Wait for the poller to observe the POLLIN edge. Under -smp N the writer
    // runs on a SECONDARY CPU concurrently, so ONE sched() is not guaranteed
    // to let it fill + wake the poller.
    //
    // #92-audit F1: this was a 10000-ITERATION spin, the shape #92 retired --
    // and it survived in the same function whose FIRST wait (above) #92 DID
    // convert, in the file that produced both witnessed failures. The census's
    // own false-positive filter ("exclude sched() inside existing spin loops")
    // swallowed it: this is a hand-rolled `while (...) sched()` wait loop, a
    // true positive wearing the excluded shape. 10000 empty-runqueue sched()
    // is ~1-2 ms; the stalls that produced the witnesses were tens of ms, so
    // the bound could burn out while the peer was still legitimately running
    // -- manufacturing the failure it was added to prevent. The unit must be
    // WALL CLOCK. A real regression (no wake -> the #349 F1 circular wait)
    // still fails, now loudly and by deadline.
    TEST_YIELD_UNTIL(g_pe_ran_p >= 2u);
    TEST_ASSERT(g_pe_ran_p >= 2u,
        "the poller saw the POLLIN edge WHILE the send was in flight "
        "(pre-F1-fix: no wake until end-of-delivery -> circular wait)");

    // Wait for both threads to run to completion (the poller finished its
    // drain pass; the writer delivered the whole payload past its park).
    // #92-audit F1, the second survivor -- same reasoning as above.
    TEST_YIELD_UNTIL(g_pe_ran_w >= 2u && g_pe_ran_p >= 3u);
    TEST_EXPECT_EQ(g_pe_ran_w, 2u, "writer completed past the park");
    TEST_EXPECT_EQ(g_pe_ret_w, (long)PE_PAYLOAD_LEN,
        "client_send_blocking delivered the WHOLE >cap payload");
    TEST_EXPECT_EQ(g_pe_ran_p, 3u, "poller drained after the edge");

    // The poller's ONE drain pass took g_pe_drained bytes -- a NON-EMPTY
    // bounded prefix. Under -smp N the writer's tail can land in the ring
    // DURING the poller's pass, so the split is concurrency-dependent and NOT
    // guaranteed to be exactly c2s.cap (the smp8 gate exposed this
    // over-specification; task #28). The mechanism invariant: the poller woke
    // + drained something, and the WHOLE stream reconstructs intact.
    TEST_ASSERT(g_pe_drained >= 1 && g_pe_drained <= (long)PE_PAYLOAD_LEN,
        "the poller drained a non-empty bounded prefix (SMP: not exactly cap)");

    // Drain the REMAINDER (sizeof payload - g_pe_drained) and byte-verify each
    // at its stream offset -- proving the poller's prefix + the remainder
    // reconstruct the 0x3C ramp with no loss/reorder (the byte-integrity proof,
    // now split-agnostic). The writer already delivered the whole payload
    // (g_pe_ret_w asserted), so every remaining byte is buffered.
    {
        long base = g_pe_drained;
        long remaining = (long)PE_PAYLOAD_LEN - base;
        u8 buf[1024];
        long verified = 0;
        int spins = 0;
        while (verified < remaining && spins++ < 10000) {
            long got = srvconn_server_recv(cn, buf, sizeof buf);
            if (got <= 0) { sched(); continue; }
            for (long j = 0; j < got; j++)
                TEST_ASSERT(buf[j] == (u8)(0x3C + (u8)(base + verified + j)),
                    "stream byte intact at its offset (split-agnostic)");
            verified += got;
        }
        TEST_EXPECT_EQ(verified, remaining,
            "the full remainder drained + byte-verified past the poller's prefix");
    }

    TEST_ASSERT(srv_reap(0), "the helper returned and was reaped");
    TEST_ASSERT(srv_reap(1), "the helper returned and was reaped");
    srvconn_unref(cn);
}

// ---------------------------------------------------------------------------
// #210: the ctl registry + ring counters -- conservation (produced ==
// consumed + buffered per direction), the whole-frame server send count,
// registry visibility by peer pid, and unlink at the last unref.
// ---------------------------------------------------------------------------

struct sc_ctl_probe {
    int  want_pid;
    bool found;
    struct srvconn_ctl_row row;
};

static bool sc_ctl_cb(const struct srvconn_ctl_row *row, void *arg) {
    struct sc_ctl_probe *p = (struct sc_ctl_probe *)arg;
    if (row->peer_pid != p->want_pid) return true;
    p->row   = *row;
    p->found = true;
    return false;
}

void test_srvconn_ctl_counters(void) {
    struct SrvConn *cn = srvconn_create(0xAAAAu, 4242, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");

    // One whole 71-byte "reply frame" through s2c: blocking server send
    // (never parks -- the ring is empty), then the client drains it.
    u8 frame[71];
    for (u32 i = 0; i < sizeof frame; i++) frame[i] = (u8)(0x51 + i);
    TEST_EXPECT_EQ(srvconn_server_send_blocking(cn, frame, (long)sizeof frame),
                   (long)sizeof frame, "server frame delivered whole");
    u8 out[128];
    TEST_EXPECT_EQ(srvconn_client_recv(cn, out, (long)sizeof out),
                   (long)sizeof frame, "client drains the frame");

    // And 5 bytes into c2s left UNDRAINED -- the buffered arm of the
    // conservation law.
    const u8 req[5] = { 1, 2, 3, 4, 5 };
    TEST_EXPECT_EQ(srvconn_client_send(cn, req, 5), (long)5, "client bytes in");

    struct sc_ctl_probe p = { 4242, false, {0} };
    srvconn_ctl_iterate(sc_ctl_cb, &p);
    TEST_ASSERT(p.found,                                  "conn visible in the ctl registry");
    TEST_EXPECT_EQ(p.row.s2c_produced, (u64)sizeof frame, "s2c produced = the frame");
    TEST_EXPECT_EQ(p.row.s2c_consumed, (u64)sizeof frame, "s2c consumed = the frame");
    TEST_EXPECT_EQ((u64)p.row.s2c_buffered, (u64)0,       "s2c drained empty");
    TEST_EXPECT_EQ(p.row.s2c_frames, (u64)1,              "one whole server send counted");
    TEST_EXPECT_EQ(p.row.c2s_produced, (u64)5,            "c2s produced = the request bytes");
    TEST_EXPECT_EQ(p.row.c2s_consumed, (u64)0,            "c2s not drained");
    TEST_EXPECT_EQ((u64)p.row.c2s_buffered, (u64)5,       "c2s holds the undrained bytes");
    TEST_ASSERT(p.row.c2s_produced == p.row.c2s_consumed + p.row.c2s_buffered,
                "c2s conservation: produced == consumed + buffered");
    TEST_ASSERT(p.row.s2c_produced == p.row.s2c_consumed + p.row.s2c_buffered,
                "s2c conservation: produced == consumed + buffered");

    srvconn_teardown(cn);
    srvconn_unref(cn);

    struct sc_ctl_probe p2 = { 4242, false, {0} };
    srvconn_ctl_iterate(sc_ctl_cb, &p2);
    TEST_ASSERT(!p2.found, "freed conn unlinked from the registry");
}

// AS-1 exercises the real adapter and channel role guards. The session is off
// the small kernel stack and one for all of these tests, which are serialized.
static struct p9_session *fx_progress_session(void) {
    static void *slot;
    return test_fixture(&slot, sizeof(struct p9_session));
}
static u8 g_progress_out[256], g_progress_recv[256], g_progress_peer[256];
static void test_srvconn_private_progress(void) {
    struct SrvConn *cn = srvconn_create(123, 11, PRINCIPAL_INVALID, false, 456, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "private progress connection");
    struct p9_srvconn_transport adapter;
    TEST_ASSERT(p9_srvconn_transport_init(&adapter, cn) == 0, "progress adapter");
    struct p9_transport transport;
    struct p9_transport_progress progress;
    struct p9_handshake_progress handshake;
    TEST_ASSERT(p9_transport_init(&transport, p9_srvconn_transport_ops(&adapter),
        g_progress_recv, sizeof(g_progress_recv)) == 0, "progress transport");
    TEST_ASSERT(p9_transport_progress_init(&progress, &transport,
        p9_srvconn_progress_ops(cn), 256) == 0, "private nonblocking mode");
    TEST_ASSERT(p9_session_init(fx_progress_session(), 17, 256) == 0, "progress session");
    TEST_ASSERT(p9_handshake_progress_init(&handshake, fx_progress_session(),
        &progress, g_progress_out, sizeof(g_progress_out), 1007, 100) == 0,
        "queue native handshake");
    TEST_EXPECT_EQ(p9_handshake_progress_step(&handshake, 1), 0, "send version");
    TEST_EXPECT_EQ(srvconn_io_nonblock(cn, true, false, g_progress_peer, 256),
        21L, "server gets one complete version");
    TEST_EXPECT_EQ(p9_handshake_progress_step(&handshake, 1), 0,
        "empty alive peer yields without blocking");
    int len = p9_build_tversion(g_progress_peer, sizeof(g_progress_peer),
        P9_NOTAG, 128, (const u8 *)"9P2000.L", 8);
    TEST_ASSERT(len == 21, "version response fixture");
    g_progress_peer[4] = P9_RVERSION;
    for (int i = 0; i < len; i++) {
        TEST_EXPECT_EQ(srvconn_io_nonblock(cn, true, true, &g_progress_peer[i], 1),
            1L, "one response byte");
        if (i == 0) {
            spin_lock(&cn->s2c.lock); cn->s2c.reading = true; spin_unlock(&cn->s2c.lock);
            TEST_EXPECT_EQ(p9_handshake_progress_step(&handshake, 1), 0,
                "private reader never bypasses a busy role");
            TEST_EXPECT_EQ(progress.rx_have, 0u, "busy role retained byte");
            spin_lock(&cn->s2c.lock); cn->s2c.reading = false; spin_unlock(&cn->s2c.lock);
        }
        TEST_EXPECT_EQ(p9_handshake_progress_step(&handshake, 1), 0,
            "partial version remains resumable");
    }
    TEST_EXPECT_EQ(handshake.phase, P9_HS_ATTACH_SEND, "version validated");
    TEST_EXPECT_EQ(p9_handshake_progress_step(&handshake, 1), 0, "send attach");
    TEST_EXPECT_EQ(srvconn_io_nonblock(cn, true, false, g_progress_peer, 256),
        23L, "server gets native attach");
    TEST_EXPECT_EQ(g_progress_peer[19], (u8)(1007 & 255), "captured principal low byte");
    u8 reply[20] = {20, 0, 0, 0, P9_RATTACH, 0, 0, 0x80};
    reply[5] = g_progress_peer[5]; reply[6] = g_progress_peer[6];
    for (unsigned i = 0; i < sizeof(reply); i++) {
        TEST_EXPECT_EQ(srvconn_io_nonblock(cn, true, true, &reply[i], 1), 1L,
            "attach response byte");
        TEST_EXPECT_EQ(p9_handshake_progress_step(&handshake, 1),
            i + 1 == sizeof(reply) ? 1 : 0, "READY only on complete attach");
    }
    TEST_EXPECT_EQ(progress.frame_limit, 128u, "negotiation bounds future frames");
    srvconn_ref(cn); // retained peer endpoint outlives local retirement
    p9_handshake_progress_abort(&handshake);
    TEST_EXPECT_EQ(p9_handshake_progress_step(&handshake, 1), -T_E_CANCELED,
        "abort cannot be revived by a ready root");
    TEST_EXPECT_EQ(srvconn_io_nonblock(cn, true, true, reply, 1), -(long)T_E_PIPE,
        "abort tears down the actual channel");
    TEST_EXPECT_EQ(p9_transport_close(&transport), 0, "release adapter after abort");
    p9_session_destroy(fx_progress_session());
    srvconn_unref(cn); // original local owner
    TEST_EXPECT_EQ(cn->ref, 1, "retained peer reference remains charged");
    srvconn_unref(cn);
}

// Discriminates poll-ready from write-all-ready: only three bytes remain, yet
// a 16-byte nonblocking write must return three without parking the seat loop.
void test_srvconn_nonblocking_backpressure(void) {
    struct SrvConn *cn = srvconn_create(123, 11, PRINCIPAL_INVALID, false, 456, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "nonblocking connection");
    struct Spoor *sp = devsrv_make_conn_spoor(cn);
    TEST_ASSERT(sp != NULL, "server endpoint");
    spoor_flag_set(sp, CNONBLOCK);
    fill_pattern(g_sc_chunk, sizeof g_sc_chunk, 7);
    long left = SRVCONN_RING_CAP - 3;
    while (left) {
        long n = left < (long)sizeof g_sc_chunk ? left : (long)sizeof g_sc_chunk;
        TEST_EXPECT_EQ(sp->dev->write(sp, g_sc_chunk, n, 0), n, "fill without client progress");
        left -= n;
    }
    TEST_EXPECT_NE(srvconn_poll(cn, false, POLLOUT, NULL) & POLLOUT, 0, "three bytes is writable");
    TEST_EXPECT_EQ(sp->dev->write(sp, g_sc_chunk, 16, 0), 3L, "short progress never parks");
    TEST_EXPECT_EQ(sp->dev->write(sp, g_sc_chunk, 16, 0), -(long)T_E_AGAIN, "full ring retries");
    TEST_EXPECT_EQ(sp->dev->read(sp, g_sc_chunk, 16, 0), -(long)T_E_AGAIN, "empty live read is not EOF");
    u8 byte = 42;
    TEST_EXPECT_EQ(srvconn_io_nonblock(cn, false, true, &byte, 1), 1L, "client direction");
    spin_lock(&cn->c2s.lock); cn->c2s.reading = true; spin_unlock(&cn->c2s.lock);
    TEST_EXPECT_EQ(sp->dev->read(sp, &byte, 1, 0), -(long)T_E_AGAIN, "busy blocking role is not bypassed");
    spin_lock(&cn->c2s.lock); cn->c2s.reading = false; spin_unlock(&cn->c2s.lock);
    TEST_EXPECT_EQ(sp->dev->read(sp, &byte, 1, 0), 1L, "retry receives the original byte");
    TEST_EXPECT_EQ(byte, 42, "no contention data loss");
    srvconn_teardown(cn);
    TEST_EXPECT_EQ(sp->dev->read(sp, &byte, 1, 0), 0L, "drained EOF");
    TEST_EXPECT_EQ(sp->dev->write(sp, &byte, 1, 0), -(long)T_E_PIPE, "dead peer write");
    spoor_clunk(sp);
    test_srvconn_private_progress();
}

// ---------------------------------------------------------------------------
// Who moves bytes tells who polls, and who sleeps, whichever way the bytes are moved.
// ---------------------------------------------------------------------------

static bool sc_tells_pollers(struct SrvConn *cn, long (*move)(struct SrvConn *cn)) {
    struct Rendez r;
    struct poll_waiter pw;
    rendez_init(&r);
    poll_waiter_init(&pw, &r);
    (void)srvconn_poll(cn, false, POLLIN | POLLOUT, &pw);
    const bool early = pw.ready;
    const long moved = move(cn);
    const bool told = pw.ready;
    poll_waiter_list_unregister(&pw);
    return !early && moved == 4L && told;
}

static long sc_server_tries(struct SrvConn *cn)  { return srvconn_io_nonblock(cn, true, true, g_sc_chunk, 4); }
static long sc_client_tries(struct SrvConn *cn)  { return srvconn_io_nonblock(cn, false, false, g_sc_chunk, 4); }
static long sc_server_sends(struct SrvConn *cn)  { return srvconn_server_send_blocking(cn, g_sc_chunk, 4); }
static long sc_client_looks(struct SrvConn *cn)  { return srvconn_client_recv_now(cn, g_sc_chunk, 4); }

void test_srvconn_each_move_tells_the_pollers(void) {
    struct SrvConn *cn = srvconn_create(0xABABu, 112, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");
    const bool put_try  = sc_tells_pollers(cn, sc_server_tries);
    const bool got_try  = sc_tells_pollers(cn, sc_client_tries);
    const bool put_send = sc_tells_pollers(cn, sc_server_sends);
    const bool got_now  = sc_tells_pollers(cn, sc_client_looks);
    srvconn_teardown(cn);
    srvconn_unref(cn);

    TEST_ASSERT(put_try, "a write that does not wait");
    TEST_ASSERT(got_try, "a read that does not wait");
    TEST_ASSERT(put_send, "a server's write");
    TEST_ASSERT(got_now, "the kernel client's look");
}

// A client asleep in its write on a full ring, with `role` behind another writer of its end.
static bool sc_client_waits(struct SrvConn *cn, bool role) {
    g_rp_conn = cn;
    g_cs_ran  = 0;
    g_cs_ret  = -999;
    fill_pattern(g_cs_payload, sizeof g_cs_payload, 0x5b);
    if (role) {
        spin_lock(&cn->c2s.lock); cn->c2s.writing = true; spin_unlock(&cn->c2s.lock);
    } else {
        while (srvconn_client_send(cn, g_sc_chunk, (long)sizeof g_sc_chunk) > 0) { }
    }
    if (!test_dying_start(&g_srv_slot[0], cs_send_producer, NULL, /*dead_now=*/false)) return false;
    TEST_YIELD_UNTIL_SOFT(g_cs_ran >= 1u && test_dying_parked(&g_srv_slot[0]));
    return g_cs_ran == 1u && test_dying_parked(&g_srv_slot[0]) &&
           role != test_dying_is(&g_srv_slot[0], cn->c2s.wrendez.waiter);
}

// Ended by its kill where nothing woke it, so that a red leaves neither thread nor connection.
static bool sc_client_ended(struct SrvConn *cn, long *ret) {
    TEST_YIELD_UNTIL_SOFT(g_cs_ran >= 2u);
    const bool woke = g_cs_ran >= 2u;
    *ret = g_cs_ret;
    if (g_srv_slot[0].proc && !woke) test_dying_kill(&g_srv_slot[0]);
    if (g_srv_slot[0].proc && !srv_reap(0)) return false;
    spin_lock(&cn->c2s.lock); cn->c2s.writing = false; spin_unlock(&cn->c2s.lock);
    srvconn_teardown(cn);
    srvconn_unref(cn);
    return woke;
}

// Three that wake a client's write: a server's read that does not wait makes room; the end of the
// connection; and the kernel's taking of it, also for a write that is queued behind one which keeps
// its turn, as a stopped thread does.
void test_srvconn_what_ends_a_clients_write(void) {
    bool waits[3], woke[3];
    long ret[3], got = 0;
    bool taken = false;
    for (u32 leg = 0; leg < 3u; leg++) {
        struct SrvConn *cn = srvconn_create(0xACACu, 113, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
        TEST_ASSERT(cn != NULL, "srvconn_create");
        waits[leg] = sc_client_waits(cn, leg == 2u);
        if (waits[leg] && leg == 0u) got = srvconn_io_nonblock(cn, true, false, g_sc_chunk, (long)sizeof g_cs_payload);
        if (waits[leg] && leg == 1u) srvconn_teardown(cn);
        if (waits[leg] && leg == 2u) taken = srvconn_set_kernel_attached(cn);
        woke[leg] = sc_client_ended(cn, &ret[leg]);
    }
    TEST_ASSERT(waits[0] && waits[1] && waits[2], "each write waits");
    TEST_ASSERT(got > 0 && woke[0], "a read that does not wait makes room and says so");
    TEST_ASSERT(woke[1], "the end of the connection wakes a writer");
    TEST_EXPECT_EQ(ret[1], -1L, "with nothing written");
    TEST_ASSERT(taken && woke[2], "the kernel's client wakes one that is queued");
    TEST_EXPECT_EQ(ret[2], -1L, "with nothing written");
}

// And a client's read, by a server's write that does not wait.
void test_srvconn_a_try_wakes_a_blocked_reader(void) {
    struct SrvConn *cn = srvconn_create(0xADADu, 114, PRINCIPAL_INVALID, false, 0, PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");
    g_sc_conn = cn;
    g_sc_ran  = 0;
    g_sc_ret  = -999;
    const bool started = test_dying_start(&g_srv_slot[0], sc_recv_consumer, NULL, /*dead_now=*/false);
    if (started) TEST_YIELD_UNTIL_SOFT(g_sc_ran >= 1u && test_dying_parked(&g_srv_slot[0]));
    const bool parked = started && test_dying_parked(&g_srv_slot[0]);
    const long put = parked ? srvconn_io_nonblock(cn, true, true, g_sc_chunk, 4) : 0;
    if (parked) TEST_YIELD_UNTIL_SOFT(g_sc_ran >= 2u);
    const bool woke = g_sc_ran >= 2u;
    const long got  = g_sc_ret;
    if (started && !woke) test_dying_kill(&g_srv_slot[0]);
    const bool reaped = !started || srv_reap(0);
    if (reaped) { srvconn_teardown(cn); srvconn_unref(cn); }

    TEST_ASSERT(parked && put == 4L, "the reader sleeps and the server's four bytes go in");
    TEST_ASSERT(woke, "they wake it");
    TEST_EXPECT_EQ(got, 4L, "and it has them");
    TEST_ASSERT(reaped, "the helper returned and was reaped");
}

// The runner's claim on this suite's slots: a helper a failed test left is
// killed and reaped by its sweep. What it used is its test's own conn, never a
// later test's, so there is no release: a failed test's conn is leaked.
bool test_srvconn_owns_thread(const struct test_dying *d) {
    for (u32 i = 0; i < sizeof(g_srv_slot) / sizeof(g_srv_slot[0]); i++)
        if (d == &g_srv_slot[i]) return true;
    return false;
}

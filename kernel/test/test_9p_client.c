// 9P client high-level API tests (P5-client).
//
// The wire + session + transport layers each have their own test
// suites; these tests verify the COMPOSITION — that each high-level
// op correctly chains session.send + transport.exchange + result
// extraction + error mapping.
//
// One representative test per op category + lifecycle + handshake +
// error-propagation through Rlerror.

#include "test.h"
#include "test_ear.h"

#include <thylacine/9p_attach.h>
#include <thylacine/9p_client.h>
#include <thylacine/9p_session.h>
#include <thylacine/9p_transport.h>
#include <thylacine/9p_transport_loopback.h>
#include <thylacine/9p_transport_mq.h>   // Loom-6c multi-in-flight queueing transport
#include <thylacine/9p_wire.h>
#include <thylacine/burrow.h>     // Loom-6 white-box registered-buffer install
#include <thylacine/cons.h>
#include <thylacine/caps.h>       // LOOM.md 8.5.1: the DAC-override + chown-any caps
#include <thylacine/dev.h>        // dev9p.walk (the 8.5.1 second directory fid)
#include <thylacine/dev9p.h>
#include <thylacine/weft.h>       // Weft-6c: weft_binding_alloc + the zero-copy drive
#include <thylacine/errno.h>
#include <thylacine/fid_payer.h>
#include <thylacine/handle.h>
#include <thylacine/image.h>      // image_cache_evict_idle_for_test
#include <thylacine/larder.h>
#include <thylacine/loom.h>
#include <thylacine/loom_service_wire.h>   // ARCH 21.12: the async walk's slot shortage
#include <thylacine/page.h>       // pa_to_kva / page_to_pa (the buffer direct map)
#include <thylacine/memaccount.h>
#include <thylacine/proc.h>       // 8c-3 (#89): struct Proc + debug_stop_req (handoff skip)
#include <thylacine/retain.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>      // sched(): yield to the SQPOLL kthread
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>    // T_S_IFDIR (the 8.5.1 directory Rgetattr)
#include <thylacine/territory.h>
#include <thylacine/notes.h>      // flush(5) legs: a direct note
#include <thylacine/thread.h>     // flush(5) legs: current_thread()->note_interruptible
#include <thylacine/types.h>
#include <thylacine/vivarium.h>  // flush(5) legs: a Linux sigtab row catches child_exit
#include "../../arch/arm64/uart.h"  // a stalled line, to look at the ring
#include "../../mm/phys.h"       // phys_free_pages: what a waiting call holds
#include "../../mm/slub.h"       // flush(5) legs: kzalloc a sigtab proc_free frees

// The pool as it was before ARCH 21.11. A test that needs a full pool sets it
// as the op share (ops_max), or as the table's ceiling (tag_limit) when a
// Tflush must find no tag either -- what a failed chunk allocation leaves.
#define TP_POOL 64u
#define FULL_POOL_N 70u   // the full-pool witness's walks: more than TP_POOL
_Static_assert(FULL_POOL_N > TP_POOL, "the burst outnumbers the op share");

// File-scope buffers (kernel test stack is 16 KiB — client struct is
// ~4 KiB; multiple in one frame is fine but file-scope is cleaner).
#define CLIENT_FRAME 4096u
static u8 *fx_recv_buf(void) {
    static void *slot;
    return test_fixture(&slot, CLIENT_FRAME);
}
static u8 *fx_loopback_resp(void) {
    static void *slot;
    return test_fixture(&slot, CLIENT_FRAME);
}

// Staged by the walkgetattr test: the responder answers one element
// FEWER than requested (a partial walk).
static bool g_wga_partial = false;

// A leg's hostile server: this many qids more than the walk's reply should name.
static u16 g_walk_overcount;
static u32 g_walk_overcounts_sent;
static u32 g_write_overcount;
static u32 g_weft_overcount;
static u32 g_weft_ecode;       // != 0: a Tweftio is answered by an Rlerror with it

// Reusable responder that handles every Tmsg type with a sensible
// canned response. Tests choose which fid path / qid the server
// returns by reading the request opcode + tag. The SrvConn-vehicle
// device-gone tests (test_9p_srvconn_transport.c) pre-stage handshake
// replies through it -- the single source of truth for the canonical
// 9P2000.L reply byte layouts.
int canonical_responder(void *ctx, const u8 *req, size_t req_len,
                                 u8 *resp, size_t resp_cap) {
    (void)ctx;
    if (req_len < P9_HDR_LEN) return -1;
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(req, req_len, &size, &type, &tag) < 0) return -1;

    if (type == P9_TVERSION) {
        size_t total = P9_HDR_LEN + 4 + 2 + 8;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = (u8)((total >> 8) & 0xff);
        resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RVERSION;
        resp[5] = 0xff; resp[6] = 0xff;     // NOTAG
        resp[7] = 0; resp[8] = 0x20; resp[9] = 0; resp[10] = 0;   // msize=8192
        resp[11] = 8; resp[12] = 0;
        const char *v = "9P2000.L";
        for (int i = 0; i < 8; i++) resp[13 + i] = (u8)v[i];
        return (int)total;
    }
    if (type == P9_TATTACH) {
        size_t total = P9_HDR_LEN + P9_QID_LEN;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RATTACH;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = P9_QTDIR;
        for (int i = 0; i < 4; i++) resp[8 + i] = 0;
        resp[12] = 42; for (int i = 1; i < 8; i++) resp[12 + i] = 0;
        return (int)total;
    }
    if (type == P9_TWALK) {
        // One qid for a walk of any names, none for a clone, and g_walk_overcount
        // more than that when a leg asks.
        if (req_len < P9_HDR_LEN + 10) return -1;
        u16 nwname = (u16)(req[P9_HDR_LEN + 8] | ((u16)req[P9_HDR_LEN + 9] << 8));
        u16 n = (u16)((nwname ? 1 : 0) + g_walk_overcount);
        size_t total = P9_HDR_LEN + 2 + (size_t)n * P9_QID_LEN;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = (u8)((total >> 8) & 0xff); resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RWALK;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = (u8)n; resp[8] = 0;
        for (u16 q = 0; q < n; q++) {
            u8 *el = resp + 9 + (size_t)q * P9_QID_LEN;
            el[0] = P9_QTFILE;
            for (int i = 0; i < 4; i++) el[1 + i] = 0;
            el[5] = 77; for (int i = 1; i < 8; i++) el[5 + i] = 0;
        }
        if (g_walk_overcount) g_walk_overcounts_sent++;
        return (int)total;
    }
    if (type == P9_TWALKGETATTR) {
        // POUNCE: echo the REQUESTED nwname back as full-walk elements
        // (or one fewer when the partial-walk flag is staged), each with
        // distinctive per-index attrs so client-side extraction is
        // assertable. Bytes hand-written (independent of the builders).
        if (req_len < P9_HDR_LEN + 18) return -1;
        u16 nwname = (u16)(req[P9_HDR_LEN + 16] |
                           ((u16)req[P9_HDR_LEN + 17] << 8));
        u16 n = (g_wga_partial && nwname > 0) ? (u16)(nwname - 1) : nwname;
        n = (u16)(n + g_walk_overcount);
        size_t total = P9_HDR_LEN + 2 + (size_t)n * P9_WGA_BODY_LEN;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = (u8)((total >> 8) & 0xff);
        resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RWALKGETATTR;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = (u8)(n & 0xff); resp[8] = (u8)((n >> 8) & 0xff);
        for (u16 i = 0; i < n; i++) {
            u8 *el = resp + 9 + (size_t)i * P9_WGA_BODY_LEN;
            for (u32 b = 0; b < P9_WGA_BODY_LEN; b++) el[b] = 0;
            el[0] = 0xFF; el[1] = 0x3F;                  // valid = ALL
            el[8] = (i + 1 == n) ? P9_QTFILE : P9_QTDIR; // qid.type
            el[13] = (u8)(200 + i);                      // qid.path
            if (i + 1 == n) { el[21] = 0xA4; el[22] = 0x81; }  // 0100644
            else            { el[21] = 0xED; el[22] = 0x41; }  // 0040755
            el[25] = 7;                                  // uid
            el[29] = 8;                                  // gid
            el[33] = 1;                                  // nlink
            el[49] = (u8)(100 + i);                      // size
        }
        if (g_walk_overcount) g_walk_overcounts_sent++;
        return (int)total;
    }
    if (type == P9_TCLUNK || type == P9_TSETATTR || type == P9_TFSYNC ||
        type == P9_TRENAME || type == P9_TRENAMEAT || type == P9_TLINK ||
        type == P9_TUNLINKAT || type == P9_TFLUSH) {
        // Empty body (Rflush is header-only too -- P9_RFLUSH == P9_TFLUSH+1, so
        // the type+1 reply below is a valid Rflush; the Loom-3 quiesce test
        // exercises the abandon Tflush -> Rflush path).
        size_t total = P9_HDR_LEN;
        if (resp_cap < total) return -1;
        resp[0] = 7; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = (u8)(type + 1);
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        return (int)total;
    }
    if (type == P9_TLOPEN || type == P9_TLCREATE) {
        // qid + iounit.
        size_t total = P9_HDR_LEN + P9_QID_LEN + 4;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = (u8)(type + 1);
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = P9_QTFILE;
        for (int i = 0; i < 4; i++) resp[8 + i] = 0;
        resp[12] = 99; for (int i = 1; i < 8; i++) resp[12 + i] = 0;
        resp[20] = 0x00; resp[21] = 0x10; resp[22] = 0; resp[23] = 0;  // iounit=4096
        return (int)total;
    }
    if (type == P9_TREAD) {
        // count=5 with payload "hello".
        const u8 payload[] = {'h','e','l','l','o'};
        size_t total = P9_HDR_LEN + 4 + sizeof(payload);
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RREAD;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = (u8)sizeof(payload); resp[8] = 0; resp[9] = 0; resp[10] = 0;
        for (size_t i = 0; i < sizeof(payload); i++) resp[11 + i] = payload[i];
        return (int)total;
    }
    if (type == P9_TWRITE) {
        // Echo the requested count back as accepted-count, and g_write_overcount
        // more when a leg asks.
        // Request body: fid(4) + offset(8) + count(4) + data(count).
        if (req_len < P9_HDR_LEN + 4 + 8 + 4) return -1;
        u32 count = (u32)req[P9_HDR_LEN + 4 + 8]
                  | ((u32)req[P9_HDR_LEN + 4 + 8 + 1] << 8)
                  | ((u32)req[P9_HDR_LEN + 4 + 8 + 2] << 16)
                  | ((u32)req[P9_HDR_LEN + 4 + 8 + 3] << 24);
        count += g_write_overcount;
        size_t total = P9_HDR_LEN + 4;
        if (resp_cap < total) return -1;
        resp[0] = 11; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RWRITE;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = (u8)(count & 0xff);
        resp[8] = (u8)((count >> 8) & 0xff);
        resp[9] = (u8)((count >> 16) & 0xff);
        resp[10] = (u8)((count >> 24) & 0xff);
        return (int)total;
    }
    if (type == P9_TGETATTR) {
        // Minimum statx-shape response (153-byte body).
        size_t body_len = 8 + P9_QID_LEN + 4 * 3 + 8 * 15;
        size_t total = P9_HDR_LEN + body_len;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff);
        resp[1] = (u8)((total >> 8) & 0xff);
        resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RGETATTR;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        size_t off = P9_HDR_LEN;
        // valid = P9_GETATTR_BASIC
        u64 valid = P9_GETATTR_BASIC;
        for (int i = 0; i < 8; i++) resp[off + i] = (u8)((valid >> (i * 8)) & 0xff);
        off += 8;
        // qid: type / version / path
        resp[off] = P9_QTFILE; off += 1;
        for (int i = 0; i < 4; i++) resp[off + i] = 0;  off += 4;     // version
        resp[off] = 55; for (int i = 1; i < 8; i++) resp[off + i] = 0; off += 8;  // path=55
        // mode/uid/gid = 0644 / 0 / 0
        resp[off] = 0xA4; resp[off+1] = 0x01; resp[off+2] = 0; resp[off+3] = 0; off += 4;
        for (int i = 0; i < 8; i++) resp[off + i] = 0; off += 8;       // uid + gid
        // 5 u64 mid + 8 u64 times + 2 u64 trailing = 15 u64 (120 bytes)
        for (int i = 0; i < 120; i++) resp[off + i] = 0;
        // size at offset 16 of mid block; just set size=128
        size_t size_off = P9_HDR_LEN + 8 + P9_QID_LEN + 12 + 16;
        resp[size_off] = 0x80; for (int i = 1; i < 8; i++) resp[size_off + i] = 0;
        return (int)total;
    }
    if (type == P9_TREADDIR) {
        // Empty dirent stream (count=0).
        size_t total = P9_HDR_LEN + 4;
        if (resp_cap < total) return -1;
        resp[0] = 11; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RREADDIR;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = 0; resp[8] = 0; resp[9] = 0; resp[10] = 0;
        return (int)total;
    }
    if (type == P9_TSTATFS) {
        size_t total = P9_HDR_LEN + 60;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RSTATFS;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        for (int i = 0; i < 60; i++) resp[P9_HDR_LEN + i] = 0;
        // type (4) + bsize (4) -- set bsize = 4096
        resp[P9_HDR_LEN + 4] = 0; resp[P9_HDR_LEN + 5] = 0x10;
        return (int)total;
    }
    if (type == P9_TSYMLINK || type == P9_TMKNOD || type == P9_TMKDIR) {
        // Qid-only response.
        size_t total = P9_HDR_LEN + P9_QID_LEN;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = (u8)(type + 1);
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        u8 qt = (type == P9_TMKDIR) ? P9_QTDIR :
                (type == P9_TSYMLINK) ? P9_QTSYMLINK : P9_QTFILE;
        resp[7] = qt;
        for (int i = 0; i < 4; i++) resp[8 + i] = 0;
        resp[12] = 88; for (int i = 1; i < 8; i++) resp[12 + i] = 0;
        return (int)total;
    }
    if (type == P9_TREADLINK) {
        const u8 tgt[] = {'/','t','m','p'};
        size_t total = P9_HDR_LEN + 2 + sizeof(tgt);
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RREADLINK;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = (u8)sizeof(tgt); resp[8] = 0;
        for (size_t i = 0; i < sizeof(tgt); i++) resp[9 + i] = tgt[i];
        return (int)total;
    }
    if (type == P9_TWEFT) {
        // Canned Rweft: share_id 0x1122334455667788, ring_size 64 KiB,
        // ring_entries 256. Body = [share_id u64][ring_size u32][entries u32].
        // Bytes hand-written (independent of p9_build_rweft, so a builder bug
        // can't mask a dispatch/copy-out bug at the client-composition layer).
        size_t total = P9_HDR_LEN + 8 + 4 + 4;   // 23
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RWEFT;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        // share_id = 0x1122334455667788 (little-endian)
        resp[7]  = 0x88; resp[8]  = 0x77; resp[9]  = 0x66; resp[10] = 0x55;
        resp[11] = 0x44; resp[12] = 0x33; resp[13] = 0x22; resp[14] = 0x11;
        // ring_size = 0x00010000 (64 KiB)
        resp[15] = 0x00; resp[16] = 0x00; resp[17] = 0x01; resp[18] = 0x00;
        // ring_entries = 256 = 0x00000100
        resp[19] = 0x00; resp[20] = 0x01; resp[21] = 0x00; resp[22] = 0x00;
        return (int)total;
    }
    if (type == P9_TWEFTIO) {
        // Canned Rweftio: count = 0x00001000 (4096). Body = [count u32].
        // Hand-written (independent of p9_build_rweftio) so a builder bug can't
        // mask a dispatch / copy-out bug at the client-composition layer.
        size_t total = P9_HDR_LEN + 4;   // 11
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RWEFTIO;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        // count = 0x00001000 (little-endian)
        resp[7] = 0x00; resp[8] = 0x10; resp[9] = 0x00; resp[10] = 0x00;
        return (int)total;
    }
    return -1;
}

// Responder that always returns Rlerror. The ecode is file-scope so the
// hostile-ecode test can stage out-of-range values; default 2 (ENOENT).
static u32 g_rlerror_ecode = 2;

static int rlerror_responder(void *ctx, const u8 *req, size_t req_len,
                               u8 *resp, size_t resp_cap) {
    (void)ctx;
    if (req_len < P9_HDR_LEN) return -1;
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(req, req_len, &size, &type, &tag) < 0) return -1;
    if (type == P9_TVERSION) {
        // Special-case: Tversion is out-of-band; can't Rlerror it.
        // Return a normal Rversion.
        return canonical_responder(ctx, req, req_len, resp, resp_cap);
    }
    if (type == P9_TATTACH) {
        // Same — give Rattach so handshake completes.
        return canonical_responder(ctx, req, req_len, resp, resp_cap);
    }
    // Anything else: Rlerror with ecode = g_rlerror_ecode.
    size_t total = P9_HDR_LEN + 4;
    if (resp_cap < total) return -1;
    resp[0] = 11; resp[1] = 0; resp[2] = 0; resp[3] = 0;
    resp[4] = P9_RLERROR;
    resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
    resp[7]  = (u8)(g_rlerror_ecode & 0xff);
    resp[8]  = (u8)((g_rlerror_ecode >> 8) & 0xff);
    resp[9]  = (u8)((g_rlerror_ecode >> 16) & 0xff);
    resp[10] = (u8)((g_rlerror_ecode >> 24) & 0xff);
    return (int)total;
}

// Helper: initialize a client with the canonical responder, drive
// handshake, leave the client ready for ops. Caller-provided storage.
static int drive_client_open(struct p9_client *c, struct p9_loopback *lb) {
    int rc = p9_loopback_init(lb, fx_loopback_resp(), CLIENT_FRAME,
                                canonical_responder, NULL);
    if (rc < 0) return -1;
    rc = p9_client_init(c, /*root_fid=*/0, /*msize=*/8192,
                         p9_loopback_ops_for(lb),
                         fx_recv_buf(), CLIENT_FRAME);
    if (rc < 0) return -1;
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    return p9_client_handshake(c, uname, sizeof(uname), aname, sizeof(aname), 0);
}

// =============================================================================
// Tests.
// =============================================================================

// A struct p9_client is ~43 KiB (its 32 KiB inline send buffer and the
// session): too big for the 16 KiB test thread stack, and as a static the
// same cost to the kernel image's window. A heap fixture costs neither.
static void *fx_client_slot;
static struct p9_client *fx_client(void) {
    return test_fixture(&fx_client_slot, sizeof(struct p9_client));
}

static struct p9_loopback g_loopback;

void test_9p_client_init_destroy(void) {
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(),
                                CLIENT_FRAME,
                                canonical_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init");

    rc = p9_client_init(fx_client(), 0, 8192,
                         p9_loopback_ops_for(&g_loopback),
                         fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init");
    TEST_ASSERT(!p9_client_is_open(fx_client()),
                 "client not open before handshake (session in INIT)");

    p9_client_destroy(fx_client());
    TEST_EXPECT_EQ((u32)fx_client()->magic, (u32)0, "destroy clobbers magic");
    p9_loopback_destroy(&g_loopback);

    // Invalid args refused.
    rc = p9_client_init(NULL, 0, 8192, p9_loopback_ops_for(&g_loopback),
                         fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, -P9_E_INVAL, "init NULL refused");
}

void test_9p_client_handshake(void) {
    TEST_EXPECT_EQ(drive_client_open(fx_client(), &g_loopback), 0,
                    "handshake completes");
    TEST_ASSERT(p9_client_is_open(fx_client()), "client is OPEN after handshake");
    TEST_EXPECT_EQ((u64)fx_client()->total_ops, (u64)2,
                    "handshake = 2 ops (version + attach)");
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

void test_9p_client_walk_and_clunk(void) {
    drive_client_open(fx_client(), &g_loopback);

    // Walk root -> a new fid (clone, no names).
    struct p9_qid qids[P9_MAX_WALK];
    u16 nwqid;
    u32 clone_fid = P9_NOFID;
    int rc = p9_client_walk(fx_client(), /*src=*/0, &clone_fid,
                              /*nwname=*/0, NULL, NULL, &nwqid, qids);
    TEST_EXPECT_EQ(rc, 0, "walk(0->new, clone) ok");
    TEST_EXPECT_EQ((u64)nwqid, (u64)0, "a clone names no qids");

    // Walk-one convenience.
    const u8 name[] = {'a'};
    struct p9_qid q;
    u32 one_fid = P9_NOFID;
    rc = p9_client_walk_one(fx_client(), /*src=*/0, &one_fid,
                              name, sizeof(name), &q);
    TEST_EXPECT_EQ(rc, 0,                              "walk_one(0->new) ok");
    TEST_EXPECT_EQ(q.path, (u64)77,                    "walked qid.path = 77");

    rc = p9_client_clunk(fx_client(), clone_fid);
    TEST_EXPECT_EQ(rc, 0, "clunk of the clone ok");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// A server names more components than the walk asked: the session refuses the
// reply before any of it reaches the caller's array, which is sized by the walk.
// Any process can serve a mount, so this is kernel memory against an EL0 peer.
void test_9p_client_walk_overcount_fails_closed(void) {
    drive_client_open(fx_client(), &g_loopback);
    static struct { struct p9_qid q[1]; u8 canary[sizeof(struct p9_qid) * 4]; } w;
    for (size_t i = 0; i < sizeof(w.canary); i++) w.canary[i] = 0xA5;
    const u8 name[] = {'a'};
    const u8 *names[1] = { name };
    size_t lens[1] = { 1 };
    u16 nwqid = 0xffff;

    u32 ok_fid = P9_NOFID;
    int rc = p9_client_walk(fx_client(), 0, &ok_fid, 1, names, lens, &nwqid, w.q);
    TEST_EXPECT_EQ(rc, 0, "control: a reply naming what was asked");
    TEST_EXPECT_EQ((u64)nwqid, (u64)1, "one qid");

    // The refused walk takes the lowest free number, the one past the control's.
    u32 bad_slot = ok_fid + 1;
    size_t bound_before = p9_session_n_bound_fids(&fx_client()->session);
    u32 bad_fid = 0;
    g_walk_overcount = 4;
    g_walk_overcounts_sent = 0;
    rc = p9_client_walk(fx_client(), 0, &bad_fid, 1, names, lens, &nwqid, w.q);
    g_walk_overcount = 0;
    TEST_EXPECT_EQ(g_walk_overcounts_sent, 1u, "the server over-counted");
    TEST_ASSERT(rc != 0, "the walk fails");
    TEST_ASSERT(fx_client()->dead, "and the session with it");
    TEST_EXPECT_EQ((u64)bad_fid, (u64)P9_NOFID, "it names no fid");
    TEST_ASSERT(!p9_session_fid_bound(&fx_client()->session, bad_slot), "it bound nothing");
    TEST_EXPECT_EQ((u64)p9_session_n_bound_fids(&fx_client()->session), (u64)bound_before,
                   "no fid was bound");
    bool intact = true;
    for (size_t i = 0; i < sizeof(w.canary); i++) intact = intact && w.canary[i] == 0xA5;
    TEST_ASSERT(intact, "nothing landed past the caller's one qid");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

void test_9p_client_walkgetattr_overcount_fails_closed(void) {
    drive_client_open(fx_client(), &g_loopback);
    static struct p9_qid qids[P9_MAX_WALK];
    static struct { struct p9_attr a[1]; u8 canary[sizeof(struct p9_attr) * 4]; } w;
    for (size_t i = 0; i < sizeof(w.canary); i++) w.canary[i] = 0xA5;
    const u8 name[] = {'a'};
    const u8 *names[1] = { name };
    size_t lens[1] = { 1 };
    u16 nwqid = 0xffff;

    u32 ok_fid = P9_NOFID, bad_fid = P9_NOFID;
    int rc = p9_client_walkgetattr(fx_client(), 0, &ok_fid, P9_GETATTR_BASIC, 1, names, lens,
                                   &nwqid, qids, w.a);
    TEST_EXPECT_EQ(rc, 0, "control: a reply naming what was asked");
    TEST_EXPECT_EQ((u64)nwqid, (u64)1, "one element");

    g_walk_overcount = 4;
    g_walk_overcounts_sent = 0;
    rc = p9_client_walkgetattr(fx_client(), 0, &bad_fid, P9_GETATTR_BASIC, 1, names, lens,
                               &nwqid, qids, w.a);
    g_walk_overcount = 0;
    TEST_EXPECT_EQ(g_walk_overcounts_sent, 1u, "the server over-counted");
    TEST_ASSERT(rc != 0, "the walk fails");
    TEST_ASSERT(fx_client()->dead, "and the session with it");
    bool intact = true;
    for (size_t i = 0; i < sizeof(w.canary); i++) intact = intact && w.canary[i] == 0xA5;
    TEST_ASSERT(intact, "nothing landed past the caller's one element");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

void test_9p_client_walkgetattr(void) {
    drive_client_open(fx_client(), &g_loopback);

    const u8 *names[2];
    size_t lens[2];
    names[0] = (const u8 *)"a"; lens[0] = 1;
    names[1] = (const u8 *)"f"; lens[1] = 1;
    u16 nwqid;
    struct p9_qid  qids[P9_MAX_WALK];
    struct p9_attr attrs[2];

    // Full walk with a real newfid: binds + per-component attrs extract.
    u32 full_fid = P9_NOFID;
    int rc = p9_client_walkgetattr(fx_client(), /*src=*/0, &full_fid,
                                   P9_GETATTR_ALL, 2, names, lens,
                                   &nwqid, qids, attrs);
    TEST_EXPECT_EQ(rc, 0,                              "walkgetattr(0->new) ok");
    TEST_ASSERT(full_fid != P9_NOFID &&
                p9_session_fid_bound(&fx_client()->session, full_fid),
                "the full walk names its bound fid");
    TEST_EXPECT_EQ((u64)nwqid, (u64)2,                 "2 elements");
    TEST_EXPECT_EQ(qids[0].path, (u64)200,             "qid0.path 200");
    TEST_EXPECT_EQ(qids[1].path, (u64)201,             "qid1.path 201");
    TEST_EXPECT_EQ((u64)attrs[0].mode, (u64)0x41ED,    "attr0 dir mode");
    TEST_EXPECT_EQ((u64)attrs[1].mode, (u64)0x81A4,    "attr1 file mode");
    TEST_EXPECT_EQ((u64)attrs[1].uid, (u64)7,          "attr1 uid");
    TEST_EXPECT_EQ(attrs[1].size, (u64)101,            "attr1 size");
    TEST_EXPECT_EQ(attrs[0].qid.path, (u64)200,        "attr0 embedded qid");
    rc = p9_client_clunk(fx_client(), full_fid);
    TEST_EXPECT_EQ(rc, 0,                              "bound newfid clunks ok");

    // NOFID query: attrs return; the session binds NOTHING.
    size_t fids_before = p9_session_n_bound_fids(&fx_client()->session);
    rc = p9_client_walkgetattr(fx_client(), 0, NULL, P9_GETATTR_ALL,
                               2, names, lens, &nwqid, qids, attrs);
    TEST_EXPECT_EQ(rc, 0,                              "NOFID query ok");
    TEST_EXPECT_EQ((u64)nwqid, (u64)2,                 "query: 2 elements");
    TEST_EXPECT_EQ((u64)attrs[0].gid, (u64)8,          "query attr gid");
    TEST_EXPECT_EQ((u64)p9_session_n_bound_fids(&fx_client()->session),
                   (u64)fids_before,                   "query bound NOTHING");

    // Partial walk with a real newfid: prefix attrs; newfid NOT bound.
    // The partial walk takes the lowest free number: the full walk's, freed by
    // its Rclunk above.
    u32 part_fid = 0;
    g_wga_partial = true;
    rc = p9_client_walkgetattr(fx_client(), 0, &part_fid, P9_GETATTR_ALL,
                               2, names, lens, &nwqid, qids, attrs);
    g_wga_partial = false;
    TEST_EXPECT_EQ(rc, 0,                              "partial walkgetattr ok");
    TEST_EXPECT_EQ((u64)nwqid, (u64)1,                 "partial: 1 element");
    TEST_EXPECT_EQ((u64)part_fid, (u64)P9_NOFID,       "partial names no fid");
    TEST_EXPECT_EQ((u64)p9_session_n_bound_fids(&fx_client()->session),
                   (u64)fids_before,                   "partial bound NOTHING");
    TEST_ASSERT(!p9_session_fid_bound(&fx_client()->session, full_fid),
                "the partial walk's slot is not bound");
    rc = p9_client_clunk(fx_client(), full_fid);
    TEST_ASSERT(rc != 0,               "unbound partial newfid cannot clunk");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

void test_9p_client_lopen_read(void) {
    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL);

    struct p9_qid q;
    u32 iounit;
    int rc = p9_client_lopen(fx_client(), fid, /*flags=*/0, &q, &iounit);
    TEST_EXPECT_EQ(rc, 0,                          "lopen ok");
    TEST_EXPECT_EQ((u64)iounit, (u64)4096,         "iounit round-trip");

    u8 data[64];
    u32 n;
    rc = p9_client_read(fx_client(), fid, /*offset=*/0, /*count=*/64, data, &n);
    TEST_EXPECT_EQ(rc, 0,                          "read ok");
    TEST_EXPECT_EQ((u64)n, (u64)5,                 "read count = 5 (hello)");
    TEST_ASSERT(data[0] == 'h' && data[4] == 'o',  "read payload matches");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// A server claims it took more than the request carried. A caller subtracts the
// answer from what it has left, so the claim stops here. The op fails as an
// over-long Rread does, and the session lives.
void test_9p_client_write_overcount_refused(void) {
    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL);
    const u8 payload[4] = {'w', 'r', 'i', 't'};
    u32 got = 0;
    int rc = p9_client_write(fx_client(), fid, 0, (u32)sizeof(payload), payload, &got);
    TEST_EXPECT_EQ(rc, 0, "control: a reply naming what was sent");
    TEST_EXPECT_EQ((u64)got, (u64)sizeof(payload), "its count");

    g_write_overcount = 1;
    got = 0xffffffffu;
    rc = p9_client_write(fx_client(), fid, 0, (u32)sizeof(payload), payload, &got);
    g_write_overcount = 0;
    TEST_EXPECT_EQ(rc, -P9_E_IO, "an Rwrite past the Twrite is refused");
    TEST_EXPECT_EQ((u64)got, (u64)0xffffffffu, "its count reaches no caller");
    TEST_ASSERT(!fx_client()->dead, "the session lives");

    // The canned Rweftio names 0x1000.
    u32 dfid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &dfid, (const u8 *)"d", 1, NULL);
    got = 0;
    rc = p9_client_weftio(fx_client(), dfid, 0, 0x1000u, WEFT_DIR_WRITE, &got);
    TEST_EXPECT_EQ(rc, 0, "control: a Tweftio that asked for it");
    TEST_EXPECT_EQ((u64)got, (u64)0x1000u, "its count");
    got = 0xffffffffu;
    rc = p9_client_weftio(fx_client(), dfid, 0, 0xfffu, WEFT_DIR_READ, &got);
    TEST_EXPECT_EQ(rc, -P9_E_IO, "an Rweftio past the Tweftio is refused");
    TEST_EXPECT_EQ((u64)got, (u64)0xffffffffu, "its count reaches no caller");
    TEST_ASSERT(!fx_client()->dead, "the session lives");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

void test_9p_client_write(void) {
    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL);

    const u8 payload[] = {'w', 'r', 'i', 't', 'e'};
    u32 accepted;
    int rc = p9_client_write(fx_client(), fid, 0,
                               (u32)sizeof(payload), payload, &accepted);
    TEST_EXPECT_EQ(rc, 0,                                  "write ok");
    TEST_EXPECT_EQ((u64)accepted, (u64)sizeof(payload),    "accepted = sent");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// CF-3 A regression: a write whose count exceeds the negotiated msize's
// Twrite payload must be CLAMPED to a short write (the POSIX contract;
// callers loop), never fail the frame build. Pre-clamp this returned
// -P9_E_IO for every over-payload write -- the bench cascade: the go
// compiler's bulk object writes EIO'd, no cache puts landed, the warm
// build ran cold. msize here is the negotiated 8192, so the payload max
// is 8192 - 23 (hdr 7 + fid 4 + offset 8 + count 4) = 8169.
void test_9p_client_bulk_write_clamps_short(void) {
    struct { u8 big[16000]; u8 rbuf[16000]; } *bufs = test_scratch(sizeof *bufs);
    if (!bufs) return;
    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL);

    for (u32 i = 0; i < sizeof(bufs->big); i++) bufs->big[i] = (u8)(i & 0xFF);
    u32 nmsize = fx_client()->session.negotiated_msize;
    TEST_ASSERT(nmsize > 0 && nmsize <= 8192, "loopback msize sanity");
    u64 wmax = (u64)nmsize - 23u;

    u32 accepted = 0;
    int rc = p9_client_write(fx_client(), fid, 0,
                               (u32)sizeof(bufs->big), bufs->big, &accepted);
    TEST_EXPECT_EQ(rc, 0,               "over-payload write must not EIO");
    TEST_EXPECT_EQ((u64)accepted, wmax, "accepted = the msize payload max");

    // The read-side twin clamp: an over-payload count is clamped before the
    // Tread goes out (observable only as rc==0 here -- the loopback file is
    // 5 bytes; the pre-clamp count would have been legal on the wire anyway
    // since Tread carries no payload, but the clamp keeps the REPLY bound
    // inside the negotiated msize by construction).
    u32 n = 0;
    rc = p9_client_read(fx_client(), fid, 0, (u32)sizeof(bufs->rbuf), bufs->rbuf, &n);
    TEST_EXPECT_EQ(rc, 0, "over-payload read count must not error");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

void test_9p_client_getattr(void) {
    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL);

    struct p9_attr attr;
    int rc = p9_client_getattr(fx_client(), fid, P9_GETATTR_BASIC, &attr);
    TEST_EXPECT_EQ(rc, 0,                         "getattr ok");
    TEST_EXPECT_EQ((u64)attr.mode, (u64)0644,     "mode round-trip");
    TEST_EXPECT_EQ(attr.size, (u64)128,           "size round-trip");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

void test_9p_client_readdir(void) {
    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"d", 1, NULL);

    u8 buf[256];
    u32 n;
    int rc = p9_client_readdir(fx_client(), fid, 0, sizeof(buf), buf, &n);
    TEST_EXPECT_EQ(rc, 0,            "readdir ok");
    TEST_EXPECT_EQ((u64)n, (u64)0,   "empty dir → count 0");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

void test_9p_client_statfs(void) {
    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"d", 1, NULL);

    struct p9_statfs sf;
    int rc = p9_client_statfs(fx_client(), fid, &sf);
    TEST_EXPECT_EQ(rc, 0,                       "statfs ok");
    TEST_EXPECT_EQ((u64)sf.bsize, (u64)4096,    "bsize round-trip");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Weft-6a-1: p9_client_weft composition -- send_weft -> client_run ->
// dispatch (Rweft) -> copy the geom out. The walked fid stands in for an opened
// /net data fid; the canned Rweft carries a known share_id + geometry.
void test_9p_client_weft(void) {
    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"d", 1, NULL);

    struct p9_weft_geom geom;
    int rc = p9_client_weft(fx_client(), fid, &geom);
    TEST_EXPECT_EQ(rc, 0,                                       "weft ok");
    TEST_EXPECT_EQ(geom.share_id, (u64)0x1122334455667788ULL,   "share_id round-trip");
    TEST_EXPECT_EQ((u64)geom.ring_size, (u64)0x00010000,        "ring_size round-trip");
    TEST_EXPECT_EQ((u64)geom.ring_entries, (u64)256,            "ring_entries round-trip");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Weft-6b-2a: p9_client_weftio composition -- send_weftio -> client_run ->
// dispatch (Rweftio) -> copy the count out. The walked fid stands in for an opened
// /net data fid; the canned Rweftio carries a known moved-byte count.
void test_9p_client_weftio(void) {
    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"d", 1, NULL);

    u32 count = 0;
    int rc = p9_client_weftio(fx_client(), fid, /*off=*/0x100u, /*len=*/0x1000u,
                              WEFT_DIR_WRITE, &count);
    TEST_EXPECT_EQ(rc, 0,                        "weftio ok");
    TEST_EXPECT_EQ((u64)count, (u64)0x00001000u, "weftio count round-trip");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

void test_9p_client_mkdir(void) {
    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"d", 1, NULL);

    const u8 name[] = {'s', 'u', 'b'};
    struct p9_qid q;
    int rc = p9_client_mkdir(fx_client(), fid, name, sizeof(name),
                              /*mode=*/0755, /*gid=*/0, &q);
    TEST_EXPECT_EQ(rc, 0,                          "mkdir ok");
    TEST_EXPECT_EQ((u64)q.type, (u64)P9_QTDIR,     "mkdir qid.type = DIR");
    TEST_EXPECT_EQ(q.path, (u64)88,                "mkdir qid.path = 88");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

void test_9p_client_unlinkat(void) {
    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"d", 1, NULL);

    const u8 name[] = {'r', 'm'};
    int rc = p9_client_unlinkat(fx_client(), fid, name, sizeof(name), 0);
    TEST_EXPECT_EQ(rc, 0, "unlinkat ok");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

void test_9p_client_readlink(void) {
    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"s", 1, NULL);

    u8 target[256];
    u16 target_len = sizeof(target);
    int rc = p9_client_readlink(fx_client(), fid, target, &target_len);
    TEST_EXPECT_EQ(rc, 0,                          "readlink ok");
    TEST_EXPECT_EQ((u64)target_len, (u64)4,        "target len = 4 (/tmp)");
    TEST_ASSERT(target[0] == '/' && target[3] == 'p', "target = /tmp");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// While the server has a request, the call that waits for it holds no memory for
// the answer, however long an answer the session may carry: a program chooses how
// many calls wait. Nor does a finished call leave any behind.
static u64 g_metered_free;
static int metered_responder(void *ctx, const u8 *req, size_t req_len,
                             u8 *resp, size_t resp_cap) {
    g_metered_free = phys_free_pages();
    return canonical_responder(ctx, req, req_len, resp, resp_cap);
}

void test_9p_client_waiting_call_holds_no_memory(void) {
    enum { FRAME = 128 * 1024, FRAME_PAGES = FRAME / 4096 };
    u8 *frame = test_scratch(FRAME);
    if (!frame) return;
    TEST_EXPECT_EQ(p9_loopback_init(&g_loopback, fx_loopback_resp(), CLIENT_FRAME,
                                    metered_responder, NULL), 0, "loopback");
    TEST_EXPECT_EQ(p9_client_init(fx_client(), 0, FRAME, p9_loopback_ops_for(&g_loopback),
                                  frame, FRAME), 0, "a session of long frames");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    u64 before = phys_free_pages();
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname),
                                       aname, sizeof(aname), 0), 0, "handshake");
    TEST_ASSERT(phys_free_pages() + FRAME_PAGES / 2 > before, "the handshake leaves none behind");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL), 0, "walk");
    TEST_ASSERT(g_metered_free + FRAME_PAGES / 2 > before, "a walk holds no frame while it waits");
    TEST_ASSERT(phys_free_pages() + FRAME_PAGES / 2 > before, "and leaves none");
    before = phys_free_pages();
    u8 data[8];
    u32 n = 0;
    TEST_EXPECT_EQ(p9_client_read(fx_client(), fid, 0, sizeof(data), data, &n), 0, "read");
    TEST_EXPECT_EQ((u64)n, (u64)5, "hello");
    TEST_ASSERT(g_metered_free + FRAME_PAGES / 2 > before, "a read holds no frame while it waits");
    TEST_ASSERT(phys_free_pages() + FRAME_PAGES / 2 > before, "and leaves none");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// A server that answers a read or a readdir with more than was asked for. The
// bytes go straight to the caller's memory, so what does not fit there is dropped
// before the count is refused.
static u32 g_long_reply_by;
static int long_reply_responder(void *ctx, const u8 *req, size_t req_len,
                                u8 *resp, size_t resp_cap) {
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(req, req_len, &size, &type, &tag) < 0 ||
        (type != P9_TREAD && type != P9_TREADDIR))
        return canonical_responder(ctx, req, req_len, resp, resp_cap);
    u32 n = (u32)req[P9_HDR_LEN + 12] + g_long_reply_by;   // the legs ask for under 256
    u32 total = P9_HDR_LEN + 4 + n;
    if (n > 255 || resp_cap < total) return -1;
    for (u32 i = 0; i < total; i++) resp[i] = 0;
    resp[0]  = (u8)total;
    resp[4]  = (u8)(type + 1);
    resp[5]  = (u8)tag;
    resp[6]  = (u8)(tag >> 8);
    resp[7]  = (u8)n;
    for (u32 i = 0; i < n; i++) resp[P9_HDR_LEN + 4 + i] = 'Z';
    return (int)total;
}

void test_9p_client_reply_stays_in_what_was_asked(void) {
    TEST_EXPECT_EQ(p9_loopback_init(&g_loopback, fx_loopback_resp(), CLIENT_FRAME,
                                    long_reply_responder, NULL), 0, "loopback");
    TEST_EXPECT_EQ(p9_client_init(fx_client(), 0, 8192, p9_loopback_ops_for(&g_loopback),
                                  fx_recv_buf(), CLIENT_FRAME), 0, "client");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname),
                                       aname, sizeof(aname), 0), 0, "handshake");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL), 0, "walk");

    for (u32 leg = 0; leg < 4; leg++) {
        bool dir = (leg & 1u) != 0, too_long = (leg & 2u) != 0;
        struct { u8 asked[8]; u8 after[24]; } b;
        for (u32 i = 0; i < sizeof(b); i++) ((u8 *)&b)[i] = 0xA5;
        g_long_reply_by = too_long ? sizeof(b.after) : 0;
        u32 n = 0;
        int rc = dir ? p9_client_readdir(fx_client(), fid, 0, sizeof(b.asked), b.asked, &n)
                     : p9_client_read(fx_client(), fid, 0, sizeof(b.asked), b.asked, &n);
        bool filled = true, intact = true;
        for (u32 i = 0; i < sizeof(b.asked); i++) filled = filled && b.asked[i] == 'Z';
        for (u32 i = 0; i < sizeof(b.after); i++) intact = intact && b.after[i] == 0xA5;
        TEST_EXPECT_EQ((s64)rc, too_long ? (s64)-P9_E_IO : (s64)0, "a reply past the count is refused");
        TEST_EXPECT_EQ((u64)n, too_long ? (u64)0 : (u64)sizeof(b.asked), "its count reaches no caller");
        TEST_ASSERT(too_long || filled, "control: what was asked for arrives");
        TEST_ASSERT(intact, "and nothing past it is written");
    }

    // A link's target longer than the room for it: what fits, and its true length.
    u8 target[4] = { 0xA5, 0xA5, 0xA5, 0xA5 };
    u16 target_len = 2;
    TEST_EXPECT_EQ(p9_client_readlink(fx_client(), fid, target, &target_len), -P9_E_INVAL, "too short");
    TEST_EXPECT_EQ((u64)target_len, (u64)4, "the target's length");
    TEST_ASSERT(target[0] == '/' && target[1] == 't' && target[2] == 0xA5, "what fits of it");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Rlerror responder returns ecode=2 (ENOENT) for every op except
// version/attach. The client must surface -2.
void test_9p_client_rlerror_propagates_to_negative_errno(void) {
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(),
                                CLIENT_FRAME,
                                rlerror_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init (rlerror)");

    rc = p9_client_init(fx_client(), 0, 8192,
                         p9_loopback_ops_for(&g_loopback),
                         fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init");

    const u8 uname[] = {'r'};
    const u8 aname[] = {'/'};
    rc = p9_client_handshake(fx_client(), uname, sizeof(uname),
                               aname, sizeof(aname), 0);
    TEST_EXPECT_EQ(rc, 0, "handshake ok (server gives normal Rversion + Rattach)");

    // Now any op should surface -ENOENT (= -2).
    u32 fid = P9_NOFID;
    rc = p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"x", 1, NULL);
    TEST_EXPECT_EQ(rc, -2, "walk Rlerror → -ENOENT");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// A hostile/buggy server controls the Rlerror ecode wire field. The
// client bounds it before negating (9p_client.c map_error): ecode 0 (an
// error reply must carry a nonzero errno) and anything past the 4095
// errno window collapse to -P9_E_IO — without the bound, -(int)ecode on
// 0x80000000 is signed-overflow UB (a UBSan kernel halt reachable by any
// Rlerror). Regression for the bound (RW-10 ledger I-14 test gap).
void test_9p_client_rlerror_hostile_ecode_bounded(void) {
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(),
                                CLIENT_FRAME,
                                rlerror_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init (hostile rlerror)");

    rc = p9_client_init(fx_client(), 0, 8192,
                         p9_loopback_ops_for(&g_loopback),
                         fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init");

    const u8 uname[] = {'r'};
    const u8 aname[] = {'/'};
    rc = p9_client_handshake(fx_client(), uname, sizeof(uname),
                               aname, sizeof(aname), 0);
    TEST_EXPECT_EQ(rc, 0, "handshake ok");

    u32 fid = P9_NOFID;
    // ecode = 0: collapses to -EIO, never 0 ("success" from an error).
    g_rlerror_ecode = 0;
    rc = p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"x", 1, NULL);
    TEST_EXPECT_EQ(rc, -P9_E_IO, "ecode 0 collapses to -EIO");

    // ecode = 0x80000000: -(int)ecode would be signed-overflow UB.
    g_rlerror_ecode = 0x80000000u;
    rc = p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"x", 1, NULL);
    TEST_EXPECT_EQ(rc, -P9_E_IO, "ecode 2^31 collapses to -EIO");

    // ecode = 4096: one past the pouch [-4095,-2] passthrough window.
    g_rlerror_ecode = 4096;
    rc = p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"x", 1, NULL);
    TEST_EXPECT_EQ(rc, -P9_E_IO, "ecode 4096 collapses to -EIO");

    // Control: 4095 (in-window) passes through as -4095.
    g_rlerror_ecode = 4095;
    rc = p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"x", 1, NULL);
    TEST_EXPECT_EQ(rc, -4095, "ecode 4095 passes through");

    g_rlerror_ecode = 2;
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Only the kernel's handle gate answers EBADF (docs/ERRORS.md): map_error
// reads a server's ecode 9 as -EIO. Its neighbours, 8 and 10, cross as
// themselves, so the fold is one value wide.
void test_9p_client_rlerror_ebadf_reads_eio(void) {
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(),
                                CLIENT_FRAME,
                                rlerror_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init (EBADF rlerror)");

    rc = p9_client_init(fx_client(), 0, 8192,
                         p9_loopback_ops_for(&g_loopback),
                         fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init");

    const u8 uname[] = {'r'};
    const u8 aname[] = {'/'};
    rc = p9_client_handshake(fx_client(), uname, sizeof(uname),
                               aname, sizeof(aname), 0);
    TEST_EXPECT_EQ(rc, 0, "handshake ok");

    u32 fid = P9_NOFID;
    g_rlerror_ecode = T_E_BADF;
    rc = p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"x", 1, NULL);
    TEST_EXPECT_EQ(rc, -P9_E_IO, "a server's EBADF reads -EIO");

    g_rlerror_ecode = T_E_BADF - 1;
    rc = p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"x", 1, NULL);
    TEST_EXPECT_EQ(rc, -(int)(T_E_BADF - 1), "ecode 8 crosses as itself");

    g_rlerror_ecode = T_E_BADF + 1;
    rc = p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"x", 1, NULL);
    TEST_EXPECT_EQ(rc, -(int)(T_E_BADF + 1), "ecode 10 crosses as itself");

    g_rlerror_ecode = 2;
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Calling an op before handshake (session in INIT state) should
// return -EBUSY since p9_client_is_open returns false.
void test_9p_client_op_before_handshake_returns_ebusy(void) {
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(),
                                CLIENT_FRAME,
                                canonical_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init");

    rc = p9_client_init(fx_client(), 0, 8192,
                         p9_loopback_ops_for(&g_loopback),
                         fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init");

    // No handshake yet; client.session.state == INIT.
    u32 fid = P9_NOFID;
    rc = p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"x", 1, NULL);
    TEST_EXPECT_EQ(rc, -P9_E_BUSY, "walk before handshake → -EBUSY");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// R15-c F230 regression: verify the per-client spin_lock is properly
// acquired and released around every public op. Single-CPU at v1.0 so
// the spin part is a no-op, but the acquire/release plumbing matters:
// a missed release would leave c->lock.value at 1 after the op, which
// would deadlock the NEXT op (assuming SMP). The clean state between
// ops is the structural witness. SMP race detection awaits TSan.
void test_9p_client_lock_released_between_ops(void) {
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(),
                                CLIENT_FRAME,
                                canonical_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init");

    rc = p9_client_init(fx_client(), 0, 8192,
                         p9_loopback_ops_for(&g_loopback),
                         fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init");
    TEST_EXPECT_EQ((u64)fx_client()->lock.value, (u64)0,
                    "lock unlocked at init");

    drive_client_open(fx_client(), &g_loopback);
    TEST_EXPECT_EQ((u64)fx_client()->lock.value, (u64)0,
                    "lock released after handshake");

    // Walk + clunk sequence — exercises walk + clunk lock paths.
    u32 first = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &first, (const u8 *)"a", 1, NULL);
    TEST_EXPECT_EQ((u64)fx_client()->lock.value, (u64)0,
                    "lock released after walk");

    p9_client_clunk(fx_client(), first);
    TEST_EXPECT_EQ((u64)fx_client()->lock.value, (u64)0,
                    "lock released after clunk");

    // A walk takes its number under the lock: the lowest free one. Two walks
    // with no clunk between take consecutive numbers, and a number is taken
    // again only once its Rclunk has been read.
    u32 fid1 = P9_NOFID, fid2 = P9_NOFID, fid3 = P9_NOFID;
    TEST_EXPECT_EQ(p9_client_walk_one(fx_client(), 0, &fid1, (const u8 *)"a", 1, NULL), 0,
                   "first numbering walk ok");
    TEST_EXPECT_EQ((u64)fx_client()->lock.value, (u64)0,
                    "lock released after the first numbering walk");
    TEST_EXPECT_EQ(p9_client_walk_one(fx_client(), 0, &fid2, (const u8 *)"a", 1, NULL), 0,
                   "second numbering walk ok");
    TEST_EXPECT_EQ((u64)fx_client()->lock.value, (u64)0,
                    "lock released after the second numbering walk");
    TEST_EXPECT_EQ((u64)fid1, (u64)first, "the clunked number, its Rclunk read, is taken again");
    TEST_EXPECT_EQ((u64)fid2, (u64)fid1 + 1, "the next walk takes the next lowest number");
    TEST_EXPECT_EQ(p9_client_clunk(fx_client(), fid1), 0, "clunk the first numbered fid");
    TEST_EXPECT_EQ(p9_client_walk_one(fx_client(), 0, &fid3, (const u8 *)"a", 1, NULL), 0,
                   "third numbering walk ok");
    TEST_EXPECT_EQ((u64)fx_client()->lock.value, (u64)0,
                    "lock released after the third numbering walk");
    TEST_EXPECT_EQ((u64)fid3, (u64)fid1, "the lowest free number is the one just freed");

    // Diagnostic read path.
    (void)p9_client_is_open(fx_client());
    TEST_EXPECT_EQ((u64)fx_client()->lock.value, (u64)0,
                    "lock released after is_open");
    (void)p9_client_inflight(fx_client());
    TEST_EXPECT_EQ((u64)fx_client()->lock.value, (u64)0,
                    "lock released after inflight");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// =============================================================================
// Loom-2b: the pluggable-completion seam (POST_CQE).
//
// An async op embeds a p9_rpc with on_complete set. The engine never blocks a
// submitter on it -- when the reply is demuxed (or the session dies) the engine
// invokes on_complete, which posts a CQE into a Loom's CQ ring. These tests
// exercise the seam end-to-end over the loopback: submit_async (no wait) ->
// reader_pump_ready (demux) -> on_complete -> loom_post_cqe.
//
// The test OWNS the Loom ref for the whole test (so the callback's lifetime is
// trivial: post + record, never loom_unref). The production async-op container
// + the ref-holding / quiesce-before-free lifetime are Loom-3, where
// SYS_LOOM_ENTER makes the op's ref-drop safe outside the lock.
// =============================================================================

struct test_async_op {
    struct p9_rpc rpc;       // FIRST member -> the callback recovers it by cast
    struct Loom  *loom;
    u64           user_data;
    s32           last_result;
    bool          completed;
};
_Static_assert(__builtin_offsetof(struct test_async_op, rpc) == 0,
               "rpc must be first: the on_complete callback casts rpc -> op");

static struct test_async_op g_async_op;

static void test_async_on_complete(struct p9_rpc *rpc, int status,
                                   struct p9_dispatch_result *dr) {
    struct test_async_op *op = (struct test_async_op *)rpc;   // rpc is first
    (void)dr;   // clunk carries no payload; `status` is the mapped result
    op->last_result = (s32)status;
    op->completed   = true;
    (void)loom_post_cqe(op->loom, op->user_data, (s32)status, 0);
}

// NULL-safe recorder for the handoff-skip test: it must NEVER fire (the handoff
// skips async ops), so it records the invocation without dereferencing a
// container -- a skip regression becomes a clean assertion failure, not a wild
// deref of a bare p9_rpc cast to a test_async_op.
static bool g_handoff_async_fired;
static void test_handoff_async_recorder(struct p9_rpc *rpc, int status,
                                        struct p9_dispatch_result *dr) {
    (void)rpc; (void)status; (void)dr;
    g_handoff_async_fired = true;
}

// Build thunk for submit_async: a Tclunk on the fid passed via ctx.
static int test_build_clunk(struct p9_session *s, u8 *out, size_t cap, void *ctx) {
    u32 fid = *(u32 *)ctx;
    return p9_session_send_clunk(s, out, cap, fid, /*exempt=*/true);
}

// Build thunk for submit_async: a Tgetattr on the fid passed via ctx -- an op
// an abandon flushes (a Tclunk is never flushed).
static int test_build_getattr(struct p9_session *s, u8 *out, size_t cap, void *ctx) {
    u32 fid = *(u32 *)ctx;
    return p9_session_send_getattr(s, out, cap, fid, P9_GETATTR_BASIC);
}

// A demuxed reply drives on_complete, which posts a CQE carrying the op's
// user_data + the mapped (success = 0) result.
#include "private_client_fixture.h"

void test_9p_client_async_op_posts_cqe(void) {
    struct pc_fixture *storage = test_scratch(sizeof *storage);
    if (!storage) return;
    const char *private_error = private_client_fixture_run(storage);
    TEST_ASSERT(private_error == NULL, private_error);
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL);  // bind a fid

    g_async_op.loom        = l;
    g_async_op.user_data   = 0xCAFEBABE12345678ULL;
    g_async_op.last_result = 0x7fffffff;
    g_async_op.completed   = false;
    g_async_op.rpc.on_complete = test_async_on_complete;

    int rc = p9_client_submit_async(fx_client(), &g_async_op.rpc, test_build_clunk, &fid);
    TEST_EXPECT_EQ(rc, 0, "submit_async(clunk) succeeds (op in flight)");
    TEST_ASSERT(!g_async_op.completed, "not completed before the reader pumps");
    TEST_EXPECT_EQ((u64)h->cq_tail, (u64)0, "no CQE before pump");

    int pumped = p9_client_reader_pump_ready(fx_client());   // recv Rclunk + demux
    TEST_EXPECT_EQ(pumped, 1, "pump demuxed one frame");
    TEST_ASSERT(g_async_op.completed, "on_complete fired");
    TEST_EXPECT_EQ(g_async_op.last_result, 0, "clunk success -> result 0");

    TEST_EXPECT_EQ((u64)h->cq_tail, (u64)1, "exactly one CQE posted");
    TEST_EXPECT_EQ(cqes[0].user_data, 0xCAFEBABE12345678ULL, "CQE user_data echoed");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)0, "CQE result = 0 (success)");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
    loom_unref(l);
}

// A session death (transport error) completes an in-flight async op with an
// error CQE -- there is no submitter rendez to wake (mark_dead's async arm).
void test_9p_client_async_session_death_posts_error_cqe(void) {
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);

    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL);

    g_async_op.loom        = l;
    g_async_op.user_data   = 0xABCDEF01;
    g_async_op.last_result = 0x7fffffff;
    g_async_op.completed   = false;
    g_async_op.rpc.on_complete = test_async_on_complete;

    int rc = p9_client_submit_async(fx_client(), &g_async_op.rpc, test_build_clunk, &fid);
    TEST_EXPECT_EQ(rc, 0, "submit_async succeeds (op in flight)");
    TEST_ASSERT(!g_async_op.completed, "not yet completed");

    // The TRANSPORT-ERROR death leg (MENAGERIE.md section 10): destroy closes the
    // loopback, so the next recv returns -1 (an error, NOT a clean EOF) -> the
    // reader marks the session dead with the TRANSPORT reason -> the in-flight
    // async op completes with the generic -EIO. (The device-gone leg, a clean
    // peer-gone EOF, is the two tests below; they yield -ENODEV.)
    p9_loopback_destroy(&g_loopback);
    int pumped = p9_client_reader_pump_ready(fx_client());
    TEST_EXPECT_EQ(pumped, (int)P9_PUMP_DEAD, "pump sees the dead transport");
    TEST_ASSERT(g_async_op.completed, "async op completed on session death");
    TEST_EXPECT_EQ((u64)(s64)g_async_op.last_result, (u64)(s64)(-P9_E_IO),
                    "transport-error CQE result = -EIO (not device-gone)");
    TEST_EXPECT_EQ((u64)h->cq_tail, (u64)1, "exactly one (error) CQE posted");

    p9_client_destroy(fx_client());   // loopback already destroyed
    loom_unref(l);
}

// Device-gone leg 1 (MENAGERIE.md section 10): a PEER-GONE EOF -- the server /
// driver endpoint closed cleanly (recv 0), the automatic path a DeviceRemoved
// drives -- completes the in-flight async op with the device-gone -ENODEV
// terminal CQE, distinct from the transport -EIO above. force_eof drops the
// staged reply WITHOUT closing the transport, so the next recv returns 0.
void test_9p_client_async_peer_gone_posts_nodev_cqe(void) {
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL);

    g_async_op.loom        = l;
    g_async_op.user_data   = 0xD00DFEED;
    g_async_op.last_result = 0x7fffffff;
    g_async_op.completed   = false;
    g_async_op.rpc.on_complete = test_async_on_complete;

    int rc = p9_client_submit_async(fx_client(), &g_async_op.rpc, test_build_clunk, &fid);
    TEST_EXPECT_EQ(rc, 0, "submit_async succeeds (op in flight)");
    TEST_ASSERT(!g_async_op.completed, "not yet completed");

    // The server endpoint vanishes cleanly: drop the staged reply so the pump's
    // recv returns 0 (a clean EOF = peer gone), NOT -1 (an error). The reader
    // classifies this device-gone -> the op gets a -ENODEV CQE.
    p9_loopback_force_eof(&g_loopback);
    int pumped = p9_client_reader_pump_ready(fx_client());
    TEST_EXPECT_EQ(pumped, (int)P9_PUMP_DEAD, "pump returns DEAD (a control signal)");
    TEST_ASSERT(g_async_op.completed, "async op completed on the peer-gone EOF");
    TEST_EXPECT_EQ((u64)(s64)g_async_op.last_result, (u64)(s64)(-P9_E_NODEV),
                    "device-gone CQE result = -ENODEV (not -EIO)");
    TEST_EXPECT_EQ((u64)h->cq_tail, (u64)1, "exactly one (device-gone) CQE posted");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)(s64)(-P9_E_NODEV),
                    "the posted CQE carries -ENODEV");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
    loom_unref(l);
}

// Device-gone leg 2 (MENAGERIE.md section 10): the EXPLICIT entry point. A holder
// of the client (a device-teardown / warden-removal hook) calls
// p9_client_mark_devgone to proactively fail every in-flight async op with the
// device-gone -ENODEV terminal -- no transport interaction, fully deterministic.
void test_9p_client_async_mark_devgone_posts_nodev_cqe(void) {
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL);

    g_async_op.loom        = l;
    g_async_op.user_data   = 0xFEEDFACE;
    g_async_op.last_result = 0x7fffffff;
    g_async_op.completed   = false;
    g_async_op.rpc.on_complete = test_async_on_complete;

    int rc = p9_client_submit_async(fx_client(), &g_async_op.rpc, test_build_clunk, &fid);
    TEST_EXPECT_EQ(rc, 0, "submit_async succeeds (op in flight)");
    TEST_ASSERT(!g_async_op.completed, "not yet completed");

    // The explicit device-gone mark: complete the in-flight op NOW with -ENODEV.
    p9_client_mark_devgone(fx_client());
    TEST_ASSERT(g_async_op.completed, "mark_devgone completed the in-flight op");
    TEST_EXPECT_EQ((u64)(s64)g_async_op.last_result, (u64)(s64)(-P9_E_NODEV),
                    "explicit mark_devgone -> -ENODEV CQE");
    TEST_EXPECT_EQ((u64)h->cq_tail, (u64)1, "exactly one CQE posted");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)(s64)(-P9_E_NODEV),
                    "the posted CQE carries -ENODEV");

    // Idempotent: a second mark on the already-dead session is a no-op (the
    // in-flight slot was cleared), so no second CQE is posted.
    p9_client_mark_devgone(fx_client());
    TEST_EXPECT_EQ((u64)h->cq_tail, (u64)1, "mark_devgone idempotent -- still one CQE");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
    loom_unref(l);
}

// ARCH 21.10, "A death hangs up": the client asks its transport to hang up
// once, on the death's edge, however many paths later find the session dead --
// p9_client_mark_devgone reaches client_mark_dead_locked every time it is
// called, so the second call is a real second death. The control is the live
// session, which has asked for nothing, and the close is not a hangup.
void test_9p_client_death_hangs_up_once(void) {
    int open_rc = drive_client_open(fx_client(), &g_loopback);
    struct p9_qid q;
    u32 wfid = P9_NOFID;
    int walk = p9_client_walk_one(fx_client(), 0, &wfid, (const u8 *)"a", 1, &q);
    u32 live = g_loopback.hangups;
    p9_client_mark_devgone(fx_client());
    u32 first = g_loopback.hangups;
    p9_client_mark_devgone(fx_client());
    u32 again = g_loopback.hangups;
    int close_rc = p9_client_close(fx_client());
    bool lb_closed = g_loopback.closed;
    u32 closed = g_loopback.hangups;
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);

    TEST_EXPECT_EQ(open_rc, 0, "handshake");
    TEST_EXPECT_EQ(walk, 0, "control: a live op");
    TEST_EXPECT_EQ(live, 0u, "control: a live session has asked for no hangup");
    TEST_EXPECT_EQ(first, 1u, "the death hangs up");
    TEST_EXPECT_EQ(again, 1u, "once: a second death asks for no more");
    TEST_EXPECT_EQ(close_rc, 0, "the dead session closes");
    TEST_ASSERT(lb_closed, "the close reached the transport");
    TEST_EXPECT_EQ(closed, 1u, "the close is not a hangup");
}

// Hold a tag on `c` with a built, never-sent Tgetattr on the root fid, so a
// test can register a hand-built rpc where only an op in flight has one;
// tp_drop_tag takes it back. P9_NOTAG when no tag was had.
static u16 tp_hold_tag(struct p9_client *c) {
    u8 frame[64];
    u32 sz; u8 ty; u16 tag = P9_NOTAG;
    spin_lock(&c->lock);
    int len = p9_session_send_getattr(&c->session, frame, sizeof(frame),
                                      c->session.root_fid, P9_GETATTR_BASIC);
    if (len > 0) (void)p9_peek_header(frame, (size_t)len, &sz, &ty, &tag);
    spin_unlock(&c->lock);
    return tag;
}

static void tp_drop_tag(struct p9_client *c, u16 tag) {
    spin_lock(&c->lock);
    (void)p9_session_retract_unsent(&c->session, tag);
    spin_unlock(&c->lock);
}

// The elected-reader handoff hands the role to a pending SYNC op and SKIPS an
// async op (which has no thread to run the reader loop). White-box: register
// one of each on a held tag and assert which one is flagged be_reader.
void test_9p_client_async_handoff_skips_async(void) {
    drive_client_open(fx_client(), &g_loopback);
    u16 ta = tp_hold_tag(fx_client());
    u16 ts = tp_hold_tag(fx_client());

    g_handoff_async_fired = false;
    // Every hand-built rpc starts from zero: the handoff reads fields these
    // assignments do not name (`sending`), and stack garbage there would skip
    // the target.
    struct p9_rpc async_rpc = { 0 };
    async_rpc.tag = ta; async_rpc.done = false; async_rpc.dead = false;
    async_rpc.be_reader = false;
    async_rpc.on_complete = test_handoff_async_recorder;   // async -> must be skipped
    rendez_init(&async_rpc.rendez);

    struct p9_rpc sync_rpc = { 0 };
    sync_rpc.tag = ts; sync_rpc.done = false; sync_rpc.dead = false;
    sync_rpc.be_reader = false;
    sync_rpc.on_complete = NULL;                      // sync -> the handoff target
    rendez_init(&sync_rpc.rendez);

    spin_lock(&fx_client()->lock);
    p9_session_set_owner(&fx_client()->session, ta, &async_rpc);
    p9_session_set_owner(&fx_client()->session, ts, &sync_rpc);
    spin_unlock(&fx_client()->lock);

    p9_client_handoff_reader(fx_client());

    TEST_ASSERT(!async_rpc.be_reader, "async op NOT chosen as the elected reader");
    TEST_ASSERT(!g_handoff_async_fired, "async op's callback NOT invoked (it was skipped)");
    TEST_ASSERT(sync_rpc.be_reader, "sync op chosen as the elected reader");

    TEST_ASSERT(ta != P9_NOTAG && ts != P9_NOTAG, "two tags held");

    tp_drop_tag(fx_client(), ta);   // the owner goes with the tag
    tp_drop_tag(fx_client(), ts);

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// 8c-3 (#89): the elected-reader handoff MUST skip an op whose thread is
// parked for a stop (DEBUG-FS-DESIGN 5c.6). That thread cannot run the reader
// loop, and the be_reader wakeup lands on a rendez it is not asleep on, so
// handing it the role strands every survivor. The role lands on a runnable
// survivor, or is dropped if none is pending (reader_active is already false
// -> a future survivor op self-elects). The handoff reads stop_parked, the
// parked thread's own record, and nothing of its Proc, so synthetic inflight
// rpcs drive it. The parked op sits at the LOWER tag: a handoff that ignored
// the flag would pick it.
void test_9p_client_handoff_skips_stop_parked(void) {
    drive_client_open(fx_client(), &g_loopback);
    u16 tp = tp_hold_tag(fx_client());
    u16 tv = tp_hold_tag(fx_client());

    // From zero: the handoff reads fields the assignments below do not name.
    struct p9_rpc rpc_parked = { 0 };
    rpc_parked.tag = tp;
    rpc_parked.stop_parked = true;
    rendez_init(&rpc_parked.rendez);

    struct p9_rpc rpc_survivor = { 0 };
    rpc_survivor.tag = tv;
    rendez_init(&rpc_survivor.rendez);

    spin_lock(&fx_client()->lock);
    p9_session_set_owner(&fx_client()->session, tp, &rpc_parked);
    p9_session_set_owner(&fx_client()->session, tv, &rpc_survivor);
    spin_unlock(&fx_client()->lock);

    p9_client_handoff_reader(fx_client());
    bool skip_parked = !rpc_parked.be_reader;
    bool to_survivor = rpc_survivor.be_reader;

    // Both parked: no eligible op -> the role is dropped.
    rpc_survivor.be_reader   = false;
    rpc_survivor.stop_parked = true;
    p9_client_handoff_reader(fx_client());
    bool dropped = !rpc_parked.be_reader && !rpc_survivor.be_reader;

    // The control, one variable away: unparked, the lower tag takes it.
    rpc_parked.stop_parked = false;
    p9_client_handoff_reader(fx_client());
    bool control = rpc_parked.be_reader && !rpc_survivor.be_reader;

    // Unhook the stack rpcs before any verdict, so a failing assert leaves the
    // shared client holding no pointer into this frame: the owners go with
    // their tags.
    tp_drop_tag(fx_client(), tp);
    tp_drop_tag(fx_client(), tv);

    TEST_ASSERT(tp != P9_NOTAG && tv != P9_NOTAG && tp < tv, "two tags held, the parked one lower");
    TEST_ASSERT(skip_parked, "#89: a stop-parked op is NOT handed the reader role");
    TEST_ASSERT(to_survivor, "#89: the runnable survivor's op IS handed the reader role");
    TEST_ASSERT(dropped, "#89: every op stop-parked -> the role is dropped");
    TEST_ASSERT(control, "an unparked op at the lower tag takes the role (the control)");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

static bool g_pump_async_completed;
static s32  g_pump_async_result;
static struct p9_rpc g_pump_rpc;

static void pump_async_on_complete(struct p9_rpc *rpc, int status,
                                   struct p9_dispatch_result *dr) {
    (void)rpc; (void)dr;
    g_pump_async_result    = (s32)status;
    g_pump_async_completed = true;
}

// A fan-in waiter's hook on one client (LOOM.md 8.6). A free role over an empty
// stream files it on the transport's readiness list, and the reply's arrival
// wakes it; a free role over a staged frame files nothing (pump now). A held
// role files it on the role-waiter list only: a handoff that designates a sync
// op leaves it quiet (that op will read), one that leaves the role free and
// undesignated wakes it. A dead session refuses it. The unhook is idempotent.
void test_9p_client_reader_hook_contract(void) {
    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL);   // bind a fid
    struct Rendez rr;
    rendez_init(&rr);
    struct p9_reader_hook h;
    poll_waiter_init(&h.pw, &rr);

    // Free role, empty stream: the readiness list.
    int  idle_rc     = p9_client_reader_hook(fx_client(), &h);
    bool idle_place  = (h.place == P9_HOOK_READY) && (h.pw.list == &g_loopback.ready_list);
    bool idle_quiet  = !h.pw.ready;
    g_pump_rpc.on_complete = pump_async_on_complete;
    g_pump_async_completed = false;
    int  sub_rc      = p9_client_submit_async(fx_client(), &g_pump_rpc, test_build_clunk, &fid);
    bool arrived     = h.pw.ready;   // the staged Rclunk walked the list
    p9_client_reader_unhook(fx_client(), &h);
    bool idle_off    = (h.pw.list == NULL) && (h.place == P9_HOOK_NONE);

    // Free role, a frame staged: nothing filed, pump now.
    int  ready_rc    = p9_client_reader_hook(fx_client(), &h);
    bool ready_none  = (h.pw.list == NULL) && (h.place == P9_HOOK_NONE);
    int  pumped      = p9_client_reader_pump_ready(fx_client());

    // Held role: the role-waiter list only.
    spin_lock(&fx_client()->lock);
    fx_client()->reader_active = true;
    spin_unlock(&fx_client()->lock);
    int  held_rc     = p9_client_reader_hook(fx_client(), &h);
    bool held_place  = (h.place == P9_HOOK_ROLE) && (h.pw.list == &fx_client()->role_waiters_list);
    u32  hooked      = fx_client()->role_waiters;

    u16 tr = tp_hold_tag(fx_client());
    struct p9_rpc rpc_sync = { 0 };
    rpc_sync.tag = tr;
    rendez_init(&rpc_sync.rendez);
    spin_lock(&fx_client()->lock);
    p9_session_set_owner(&fx_client()->session, tr, &rpc_sync);
    fx_client()->reader_active = false;
    spin_unlock(&fx_client()->lock);
    p9_client_handoff_reader(fx_client());
    bool designated  = rpc_sync.be_reader;
    bool held_quiet  = !h.pw.ready;

    tp_drop_tag(fx_client(), tr);
    p9_client_handoff_reader(fx_client());
    bool woken       = h.pw.ready;

    p9_client_reader_unhook(fx_client(), &h);
    u32  after       = fx_client()->role_waiters;
    p9_client_reader_unhook(fx_client(), &h);
    u32  after2      = fx_client()->role_waiters;

    // Dead: refused, nothing filed.
    spin_lock(&fx_client()->lock);
    fx_client()->dead = true;
    spin_unlock(&fx_client()->lock);
    int  dead_rc     = p9_client_reader_hook(fx_client(), &h);
    bool dead_none   = (h.pw.list == NULL) && (h.place == P9_HOOK_NONE);
    p9_client_reader_unhook(fx_client(), &h);
    spin_lock(&fx_client()->lock);
    fx_client()->dead = false;
    spin_unlock(&fx_client()->lock);
    h.pw.magic = 0;

    TEST_ASSERT(idle_rc == 1 && idle_place && idle_quiet,
                "a free role over an empty stream hooks readiness (1)");
    TEST_ASSERT(sub_rc == 0 && arrived, "the reply's arrival wakes the readiness hook");
    TEST_ASSERT(idle_off, "the unhook takes it off the backend's list");
    TEST_ASSERT(ready_rc == 0 && ready_none, "a free role over a staged frame files nothing (0)");
    TEST_ASSERT(pumped == (int)P9_PUMP_PROGRESS && g_pump_async_completed,
                "and the pump reads it");
    TEST_ASSERT(held_rc == 1 && held_place && hooked == 1,
                "a held role hooks the role list only (1)");
    TEST_ASSERT(designated && held_quiet, "a handoff that designates a sync op leaves the hook quiet");
    TEST_ASSERT(woken, "a handoff leaving the role free and undesignated wakes the hook");
    TEST_ASSERT(after == 0 && after2 == 0, "the unhook drops the count once");
    TEST_ASSERT(dead_rc == -P9_E_IO && dead_none, "a dead session refuses the hook");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// =============================================================================
// The readiness-gated reader pump (LOOM.md 8.6). It reads only over a ready
// stream -- bytes or the EOF at a frame boundary -- so it never blocks there;
// an empty loopback models a blocking recv and is not ready.
// =============================================================================

// Nothing to read: IDLE, the stream untouched, the session alive and usable.
// The pre-10-06 pump read blind here, and an empty loopback's recv is the EOF
// that latches the session dead.
void test_9p_client_pump_ready_idle(void) {
    drive_client_open(fx_client(), &g_loopback);   // handshake drains the loopback

    int r = p9_client_reader_pump_ready(fx_client());
    TEST_EXPECT_EQ(r, (int)P9_PUMP_IDLE, "empty stream -> IDLE");
    TEST_ASSERT(!fx_client()->dead, "IDLE must NOT mark the session dead");
    TEST_ASSERT(!fx_client()->reader_active, "IDLE leaves the role free");
    TEST_ASSERT(p9_client_is_open(fx_client()), "session still open after IDLE");

    u32 wfid = P9_NOFID;
    int wrc = p9_client_walk_one(fx_client(), 0, &wfid, (const u8 *)"f", 1, NULL);
    TEST_EXPECT_EQ(wrc, 0, "walk succeeds after IDLE (session reusable)");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// A reply on the wire: the pump demuxes it -> PROGRESS.
void test_9p_client_pump_ready_data_progresses(void) {
    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL);   // bind a fid

    g_pump_rpc.on_complete = pump_async_on_complete;
    g_pump_async_completed = false;
    g_pump_async_result    = 0x7fffffff;
    int rc = p9_client_submit_async(fx_client(), &g_pump_rpc, test_build_clunk, &fid);
    TEST_EXPECT_EQ(rc, 0, "submit_async stages an Rclunk on the wire");

    int r = p9_client_reader_pump_ready(fx_client());
    bool latch = current_thread() && current_thread()->stop_unwinds;
    TEST_EXPECT_EQ(r, (int)P9_PUMP_PROGRESS, "data ready -> PROGRESS");
    TEST_ASSERT(g_pump_async_completed, "on_complete fired");
    TEST_EXPECT_EQ(g_pump_async_result, 0, "clunk success -> result 0");
    // The pump never sleeps, so it leaves the reader's stop-unwind latch alone.
    // An Rclunk is all header, after which a blocking reader's latch reads "at
    // a frame boundary"; left set, sched's stop branch would unwind this
    // thread's next sleep whatever it waits for.
    TEST_ASSERT(!latch, "the pump left the stop-unwind latch clear");
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), (int)P9_PUMP_IDLE,
                   "and the drained stream is IDLE again");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Frame atomicity: a frame delivered in sub-header chunks is assembled whole.
void test_9p_client_pump_ready_chunked_frame_completes(void) {
    drive_client_open(fx_client(), &g_loopback);
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL);

    p9_loopback_set_chunk_size(&g_loopback, 3);   // < the 7-byte Rclunk frame

    g_pump_rpc.on_complete = pump_async_on_complete;
    g_pump_async_completed = false;
    int rc = p9_client_submit_async(fx_client(), &g_pump_rpc, test_build_clunk, &fid);
    TEST_EXPECT_EQ(rc, 0, "submit_async stages a chunked Rclunk");

    int r = p9_client_reader_pump_ready(fx_client());
    TEST_EXPECT_EQ(r, (int)P9_PUMP_PROGRESS, "chunked frame -> PROGRESS");
    TEST_ASSERT(g_pump_async_completed, "on_complete fired for the aggregated frame");

    p9_loopback_set_chunk_size(&g_loopback, 0);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Another thread already holds the reader role: the pump defers (P9_PUMP_BUSY)
// without touching the stream. White-box: set reader_active directly.
void test_9p_client_pump_ready_busy_when_reader_active(void) {
    drive_client_open(fx_client(), &g_loopback);

    fx_client()->reader_active = true;     // simulate a concurrent elected reader
    int r = p9_client_reader_pump_ready(fx_client());
    TEST_EXPECT_EQ(r, (int)P9_PUMP_BUSY, "reader already active -> BUSY (no-op)");
    TEST_ASSERT(!fx_client()->dead, "BUSY must not mark the session dead");
    fx_client()->reader_active = false;    // release so destroy is clean

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// The peer's EOF is readiness too: the pump reads it, and the session dies.
void test_9p_client_pump_ready_eof_is_dead(void) {
    drive_client_open(fx_client(), &g_loopback);

    p9_loopback_force_eof(&g_loopback);
    int r = p9_client_reader_pump_ready(fx_client());
    TEST_EXPECT_EQ(r, (int)P9_PUMP_DEAD, "the EOF -> DEAD");
    TEST_ASSERT(fx_client()->dead, "the EOF marks the session dead");
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), (int)P9_PUMP_DEAD,
                   "and a dead session stays DEAD");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// =============================================================================
// Loom-3 engine-driven tests: the full SYS_LOOM_ENTER path against the loopback
// 9P client -- register a dev9p Spoor in a Loom, stage an FSYNC SQE, loom_enter
// submits (Tfsync via the submit-time pin) + pumps the reply (Rfsync) + posts a
// CQE. Plus the I-30 rights gate (a handle with neither right denies fsync; a
// read-only one syncs, vote M22, and so does a navigation one, vote M22a) and
// the #898
// quiesce (a loom torn down with an op in flight abandons it cleanly).
// =============================================================================

// Stage one SQE into a Loom's ring (kernel direct map), identity SQ-index
// indirection (ring slot `slot` -> SQE `slot`). Mirrors test_loom.c's helper.
static void cl_stage_sqe(struct Loom *l, u32 slot, u8 opcode, u32 handle_idx,
                         u32 len, u64 user_data) {
    struct loom_sqe *sqes = (struct loom_sqe *)(l->ring_kva + l->sqe_off);
    u32 *sqa = (u32 *)(l->ring_kva + l->sq_array_off);
    struct loom_sqe *s = &sqes[slot];
    for (u32 i = 0; i < sizeof(*s); i++) ((u8 *)s)[i] = 0;
    s->opcode     = opcode;
    s->handle_idx = handle_idx;
    s->len        = len;
    s->user_data  = user_data;
    sqa[slot] = slot;
}

// FSYNC end-to-end: the SQE dispatches a Tfsync against the registered dev9p
// Spoor's (client, fid); the elected reader pumps the Rfsync; on_complete posts
// a success CQE. Exercises Consume + the submit-time pin + Dispatch +
// ReplyArrives + PostCqe + the reap.
void test_9p_client_loom_fsync_e2e(void) {
    drive_client_open(fx_client(), &g_loopback);   // handshake; root_fid 0 bound, OPEN

    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);   // root Spoor (fid 0)
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p spoor (adopts ref)");

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    cl_stage_sqe(l, 0, LOOM_OP_FSYNC, /*handle_idx=*/0, /*len=datasync*/0,
                 0xF00DCAFE12345678ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    int n = loom_enter(l, /*to_submit=*/1, /*min_complete=*/1, /*flags=*/0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)1, "one CQE posted (fsync completed)");
    TEST_EXPECT_EQ(cqes[0].user_data, 0xF00DCAFE12345678ULL, "CQE user_data echoed");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)0, "fsync success -> result 0");
    TEST_EXPECT_EQ((u64)h->sq_head, (u64)1, "sq_head advanced + mirrored");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "op completed + reaped");
    TEST_ASSERT(l->inflight_ops == NULL, "container reclaimed by loom_reap_terminal");

    loom_unref(l);                  // clunks the registered spoor (fid_owned=false -> client untouched)
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// I-30 submit-time rights pin: an FSYNC against a registered handle whose rights
// snapshot holds neither RIGHT_READ nor RIGHT_WRITE is denied at submit (-EACCES
// CQE) and NEVER dispatched -- the op does not go in flight, so the gate cannot
// be bypassed by a later re-resolve at completion.
void test_9p_client_loom_rights_deny(void) {
    drive_client_open(fx_client(), &g_loopback);

    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    rights_t rt = RIGHT_TRANSFER;   // neither RIGHT_READ nor RIGHT_WRITE -> fsync denied
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register a handle with neither right");

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    cl_stage_sqe(l, 0, LOOM_OP_FSYNC, 0, 0, 0xDEADBEEFu);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 1, 1, 0);
    TEST_EXPECT_EQ(n, 1, "SQE consumed");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)1, "one (error) CQE");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)(s64)(-(s32)T_E_ACCES),
                   "neither right -> fsync -EACCES (I-30 rights pin)");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "denied at submit -> never dispatched");

    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Vote M22: a read-only registered handle's FSYNC dispatches, as SYS_FSYNC's
// does; so does the same handle as a navigation (CWALKONLY) one (vote M22a:
// corvus's rename-swap barrier syncs its directories through one).
void test_9p_client_loom_fsync_read_only(void) {
    drive_client_open(fx_client(), &g_loopback);

    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    rights_t rt = RIGHT_READ;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register a read-only handle");

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    cl_stage_sqe(l, 0, LOOM_OP_FSYNC, 0, 0, 0xAAAA0001u);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);
    int n1 = loom_enter(l, 1, 1, 0);
    u64 tail1 = l->cq_tail, flight1 = l->async_inflight;
    s64 res1 = (s64)cqes[0].result;
    // Reaped, as a ring's user does: else the next enter's min_complete is met
    // by this CQE and it returns before its own op completes.
    __atomic_store_n(&h->cq_head, 1u, __ATOMIC_RELEASE);

    sp->flag |= CWALKONLY;
    cl_stage_sqe(l, 1, LOOM_OP_FSYNC, 0, 0, 0xAAAA0002u);
    __atomic_store_n(&h->sq_tail, 2u, __ATOMIC_RELEASE);
    int n2 = loom_enter(l, 1, 1, 0);
    sp->flag &= ~CWALKONLY;
    u64 tail2 = l->cq_tail, flight2 = l->async_inflight;
    s64 res2 = (s64)cqes[1].result;

    // The fixtures go back before any assert: a red leg leaves none behind.
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);

    TEST_EXPECT_EQ(n1, 1, "SQE consumed");
    TEST_EXPECT_EQ(tail1, (u64)1, "one CQE");
    TEST_EXPECT_EQ((u64)res1, (u64)0, "a read-only handle's fsync succeeds");
    TEST_EXPECT_EQ(flight1, (u64)0, "dispatched, completed, reaped");
    TEST_EXPECT_EQ(n2, 1, "second SQE consumed");
    TEST_EXPECT_EQ(tail2, (u64)2, "a second CQE");
    TEST_EXPECT_EQ((u64)res2, (u64)0, "a navigation handle's fsync succeeds");
    TEST_EXPECT_EQ(flight2, (u64)0, "dispatched, completed, reaped");
}

// #898 quiesce: a Loom torn down with an async op in flight must abandon it --
// Tflush on the client (dropping the registration so a late reply is discarded
// ownerless), release the submit-time pin, and free the container -- with no
// hang, no leak, and no use-after-free. Submit WITHOUT pumping (the reply is
// staged but not demuxed), then loom_unref drives loom_free's quiesce.
void test_9p_client_loom_quiesce_abandons_inflight(void) {
    drive_client_open(fx_client(), &g_loopback);

    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p spoor");

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    cl_stage_sqe(l, 0, LOOM_OP_FSYNC, 0, 0, 0x5151515151515151ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    // Submit-only (min_complete 0, NONBLOCK): the Tfsync is sent + the op is in
    // flight, but the reply is NOT demuxed (no pump) -- so it sits non-terminal.
    int n = loom_enter(l, 1, 0, LOOM_ENTER_NONBLOCK);
    TEST_EXPECT_EQ(n, 1, "one SQE submitted");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)1, "op is in flight (not pumped)");
    TEST_ASSERT(l->inflight_ops != NULL, "container linked");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)0, "no CQE (op not completed)");

    u64 freed0     = spoor_total_freed();
    u64 destroyed0 = loom_total_destroyed();

    // Tear the ring down with the op in flight (#898). loom_free quiesces: the
    // abandon drops the registration + Tflushes, the pin is clunked, the container
    // freed. The dev9p root spoor (reg ref + the op's pin ref = 2) is fully
    // released; the loom is destroyed exactly once. No hang / leak / UAF.
    loom_unref(l);
    TEST_EXPECT_EQ(loom_total_destroyed() - destroyed0, (u64)1, "loom freed once");
    TEST_EXPECT_EQ(spoor_total_freed() - freed0, (u64)1, "dev9p spoor freed (both refs released)");

    // The single-slot loopback still holds the unread Rfsync, so it refuses the
    // abandon's Tflush and the session latches dead: a pump after the teardown
    // finds it dead without touching the freed container. The late reply itself
    // arrives over a FIFO in loom_quiesce_drains_the_late_reply.
    int pumped = p9_client_reader_pump_ready(fx_client());
    TEST_EXPECT_EQ(pumped, (int)P9_PUMP_DEAD, "the refused Tflush latched the session dead");

    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Stage one MULTISHOT FSYNC SQE: LOOM_SQE_MULTISHOT + the synthetic shot_limit
// (total CQEs in the stream) carried in sqe->offset (FSYNC ignores the offset).
static void cl_stage_multishot_fsync(struct Loom *l, u32 slot, u32 handle_idx,
                                     u64 shot_limit, u64 user_data) {
    struct loom_sqe *sqes = (struct loom_sqe *)(l->ring_kva + l->sqe_off);
    u32 *sqa = (u32 *)(l->ring_kva + l->sq_array_off);
    struct loom_sqe *s = &sqes[slot];
    for (u32 i = 0; i < sizeof(*s); i++) ((u8 *)s)[i] = 0;
    s->opcode     = LOOM_OP_FSYNC;
    s->flags      = LOOM_SQE_MULTISHOT;
    s->handle_idx = handle_idx;
    s->offset     = shot_limit;
    s->user_data  = user_data;
    sqa[slot] = slot;
}

// Multishot stream (specs/loom_multishot.tla): ONE LOOM_SQE_MULTISHOT FSYNC SQE
// produces a STREAM of CQEs -- (N-1) LOOM_CQE_MORE shots that each RE-ARM the op
// + ONE MORE-clear terminal -- driven by repeated Tfsync->Rfsync round-trips in a
// SINGLE loom_enter. The submit-time pin (the dev9p spoor) is held across ALL
// shots + released exactly once at the terminal (ObjPinnedAcrossShots;
// ExactlyOneTerminal; TerminalEndsStream).
void test_9p_client_loom_multishot_stream(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p spoor");

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    cl_stage_multishot_fsync(l, 0, /*handle_idx=*/0, /*shot_limit=*/3,
                             0xA5A5000012345678ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    // min_complete=3: drive 2 MORE shots + the terminal in one enter.
    int n = loom_enter(l, /*to_submit=*/1, /*min_complete=*/3, /*flags=*/0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed (the stream is one op)");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)3, "3 CQEs posted (2 MORE + 1 terminal)");
    TEST_ASSERT((cqes[0].flags & LOOM_CQE_MORE) != 0, "shot 0 sets LOOM_CQE_MORE");
    TEST_ASSERT((cqes[1].flags & LOOM_CQE_MORE) != 0, "shot 1 sets LOOM_CQE_MORE");
    TEST_ASSERT((cqes[2].flags & LOOM_CQE_MORE) == 0, "terminal clears LOOM_CQE_MORE");
    for (u32 i = 0; i < 3; i++) {
        TEST_EXPECT_EQ(cqes[i].user_data, 0xA5A5000012345678ULL, "every CQE echoes user_data");
        TEST_EXPECT_EQ((u64)(s64)cqes[i].result, (u64)0, "every shot succeeds (result 0)");
    }
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "stream terminal -> nothing in flight");
    TEST_ASSERT(l->inflight_ops == NULL, "terminal op reaped (one container, whole stream)");
    TEST_EXPECT_EQ((u64)h->overflow, (u64)0, "no shot dropped (CqNeverOverfull)");

    u64 freed0 = spoor_total_freed();
    loom_unref(l);                  // releases the reg ref (the pin was released at the terminal)
    TEST_EXPECT_EQ(spoor_total_freed() - freed0, (u64)1,
                   "dev9p spoor freed once (pin held across all shots, released exactly once)");
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Multishot back-pressure (CqNeverOverfull, NOT BUGGY_SHOT_LOST_ON_FULL): a MORE
// shot is HELD -- never dropped -- when the CQ is full, and the stream RESUMES
// when userspace reaps a slot + re-enters. cq_entries=2, shot_limit=4 (3 MORE + 1
// terminal): the first enter fills the 2-slot CQ with 2 MORE shots then the op
// stays rearm-pending (held, not reaped); after reaping both, the second enter
// re-arms + drains the rest. `overflow` stays 0 throughout (the shot was held, not
// dropped into a full CQ).
void test_9p_client_loom_multishot_backpressure(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(2, 2, false);   // cq_entries = 2 (smallest exercising the hold)
    TEST_ASSERT(l != NULL, "loom_create(2,2)");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p spoor");

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    cl_stage_multishot_fsync(l, 0, 0, /*shot_limit=*/4, 0xBACE000087654321ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    // Enter 1: fills the 2-slot CQ with 2 MORE shots, then the 3rd shot cannot
    // admit -- the op HOLDS (rearm-pending, not terminal, not reaped).
    int n = loom_enter(l, 1, /*min_complete=*/2, 0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)2, "CQ filled with 2 MORE shots");
    TEST_ASSERT((cqes[0].flags & LOOM_CQE_MORE) != 0, "shot 0 MORE");
    TEST_ASSERT((cqes[1].flags & LOOM_CQE_MORE) != 0, "shot 1 MORE");
    TEST_ASSERT(l->inflight_ops != NULL, "op HELD (rearm-pending), not reaped");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "no request in flight (held for CQ room)");
    TEST_EXPECT_EQ((u64)h->overflow, (u64)0, "no shot dropped -- held, not overflowed");

    // Userspace reaps both CQEs (advance cq_head): the CQ now has room.
    __atomic_store_n(&h->cq_head, 2u, __ATOMIC_RELEASE);

    // Enter 2: re-arms the held op + drives the remaining MORE shot + the terminal.
    // The CQ wraps (cq_entries=2): tail 2->slot 0 (shot 2, MORE), tail 3->slot 1
    // (terminal, MORE-clear) -- both over already-reaped slots.
    n = loom_enter(l, 0, /*min_complete=*/2, 0);
    TEST_EXPECT_EQ(n, 0, "no new SQE (the resume re-arms the held op)");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)4, "stream resumed: shot 2 + terminal posted");
    TEST_ASSERT((cqes[0].flags & LOOM_CQE_MORE) != 0, "shot 2 MORE (slot 0 wrapped)");
    TEST_ASSERT((cqes[1].flags & LOOM_CQE_MORE) == 0, "terminal clears MORE (slot 1 wrapped)");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "stream done");
    TEST_ASSERT(l->inflight_ops == NULL, "terminal op reaped");
    TEST_EXPECT_EQ((u64)h->overflow, (u64)0, "overflow still 0 -- back-pressure, never dropped");

    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// =============================================================================
// Loom-5b LINK/DRAIN chain (specs/loom_order.tla): an SQE with LINK/DRAIN (or any
// op consumed while the chain is non-empty) is HELD until its ordering gates open.
// These tests drive the full loom_enter path against the loopback 9P client:
// FSYNC against a write handle is async (a Rfsync drives completion); FSYNC
// against a handle with neither right fails inline (-EACCES; a read-only one
// dispatches, vote M22) -- the deterministic head-failure for the cancel-cascade;
// NOP completes inline. CQ order (cq index + user_data) witnesses the admission
// order.
// =============================================================================

// Stage one SQE with explicit flags (LINK / DRAIN). Identity SQ-index indirection.
static void cl_stage_sqe_flags(struct Loom *l, u32 slot, u8 opcode, u8 flags,
                               u32 handle_idx, u64 user_data) {
    struct loom_sqe *sqes = (struct loom_sqe *)(l->ring_kva + l->sqe_off);
    u32 *sqa = (u32 *)(l->ring_kva + l->sq_array_off);
    struct loom_sqe *s = &sqes[slot];
    for (u32 i = 0; i < sizeof(*s); i++) ((u8 *)s)[i] = 0;
    s->opcode     = opcode;
    s->flags      = flags;
    s->handle_idx = handle_idx;
    s->user_data  = user_data;
    sqa[slot] = slot;
}

// The failure of the last op taken is remembered for the next SQE while an older op of the
// chain is still in flight, and is not forgotten when that one goes back after it.
void test_9p_client_loom_link_outlives_its_entry(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    struct Loom *l = loom_create(4, 8, false);
    TEST_ASSERT(l != NULL, "loom_create(4,8)");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p handle");
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    // A NOP opens the chain, an FSYNC goes in flight in it, and one of no handle fails at once.
    cl_stage_sqe_flags(l, 0, LOOM_OP_NOP, LOOM_SQE_LINK, 0, 0x11E0u);
    cl_stage_sqe_flags(l, 1, LOOM_OP_FSYNC, 0, 0, 0x11E1u);
    cl_stage_sqe_flags(l, 2, LOOM_OP_FSYNC, LOOM_SQE_LINK, 1, 0x11E2u);
    __atomic_store_n(&h->sq_tail, 3u, __ATOMIC_RELEASE);
    int  took   = loom_enter(l, 3, 0, LOOM_ENTER_NONBLOCK);
    u32  posted = l->cq_tail, flight = l->async_inflight, held = l->chain_len;
    s32  failed = cqes[1].result;
    bool read   = p9_client_reader_pump_ready(fx_client()) == (int)P9_PUMP_PROGRESS;
    (void)loom_enter(l, 0, 0, LOOM_ENTER_NONBLOCK);
    bool gone = loom_idle_for_test(l);
    cl_stage_sqe_flags(l, 3, LOOM_OP_NOP, 0, 0, 0x11E3u);
    cl_stage_sqe_flags(l, 0, LOOM_OP_NOP, 0, 0, 0x11E4u);
    __atomic_store_n(&h->sq_tail, 5u, __ATOMIC_RELEASE);
    int  more = loom_enter(l, 2, 0, LOOM_ENTER_NONBLOCK);
    u32  tail = l->cq_tail;
    s32  next = cqes[3].result, after = cqes[4].result;
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
    TEST_ASSERT(took == 3 && posted == 2 && flight == 1 && held == 1,
                "the failed op's entry goes back before the older one's");
    TEST_EXPECT_EQ((u64)(s64)failed, (u64)(s64)(-(s32)T_E_BADF), "it failed");
    TEST_ASSERT(read && gone, "then the older one ends, and the chain is empty");
    TEST_ASSERT(more == 2 && tail == 5, "two more");
    TEST_EXPECT_EQ((u64)(s64)next, (u64)(s64)(-(s32)T_E_CANCELED), "what is linked to the failed op is cancelled");
    TEST_EXPECT_EQ((u64)(s64)after, (u64)0, "and nothing behind it");
}

// LINK cancel-cascade (LinkOrdered + EveryDoneOpPosted + NoOrphanCancel): a chain
// [FSYNC(neither right, LINK)][NOP] -- the head fails inline (-EACCES), so the linked
// NOP successor is CANCELLED with exactly ONE -ECANCELED CQE and is NEVER
// dispatched. The cancel is not silently dropped (EveryDoneOpPosted).
void test_9p_client_loom_link_cancel_cascade(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    rights_t rt = RIGHT_TRANSFER;        // neither right -> the head FSYNC fails inline
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register a handle with neither right");

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    cl_stage_sqe_flags(l, 0, LOOM_OP_FSYNC, LOOM_SQE_LINK, /*handle=*/0, 0xC0DE0001u);
    cl_stage_sqe_flags(l, 1, LOOM_OP_NOP, 0, 0, 0xC0DE0002u);
    __atomic_store_n(&h->sq_tail, 2u, __ATOMIC_RELEASE);

    int n = loom_enter(l, /*to_submit=*/2, /*min_complete=*/2, 0);
    TEST_EXPECT_EQ(n, 2, "two SQEs consumed (both routed to the chain)");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)2, "two CQEs (head fail + successor cancel)");
    TEST_EXPECT_EQ(cqes[0].user_data, 0xC0DE0001u, "CQE0 = the head FSYNC");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)(s64)(-(s32)T_E_ACCES),
                   "head FSYNC denied (-EACCES), DONE_FAIL");
    TEST_EXPECT_EQ(cqes[1].user_data, 0xC0DE0002u, "CQE1 = the cancelled successor");
    TEST_EXPECT_EQ((u64)(s64)cqes[1].result, (u64)(s64)(-(s32)T_E_CANCELED),
                   "linked successor CANCELLED (-ECANCELED), exactly one CQE");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "nothing in flight (head failed inline)");
    TEST_ASSERT(l->inflight_ops == NULL, "no async op (cascade is all inline)");

    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// LINK success ordering (LinkOrdered): a chain [FSYNC(write, LINK)][NOP] -- the
// linked NOP runs ONLY after the FSYNC's Rfsync completes. Witness: the FSYNC CQE
// (async) is posted BEFORE the NOP CQE; if the link gate were dropped the NOP
// (inline) would post first.
void test_9p_client_loom_link_success_ordering(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register write handle");

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    cl_stage_sqe_flags(l, 0, LOOM_OP_FSYNC, LOOM_SQE_LINK, /*handle=*/0, 0x11110001u);
    cl_stage_sqe_flags(l, 1, LOOM_OP_NOP, 0, 0, 0x11110002u);
    __atomic_store_n(&h->sq_tail, 2u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 2, /*min_complete=*/2, 0);
    TEST_EXPECT_EQ(n, 2, "two SQEs consumed");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)2, "two CQEs");
    TEST_EXPECT_EQ(cqes[0].user_data, 0x11110001u, "CQE0 = FSYNC (the predecessor, async)");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)0, "FSYNC succeeded");
    TEST_EXPECT_EQ(cqes[1].user_data, 0x11110002u, "CQE1 = NOP (admitted only AFTER FSYNC done)");
    TEST_EXPECT_EQ((u64)(s64)cqes[1].result, (u64)0, "NOP succeeded");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "all done + reaped");
    TEST_ASSERT(loom_idle_for_test(l), "every op and held-op entry is free again");

    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// DRAIN barrier (DrainOrdered): a chain [FSYNC A][NOP DRAIN B][NOP C] -- A is a
// FAST async op (no flags, dispatched before the chain starts); the DRAIN op B
// must wait for A's async completion (async_inflight -> 0, the load-bearing
// drain-self gate that catches prior non-chain async ops) before it admits; the
// post-drain op C waits for B. Witness: B's CQE is at index 1 (AFTER A, not
// inline-first), C's at index 2. (One prior async op, not two: the loopback test
// transport is strictly single-in-flight -- it refuses a send while a prior
// response is unread -- so a second concurrent async op would fail the loopback's
// own discipline, not the drain gate. The async_inflight==0 gate is identical for
// one or many prior ops; the multi-op barrier is covered by loom_order.tla.)
void test_9p_client_loom_drain_barrier(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register write handle");

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    cl_stage_sqe_flags(l, 0, LOOM_OP_FSYNC, 0, /*handle=*/0, 0xAAAA0001u);  // A (fast async)
    cl_stage_sqe_flags(l, 1, LOOM_OP_NOP, LOOM_SQE_DRAIN, 0, 0xBBBB0002u);  // B (drain barrier)
    cl_stage_sqe_flags(l, 2, LOOM_OP_NOP, 0, 0, 0xCCCC0003u);               // C (post-drain)
    __atomic_store_n(&h->sq_tail, 3u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 3, /*min_complete=*/3, 0);
    TEST_EXPECT_EQ(n, 3, "three SQEs consumed");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)3, "three CQEs");
    // A posts first (its async Rfsync), then the barrier B, then C.
    TEST_EXPECT_EQ(cqes[0].user_data, 0xAAAA0001u, "CQE0 = A (the prior async op)");
    TEST_EXPECT_EQ(cqes[1].user_data, 0xBBBB0002u,
                   "CQE1 = DRAIN B -- AFTER A (not inline-first; the barrier held)");
    TEST_EXPECT_EQ(cqes[2].user_data, 0xCCCC0003u, "CQE2 = C -- after the drain");
    for (u32 i = 0; i < 3; i++)
        TEST_EXPECT_EQ((u64)(s64)cqes[i].result, (u64)0, "every op succeeded");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "all done + reaped");
    TEST_ASSERT(loom_idle_for_test(l), "every op and held-op entry is free again");

    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Independent op admits past a HELD linked op (the loom_order.tla head->tail
// continue-not-break admission): a chain [FSYNC A (LINK)][NOP B][NOP C] -- B is
// A's linked successor (held until A's Rfsync); C is INDEPENDENT (B does not link
// to it), so C admits IMMEDIATELY, out of order, while B is still held. Witness:
// C's CQE is index 0 (before A and B); then A, then B.
void test_9p_client_loom_independent_past_held(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register write handle");

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    cl_stage_sqe_flags(l, 0, LOOM_OP_FSYNC, LOOM_SQE_LINK, /*handle=*/0, 0xA0000001u);  // A (links to B)
    cl_stage_sqe_flags(l, 1, LOOM_OP_NOP, 0, 0, 0xB0000002u);   // B (A's held successor)
    cl_stage_sqe_flags(l, 2, LOOM_OP_NOP, 0, 0, 0xC0000003u);   // C (independent of B)
    __atomic_store_n(&h->sq_tail, 3u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 3, /*min_complete=*/3, 0);
    TEST_EXPECT_EQ(n, 3, "three SQEs consumed");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)3, "three CQEs");
    TEST_EXPECT_EQ(cqes[0].user_data, 0xC0000003u,
                   "CQE0 = C -- the independent op admitted PAST the held B");
    TEST_EXPECT_EQ(cqes[1].user_data, 0xA0000001u, "CQE1 = A (the linked predecessor)");
    TEST_EXPECT_EQ(cqes[2].user_data, 0xB0000002u, "CQE2 = B (admitted only after A done)");
    for (u32 i = 0; i < 3; i++)
        TEST_EXPECT_EQ((u64)(s64)cqes[i].result, (u64)0, "every op succeeded");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "all done + reaped");
    TEST_ASSERT(loom_idle_for_test(l), "every op and held-op entry is free again");

    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// DRAIN waits for a rearm-pending FAST multishot (audit F1 regression, DrainOrdered):
// a FAST (chain-empty) MULTISHOT stream that is BACK-PRESSURED (rearm-pending,
// async_inflight==0 but its stream not done) must still hold a later DRAIN. The
// drain is submitted in a NONBLOCK enter whose submit-phase loom_admit_chain has no
// preceding loom_rearm_pending -- so without the rearm_pending term in the drain
// gate, the drain would admit early (cq_tail bumps to 3 here). With the fix it
// HOLDS (cq_tail stays 2) until the multishot terminates.
void test_9p_client_loom_drain_waits_for_rearm_pending(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(2, 2, false);   // cq=2 forces the multishot to back-pressure
    TEST_ASSERT(l != NULL, "loom_create(2,2)");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p spoor");

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    // FAST multishot (no LINK/DRAIN, chain empty): shot_limit=3 (2 MORE + terminal).
    cl_stage_multishot_fsync(l, 0, /*handle_idx=*/0, /*shot_limit=*/3, 0x3EA10001u);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);
    int n = loom_enter(l, 1, /*min_complete=*/2, 0);
    TEST_EXPECT_EQ(n, 1, "multishot SQE consumed");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)2, "CQ filled with 2 MORE shots");
    TEST_EXPECT_EQ((u64)l->rearm_pending, (u64)1, "multishot HELD rearm-pending (back-pressured)");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "no request in flight (rearm-pending)");

    // Reap the 2 shots so the CQ has room (else the drain's own CQ gate would mask
    // the bug). The multishot stays rearm-pending.
    __atomic_store_n(&h->cq_head, 2u, __ATOMIC_RELEASE);

    // Submit a DRAIN, NONBLOCK: the submit-phase admit runs but does NOT wait. The
    // drain must HOLD (the rearm-pending multishot is a prior FAST op, not done).
    cl_stage_sqe_flags(l, 1, LOOM_OP_NOP, LOOM_SQE_DRAIN, 0, 0x3EA10002u);
    __atomic_store_n(&h->sq_tail, 2u, __ATOMIC_RELEASE);
    n = loom_enter(l, 1, /*min_complete=*/0, LOOM_ENTER_NONBLOCK);
    TEST_EXPECT_EQ(n, 1, "DRAIN SQE consumed");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)2,
                   "DRAIN HELD -- did NOT admit early past the rearm-pending multishot (F1)");
    TEST_ASSERT(l->chain != NULL, "DRAIN still in the chain (held)");

    // Drive to completion: the multishot re-arms + terminates, THEN the drain admits.
    n = loom_enter(l, 0, /*min_complete=*/2, 0);
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)4, "multishot terminal (cq 3) then DRAIN (cq 4)");
    TEST_ASSERT((cqes[0].flags & LOOM_CQE_MORE) == 0, "cq3 (slot 0) = multishot terminal");
    TEST_EXPECT_EQ(cqes[0].user_data, 0x3EA10001u, "terminal is the multishot");
    TEST_EXPECT_EQ(cqes[1].user_data, 0x3EA10002u, "cq4 (slot 1) = the DRAIN, AFTER the terminal");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "all done");
    TEST_ASSERT(l->inflight_ops == NULL, "multishot reaped");
    TEST_ASSERT(l->chain == NULL, "DRAIN reclaimed");

    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// A multishot op between two shots has no CQ slot and is not done, so only its ring's own
// number of ops bounds how many of them there are: a ring of two takes two streams, and the
// next SQE stays where it is until one ends. ENTERs that do not wait never re-arm, and the
// replies are read by another caller of the session, so nothing else would stop them.
void test_9p_client_loom_streams_keep_their_ops(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    struct Loom *l = loom_create(2, 2, false);
    TEST_ASSERT(l != NULL && loom_register_handles(l, &sp, &rt, 1) == 0, "a ring of two");
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    // Two streams of three shots, each between its first and its second.
    u32 took = 0, read = 0;
    for (u32 i = 0; i < 2; i++) {
        cl_stage_multishot_fsync(l, i, 0, 3, 0x57A0u + i);
        __atomic_store_n(&h->sq_tail, i + 1u, __ATOMIC_RELEASE);
        took += (u32)loom_enter(l, 1, 0, LOOM_ENTER_NONBLOCK);
        read += p9_client_reader_pump_ready(fx_client()) == (int)P9_PUMP_PROGRESS;
    }
    // One completion is left unread throughout: the room is for one op, which is also all
    // that this transport carries at a time.
    __atomic_store_n(&h->cq_head, l->cq_tail - 1u, __ATOMIC_RELEASE);
    u32 waiting = l->rearm_pending, flight = l->async_inflight;
    cl_stage_sqe_flags(l, 0, LOOM_OP_NOP, 0, 0, 0x57AFu);
    __atomic_store_n(&h->sq_tail, 3u, __ATOMIC_RELEASE);
    u32 third = (u32)loom_enter(l, 1, 0, LOOM_ENTER_NONBLOCK);
    u32 head  = l->sq_head, tail = l->cq_tail;

    // The streams run to their ends, and then the SQE is taken.
    u32 ends = 0, shots = 0;
    for (u32 i = 0; i < 4; i++) {
        (void)loom_enter(l, 0, 2, 0);
        const struct loom_cqe *c = &cqes[(l->cq_tail - 1u) & 1u];
        if (c->flags & LOOM_CQE_MORE) shots++;
        else if (c->result == 0)      ends++;
        __atomic_store_n(&h->cq_head, l->cq_tail - 1u, __ATOMIC_RELEASE);
    }
    u32 late = (u32)loom_enter(l, 1, 0, LOOM_ENTER_NONBLOCK);
    u64 last = cqes[(l->cq_tail - 1u) & 1u].user_data;
    u32 lost = h->overflow, total = l->cq_tail;
    bool idle = loom_idle_for_test(l);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);

    TEST_ASSERT(took == 2 && read == 2 && waiting == 2 && flight == 0, "two streams between shots");
    TEST_ASSERT(third == 0 && head == 2 && tail == 2, "every op is out: the SQE stays in the ring");
    TEST_ASSERT(shots == 2 && ends == 2, "both streams end");
    TEST_ASSERT(late == 1 && last == 0x57AFu && total == 7 && lost == 0, "then the SQE runs, and nothing is lost");
    TEST_ASSERT(idle, "every op is free again");
}

// A sibling's ENTER, in the moment between this driver's look at the free ops and its own reap.
static u32 g_loom_sibling_reaps;
static void loom_sibling_reap(struct Loom *l) {
    loom_no_op_hook_for_test(NULL);
    g_loom_sibling_reaps++;
    loom_reap_for_test(l);          // the end of its ENTER, and nothing else of it
}

static const char *loom_reap_for_its_own(struct Spoor *sp, bool sibling) {
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    void (*hook)(struct Loom *) = sibling ? loom_sibling_reap : NULL;
    const char *error = NULL;
    #define RO(cond, msg) do { if (!error && !(cond)) error = msg; } while (0)
    g_loom_sibling_reaps = 0;

    // A ring of one, whose reply another caller reads. A new SQE takes the op of what is done.
    struct Loom *l = loom_create(1, 1, false);
    if (!l) return "a ring of one";
    spoor_ref(sp);                          // the table adopts it
    if (loom_register_handles(l, &sp, &rt, 1) != 0) { spoor_clunk(sp); loom_unref(l); return "register in the first"; }
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    cl_stage_sqe_flags(l, 0, LOOM_OP_FSYNC, 0, 0, 0x4E1Bu);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);
    RO(loom_enter(l, 1, 0, LOOM_ENTER_NONBLOCK) == 1, "an FSYNC");
    RO(p9_client_reader_pump_ready(fx_client()) == (int)P9_PUMP_PROGRESS, "whose reply is read elsewhere");
    __atomic_store_n(&h->cq_head, 1u, __ATOMIC_RELEASE);
    cl_stage_sqe_flags(l, 0, LOOM_OP_NOP, 0, 0, 0x4E1Cu);
    __atomic_store_n(&h->sq_tail, 2u, __ATOMIC_RELEASE);
    RO(l->op_free == NULL, "no op is free");
    loom_no_op_hook_for_test(hook);
    int two = loom_enter(l, 1, 0, LOOM_ENTER_NONBLOCK);
    loom_no_op_hook_for_test(NULL);
    RO(two == 1 && l->cq_tail == 2, "a new SQE runs on the op of what is done");
    RO(loom_idle_for_test(l), "every op of the first ring is free again");
    loom_unref(l);

    l = loom_create(2, 2, false);
    if (!l) return "a ring of two";
    spoor_ref(sp);
    if (loom_register_handles(l, &sp, &rt, 1) != 0) { spoor_clunk(sp); loom_unref(l); return "register in the second"; }
    h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);
    // A stream between shots keeps one op.
    cl_stage_multishot_fsync(l, 0, 0, 2, 0x4E1Du);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);
    RO(loom_enter(l, 1, 0, LOOM_ENTER_NONBLOCK) == 1, "a stream");
    RO(p9_client_reader_pump_ready(fx_client()) == (int)P9_PUMP_PROGRESS, "after its first shot");
    // An FSYNC takes the other, and its linked successor is held; the reply is read elsewhere.
    cl_stage_sqe_flags(l, 1, LOOM_OP_FSYNC, LOOM_SQE_LINK, 0, 0x4E1Eu);
    cl_stage_sqe_flags(l, 0, LOOM_OP_NOP, 0, 0, 0x4E1Fu);
    __atomic_store_n(&h->sq_tail, 3u, __ATOMIC_RELEASE);
    RO(loom_enter(l, 2, 0, LOOM_ENTER_NONBLOCK) == 2 && l->chain != NULL, "an FSYNC with a held successor");
    RO(p9_client_reader_pump_ready(fx_client()) == (int)P9_PUMP_PROGRESS, "and its reply");
    RO(l->op_free == NULL, "no op of the second ring is free");
    __atomic_store_n(&h->cq_head, 1u, __ATOMIC_RELEASE);
    loom_no_op_hook_for_test(hook);
    (void)loom_enter(l, 0, 0, LOOM_ENTER_NONBLOCK);
    loom_no_op_hook_for_test(NULL);
    u32 tail = l->cq_tail;
    const struct loom_cqe *c = &cqes[(tail - 1u) & 1u];
    RO(tail == 3 && c->user_data == 0x4E1Fu && c->result == 0, "the held op runs on the op of what is done");
    // The stream ends too.
    __atomic_store_n(&h->cq_head, tail - 1u, __ATOMIC_RELEASE);
    (void)loom_enter(l, 0, 2, 0);
    RO(loom_idle_for_test(l), "every op of the second ring is free again");
    loom_unref(l);
    RO(g_loom_sibling_reaps == (sibling ? 2u : 0u), "the sibling had both its turns");
    #undef RO
    return error;
}

// With no op free, a new SQE and a held op whose turn has come each take the op of one that is
// done but not reaped, in the same ENTER; and so they do when a sibling reaps it first, between
// the look at the free ops and the reap. Then nothing is terminal and the op is free: left where
// it was, the SQE would have waited for a completion that owes it nothing.
void test_9p_client_loom_held_op_reaps_for_its_own(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    const char *alone = loom_reap_for_its_own(sp, false);
    const char *beside = alone ? NULL : loom_reap_for_its_own(sp, true);
    spoor_clunk(sp);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
    TEST_ASSERT(alone == NULL, alone);
    TEST_ASSERT(beside == NULL, beside);
}

// =============================================================================
// Loom-6a: the registered-buffer data-path ops (READ / WRITE) over the loopback
// 9P client. White-box buffer install (Proc-less, like the FSYNC e2e installs
// the handle directly): a fresh anon Burrow's create ref IS the table's pin; the
// test takes ONE EXTRA ref so it can observe the op's I-30 buffer pin being
// taken + released around the dispatch.
// =============================================================================

// Stage a READ/WRITE SQE (all the data-path fields the scalar cl_stage_sqe omits).
static void cl_stage_rw(struct Loom *l, u32 slot, u8 opcode, u32 handle_idx,
                        u64 offset, u32 count, u32 bidx, u64 buf_off, u64 user_data) {
    struct loom_sqe *sqes = (struct loom_sqe *)(l->ring_kva + l->sqe_off);
    u32 *sqa = (u32 *)(l->ring_kva + l->sq_array_off);
    struct loom_sqe *s = &sqes[slot];
    for (u32 i = 0; i < sizeof(*s); i++) ((u8 *)s)[i] = 0;
    s->opcode        = opcode;
    s->handle_idx    = handle_idx;
    s->offset        = offset;
    s->len           = count;
    s->buf_idx_or_off = bidx;
    s->_resv1[0]     = buf_off;     // LOOM_SQE_BUF_OFF
    s->user_data     = user_data;
    sqa[slot] = slot;
}

// Install a fresh anon Burrow of `len` into l->reg_buf[idx] (its create ref is
// the table's pin) + take one extra ref for the test to observe lifetime.
static void loom_install_test_buf(struct Loom *l, u32 idx, u32 len,
                                  struct Burrow **out_b, u8 **out_kva) {
    struct Burrow *b = burrow_create_anon(len, false);
    u8 *kva = (u8 *)pa_to_kva(page_to_pa(b->pages));
    spin_lock(&l->lock);
    l->reg_buf[idx].burrow = b;
    l->reg_buf[idx].kva    = kva;
    l->reg_buf[idx].len    = len;
    if (idx + 1u > l->n_reg_buf) l->n_reg_buf = idx + 1u;
    spin_unlock(&l->lock);
    burrow_ref(b);   // the test's observation ref (on top of the table pin)
    *out_b = b; *out_kva = kva;
}

// Capture responder: stash the Twrite payload (to prove the build read the
// pinned buffer), then delegate every reply (incl. the Rwrite count-echo) to
// canonical_responder.
static u8  g_loom_wcap[64];
static u32 g_loom_wcap_len;
static u32 g_loom_wcap_n;                  // Treads and Twrites
static u64 g_loom_wcap_off;                // the last one's offset
static int loom_write_capture_responder(void *ctx, const u8 *req, size_t req_len,
                                        u8 *resp, size_t cap) {
    u32 size; u8 type; u16 tag;
    bool any = p9_peek_header(req, req_len, &size, &type, &tag) >= 0;
    if (any && (type == P9_TREAD || type == P9_TWRITE) && req_len >= P9_HDR_LEN + 16) {
        g_loom_wcap_n++;
        g_loom_wcap_off = 0;
        for (u32 i = 0; i < 8; i++) g_loom_wcap_off |= (u64)req[P9_HDR_LEN + 4 + i] << (8 * i);
    }
    if (any && type == P9_TWRITE && req_len >= P9_HDR_LEN + 16) {
        u32 count = (u32)req[P9_HDR_LEN + 12] | ((u32)req[P9_HDR_LEN + 13] << 8)
                  | ((u32)req[P9_HDR_LEN + 14] << 16) | ((u32)req[P9_HDR_LEN + 15] << 24);
        u32 nn = count > (u32)sizeof(g_loom_wcap) ? (u32)sizeof(g_loom_wcap) : count;
        for (u32 i = 0; i < nn; i++) g_loom_wcap[i] = req[P9_HDR_LEN + 16 + i];
        g_loom_wcap_len = nn;
    }
    return canonical_responder(ctx, req, req_len, resp, cap);
}

// READ end-to-end: the SQE dispatches a Tread; the loopback replies Rread with
// "hello" (5 bytes); loom_async_complete copies the reply payload INTO the
// registered buffer; the CQE result is the byte count. Exercises the new
// completion-time wire->buffer copy + the I-30 buffer pin lifecycle.
void test_9p_client_loom_read_e2e(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p handle");

    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    int hc0 = burrow_handle_count(b);          // test ref + table pin
    bkva[0] = bkva[1] = bkva[2] = bkva[3] = bkva[4] = 0xAA;   // poison

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    cl_stage_rw(l, 0, LOOM_OP_READ, /*handle=*/0, /*offset=*/0, /*count=*/5,
                /*bidx=*/0, /*buf_off=*/0, 0xBEEF000000000005ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 1, 1, 0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)1, "one CQE posted");
    TEST_EXPECT_EQ(cqes[0].user_data, 0xBEEF000000000005ULL, "user_data echoed");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)5, "READ result = 5 bytes read");
    TEST_ASSERT(bkva[0]=='h' && bkva[1]=='e' && bkva[2]=='l' && bkva[3]=='l' && bkva[4]=='o',
                "Rread payload copied into the registered buffer");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "op reaped");
    TEST_EXPECT_EQ(burrow_handle_count(b), hc0, "op buffer pin balanced (released at reap)");

    burrow_unref(b);                // drop the observation ref (table pin remains)
    loom_unref(l);                  // releases the table pin -> the buffer frees
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// An op's pin can be the last hold on its buffer, and then its drop settles what the ring's
// owner paid for the pages: with the space that paid, or with nobody. `exec` gives the owner
// another space while the op is out, as an exec does beside an SQPOLL ring's kthread; the new
// one bought nothing. Leaves the counts of both in left[].
static const char *loom_op_pin_settle(struct Spoor *sp, struct Proc *p, bool exec, u32 left[2]) {
    enum { LEN = 2 * PAGE_SIZE, PAGES = 2, OTHER = 5 };
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    struct Loom *l = loom_create(1, 1, false);
    if (!l) return "a ring";
    spoor_ref(sp);
    if (loom_register_handles(l, &sp, &rt, 1) != 0) { spoor_clunk(sp); loom_unref(l); return "register"; }
    l->owner     = p;
    l->owner_pid = p->pid;
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct Burrow *b; u8 *kva;
    loom_install_test_buf(l, 0, LEN, &b, &kva);
    struct AddrSpace *paid = p->as, *next = NULL;
    const char *error = NULL;
    #define PO(cond, msg) do { if (!error && !(cond)) error = msg; } while (0)
    PO(proc_page_charge(p, PAGES), "the owner pays");
    burrow_charge_record(b, p, PAGES);
    PO(retain_hold_new(burrow_retainee(b), p->account, &l->reg_buf[0].hold), "and claims it");
    cl_stage_rw(l, 0, LOOM_OP_READ, 0, 0, 5, 0, 0, 0x5E77u);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);
    PO(loom_enter(l, 1, 0, LOOM_ENTER_NONBLOCK) == 1 && l->async_inflight == 1, "a READ is out");
    // The table and the mapping let go: the pin is the last.
    PO(loom_register_buffers(l, p, NULL, 0) == 0, "the table is cleared");
    PO(burrow_handle_count(b) == 2, "the op and this test hold the buffer");
    PO(account_used(p->account, CLASS_RETAIN) == PAGES, "the op's pin still pays to keep it");
    burrow_unref(b);
    PO(p9_client_reader_pump_ready(fx_client()) == (int)P9_PUMP_PROGRESS, "its reply is read elsewhere");
    if (exec) {
        next = addrspace_alloc(proc_default_page_budget());
        PO(next != NULL, "another space");
        if (next) { p->as = next; PO(proc_page_charge(p, OTHER), "with pages of its own"); }
    }
    (void)loom_enter(l, 0, 0, LOOM_ENTER_NONBLOCK);
    PO(loom_idle_for_test(l), "the op is reaped");
    PO(account_used(p->account, CLASS_RETAIN) == 0u, "and with it the claim");
    left[0] = paid->page_count;
    left[1] = next ? next->page_count : 0;
    if (next) {
        proc_page_uncharge(p, next->page_count);
        p->as = paid;
        addrspace_unref(next);
        addrspace_uncharge_pages(paid, PAGES);      // what an exec leaves with the old space
    }
    l->owner = NULL;
    loom_unref(l);
    #undef PO
    return error;
}

// The ring ends with the op still out: the abandon drops its pin, and its share of the claim.
static const char *loom_op_abandoned(struct Spoor *sp, struct Proc *p) {
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    struct Loom *l = loom_create(1, 1, false);
    if (!l) return "a ring";
    spoor_ref(sp);
    if (loom_register_handles(l, &sp, &rt, 1) != 0) { spoor_clunk(sp); loom_unref(l); return "register"; }
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct Burrow *b; u8 *kva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &kva);
    burrow_unref(b);
    bool claimed = retain_hold_new(burrow_retainee(b), p->account, &l->reg_buf[0].hold);
    cl_stage_rw(l, 0, LOOM_OP_READ, 0, 0, 5, 0, 0, 0x5E78u);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);
    bool out  = loom_enter(l, 1, 0, LOOM_ENTER_NONBLOCK) == 1 && l->async_inflight == 1;
    bool bare = loom_register_buffers(l, p, NULL, 0) == 0;
    bool paid = account_used(p->account, CLASS_RETAIN) == 1u;
    loom_unref(l);
    if (!claimed || !out || !bare) return "a READ is out on a buffer of an emptied table";
    if (!paid) return "its pin pays";
    return account_used(p->account, CLASS_RETAIN) == 0u ? NULL : "the ring's end gives it back";
}

void test_9p_client_loom_op_pin_settles(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    struct test_retained was = test_retained_now();
    struct MemoryAccount *mine = account_child(account_root());
    struct Proc *p = proc_alloc();
    if (p && mine) test_proc_adopt(p, mine);
    u32 base = p ? p->as->page_count : 0, stay[2] = { 0, 0 }, gone[2] = { 0, 0 };
    const char *one = p && mine ? loom_op_pin_settle(sp, p, false, stay) : "a Proc and its account";
    const char *two = one ? NULL : loom_op_pin_settle(sp, p, true, gone);
    if (!one && !two) two = loom_op_abandoned(sp, p);
    u32 end = p ? p->as->page_count : 0;
    if (p) test_proc_free_drained(p);
    if (mine) account_unref(mine);
    bool same = test_retained_same(&was);
    spoor_clunk(sp);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
    TEST_ASSERT(one == NULL, one);
    TEST_ASSERT(two == NULL, two);
    TEST_EXPECT_EQ((u64)stay[0], (u64)base, "the reap gives the owner its pages back");
    TEST_EXPECT_EQ((u64)gone[1], (u64)5, "a space that did not pay gets nothing");
    TEST_EXPECT_EQ((u64)gone[0], (u64)base + 2u, "and the one that did is not the owner's any more");
    TEST_EXPECT_EQ((u64)end, (u64)base, "nothing is left behind");
    TEST_ASSERT(same, "nor a claim");
}

// WRITE end-to-end: the SQE dispatches a Twrite whose data is read FROM the
// registered buffer in the build thunk; the capture responder proves the buffer
// bytes reached the wire; the CQE result is the server-accepted count.
void test_9p_client_loom_write_e2e(void) {
    g_loom_wcap_len = 0;
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(), CLIENT_FRAME,
                              loom_write_capture_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init (capture responder)");
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_loopback_ops_for(&g_loopback), fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0),
                   0, "handshake");

    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p handle");

    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    int hc0 = burrow_handle_count(b);
    const u8 payload[] = {'W','O','R','L','D','!'};
    for (u32 i = 0; i < sizeof(payload); i++) bkva[i] = payload[i];

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    cl_stage_rw(l, 0, LOOM_OP_WRITE, /*handle=*/0, /*offset=*/0, /*count=*/(u32)sizeof(payload),
                /*bidx=*/0, /*buf_off=*/0, 0xF00D000000000006ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 1, 1, 0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)sizeof(payload), "WRITE result = accepted count");
    TEST_EXPECT_EQ((u64)g_loom_wcap_len, (u64)sizeof(payload), "server saw the full payload");
    TEST_ASSERT(g_loom_wcap[0]=='W' && g_loom_wcap[1]=='O' && g_loom_wcap[2]=='R' &&
                g_loom_wcap[3]=='L' && g_loom_wcap[4]=='D' && g_loom_wcap[5]=='!',
                "buffer bytes copied build-time onto the wire");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "op reaped");

    // A CQE is write(2)'s answer: it never names more than the op asked.
    g_write_overcount = 1;
    cl_stage_rw(l, 1, LOOM_OP_WRITE, /*handle=*/0, /*offset=*/0, /*count=*/(u32)sizeof(payload),
                /*bidx=*/0, /*buf_off=*/0, 0xF00D000000000007ULL);
    __atomic_store_n(&h->sq_tail, 2u, __ATOMIC_RELEASE);
    n = loom_enter(l, 1, /*min_complete=*/2, 0);   // the first CQE is still unreaped
    g_write_overcount = 0;
    TEST_EXPECT_EQ(n, 1, "the second SQE consumed");
    TEST_EXPECT_EQ((u64)(s64)cqes[1].result, (u64)sizeof(payload),
                   "an Rwrite past the op is held to the op");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "op reaped");
    TEST_EXPECT_EQ(burrow_handle_count(b), hc0, "op buffer pin balanced");

    burrow_unref(b);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// An offset mark asks something of a conversation (K-F3). To a file it would be a
// position 2^58 bytes in, so an op on one is refused before anything is sent, as
// the synchronous calls refuse it; to a conversation it goes out as it is.
void test_9p_client_loom_marked_offset(void) {
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(), CLIENT_FRAME,
                              loom_write_capture_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init (capture responder)");
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_loopback_ops_for(&g_loopback), fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0),
                   0, "handshake");
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    struct Loom *l = loom_create(8, 32, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p handle");
    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    static const struct { bool conv; u64 off; s32 err; } leg[] = {
        { false, P9_DATA_ASK,             -T_E_NOTSOCK },
        { false, P9_DATA_ADDR,            -T_E_NOTSOCK },
        { false, P9_DATA_ASK - 6u,        0 },
        { false, (u64)INT64_MAX - 5u,     -T_E_INVAL },
        { true,  P9_DATA_ASK,             0 },
        { true,  P9_DATA_ADDR,            0 },
        { true,  1ull << 63,              -T_E_INVAL },
    };
    const u8 type0 = sp->qid.type;
    u32 done = 0;
    for (u32 i = 0; i < sizeof(leg) / sizeof(leg[0]); i++)
        for (u32 w = 0; w < 2; w++) {
            sp->qid.type  = leg[i].conv ? (u8)(type0 | QTPOLL) : (u8)(type0 & ~QTPOLL);
            g_loom_wcap_n = 0;
            cl_stage_rw(l, done % 8u, w ? LOOM_OP_WRITE : LOOM_OP_READ, /*handle=*/0, leg[i].off,
                        /*count=*/6, /*bidx=*/0, /*buf_off=*/0, 0xF00D0000ull + done);
            __atomic_store_n(&h->sq_tail, done + 1u, __ATOMIC_RELEASE);
            int n = loom_enter(l, 1, done + 1u, 0);
            s64 got = cqes[done].result;
            done++;
            TEST_EXPECT_EQ(n, 1, "one SQE consumed");
            if (leg[i].err != 0) {
                TEST_EXPECT_EQ(got, (s64)leg[i].err, "refused as the synchronous call refuses it");
                TEST_EXPECT_EQ(g_loom_wcap_n, 0u, "with nothing sent");
            } else {
                TEST_ASSERT(got >= 0, "served");
                TEST_EXPECT_EQ(g_loom_wcap_n, 1u, "with one request");
                TEST_EXPECT_EQ(g_loom_wcap_off, leg[i].off, "at the offset the op names");
            }
        }
    sp->qid.type = type0;
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "every op reaped");
    burrow_unref(b);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// =============================================================================
// Weft-6c (NET-THROUGHPUT 6; I-37): the zero-copy data drive over Loom. A
// LOOM_OP_READ/WRITE on a /net data fid whose registered buffer IS the per-flow
// shared ring is routed to a Tweftio (off/len/dir descriptor) instead of a byte-
// copying Tread/Twrite -- netd moves the bytes IN PLACE in the shared ring, so the
// kernel copies NOTHING and the Rweftio count is the CQE result. The capture
// responder records which wire op the server saw (Tweftio vs Tread) + the Tweftio
// descriptor, and echoes the requested len back as the moved count.
// =============================================================================
static u8  g_weft_req_type;     // last request type the server saw (0 == none)
static u32 g_weft_off;          // captured Tweftio offset (payload-relative)
static u32 g_weft_len;          // captured Tweftio len
static u32 g_weft_dir;          // captured Tweftio direction (WEFT_DIR_*)
static int loom_weft_capture_responder(void *ctx, const u8 *req, size_t req_len,
                                       u8 *resp, size_t cap) {
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(req, req_len, &size, &type, &tag) >= 0) {
        g_weft_req_type = type;
        if (type == P9_TWEFTIO && req_len >= P9_HDR_LEN + 16) {
            // Tweftio body: [fid u32][off u32][len u32][dir u32].
            g_weft_off = (u32)req[P9_HDR_LEN+4]  | ((u32)req[P9_HDR_LEN+5]<<8)
                       | ((u32)req[P9_HDR_LEN+6]<<16) | ((u32)req[P9_HDR_LEN+7]<<24);
            g_weft_len = (u32)req[P9_HDR_LEN+8]  | ((u32)req[P9_HDR_LEN+9]<<8)
                       | ((u32)req[P9_HDR_LEN+10]<<16) | ((u32)req[P9_HDR_LEN+11]<<24);
            g_weft_dir = (u32)req[P9_HDR_LEN+12] | ((u32)req[P9_HDR_LEN+13]<<8)
                       | ((u32)req[P9_HDR_LEN+14]<<16) | ((u32)req[P9_HDR_LEN+15]<<24);
            if (g_weft_ecode != 0) {
                if (cap < P9_HDR_LEN + 4) return -1;
                resp[0] = P9_HDR_LEN + 4; resp[1] = 0; resp[2] = 0; resp[3] = 0;
                resp[4] = P9_RLERROR;
                resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
                resp[7] = (u8)g_weft_ecode; resp[8] = 0; resp[9] = 0; resp[10] = 0;
                return P9_HDR_LEN + 4;
            }
            // Rweftio echoing the requested len (proves the len round-trips the wire).
            size_t total = P9_HDR_LEN + 4;
            if (cap < total) return -1;
            u32 said = g_weft_len + g_weft_overcount;
            resp[0] = (u8)total; resp[1] = 0; resp[2] = 0; resp[3] = 0;
            resp[4] = P9_RWEFTIO;
            resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
            resp[7]  = (u8)(said & 0xff);         resp[8]  = (u8)((said >> 8) & 0xff);
            resp[9]  = (u8)((said >> 16) & 0xff); resp[10] = (u8)((said >> 24) & 0xff);
            return (int)total;
        }
    }
    return canonical_responder(ctx, req, req_len, resp, cap);
}

// Open the loopback client with the weft capture responder (mirrors
// drive_client_open, which wires canonical_responder).
static int weft_drive_open(struct p9_client *c, struct p9_loopback *lb) {
    int rc = p9_loopback_init(lb, fx_loopback_resp(), CLIENT_FRAME,
                              loom_weft_capture_responder, NULL);
    if (rc < 0) return -1;
    rc = p9_client_init(c, 0, 8192, p9_loopback_ops_for(lb),
                        fx_recv_buf(), CLIENT_FRAME);
    if (rc < 0) return -1;
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    return p9_client_handshake(c, uname, sizeof(uname), aname, sizeof(aname), 0);
}

#define WEFT_TEST_RING_SIZE   PAGE_SIZE
#define WEFT_TEST_RING_ENTS   8u
#define WEFT_TEST_GUEST_VA    0x40000000ULL
#define WEFT_TEST_MAPPER      0x7fffffffu     // no Proc's pid: nothing is mapped, so no close unmaps

// Install a fresh anon Burrow as BOTH the Loom reg_buf[idx] AND a weft binding on
// `sp`'s dev9p priv -- the SYS_WEFT_MAP'd per-flow ring. The WHOLE Burrow is the
// registered buffer (buf_reg_len == ring_size), so a slice's buf_off is ring-base-
// relative -- the weft routing's whole-ring contract. The binding holds one
// registration pin (burrow_ref), released by dev9p_close -> weft_binding_release
// when `sp` is clunked at loom_unref. Returns the payload-region offset (where a
// zero-copy slice must start); the binding pointer comes back via out_wb so the
// caller asserts the install.
static u32 weft_install_ring(struct Loom *l, u32 idx, struct Spoor *sp,
                             struct Burrow **out_b, u8 **out_kva,
                             struct weft_binding **out_wb) {
    loom_install_test_buf(l, idx, WEFT_TEST_RING_SIZE, out_b, out_kva);
    struct weft_binding *wb = weft_binding_alloc(*out_b, WEFT_TEST_GUEST_VA,
                                                 WEFT_TEST_RING_SIZE, WEFT_TEST_RING_ENTS,
                                                 WEFT_TEST_MAPPER);
    *out_wb = wb;
    if (!wb) return 0;
    burrow_ref(*out_b);                          // the binding's registration pin
    dev9p_priv_of(sp)->weft = wb;
    return wb->view.payload_off;
}

// The synchronous ring path (SYS_WRITE / SYS_READ of a buffer inside the ring)
// hands back what the server said, as the byte-copy path does for a small buffer:
// a write to a connection that sends no more is EPIPE by either way.
void test_9p_client_weft_sync_says_the_servers_errno(void) {
    TEST_ASSERT(weft_drive_open(fx_client(), &g_loopback) == 0, "weft client open");
    u32 dfid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &dfid, (const u8 *)"d", 1, NULL);
    struct Spoor *sp = dev9p_attach_client(fx_client(), dfid);
    struct Burrow *ring = burrow_create_anon(WEFT_TEST_RING_SIZE, false);
    struct weft_binding *wb = ring ? weft_binding_alloc(ring, WEFT_TEST_GUEST_VA,
                                                        WEFT_TEST_RING_SIZE,
                                                        WEFT_TEST_RING_ENTS,
                                                        WEFT_TEST_MAPPER) : NULL;
    int ok = -99, wr = -99, rd = -99, perm = -99, over = -99;
    u32 moved = 0, unmoved = 7;
    if (sp && wb) {
        dev9p_priv_of(sp)->weft = wb;       // the construction reference is the binding's pin
        u64 va = WEFT_TEST_GUEST_VA + wb->view.payload_off;
        const u32 len = WEFT_HYBRID_THRESHOLD;
        ok = dev9p_weft_try_write(sp, va, len, &moved);
        g_weft_ecode = 32;                  // EPIPE
        wr = dev9p_weft_try_write(sp, va, len, &unmoved);
        rd = dev9p_weft_try_read(sp, va, len, &unmoved);
        g_weft_ecode = 1;                   // EPERM: its negative is the bare -1
        perm = dev9p_weft_try_write(sp, va, len, &unmoved);
        g_weft_ecode = 0;
        g_weft_overcount = 1;
        over = dev9p_weft_try_write(sp, va, len, &unmoved);
        g_weft_overcount = 0;
    } else if (ring) {
        burrow_unref(ring);
    }
    if (sp) spoor_clunk(sp);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);

    TEST_ASSERT(sp != NULL && wb != NULL, "a data Spoor bound to a ring");
    TEST_EXPECT_EQ(ok, 1, "control: the write goes by the ring");
    TEST_EXPECT_EQ(moved, WEFT_HYBRID_THRESHOLD, "and says how much was taken");
    TEST_EXPECT_EQ(wr, -T_E_PIPE, "a refused write says the server's EPIPE");
    TEST_EXPECT_EQ(rd, -T_E_PIPE, "a refused read says the server's errno too");
    TEST_EXPECT_EQ(perm, -T_E_ACCES, "a server's EPERM does not cross as the bare -1");
    TEST_EXPECT_EQ(over, -T_E_IO, "a count past the request is no answer");
    TEST_EXPECT_EQ(unmoved, 7, "no refused call wrote a count");
}

// Weft READ E2E: a LOOM_OP_READ on a weft-bound fid + the ring buffer routes to a
// Tweftio(dir=READ); the kernel copies NOTHING into the ring slice (netd places the
// recv'd bytes there in place -- the canned reply carries none, so the sentinel must
// survive), and the CQE result is the Rweftio count. A single terminal CQE, no MORE.
void test_9p_client_loom_weft_read_e2e(void) {
    TEST_ASSERT(weft_drive_open(fx_client(), &g_loopback) == 0, "weft client open");
    // Walk-bind a fid (like a real /net data fid -- a walked, opened fid, never the
    // attach root); an unbound fid would fail fid_bound in p9_session_send_*.
    u32 dfid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &dfid, (const u8 *)"d", 1, NULL);
    struct Spoor *sp = dev9p_attach_client(fx_client(), dfid);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p handle");

    struct Burrow *ringb; u8 *rkva; struct weft_binding *wb;
    u32 poff = weft_install_ring(l, 0, sp, &ringb, &rkva, &wb);
    TEST_ASSERT(wb != NULL, "weft binding installed");
    int hc0 = burrow_handle_count(ringb);
    for (u32 i = 0; i < 256; i++) rkva[poff + i] = 0xAA;   // sentinel (must survive)

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    g_weft_req_type = 0;
    cl_stage_rw(l, 0, LOOM_OP_READ, /*handle=*/0, /*offset=*/0, /*count=*/256,
                /*bidx=*/0, /*buf_off=*/poff, 0xBEEFBEEF00000100ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 1, 1, 0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed");
    TEST_EXPECT_EQ((u64)g_weft_req_type, (u64)P9_TWEFTIO, "server saw a Tweftio (not Tread)");
    TEST_EXPECT_EQ((u64)g_weft_dir, (u64)WEFT_DIR_READ, "Tweftio dir = READ");
    TEST_EXPECT_EQ((u64)g_weft_off, (u64)0, "Tweftio off = payload-relative 0");
    TEST_EXPECT_EQ((u64)g_weft_len, (u64)256, "Tweftio len = 256");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)1, "one CQE");
    TEST_ASSERT((cqes[0].flags & LOOM_CQE_MORE) == 0, "single terminal CQE (no MORE)");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)256, "result = Rweftio count");
    bool intact = true;
    for (u32 i = 0; i < 256; i++) if (rkva[poff + i] != 0xAA) intact = false;
    TEST_ASSERT(intact, "ring slice untouched by the kernel (zero-copy READ)");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "op reaped");
    TEST_EXPECT_EQ(burrow_handle_count(ringb), hc0, "op buffer pin balanced");

    burrow_unref(ringb);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Weft WRITE E2E: a LOOM_OP_WRITE routes to a Tweftio(dir=WRITE) carrying ONLY the
// off/len descriptor (no payload on the wire -- netd reads the ring in place); the
// CQE result is the Rweftio count, and the completion is a single terminal CQE (no
// LOOM_CQE_MORE -- the COPIED F_NOTIF realization: at v1.0 netd copies the ring into
// its socket buffer, so the slice is reusable the instant the CQE arrives).
void test_9p_client_loom_weft_write_e2e(void) {
    TEST_ASSERT(weft_drive_open(fx_client(), &g_loopback) == 0, "weft client open");
    // Walk-bind a fid (like a real /net data fid -- a walked, opened fid, never the
    // attach root); an unbound fid would fail fid_bound in p9_session_send_*.
    u32 dfid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &dfid, (const u8 *)"d", 1, NULL);
    struct Spoor *sp = dev9p_attach_client(fx_client(), dfid);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p handle");

    struct Burrow *ringb; u8 *rkva; struct weft_binding *wb;
    u32 poff = weft_install_ring(l, 0, sp, &ringb, &rkva, &wb);
    TEST_ASSERT(wb != NULL, "weft binding installed");
    int hc0 = burrow_handle_count(ringb);
    for (u32 i = 0; i < 512; i++) rkva[poff + i] = (u8)i;   // the guest's payload, in the ring

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    g_weft_req_type = 0;
    cl_stage_rw(l, 0, LOOM_OP_WRITE, /*handle=*/0, /*offset=*/0, /*count=*/512,
                /*bidx=*/0, /*buf_off=*/poff, 0xF00DF00D00000200ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 1, 1, 0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed");
    TEST_EXPECT_EQ((u64)g_weft_req_type, (u64)P9_TWEFTIO, "server saw a Tweftio (not Twrite)");
    TEST_EXPECT_EQ((u64)g_weft_dir, (u64)WEFT_DIR_WRITE, "Tweftio dir = WRITE");
    TEST_EXPECT_EQ((u64)g_weft_len, (u64)512, "Tweftio len = 512");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)1, "one CQE");
    TEST_ASSERT((cqes[0].flags & LOOM_CQE_MORE) == 0,
                "single terminal CQE, no MORE (copied F_NOTIF realization)");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)512, "result = Rweftio count");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "op reaped");
    TEST_EXPECT_EQ(burrow_handle_count(ringb), hc0, "op buffer pin balanced");

    g_weft_overcount = 1;
    cl_stage_rw(l, 1, LOOM_OP_WRITE, /*handle=*/0, /*offset=*/0, /*count=*/512,
                /*bidx=*/0, /*buf_off=*/poff, 0xF00DF00D00000201ULL);
    __atomic_store_n(&h->sq_tail, 2u, __ATOMIC_RELEASE);
    n = loom_enter(l, 1, /*min_complete=*/2, 0);   // the first CQE is still unreaped
    g_weft_overcount = 0;
    TEST_EXPECT_EQ(n, 1, "the second SQE consumed");
    TEST_EXPECT_EQ((u64)(s64)cqes[1].result, (u64)512,
                   "an Rweftio past the op is held to the op");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "op reaped");

    // A Tweftio has no room for a mark: a marked request takes the byte path.
    g_weft_req_type = 0;
    sp->qid.type |= QTPOLL;
    cl_stage_rw(l, 2, LOOM_OP_WRITE, /*handle=*/0, P9_DATA_ADDR, /*count=*/512,
                /*bidx=*/0, /*buf_off=*/poff, 0xF00DF00D00000202ULL);
    __atomic_store_n(&h->sq_tail, 3u, __ATOMIC_RELEASE);
    n = loom_enter(l, 1, /*min_complete=*/3, 0);
    TEST_EXPECT_EQ(n, 1, "the third SQE consumed");
    TEST_ASSERT(g_weft_req_type != P9_TWEFTIO, "and no Tweftio sent");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "op reaped");

    burrow_unref(ringb);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Weft hybrid fallback (section 4.8): a LOOM_OP_READ on a weft-bound fid but with a
// NON-ring registered buffer (slot 1, a separate Burrow) falls through to the byte
// path -- a normal Tread, NOT a Tweftio. Only the per-flow ring goes zero-copy; a
// small/control transfer over a scratch buffer stays byte-copy, and its reply is
// copied into the buffer as usual.
void test_9p_client_loom_weft_hybrid_fallback(void) {
    TEST_ASSERT(weft_drive_open(fx_client(), &g_loopback) == 0, "weft client open");
    // Walk-bind a fid (like a real /net data fid -- a walked, opened fid, never the
    // attach root); an unbound fid would fail fid_bound in p9_session_send_*.
    u32 dfid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &dfid, (const u8 *)"d", 1, NULL);
    struct Spoor *sp = dev9p_attach_client(fx_client(), dfid);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p handle");

    struct Burrow *ringb; u8 *rkva; struct weft_binding *wb;
    (void)weft_install_ring(l, 0, sp, &ringb, &rkva, &wb);   // ring + binding -> slot 0
    TEST_ASSERT(wb != NULL, "weft binding installed");
    struct Burrow *plain; u8 *pkva;
    loom_install_test_buf(l, 1, PAGE_SIZE, &plain, &pkva);   // a NON-ring buffer -> slot 1
    pkva[0] = 0x00;

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    g_weft_req_type = 0;
    // bidx = 1 (the NON-ring buffer) -> the weft routing does not fire.
    cl_stage_rw(l, 0, LOOM_OP_READ, /*handle=*/0, /*offset=*/0, /*count=*/5,
                /*bidx=*/1, /*buf_off=*/0, 0xCAFE000000000005ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 1, 1, 0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed");
    TEST_EXPECT_EQ((u64)g_weft_req_type, (u64)P9_TREAD, "non-ring buffer -> byte Tread, not Tweftio");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)5, "byte READ result = 5 (hello)");
    TEST_ASSERT(pkva[0] == 'h' && pkva[4] == 'o', "byte path copied the reply into the buffer");

    burrow_unref(ringb);
    burrow_unref(plain);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Weft OOB rejection: a weft op whose slice lands in the ring's CONTROL region
// (buf_off < payload_off) is rejected at submit (-EINVAL) -- the same bounds gate
// the synchronous dev9p_weft_try_rw uses. No Tweftio is sent (rejected before the
// engine), proving the validator-once runs on the kernel SQE snapshot.
void test_9p_client_loom_weft_oob_rejected(void) {
    TEST_ASSERT(weft_drive_open(fx_client(), &g_loopback) == 0, "weft client open");
    // Walk-bind a fid (like a real /net data fid -- a walked, opened fid, never the
    // attach root); an unbound fid would fail fid_bound in p9_session_send_*.
    u32 dfid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &dfid, (const u8 *)"d", 1, NULL);
    struct Spoor *sp = dev9p_attach_client(fx_client(), dfid);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p handle");

    struct Burrow *ringb; u8 *rkva; struct weft_binding *wb;
    u32 poff = weft_install_ring(l, 0, sp, &ringb, &rkva, &wb);
    TEST_ASSERT(wb != NULL && poff > 0, "binding installed; payload after the control region");

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    g_weft_req_type = 0;
    // buf_off = 0 lands in the control region [0, payload_off) -> rejected.
    cl_stage_rw(l, 0, LOOM_OP_WRITE, /*handle=*/0, /*offset=*/0, /*count=*/64,
                /*bidx=*/0, /*buf_off=*/0, 0xDEAD000000000040ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 1, 1, 0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed");
    TEST_EXPECT_EQ((u64)g_weft_req_type, (u64)0, "no wire op sent (rejected at submit)");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)1, "one CQE (the inline rejection)");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)(s64)(-(s32)T_E_INVAL),
                   "in-ring slice outside payload -> -EINVAL");

    burrow_unref(ringb);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Submit-time rejections (inline CQEs; the op NEVER goes in flight): a bad
// registered-buffer index, an out-of-bounds slice, and a READ against a handle
// whose rights snapshot lacks RIGHT_READ. The I-30 gates run at submit and a
// rejected op is never dispatched, so it cannot be bypassed by a later mutation.
void test_9p_client_loom_rw_rejects(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_WRITE;          // NO RIGHT_READ -> a READ is denied
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register write-only handle");

    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    // (1) bad buffer index (n_reg_buf == 1, ask for slot 5) -> -EINVAL.
    cl_stage_rw(l, 0, LOOM_OP_WRITE, 0, 0, 4, /*bidx=*/5, 0, 0x1111u);
    // (2) OOB slice (buf_off at the buffer end, count 1) -> -EINVAL.
    cl_stage_rw(l, 1, LOOM_OP_WRITE, 0, 0, 1, /*bidx=*/0, /*buf_off=*/PAGE_SIZE, 0x2222u);
    // (3) READ against the write-only handle -> -EACCES.
    cl_stage_rw(l, 2, LOOM_OP_READ, 0, 0, 4, /*bidx=*/0, 0, 0x3333u);
    __atomic_store_n(&h->sq_tail, 3u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 3, 0, LOOM_ENTER_NONBLOCK);
    TEST_EXPECT_EQ(n, 3, "three SQEs consumed (all rejected inline)");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)3, "three inline CQEs");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)(s64)(-(s32)T_E_INVAL), "bad buf idx -> -EINVAL");
    TEST_EXPECT_EQ((u64)(s64)cqes[1].result, (u64)(s64)(-(s32)T_E_INVAL), "OOB slice -> -EINVAL");
    TEST_EXPECT_EQ((u64)(s64)cqes[2].result, (u64)(s64)(-(s32)T_E_ACCES), "READ on write-only -> -EACCES");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "no op ever went in flight");
    TEST_ASSERT(l->inflight_ops == NULL, "no async container allocated");

    burrow_unref(b);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// =============================================================================
// Loom-6b-1: the read-shaped payload ops over the registered-buffer machinery.
// READDIR / READLINK stream bytes into the dest buffer (the READ pattern);
// GETATTR / STATFS copy a fixed parsed record. All single-fid, RIGHT_READ.
// =============================================================================

// Responder that returns one well-formed Rreaddir dirent, named "dd" (the
// canonical responder returns count=0, which wouldn't exercise the completion
// copy). Every other reply delegates to canonical_responder.
static int loom_readdir_responder(void *ctx, const u8 *req, size_t req_len,
                                  u8 *resp, size_t cap) {
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(req, req_len, &size, &type, &tag) >= 0 && type == P9_TREADDIR) {
        const u8 ent[26] = {
            [5]  = 0xD1,                          // qid.path
            [13] = 1,                             // the entry's cookie
            [22] = 2, [24] = 'd', [25] = 'd',     // the name "dd"
        };
        size_t total = P9_HDR_LEN + 4 + sizeof(ent);
        if (cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RREADDIR;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = (u8)sizeof(ent); resp[8] = 0; resp[9] = 0; resp[10] = 0;  // count = 26
        for (size_t i = 0; i < sizeof(ent); i++) resp[11 + i] = ent[i];
        return (int)total;
    }
    return canonical_responder(ctx, req, req_len, resp, cap);
}

// One Rreaddir dirent named g_lrd_name (cookie 1); every other reply delegates
// to canonical_responder. The count can stop g_lrd_short bytes before the
// record ends, and g_lrd_extra bytes of a record that never completes can
// follow it.
static const u8 *g_lrd_name;
static size_t g_lrd_name_len;
static size_t g_lrd_short;
static size_t g_lrd_extra;
static int loom_readdir_name_responder(void *ctx, const u8 *req, size_t req_len,
                                       u8 *resp, size_t cap) {
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(req, req_len, &size, &type, &tag) >= 0 && type == P9_TREADDIR) {
        size_t ent = 24 + g_lrd_name_len;
        size_t count = ent - g_lrd_short + g_lrd_extra;
        size_t total = P9_HDR_LEN + 4 + count;
        if (cap < total) return -1;
        for (size_t i = 0; i < total; i++) resp[i] = 0;
        resp[0] = (u8)(total & 0xff); resp[1] = (u8)((total >> 8) & 0xff);
        resp[4] = P9_RREADDIR;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = (u8)count;                     // count
        u8 *d = resp + 11;
        d[5]  = 0x42;                            // qid.path
        d[13] = 1;                               // the entry's cookie
        d[22] = (u8)g_lrd_name_len;
        for (size_t i = 0; i < g_lrd_name_len && 24 + i < count; i++) d[24 + i] = g_lrd_name[i];
        return (int)total;
    }
    return canonical_responder(ctx, req, req_len, resp, cap);
}

// F7 (M15 round 2): Loom's READDIR asks each complete dirent's name what
// SYS_READDIR asks (p9_dirent_run_check): one path component. "ab" is copied
// into the buffer; "a/b" fails the op with EIO and nothing reaches the buffer.
// A run with no complete record fails it too, and of a record followed by part
// of another only the record reaches the buffer and the count.
void test_9p_client_loom_readdir_names(void) {
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(), CLIENT_FRAME,
                              loom_readdir_name_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init (named-dirent responder)");
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_loopback_ops_for(&g_loopback), fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init");
    const u8 uname[] = {'r','o','o','t'}; const u8 aname[] = {'/'};
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0),
                   0, "handshake");

    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_READ;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p handle");

    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    for (int i = 0; i < 384; i++) bkva[i] = 0;
    for (int i = 384; i < 512; i++) bkva[i] = 0xEE;
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    static const u8 good[] = {'a','b'};
    g_lrd_name = good; g_lrd_name_len = sizeof(good);
    cl_stage_rw(l, 0, LOOM_OP_READDIR, /*handle=*/0, /*offset=*/0, /*count=*/64,
                /*bidx=*/0, /*buf_off=*/0, 0xD11D000000000001ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);
    int n1 = loom_enter(l, 1, 1, 0);
    s64 r1 = (s64)cqes[0].result;
    bool copied1 = bkva[22] == 2 && bkva[24] == 'a' && bkva[25] == 'b';
    // Each CQE reaped once read: an unreaped one meets the next enter's
    // min_complete, and it returns before its own op completes.
    __atomic_store_n(&h->cq_head, 1u, __ATOMIC_RELEASE);

    static const u8 bad[] = {'a','/','b'};
    g_lrd_name = bad; g_lrd_name_len = sizeof(bad);
    cl_stage_rw(l, 1, LOOM_OP_READDIR, 0, 0, 64, 0, /*buf_off=*/128, 0xD11D000000000002ULL);
    __atomic_store_n(&h->sq_tail, 2u, __ATOMIC_RELEASE);
    int n2 = loom_enter(l, 1, 1, 0);
    s64 r2 = (s64)cqes[1].result;
    bool untouched2 = true;
    for (int i = 128; i < 128 + 27; i++)
        if (bkva[i] != 0) { untouched2 = false; break; }
    __atomic_store_n(&h->cq_head, 2u, __ATOMIC_RELEASE);

    g_lrd_name = good; g_lrd_name_len = sizeof(good);
    g_lrd_short = 1;
    cl_stage_rw(l, 2, LOOM_OP_READDIR, 0, 0, 64, 0, /*buf_off=*/256, 0xD11D000000000003ULL);
    __atomic_store_n(&h->sq_tail, 3u, __ATOMIC_RELEASE);
    int n3 = loom_enter(l, 1, 1, 0);
    g_lrd_short = 0;
    s64 r3 = (s64)cqes[2].result;
    bool untouched3 = true;
    for (int i = 256; i < 256 + 26; i++)
        if (bkva[i] != 0) { untouched3 = false; break; }
    __atomic_store_n(&h->cq_head, 3u, __ATOMIC_RELEASE);

    g_lrd_extra = 5;
    cl_stage_rw(l, 3, LOOM_OP_READDIR, 0, 0, 64, 0, /*buf_off=*/384, 0xD11D000000000004ULL);
    __atomic_store_n(&h->sq_tail, 4u, __ATOMIC_RELEASE);
    int n4 = loom_enter(l, 1, 1, 0);
    g_lrd_extra = 0;
    s64 r4 = (s64)cqes[3].result;
    bool copied4 = bkva[384 + 22] == 2 && bkva[384 + 24] == 'a' && bkva[384 + 25] == 'b';
    bool past4 = true;
    for (int i = 384 + 26; i < 384 + 31; i++)
        if (bkva[i] != 0xEE) { past4 = false; break; }
    u64 flight = l->async_inflight;

    // The fixtures go back before any assert: a red leg leaves none behind.
    burrow_unref(b);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);

    TEST_EXPECT_EQ(n1, 1, "one SQE consumed");
    TEST_EXPECT_EQ((u64)r1, (u64)26, "a one-component name: its 26 bytes");
    TEST_ASSERT(copied1, "copied into the buffer");
    TEST_EXPECT_EQ(n2, 1, "second SQE consumed");
    TEST_EXPECT_EQ((u64)r2, (u64)(s64)(-(s32)T_E_IO), "a name holding '/' -> -EIO");
    TEST_ASSERT(untouched2, "and nothing reaches the buffer");
    TEST_EXPECT_EQ(n3, 1, "third SQE consumed");
    TEST_EXPECT_EQ((u64)r3, (u64)(s64)(-(s32)T_E_IO), "a run with no complete record -> -EIO");
    TEST_ASSERT(untouched3, "and nothing of it reaches the buffer");
    TEST_EXPECT_EQ(n4, 1, "fourth SQE consumed");
    TEST_EXPECT_EQ((u64)r4, (u64)26, "a record and part of another: the record's 26 bytes");
    TEST_ASSERT(copied4, "the record copied");
    TEST_ASSERT(past4, "and nothing past it");
    TEST_EXPECT_EQ(flight, (u64)0, "every op reaped");
}

// Round 3 F2: a READDIR its completion refuses (a name holding '/') fails its
// chain as an error reply does, so the NOP linked after it is cancelled with
// one -ECANCELED CQE, not run.
void test_9p_client_loom_readdir_refusal_cancels_chain(void) {
    int rc_lb = p9_loopback_init(&g_loopback, fx_loopback_resp(), CLIENT_FRAME,
                                 loom_readdir_name_responder, NULL);
    int rc_cl = rc_lb == 0
        ? p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                         p9_loopback_ops_for(&g_loopback), fx_recv_buf(), CLIENT_FRAME)
        : -1;
    const u8 uname[] = {'r','o','o','t'}; const u8 aname[] = {'/'};
    int rc_hs = rc_cl == 0
        ? p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0)
        : -1;
    struct Spoor *sp = rc_hs == 0 ? dev9p_attach_client(fx_client(), 0) : NULL;
    struct Loom *l = sp ? loom_create(8, 16, false) : NULL;
    rights_t rt = RIGHT_READ;
    // On success the ring adopts sp's reference; a refusal leaves it here.
    int reg = l ? loom_register_handles(l, &sp, &rt, 1) : -1;

    struct Burrow *b = NULL;
    int n = -1;
    u64 tail = 0, flight = 0, ud0 = 0, ud1 = 0;
    s64 r0 = 0, r1 = 0;
    if (reg == 0) {
        u8 *bkva;
        loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
        struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
        struct loom_sqe *sqes = (struct loom_sqe *)(l->ring_kva + l->sqe_off);
        struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

        static const u8 bad[] = {'a','/','b'};
        g_lrd_name = bad; g_lrd_name_len = sizeof(bad);
        cl_stage_rw(l, 0, LOOM_OP_READDIR, /*handle=*/0, /*offset=*/0, /*count=*/64,
                    /*bidx=*/0, /*buf_off=*/0, 0xF2C0000000000001ULL);
        sqes[0].flags = LOOM_SQE_LINK;
        cl_stage_sqe_flags(l, 1, LOOM_OP_NOP, 0, 0, 0xF2C0000000000002ULL);
        __atomic_store_n(&h->sq_tail, 2u, __ATOMIC_RELEASE);
        n = loom_enter(l, 2, /*min_complete=*/2, 0);
        tail = l->cq_tail; flight = l->async_inflight;
        ud0 = cqes[0].user_data; ud1 = cqes[1].user_data;
        r0 = (s64)cqes[0].result; r1 = (s64)cqes[1].result;
    }

    // The fixtures go back before any assert, the setup's included: a red leg
    // leaves none behind.
    if (b) burrow_unref(b);
    if (reg != 0 && sp) spoor_clunk(sp);
    if (l) loom_unref(l);
    if (rc_cl == 0) p9_client_destroy(fx_client());
    if (rc_lb == 0) p9_loopback_destroy(&g_loopback);

    TEST_EXPECT_EQ(rc_lb, 0, "loopback init (named-dirent responder)");
    TEST_EXPECT_EQ(rc_cl, 0, "client init");
    TEST_EXPECT_EQ(rc_hs, 0, "handshake");
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    TEST_ASSERT(l != NULL, "loom_create");
    TEST_EXPECT_EQ(reg, 0, "register dev9p handle");
    TEST_EXPECT_EQ(n, 2, "two SQEs consumed");
    TEST_EXPECT_EQ(tail, (u64)2, "two CQEs");
    TEST_EXPECT_EQ(ud0, 0xF2C0000000000001ULL, "CQE0 = the READDIR");
    TEST_EXPECT_EQ((u64)r0, (u64)(s64)(-(s32)T_E_IO), "a name holding '/' -> -EIO");
    TEST_EXPECT_EQ(ud1, 0xF2C0000000000002ULL, "CQE1 = the NOP linked after it");
    TEST_EXPECT_EQ((u64)r1, (u64)(s64)(-(s32)T_E_CANCELED),
                   "the refused READDIR cancels its chain (-ECANCELED)");
    TEST_EXPECT_EQ(flight, (u64)0, "nothing in flight");
}

// READDIR end-to-end: an Rreaddir dirent stream is copied INTO the registered
// buffer (the READ pattern with op_offset = dir read offset); result = byte
// count. Uses the custom responder so the stream is non-empty.
void test_9p_client_loom_readdir_e2e(void) {
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(), CLIENT_FRAME,
                              loom_readdir_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init (readdir responder)");
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_loopback_ops_for(&g_loopback), fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init");
    const u8 uname[] = {'r','o','o','t'}; const u8 aname[] = {'/'};
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0),
                   0, "handshake");

    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_READ;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p handle");

    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    int hc0 = burrow_handle_count(b);
    for (int i = 0; i < 32; i++) bkva[i] = 0;

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    cl_stage_rw(l, 0, LOOM_OP_READDIR, /*handle=*/0, /*offset=*/0, /*count=*/64,
                /*bidx=*/0, /*buf_off=*/0, 0xD11D000000000008ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 1, 1, 0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)26, "READDIR result = the dirent's 26 bytes");
    TEST_ASSERT(bkva[5]==0xD1 && bkva[22]==2 && bkva[24]=='d' && bkva[25]=='d',
                "Rreaddir stream copied into the registered buffer");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "op reaped");
    TEST_EXPECT_EQ(burrow_handle_count(b), hc0, "op buffer pin balanced");

    burrow_unref(b);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// READLINK end-to-end: the link target ("/tmp") is copied INTO the dest buffer;
// result = its length. op_count is the dest capacity (no request count).
void test_9p_client_loom_readlink_e2e(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_READ;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p handle");

    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    int hc0 = burrow_handle_count(b);
    for (int i = 0; i < 4; i++) bkva[i] = 0;

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    cl_stage_rw(l, 0, LOOM_OP_READLINK, /*handle=*/0, /*offset=*/0, /*cap=*/64,
                /*bidx=*/0, /*buf_off=*/0, 0x1117000000000004ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 1, 1, 0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)4, "READLINK result = 4 bytes (/tmp)");
    TEST_ASSERT(bkva[0]=='/' && bkva[1]=='t' && bkva[2]=='m' && bkva[3]=='p',
                "link target copied into the registered buffer");
    TEST_EXPECT_EQ(burrow_handle_count(b), hc0, "op buffer pin balanced");

    burrow_unref(b);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// GETATTR end-to-end: the parsed struct p9_attr is copied into the dest buffer
// (op_offset = request_mask); result = sizeof(struct p9_attr). The canonical
// responder fills mode=0644 / size=128 / valid=BASIC -- assert they round-trip.
void test_9p_client_loom_getattr_e2e(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_READ;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p handle");

    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    int hc0 = burrow_handle_count(b);

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    cl_stage_rw(l, 0, LOOM_OP_GETATTR, /*handle=*/0, /*request_mask=*/P9_GETATTR_BASIC,
                /*cap=*/(u32)sizeof(struct p9_attr), /*bidx=*/0, /*buf_off=*/0,
                0x6E11000000000000ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 1, 1, 0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)sizeof(struct p9_attr),
                   "GETATTR result = sizeof(struct p9_attr)");
    struct p9_attr *a = (struct p9_attr *)bkva;
    TEST_EXPECT_EQ((u64)a->valid, (u64)P9_GETATTR_BASIC, "getattr valid mask copied");
    TEST_EXPECT_EQ((u64)a->mode, (u64)0x1A4u, "getattr mode copied (0644)");
    TEST_EXPECT_EQ((u64)a->size, (u64)128u, "getattr size copied");
    TEST_EXPECT_EQ(burrow_handle_count(b), hc0, "op buffer pin balanced");

    burrow_unref(b);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// STATFS end-to-end: the parsed struct p9_statfs is copied into the dest buffer;
// result = sizeof(struct p9_statfs). The canonical responder fills bsize=4096.
void test_9p_client_loom_statfs_e2e(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_READ;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p handle");

    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    int hc0 = burrow_handle_count(b);

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    cl_stage_rw(l, 0, LOOM_OP_STATFS, /*handle=*/0, /*offset=*/0,
                /*cap=*/(u32)sizeof(struct p9_statfs), /*bidx=*/0, /*buf_off=*/0,
                0x57F5000000000000ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 1, 1, 0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)sizeof(struct p9_statfs),
                   "STATFS result = sizeof(struct p9_statfs)");
    struct p9_statfs *st = (struct p9_statfs *)bkva;
    TEST_EXPECT_EQ((u64)st->bsize, (u64)4096u, "statfs bsize copied");
    TEST_EXPECT_EQ(burrow_handle_count(b), hc0, "op buffer pin balanced");

    burrow_unref(b);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Submit-time rejection on the read-shaped ops: GETATTR (and every read-shaped
// op) requires RIGHT_READ on the registered handle, and a bad registered-buffer
// index is rejected -- proving the 6a I-30 gates apply uniformly to the 6b ops.
void test_9p_client_loom_metaread_rejects(void) {
    drive_client_open(fx_client(), &g_loopback);
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_WRITE;          // NO RIGHT_READ -> a read-shaped op is denied
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register write-only handle");

    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    // (1) GETATTR on the write-only handle -> -EACCES.
    cl_stage_rw(l, 0, LOOM_OP_GETATTR, 0, P9_GETATTR_BASIC,
                (u32)sizeof(struct p9_attr), /*bidx=*/0, 0, 0x1u);
    // (2) READDIR with a bad registered-buffer index -> -EINVAL.
    cl_stage_rw(l, 1, LOOM_OP_READDIR, 0, 0, 64, /*bidx=*/9, 0, 0x2u);
    __atomic_store_n(&h->sq_tail, 2u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 2, 0, LOOM_ENTER_NONBLOCK);
    TEST_EXPECT_EQ(n, 2, "two SQEs consumed (both rejected inline)");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)(s64)(-(s32)T_E_ACCES),
                   "GETATTR without RIGHT_READ -> -EACCES");
    TEST_EXPECT_EQ((u64)(s64)cqes[1].result, (u64)(s64)(-(s32)T_E_INVAL),
                   "READDIR bad buf idx -> -EINVAL");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "no op ever went in flight");
    TEST_ASSERT(l->inflight_ops == NULL, "no async container allocated");

    burrow_unref(b);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// =============================================================================
// Loom-6b-2: the metadata-MUTATION ops (SETATTR / MKDIR / MKNOD / SYMLINK /
// UNLINKAT / RENAMEAT / LINK). Each reads its name(s) / input struct FROM the
// pinned registered buffer (the WRITE-payload discipline); the two-fid ops
// (RENAMEAT / LINK) pin a SECOND registered handle. The reply is scalar
// (0 / -errno). White-box install of the registered handle(s) + buffer, like the
// 6a/6b-1 e2e tests.
// =============================================================================

// Install `sp` into l->reg[idx] with `rights`, taking ONE extra ref so the test
// can register the same Spoor in two slots (the two-fid ops) without
// double-adopting dev9p_attach_client's single ref. loom_unref clunks both.
static void loom_install_test_handle(struct Loom *l, u32 idx, struct Spoor *sp,
                                     rights_t rights) {
    spoor_ref(sp);
    spin_lock(&l->lock);
    l->reg[idx].spoor  = sp;
    l->reg[idx].rights = rights;
    spin_unlock(&l->lock);
}

static void loom_set_test_rights(struct Loom *l, u32 idx, rights_t rights) {
    spin_lock(&l->lock);
    l->reg[idx].rights = rights;
    spin_unlock(&l->lock);
}

// Stage a mutation SQE: the full field set incl. the reserved-tail scalars +
// name sub-lengths (_resv1[1]/_resv1[2]) + the second-handle index (_resv1[3]).
static void cl_stage_mut(struct Loom *l, u32 slot, u8 opcode, u32 handle_idx,
                         u64 offset, u32 len, u32 bidx, u64 buf_off,
                         u64 r1, u64 r2, u64 r3, u64 user_data) {
    struct loom_sqe *sqes = (struct loom_sqe *)(l->ring_kva + l->sqe_off);
    u32 *sqa = (u32 *)(l->ring_kva + l->sq_array_off);
    struct loom_sqe *s = &sqes[slot];
    for (u32 i = 0; i < sizeof(*s); i++) ((u8 *)s)[i] = 0;
    s->opcode         = opcode;
    s->handle_idx     = handle_idx;
    s->offset         = offset;
    s->len            = len;
    s->buf_idx_or_off = bidx;
    s->_resv1[0]      = buf_off;     // LOOM_SQE_BUF_OFF
    s->_resv1[1]      = r1;
    s->_resv1[2]      = r2;
    s->_resv1[3]      = r3;          // LOOM_SQE_FID2 (two-fid ops)
    s->user_data      = user_data;
    sqa[slot] = slot;
}

// Capture responder for the mutation tests: stash the on-wire name(s) / struct
// fields the build thunk read out of the pinned buffer (proving the buffer bytes
// reached the wire), then delegate every reply to canonical_responder.
static u8  g_loom_mname[64];  static u32 g_loom_mname_len;
static u32 g_loom_mname_mode;
static u8  g_loom_mname2[64]; static u32 g_loom_mname2_len;
static u32 g_loom_msetattr_valid; static u32 g_loom_msetattr_mode;
static u64 g_loom_msetattr_size;
static u64 loom_rd_le64(const u8 *p) {
    u64 v = 0; for (int i = 0; i < 8; i++) v |= (u64)p[i] << (8 * i); return v;
}
static u32 loom_rd_le16(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8); }
static u32 loom_rd_le32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static void loom_cap_name(u8 *dst, u32 *dlen, const u8 *src, u32 n) {
    if (n > 64) n = 64;
    for (u32 i = 0; i < n; i++) dst[i] = src[i];
    *dlen = n;
}
// LOOM.md 8.5.1 fixtures -- the parent-directory check reads the Rgetattr below.
// With g_loom_ga_on, every Tgetattr answers a DIRECTORY of g_loom_ga_mode owned
// by g_loom_ga_uid:g_loom_ga_gid, except fid g_loom_ga_deny_fid, which answers a
// 0700 directory owned by LOOM_GA_OTHER_UID (writable by no identity under test).
// g_loom_ga_fail answers every Tgetattr Rlerror (the no-stat leg). The wire side:
// g_loom_wire_mut counts child-mutation T-messages that REACHED the server, and
// g_loom_wire_gid is the gid the last Tmkdir / Tsymlink / Tmknod carried, and
// g_loom_wire_mode the mode the last Tmkdir / Tmknod carried.
#define LOOM_GA_OTHER_UID 0xAAAAu
static bool g_loom_ga_on, g_loom_ga_fail;
static u32  g_loom_ga_mode, g_loom_ga_uid, g_loom_ga_gid;
static u64  g_loom_ga_valid_clear;   // valid bits the Rgetattr leaves out
static u32  g_loom_ga_deny_fid = P9_NOFID;
static u32  g_loom_wire_mut, g_loom_wire_gid, g_loom_wire_mode;
// Which tree a fid stands in: the test names a fid's (loom_tree_is), and a clone is in its
// source's. g_loom_wire_tree has the trees of the last mutation's one or two fids. The server
// denies the tree g_loom_ga_deny_tree as it denies g_loom_ga_deny_fid, and in a tree of
// g_loom_bare (a set, by bit) it has no name.
#define LOOM_TREE_FIDS 256u
static u8   g_loom_tree[LOOM_TREE_FIDS];
static u32  g_loom_wire_tree[2];
static u32  g_loom_ga_deny_tree, g_loom_bare;
static u32  g_loom_walks;                          // the walks that came
static u32  g_loom_mut_fids;                       // the most fids bound as a mutation came
static u32 loom_tree_of(u32 fid) { return fid < LOOM_TREE_FIDS ? g_loom_tree[fid] : 0; }
static void loom_ga_reset(void) {
    for (u32 i = 0; i < LOOM_TREE_FIDS; i++) g_loom_tree[i] = 0;
    g_loom_wire_tree[0] = g_loom_wire_tree[1] = 0;
    g_loom_ga_deny_tree = g_loom_bare = g_loom_walks = g_loom_mut_fids = 0;
    g_loom_ga_on = g_loom_ga_fail = false;
    g_loom_ga_mode = g_loom_ga_uid = g_loom_ga_gid = 0;
    g_loom_ga_valid_clear = 0;
    g_loom_ga_deny_fid = P9_NOFID;
    g_loom_wire_mut = 0;
    g_loom_wire_gid = 0xDEADBEEFu;
    g_loom_wire_mode = 0xDEADBEEFu;
}
static void loom_ga_dir(u32 mode, u32 uid, u32 gid) {
    g_loom_ga_on = true;
    g_loom_ga_mode = mode; g_loom_ga_uid = uid; g_loom_ga_gid = gid;
}
static void loom_wr_le32(u8 *p, u32 v) {
    for (int i = 0; i < 4; i++) p[i] = (u8)(v >> (8 * i));
}
// Bind a fresh identity as the Loom's 8.5.1 submitter (sys_loom_setup does
// this for a real ring; loom_create alone leaves it NULL). Free the Loom first.
static struct Proc *loom_test_ident(struct Loom *l, u32 principal, u32 gid,
                                    caps_t caps) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    p->principal_id = principal;
    p->primary_gid  = gid;
    p->caps         = caps;
    l->ident        = p;
    l->ident_pid    = p->pid;
    return p;
}
static void loom_test_ident_drop(struct Proc *p) {
    if (!p) return;
    test_proc_free_drained(p);
}
// M7: the session's ends admit a create, not the DAC. Stamp `principal` as the
// client end with no server end, as SYS_ATTACH_9P stamps an attacher; a DAC table
// moves it with the identity it tests, so the DAC, not M7, decides its legs.
static void loom_admit(u32 principal) {
    p9_client_set_ends(fx_client(), principal, PRINCIPAL_INVALID);
}
// The gid a create T-message carries, or 0xDEADBEEF when the frame is short.
// Layouts: Tmkdir dfid name mode gid; Tsymlink fid name symtgt gid; Tmknod dfid
// name mode major minor gid (9P2000.L).
static u32 loom_wire_create_gid(u8 type, const u8 *req, size_t req_len) {
    size_t off = (size_t)P9_HDR_LEN + 4;
    if (req_len < off + 2) return 0xDEADBEEFu;
    off += 2 + loom_rd_le16(req + off);
    if (type == P9_TSYMLINK) {
        if (req_len < off + 2) return 0xDEADBEEFu;
        off += 2 + loom_rd_le16(req + off);
    } else {
        off += (type == P9_TMKNOD) ? 12 : 4;
    }
    return req_len >= off + 4 ? loom_rd_le32(req + off) : 0xDEADBEEFu;
}

// The mode a Tmkdir / Tmknod carries: the first field after the name.
static u32 loom_wire_create_mode(const u8 *req, size_t req_len) {
    size_t off = (size_t)P9_HDR_LEN + 4;
    if (req_len < off + 2) return 0xDEADBEEFu;
    off += 2 + loom_rd_le16(req + off);
    return req_len >= off + 4 ? loom_rd_le32(req + off) : 0xDEADBEEFu;
}

// The trees of the fids that a mutation names: the directory comes first in each, and behind it
// Trenameat's new directory after the old name, or Tlink's file.
static void loom_wire_trees(u8 type, const u8 *req, size_t req_len) {
    size_t at = (size_t)P9_HDR_LEN;
    g_loom_wire_tree[0] = req_len >= at + 4 ? loom_tree_of(loom_rd_le32(req + at)) : 0;
    at += 4;
    if (type == P9_TRENAMEAT && req_len >= at + 2) at += 2 + loom_rd_le16(req + at);
    g_loom_wire_tree[1] = (type == P9_TRENAMEAT || type == P9_TLINK) && req_len >= at + 4
                              ? loom_tree_of(loom_rd_le32(req + at)) : 0;
}

// A walk of names in a bare tree finds nothing; a clone stands where its source does.
static bool loom_walk_refused(u8 type, const u8 *req, size_t req_len) {
    size_t at = (size_t)P9_HDR_LEN + (type == P9_TWALK ? 8 : 16);
    if (req_len < at + 2) return false;
    u32 from = loom_tree_of(loom_rd_le32(req + P9_HDR_LEN));
    u32 to   = loom_rd_le32(req + P9_HDR_LEN + 4);
    if (loom_rd_le16(req + at) != 0) return from != 0 && (g_loom_bare & (1u << from));
    if (to < LOOM_TREE_FIDS) g_loom_tree[to] = (u8)from;
    return false;
}

static int loom_mut_capture_responder(void *ctx, const u8 *req, size_t req_len,
                                      u8 *resp, size_t cap) {
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(req, req_len, &size, &type, &tag) >= 0) {
        if (type == P9_TMKDIR || type == P9_TMKNOD || type == P9_TSYMLINK ||
            type == P9_TUNLINKAT || type == P9_TRENAMEAT || type == P9_TLINK) {
            loom_wire_trees(type, req, req_len);
            u32 bound = (u32)p9_session_n_bound_fids(&fx_client()->session);
            if (bound > g_loom_mut_fids) g_loom_mut_fids = bound;
        }
        if (type == P9_TWALK || type == P9_TWALKGETATTR) g_loom_walks++;
        if ((type == P9_TWALK || type == P9_TWALKGETATTR) && loom_walk_refused(type, req, req_len)) {
            u32 was = g_rlerror_ecode;
            g_rlerror_ecode = T_E_NOENT;
            int n = rlerror_responder(ctx, req, req_len, resp, cap);
            g_rlerror_ecode = was;
            return n;
        }
        if (type == P9_TMKDIR || type == P9_TMKNOD || type == P9_TSYMLINK ||
            type == P9_TUNLINKAT || type == P9_TRENAMEAT || type == P9_TLINK)
            g_loom_wire_mut++;
        if (type == P9_TMKDIR || type == P9_TMKNOD || type == P9_TSYMLINK)
            g_loom_wire_gid = loom_wire_create_gid(type, req, req_len);
        if (type == P9_TMKDIR || type == P9_TMKNOD)
            g_loom_wire_mode = loom_wire_create_mode(req, req_len);
        if (type == P9_TGETATTR && g_loom_ga_fail)
            return rlerror_responder(ctx, req, req_len, resp, cap);
        if (type == P9_TGETATTR && g_loom_ga_on && req_len >= (size_t)P9_HDR_LEN + 4) {
            int n = canonical_responder(ctx, req, req_len, resp, cap);
            if (n < (int)P9_HDR_LEN + 33) return n;
            u32 of = loom_rd_le32(req + P9_HDR_LEN);
            bool deny = of == g_loom_ga_deny_fid ||
                        (g_loom_ga_deny_tree && loom_tree_of(of) == g_loom_ga_deny_tree);
            resp[P9_HDR_LEN + 8] = P9_QTDIR;                        // qid.type
            loom_wr_le32(resp + P9_HDR_LEN + 21,                    // mode
                         T_S_IFDIR | (deny ? 0700u : g_loom_ga_mode));
            loom_wr_le32(resp + P9_HDR_LEN + 25, deny ? LOOM_GA_OTHER_UID : g_loom_ga_uid);
            loom_wr_le32(resp + P9_HDR_LEN + 29, deny ? LOOM_GA_OTHER_UID : g_loom_ga_gid);
            u64 v = loom_rd_le64(resp + P9_HDR_LEN) & ~g_loom_ga_valid_clear;
            for (int i = 0; i < 8; i++) resp[P9_HDR_LEN + i] = (u8)(v >> (8 * i));
            return n;
        }
        if (type == P9_TMKDIR && req_len >= (size_t)P9_HDR_LEN + 6) {
            u32 nl = loom_rd_le16(req + P9_HDR_LEN + 4);              // name s len
            if (req_len >= (size_t)P9_HDR_LEN + 6 + nl + 4) {
                loom_cap_name(g_loom_mname, &g_loom_mname_len, req + P9_HDR_LEN + 6, nl);
                g_loom_mname_mode = loom_rd_le32(req + P9_HDR_LEN + 6 + nl);  // mode after name
            }
        } else if (type == P9_TSETATTR && req_len >= (size_t)P9_HDR_LEN + 28) {
            g_loom_msetattr_valid = loom_rd_le32(req + P9_HDR_LEN + 4);   // valid u32
            g_loom_msetattr_mode  = loom_rd_le32(req + P9_HDR_LEN + 8);   // mode u32
            g_loom_msetattr_size  = loom_rd_le64(req + P9_HDR_LEN + 20);  // size u64
        } else if (type == P9_TRENAMEAT && req_len >= (size_t)P9_HDR_LEN + 6) {
            u32 onl = loom_rd_le16(req + P9_HDR_LEN + 4);            // oldname s len
            size_t after_old = (size_t)P9_HDR_LEN + 6 + onl;        // -> newdirfid
            if (req_len >= after_old)
                loom_cap_name(g_loom_mname, &g_loom_mname_len, req + P9_HDR_LEN + 6, onl);
            if (req_len >= after_old + 6) {
                u32 nnl = loom_rd_le16(req + after_old + 4);         // newname s len
                if (req_len >= after_old + 6 + nnl)
                    loom_cap_name(g_loom_mname2, &g_loom_mname2_len, req + after_old + 6, nnl);
            }
        }
    }
    return canonical_responder(ctx, req, req_len, resp, cap);
}

// MKDIR end-to-end: the name + mode are read FROM the pinned buffer / the SQE;
// the capture responder proves both reached the wire; the scalar Rmkdir (qid
// dropped at v1.0) -> result 0. Exercises the name-from-buffer mechanism + the
// per-op scalar decode + the RIGHT_WRITE dir gate.
void test_9p_client_loom_mkdir_e2e(void) {
    g_loom_mname_len = 0; g_loom_mname_mode = 0;
    loom_ga_reset();
    loom_ga_dir(0755u, 0x1234u, 0x4321u);   // the creator's own dir (8.5.1 passes), another group
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(), CLIENT_FRAME,
                              loom_mut_capture_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init (mut capture)");
    // Drive the open MANUALLY (not drive_client_open, which would reset the
    // loopback to the canonical responder + clobber the capture): the handshake
    // rides the capture responder, which delegates Tversion/Tattach to canonical.
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_loopback_ops_for(&g_loopback), fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0),
                   0, "handshake");
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_WRITE;          // create requires RIGHT_WRITE on the dir
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register write dir handle");
    struct Proc *who = loom_test_ident(l, 0x1234u, 0x5678u, 0);
    TEST_ASSERT(who != NULL, "bind the creator identity");
    loom_admit(0x1234u);

    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    int hc0 = burrow_handle_count(b);
    const char *nm = "subdir";
    for (u32 i = 0; i < 6; i++) bkva[i] = (u8)nm[i];

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    // MKDIR: handle=0 (dir); region [0,6) = the name; _resv1[1]=mode 0755, _resv1[2]=gid.
    cl_stage_mut(l, 0, LOOM_OP_MKDIR, /*handle=*/0, /*offset=*/0, /*len=*/6,
                 /*bidx=*/0, /*buf_off=*/0, /*mode=*/0755u, /*gid=*/0, /*fid2=*/0,
                 0xD1D0000000000000ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 1, 1, 0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)0, "MKDIR result = 0 (scalar success)");
    TEST_EXPECT_EQ((u64)g_loom_mname_len, (u64)6, "mkdir name length on wire");
    TEST_ASSERT(g_loom_mname[0]=='s' && g_loom_mname[3]=='d' && g_loom_mname[5]=='r',
                "mkdir name bytes read from the pinned buffer");
    TEST_EXPECT_EQ((u64)g_loom_mname_mode, (u64)0755u, "mkdir mode decoded from the SQE");
    TEST_EXPECT_EQ((u64)g_loom_wire_gid, (u64)0x4321u,
                   "SQE gid 0 -> the directory's group on the wire, not the creator's (F-5)");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "op reaped");
    TEST_EXPECT_EQ(burrow_handle_count(b), hc0, "op buffer pin balanced");

    burrow_unref(b);
    loom_unref(l);
    loom_test_ident_drop(who);
    loom_ga_reset();
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// SETATTR end-to-end: the input struct p9_setattr is read FROM the pinned buffer
// (align-safe copy); the capture responder proves valid + mode reached the wire;
// Rsetattr (empty) -> result 0. Exercises the struct-from-buffer input path.
// Scan the CQ ring for the CQE echoing `ud` and return its result. The Loom
// completions land in submit-completion order, NOT submit order: an inline
// reject completes at submit while an async op completes when its reply lands,
// so a mixed batch (reject + async + reject) posts CQEs out of leg order.
// Match by user_data instead of assuming index == leg.
static s32 loom_cqe_result(const struct loom_cqe *cqes,
                           const struct loom_ring_hdr *h, u64 ud) {
    u32 tail = __atomic_load_n(&h->cq_tail, __ATOMIC_ACQUIRE);
    for (u32 i = 0; i < tail && i < 64; i++)
        if (cqes[i].user_data == ud) return cqes[i].result;
    return 0x7FFFFFFF;   // sentinel: not found (never a valid < 0 or == 0 result)
}

void test_9p_client_loom_setattr_e2e(void) {
    g_loom_msetattr_valid = 0; g_loom_msetattr_mode = 0;
    loom_ga_reset();
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(), CLIENT_FRAME,
                              loom_mut_capture_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init (mut capture)");
    // Drive the open MANUALLY (not drive_client_open, which would reset the
    // loopback to the canonical responder + clobber the capture): the handshake
    // rides the capture responder, which delegates Tversion/Tattach to canonical.
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_loopback_ops_for(&g_loopback), fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0),
                   0, "handshake");
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_WRITE;          // setattr mutates metadata -> RIGHT_WRITE
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register write handle");

    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    int hc0 = burrow_handle_count(b);
    struct p9_setattr *sa = (struct p9_setattr *)bkva;

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    // (a) T_WSTAT_SIZE audit F2: a Loom SETATTR carrying an IDENTITY axis
    // (MODE/UID/GID) is REJECTED fail-closed -- the async submit cannot run the
    // owner-only perm_wstat_check the sync path enforces, and a hollow-RIGHT_WRITE
    // O_PATH handle would otherwise chmod/chown any X-reachable file. The chmod
    // must NEVER reach the wire (pre-fix this landed a Tsetattr(MODE=0600)).
    g_loom_msetattr_valid = 0; g_loom_msetattr_mode = 0; g_loom_msetattr_size = 0;
    for (u32 i = 0; i < sizeof(*sa); i++) ((u8 *)sa)[i] = 0;
    sa->valid = P9_SETATTR_MODE; sa->mode = 0600u;
    cl_stage_mut(l, 0, LOOM_OP_SETATTR, /*handle=*/0, /*offset=*/0,
                 /*len=*/(u32)sizeof(struct p9_setattr), /*bidx=*/0, /*buf_off=*/0,
                 0, 0, 0, 0x5E77000000000000ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);
    int n = loom_enter(l, 1, 1, 0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed (chmod)");
    TEST_ASSERT(loom_cqe_result(cqes, h, 0x5E77000000000000ULL) < 0,
                "async chmod rejected fail-closed (F2)");
    TEST_EXPECT_EQ((u64)g_loom_msetattr_valid, (u64)0, "chmod NEVER reached the wire");
    // Drain the CQ so the NEXT leg's min_complete=1 waits for its OWN new CQE
    // (an inline reject + an async op mixed in one un-drained CQ makes a bare
    // min_complete=1 return on a stale entry before the async op lands).
    __atomic_store_n(&h->cq_head, __atomic_load_n(&h->cq_tail, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);

    // (b) SIZE (truncate) on the SAME RIGHT_WRITE (non-O_PATH) handle is the
    // legitimate content mutation -- its authority IS the write-fd -- so it
    // reaches the wire full-width (a >4 GiB value proves the u64 path).
    for (u32 i = 0; i < sizeof(*sa); i++) ((u8 *)sa)[i] = 0;
    sa->valid = P9_SETATTR_SIZE; sa->size = 0x112233445566ull;
    cl_stage_mut(l, 1, LOOM_OP_SETATTR, /*handle=*/0, /*offset=*/0,
                 /*len=*/(u32)sizeof(struct p9_setattr), /*bidx=*/0, /*buf_off=*/0,
                 0, 0, 0, 0x5E77000000000001ULL);
    __atomic_store_n(&h->sq_tail, 2u, __ATOMIC_RELEASE);
    n = loom_enter(l, 1, 1, 0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed (truncate)");
    TEST_EXPECT_EQ((u64)(s64)loom_cqe_result(cqes, h, 0x5E77000000000001ULL), (u64)0,
                   "truncate result = 0 (scalar success)");
    TEST_EXPECT_EQ((u64)g_loom_msetattr_valid, (u64)P9_SETATTR_SIZE, "truncate valid on wire");
    TEST_EXPECT_EQ(g_loom_msetattr_size, 0x112233445566ull, "truncate size is the full u64");
    __atomic_store_n(&h->cq_head, __atomic_load_n(&h->cq_tail, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);

    // (c) T_WSTAT_SIZE audit F1 [P0]: SIZE (truncate) through an O_PATH
    // (CWALKONLY) handle is REJECTED -- the O_PATH handle is born RIGHT_WRITE but
    // perm_check-EXEMPT, so its RIGHT_WRITE is hollow (the async twin of the sync
    // O_PATH truncate bypass). Flag the registered Spoor CWALKONLY + re-submit
    // SIZE; it must be rejected and NEVER reach the wire.
    sp->flag |= CWALKONLY;
    g_loom_msetattr_valid = 0; g_loom_msetattr_size = 0;
    for (u32 i = 0; i < sizeof(*sa); i++) ((u8 *)sa)[i] = 0;
    sa->valid = P9_SETATTR_SIZE; sa->size = 16;
    cl_stage_mut(l, 2, LOOM_OP_SETATTR, /*handle=*/0, /*offset=*/0,
                 /*len=*/(u32)sizeof(struct p9_setattr), /*bidx=*/0, /*buf_off=*/0,
                 0, 0, 0, 0x5E77000000000002ULL);
    __atomic_store_n(&h->sq_tail, 3u, __ATOMIC_RELEASE);
    n = loom_enter(l, 1, 1, 0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed (O_PATH truncate)");
    TEST_ASSERT(loom_cqe_result(cqes, h, 0x5E77000000000002ULL) < 0,
                "truncate via O_PATH handle rejected (F1 P0)");
    TEST_EXPECT_EQ((u64)g_loom_msetattr_valid, (u64)0, "O_PATH truncate NEVER reached the wire");

    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "ops reaped");
    TEST_EXPECT_EQ(burrow_handle_count(b), hc0, "op buffer pin balanced");

    burrow_unref(b);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// RENAMEAT end-to-end: a TWO-FID op. olddir = reg slot 0, newdir = reg slot 1
// (the same Spoor registered twice). The buffer holds oldname ++ newname; the
// split rides _resv1[1]; the second handle index rides _resv1[3]. The capture
// responder proves BOTH names reached the wire; Rrenameat (empty) -> result 0.
// Exercises the second-fid resolve+pin (two I-30 pins) + the two-name split.
void test_9p_client_loom_renameat_e2e(void) {
    g_loom_mname_len = 0; g_loom_mname2_len = 0;
    loom_ga_reset();
    loom_ga_dir(0755u, 0x1234u, 0x5678u);   // both dirs the creator's own (8.5.1)
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(), CLIENT_FRAME,
                              loom_mut_capture_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init (mut capture)");
    // Drive the open MANUALLY (not drive_client_open, which would reset the
    // loopback to the canonical responder + clobber the capture): the handshake
    // rides the capture responder, which delegates Tversion/Tattach to canonical.
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_loopback_ops_for(&g_loopback), fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0),
                   0, "handshake");
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register olddir (slot 0)");
    loom_install_test_handle(l, 1, sp, RIGHT_WRITE);   // newdir (slot 1; same Spoor)
    struct Proc *who = loom_test_ident(l, 0x1234u, 0x5678u, 0);
    TEST_ASSERT(who != NULL, "bind the creator identity");

    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    int hc0 = burrow_handle_count(b);
    bkva[0]='o'; bkva[1]='l'; bkva[2]='d'; bkva[3]='n'; bkva[4]='e'; bkva[5]='w';

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    // RENAMEAT: handle=0 (olddir); region [0,6) = oldname ++ newname; _resv1[1]=3
    // (oldname_len split); _resv1[3]=1 (newdir handle index).
    cl_stage_mut(l, 0, LOOM_OP_RENAMEAT, /*handle=*/0, /*offset=*/0, /*len=*/6,
                 /*bidx=*/0, /*buf_off=*/0, /*oldname_len=*/3, /*r2=*/0, /*fid2=*/1,
                 0xBE77000000000000ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 1, 1, 0);
    TEST_EXPECT_EQ(n, 1, "one SQE consumed");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)0, "RENAMEAT result = 0 (scalar success)");
    TEST_EXPECT_EQ((u64)g_loom_mname_len, (u64)3, "oldname length on wire");
    TEST_ASSERT(g_loom_mname[0]=='o' && g_loom_mname[1]=='l' && g_loom_mname[2]=='d',
                "oldname bytes from the pinned buffer [0,3)");
    TEST_EXPECT_EQ((u64)g_loom_mname2_len, (u64)3, "newname length on wire");
    TEST_ASSERT(g_loom_mname2[0]=='n' && g_loom_mname2[1]=='e' && g_loom_mname2[2]=='w',
                "newname bytes from the pinned buffer [3,6)");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "op reaped");
    TEST_ASSERT(l->inflight_ops == NULL, "both fid pins released at reap");
    TEST_EXPECT_EQ(burrow_handle_count(b), hc0, "op buffer pin balanced");

    burrow_unref(b);
    loom_unref(l);
    loom_test_ident_drop(who);
    loom_ga_reset();
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// =============================================================================
// LOOM.md 8.5.1: the directory-mutation authority. The six child-mutation ops
// run the sync twins' parent W|X perm_check against the creator's LIVE identity
// (l->ident), an SQPOLL ring refuses them, and the create ops' SQE gid resolves
// to one of the creator's own groups. Every refusal is inline and puts NOTHING on
// the wire (g_loom_wire_mut is the server's own count, not the kernel's).
// =============================================================================

// The capture-responder client, opened the way mkdir_e2e opens it; returns the
// root Spoor holding the attach's one ref.
static struct Spoor *loom_mut_open(void) {
    if (p9_loopback_init(&g_loopback, fx_loopback_resp(), CLIENT_FRAME,
                         loom_mut_capture_responder, NULL) != 0) return NULL;
    if (p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                       p9_loopback_ops_for(&g_loopback), fx_recv_buf(),
                       CLIENT_FRAME) != 0) return NULL;
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    if (p9_client_handshake(fx_client(), uname, sizeof(uname), aname,
                            sizeof(aname), 0) != 0) return NULL;
    loom_admit(0x1234u);             // the owner every table starts from
    return dev9p_attach_client(fx_client(), 0);
}

// A second directory Spoor with its own fid (a plain Twalk: no Twalkgetattr, so
// the client never latches cacheable and every stat below is a live Tgetattr).
static struct Spoor *loom_walk_sub(struct Spoor *root, u32 *out_fid) {
    const char *name = "sub";
    struct Spoor *nc = spoor_clone(root);
    if (!nc) return NULL;
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    if (!w || w->nqid != 1) {
        // Unbound, the clone shares root's priv: detach it, never clunk it.
        if (w) walkqid_free(w);
        nc->aux = NULL;
        spoor_unref(nc);
        return NULL;
    }
    walkqid_free(w);
    struct p9_client *cl; u32 fid;
    if (dev9p_client_fid(nc, &cl, &fid) != 0) { spoor_clunk(nc); return NULL; }
    *out_fid = fid;
    return nc;
}

static s32 loom_dm_submit(struct Loom *l, u8 opcode, u32 len, u64 offset,
                          u64 r1, u64 r2, u64 r3);

// The six ops ask the parent's stat before their own submit. On a session whose
// server went, that stat's failure is the server's going too, so each answers what
// an op past the gate answers: device-gone. The control turns the recorded reason
// and nothing else: the same ops then answer -EIO.
void test_9p_client_loom_dirmut_dead_server_reason(void) {
    static const struct { u8 op; u32 len; u64 r1, r3; } ops[6] = {
        { LOOM_OP_MKDIR, 3, 0755u, 0 },     { LOOM_OP_MKNOD, 3, 0010644u, 0 },
        { LOOM_OP_SYMLINK, 6, 3, 0 },       { LOOM_OP_UNLINKAT, 3, 0, 0 },
        { LOOM_OP_RENAMEAT, 6, 3, 1 },      { LOOM_OP_LINK, 3, 0, 1 },
    };
    loom_ga_reset();
    loom_ga_dir(0755u, 0x1234u, 0x5678u);
    struct Spoor *root = loom_mut_open();
    TEST_ASSERT(root != NULL, "capture client + root");
    u32 sub_fid = P9_NOFID;
    struct Spoor *sub = loom_walk_sub(root, &sub_fid);
    TEST_ASSERT(sub != NULL, "a second directory Spoor");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    loom_install_test_handle(l, 0, root, RIGHT_READ | RIGHT_WRITE);
    loom_install_test_handle(l, 1, sub,  RIGHT_READ | RIGHT_WRITE);
    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    for (u32 i = 0; i < 6; i++) bkva[i] = (u8)("abcdef"[i]);
    struct Proc *who = loom_test_ident(l, 0x1234u, 0x5678u, 0);

    s32 live = loom_dm_submit(l, LOOM_OP_UNLINKAT, 3, 0, 0, 0, 0);
    p9_client_mark_devgone(fx_client());
    s32 gone[6], broke[6];
    for (u32 i = 0; i < 6; i++) gone[i] = loom_dm_submit(l, ops[i].op, ops[i].len, 0, ops[i].r1, 0, ops[i].r3);
    // Where the Dev enforces no rwx only the create group's stat is taken.
    struct Dev d9;
    volatile u8 *dst = (volatile u8 *)&d9;
    const u8 *src = (const u8 *)&dev9p;
    for (u64 i = 0; i < sizeof d9; i++) dst[i] = src[i];
    d9.perm_enforced = false;
    struct Dev *real = root->dev;
    root->dev = &d9;
    s32 group = loom_dm_submit(l, LOOM_OP_MKDIR, 3, 0, 0755u, 0, 0);
    root->dev = real;
    fx_client()->devgone = false;
    for (u32 i = 0; i < 6; i++) broke[i] = loom_dm_submit(l, ops[i].op, ops[i].len, 0, ops[i].r1, 0, ops[i].r3);

    u64 left = (u64)l->async_inflight;
    burrow_unref(b);
    loom_unref(l);
    spoor_clunk(sub);
    spoor_clunk(root);
    bool bound = who != NULL;
    loom_test_ident_drop(who);
    loom_ga_reset();
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);

    TEST_ASSERT(bound, "premise: the creator's identity was bound");
    TEST_EXPECT_EQ((u64)(s64)live, 0ull, "control: on the live session the op reaches the wire");
    for (u32 i = 0; i < 6; i++) {
        TEST_EXPECT_EQ((u64)(s64)gone[i], (u64)(s64)(-(s32)T_E_NODEV), "the server went: device-gone");
        TEST_EXPECT_EQ((u64)(s64)broke[i], (u64)(s64)(-(s32)T_E_IO), "control: a broken stream: -EIO");
    }
    TEST_EXPECT_EQ((u64)(s64)group, (u64)(s64)(-(s32)T_E_NODEV), "the create group's stat: device-gone");
    TEST_EXPECT_EQ(left, 0ull, "every op reaped");
}

// Submit ONE mutation SQE at the ring's next slot (handle 0 = the directory; r3 =
// the second handle), wait for it, reap its CQE, and return the result -- so a
// long leg table never fills the CQ and each leg reads exactly its own CQE.
static s32 loom_dm_submit(struct Loom *l, u8 opcode, u32 len, u64 offset,
                          u64 r1, u64 r2, u64 r3) {
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);
    u32 tail = __atomic_load_n(&h->sq_tail, __ATOMIC_ACQUIRE);
    cl_stage_mut(l, tail & h->sq_mask, opcode, /*handle=*/0, offset, len,
                 /*bidx=*/0, /*buf_off=*/0, r1, r2, r3,
                 0x8510000000000000ULL | (u64)tail);
    __atomic_store_n(&h->sq_tail, tail + 1u, __ATOMIC_RELEASE);
    u32 ct = __atomic_load_n(&h->cq_tail, __ATOMIC_ACQUIRE);
    (void)loom_enter(l, 1, 1, 0);
    if (__atomic_load_n(&h->cq_tail, __ATOMIC_ACQUIRE) == ct) return 0x7FFFFFFF;
    s32 r = cqes[ct & h->cq_mask].result;
    __atomic_store_n(&h->cq_head, ct + 1u, __ATOMIC_RELEASE);
    return r;
}

// One op, one identity: expect `want`, and expect the op on the wire iff want == 0.
static void loom_dm_leg(struct Loom *l, u8 opcode, u32 len, u64 offset, u64 r1,
                        u64 r2, u64 r3, s32 want, const char *what) {
    u32 before = g_loom_wire_mut;
    s32 got = loom_dm_submit(l, opcode, len, offset, r1, r2, r3);
    TEST_EXPECT_EQ((u64)(s64)got, (u64)(s64)want, what);
    TEST_EXPECT_EQ((u64)(g_loom_wire_mut - before), (u64)(want == 0 ? 1u : 0u), what);
}

// The six ops' SQE shapes over region "abcdef": a one-name op names "abc"; a
// two-name op splits [0,3) ++ [3,6). gid 0 throughout (the creator's primary).
#define DM_MKDIR(l, w, s)    loom_dm_leg(l, LOOM_OP_MKDIR,    3, 0, 0755u, 0, 0, w, s)
#define DM_MKNOD(l, w, s)    loom_dm_leg(l, LOOM_OP_MKNOD,    3, 0, 0010644u, 0, 0, w, s)
#define DM_SYMLINK(l, w, s)  loom_dm_leg(l, LOOM_OP_SYMLINK,  6, 0, 3, 0, 0, w, s)
#define DM_UNLINKAT(l, w, s) loom_dm_leg(l, LOOM_OP_UNLINKAT, 3, 0, 0, 0, 0, w, s)
#define DM_RENAMEAT(l, w, s) loom_dm_leg(l, LOOM_OP_RENAMEAT, 6, 0, 3, 0, 1, w, s)
#define DM_LINK(l, w, s)     loom_dm_leg(l, LOOM_OP_LINK,     3, 0, 0, 0, 1, w, s)

// The truth table. Directory: 0755 owned by 0x1234:0x5678. Handle 0 = that dir;
// handle 1 = a second dir (RENAMEAT's newdir, LINK's source). Every leg's control
// is the leg beside it: the same op, one identity bit apart.
void test_9p_client_loom_dirmut_dac(void) {
    loom_ga_reset();
    loom_ga_dir(0755u, 0x1234u, 0x5678u);
    struct Spoor *root = loom_mut_open();
    TEST_ASSERT(root != NULL, "capture client + root");
    u32 sub_fid = P9_NOFID;
    struct Spoor *sub = loom_walk_sub(root, &sub_fid);
    TEST_ASSERT(sub != NULL, "a second directory Spoor");
    struct p9_client *root_cl; u32 root_fid = P9_NOFID;
    TEST_ASSERT(dev9p_client_fid(root, &root_cl, &root_fid) == 0 && root_fid != sub_fid,
                "the two directories carry distinct fids");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    // O_PATH-shaped rights: R|W, the hollow RIGHT_WRITE this gate exists for.
    loom_install_test_handle(l, 0, root, RIGHT_READ | RIGHT_WRITE);
    loom_install_test_handle(l, 1, sub,  RIGHT_READ | RIGHT_WRITE);
    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    const char *nm = "abcdef";
    for (u32 i = 0; i < 6; i++) bkva[i] = (u8)nm[i];

    // (1) No identity (a kernel-internal Loom): every op fails closed.
    DM_MKDIR(l, -(s32)T_E_ACCES, "no identity bound -> MKDIR -EACCES, nothing on the wire");

    // (2) A stranger (other bits r-x): each op refused, never on the wire.
    struct Proc *who = loom_test_ident(l, 0x9999u, 0x9999u, 0);
    TEST_ASSERT(who != NULL, "bind a stranger");
    loom_admit(0x9999u);
    DM_MKDIR(l,    -(s32)T_E_ACCES, "stranger MKDIR -> -EACCES");
    DM_MKNOD(l,    -(s32)T_E_ACCES, "stranger MKNOD -> -EACCES");
    DM_SYMLINK(l,  -(s32)T_E_ACCES, "stranger SYMLINK -> -EACCES");
    DM_UNLINKAT(l, -(s32)T_E_ACCES, "stranger UNLINKAT -> -EACCES");
    DM_RENAMEAT(l, -(s32)T_E_ACCES, "stranger RENAMEAT -> -EACCES");
    DM_LINK(l,     -(s32)T_E_ACCES, "stranger LINK -> -EACCES");

    // (3) The owner (owner bits rwx): each op reaches the wire.
    who->principal_id = 0x1234u; who->primary_gid = 0x5678u;
    loom_admit(0x1234u);
    DM_MKDIR(l,    0, "owner MKDIR reaches the wire");
    DM_MKNOD(l,    0, "owner MKNOD reaches the wire");
    DM_SYMLINK(l,  0, "owner SYMLINK reaches the wire");
    DM_UNLINKAT(l, 0, "owner UNLINKAT reaches the wire");
    DM_RENAMEAT(l, 0, "owner RENAMEAT reaches the wire");
    DM_LINK(l,     0, "owner LINK reaches the wire");

    // (4) W and X are both required, owner-first: an owner with rw- is refused
    // even though group/other would not help it (owner bits only).
    loom_ga_dir(0677u, 0x1234u, 0x5678u);
    DM_MKDIR(l, -(s32)T_E_ACCES, "owner without X (rw-) -> -EACCES");
    loom_ga_dir(0577u, 0x1234u, 0x5678u);
    DM_MKDIR(l, -(s32)T_E_ACCES, "owner without W (r-x) -> -EACCES (owner-first)");

    // (5) Group: a member is judged on the group triple.
    who->principal_id = 0x7777u;                     // primary 0x5678 = the dir's group
    loom_admit(0x7777u);
    loom_ga_dir(0755u, 0x1234u, 0x5678u);
    DM_MKDIR(l, -(s32)T_E_ACCES, "group member, group r-x -> -EACCES");
    loom_ga_dir(0775u, 0x1234u, 0x5678u);
    DM_MKDIR(l, 0, "group member, group rwx -> reaches the wire");

    // (6) The DAC override is a capability (I-22), read live: a stranger holding
    // CAP_HOSTOWNER or CAP_DAC_OVERRIDE passes; the same stranger without it does not.
    who->principal_id = 0x9999u; who->primary_gid = 0x9999u;
    loom_admit(0x9999u);
    loom_ga_dir(0755u, 0x1234u, 0x5678u);
    who->caps = CAP_HOSTOWNER;
    DM_MKDIR(l, 0, "stranger + CAP_HOSTOWNER -> reaches the wire");
    who->caps = CAP_DAC_OVERRIDE;
    DM_MKDIR(l, 0, "stranger + CAP_DAC_OVERRIDE -> reaches the wire");
    who->caps = 0;
    DM_MKDIR(l, -(s32)T_E_ACCES, "the same stranger, caps dropped -> -EACCES (read live)");

    // (7) RENAMEAT checks BOTH directories; LINK checks only where the link lands.
    who->principal_id = 0x1234u; who->primary_gid = 0x5678u;
    loom_admit(0x1234u);
    g_loom_ga_deny_fid = sub_fid;
    DM_RENAMEAT(l, -(s32)T_E_ACCES, "RENAMEAT, newdir unwritable -> -EACCES");
    DM_LINK(l, 0, "LINK whose SOURCE sits in an unwritable dir -> reaches the wire");
    g_loom_ga_deny_fid = root_fid;
    DM_RENAMEAT(l, -(s32)T_E_ACCES, "RENAMEAT, olddir unwritable -> -EACCES");
    DM_LINK(l, -(s32)T_E_ACCES, "LINK into an unwritable dir -> -EACCES");
    g_loom_ga_deny_fid = P9_NOFID;

    // (8) No stat, no op: a Tgetattr the server refuses fails closed.
    g_loom_ga_fail = true;
    DM_UNLINKAT(l, -(s32)T_E_IO, "parent stat refused -> -EIO, nothing on the wire");
    g_loom_ga_fail = false;

    // (9) A file held for reading gets a second name from a plain Proc, and none from a
    // confined one, which would open it for writing by that name.
    loom_set_test_rights(l, 1, RIGHT_READ);
    DM_LINK(l, 0, "LINK of a file held for reading -> reaches the wire");
    who->territory = territory_alloc();
    TEST_ASSERT(who->territory != NULL, "territory_alloc");
    proc_confine(who);
    DM_LINK(l, -(s32)T_E_ACCES, "the same from a confined Proc -> -EACCES");
    DM_MKDIR(l, 0, "whose other ops go on");
    loom_set_test_rights(l, 1, RIGHT_READ | RIGHT_WRITE);
    DM_LINK(l, 0, "and with the write right it links");
    sub->flag |= CWALKONLY;
    DM_LINK(l, -(s32)T_E_ACCES, "but not by the write right of an O_PATH handle");
    sub->flag &= ~CWALKONLY;

    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "every op reaped");
    burrow_unref(b);
    loom_unref(l);
    spoor_clunk(sub);
    spoor_clunk(root);
    loom_test_ident_drop(who);
    loom_ga_reset();
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// A directory of the session's as a tree of its own for the mount table: `sub` by another qid.
static struct Spoor *loom_tree(struct Spoor *root, u32 tree) {
    u32 fid = P9_NOFID;
    struct Spoor *c = loom_walk_sub(root, &fid);
    if (!c) return NULL;
    c->qid.type = QTDIR;
    c->qid.path = 9000u + tree;
    if (fid < LOOM_TREE_FIDS) g_loom_tree[fid] = (u8)tree;
    return c;
}

// One op by the owner: its result, and the trees that it named on the wire (0 0 for nothing).
static void loom_tree_leg(struct Loom *l, u8 opcode, u64 second, s32 want, u32 dir, u32 dir2,
                          const char *what) {
    const bool two = opcode == LOOM_OP_SYMLINK || opcode == LOOM_OP_RENAMEAT;
    g_loom_wire_tree[0] = g_loom_wire_tree[1] = 0;
    s32 got = loom_dm_submit(l, opcode, two ? 6 : 3, 0,
                             two ? 3 : opcode == LOOM_OP_MKDIR ? 0755u
                                     : opcode == LOOM_OP_MKNOD ? 0010644u : 0,
                             0, second);
    const u64 saw = (u64)(u32)got  << 32 | g_loom_wire_tree[0] << 8 | g_loom_wire_tree[1];
    const u64 due = (u64)(u32)want << 32 | dir << 8 | dir2;
    if (saw != due) { uart_puts("    opcode "); uart_putdec(opcode); uart_puts("\n"); }
    TEST_EXPECT_EQ(saw, due, what);
}

// A peer Thread that never rests: at every `step`-th look at the table the other of two trees comes
// to the point.
static struct { struct Spoor *pt, *tree[2]; u32 step, looks; } g_restless;
static void loom_restless(struct Territory *t) {
    if (++g_restless.looks % g_restless.step != 0) return;
    (void)mount(t, g_restless.tree[g_restless.looks / g_restless.step & 1u], g_restless.pt, MREPL);
}

// The six ops meet what is mounted on their directory, as the calls by descriptor do (LOOM.md
// 8.5.1). Trees: 1 the registered directory, 2 the second handle (RENAMEAT's newdir, LINK's
// file), 3 and 4 what is mounted. Each leg's control is the same op with one mount less.
void test_9p_client_loom_dirmut_meets_mounts(void) {
    static const u8 ops[6] = { LOOM_OP_MKDIR, LOOM_OP_MKNOD, LOOM_OP_SYMLINK,
                               LOOM_OP_UNLINKAT, LOOM_OP_RENAMEAT, LOOM_OP_LINK };
    loom_ga_reset();
    loom_ga_dir(0755u, 0x1234u, 0x5678u);
    struct Spoor *root = loom_mut_open();
    TEST_ASSERT(root != NULL, "capture client + root");
    struct Spoor *t[5] = { NULL };
    for (u32 i = 1; i < 5; i++) {
        t[i] = loom_tree(root, i);
        TEST_ASSERT(t[i] != NULL, "four directories of the session");
    }
    struct Spoor *rd = devramfs.attach("");
    TEST_ASSERT(rd != NULL, "a directory of another Dev");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    loom_install_test_handle(l, 0, t[1], RIGHT_READ | RIGHT_WRITE);
    loom_install_test_handle(l, 1, t[2], RIGHT_READ | RIGHT_WRITE);
    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    for (u32 i = 0; i < 6; i++) bkva[i] = (u8)("abcdef"[i]);
    struct Proc *who = loom_test_ident(l, 0x1234u, 0x5678u, 0);
    struct Territory *g = who ? territory_alloc() : NULL;
    if (who) who->territory = g;
    TEST_ASSERT(g != NULL, "the creator with a namespace");

    const int held[2] = { t[1]->ref, t[2]->ref };
    const u32 fids = (u32)p9_session_n_bound_fids(&fx_client()->session);
    for (u32 i = 0; i < 6; i++)
        loom_tree_leg(l, ops[i], 1, 0, 1, i < 4 ? 0 : 2, "nothing mounted: the directory itself");

    TEST_EXPECT_EQ(mount(g, t[3], t[1], MREPL), 0, "one tree on the directory");
    for (u32 i = 0; i < 6; i++)
        loom_tree_leg(l, ops[i], 1, 0, 3, i < 4 ? 0 : 2, "one mounted: the op goes into it");
    TEST_EXPECT_EQ(mount(g, t[4], t[2], MREPL), 0, "and one on the second handle's");
    loom_tree_leg(l, LOOM_OP_RENAMEAT, 1, 0, 3, 4, "a rename meets both");
    loom_tree_leg(l, LOOM_OP_LINK, 1, 0, 3, 2, "a link's source is the file that is held");

    // Eight in one ENTER, each behind the one before. A finished one has given its directory back
    // before the next asks for its own.
    g_loom_mut_fids = 0;
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);
    const u32 at = h->sq_tail, done = h->cq_tail;
    for (u32 i = 0; i < 8; i++) {
        const u32 slot = (at + i) & h->sq_mask;
        cl_stage_mut(l, slot, LOOM_OP_MKDIR, 0, 0, 3, 0, 0, 0755u, 0, 0, i);
        if (i < 7) ((struct loom_sqe *)(l->ring_kva + l->sqe_off))[slot].flags = LOOM_SQE_LINK;
    }
    __atomic_store_n(&h->sq_tail, at + 8u, __ATOMIC_RELEASE);
    (void)loom_enter(l, 8, 8, 0);
    TEST_EXPECT_EQ((u64)(h->cq_tail - done), 8ull, "a chain of eight ends");
    for (u32 i = 0; i < 8; i++)
        TEST_EXPECT_EQ((u64)(s64)cqes[(done + i) & h->cq_mask].result, 0ull, "each of the eight is made");
    __atomic_store_n(&h->cq_head, h->cq_tail, __ATOMIC_RELEASE);
    TEST_EXPECT_EQ((u64)g_loom_mut_fids, (u64)fids + 1u, "never more than one directory of their own");

    // The permission is asked of the directory that the op goes into.
    g_loom_ga_deny_tree = 3;
    for (u32 i = 0; i < 6; i++)
        loom_tree_leg(l, ops[i], 1, -(s32)T_E_ACCES, 0, 0, "no right in the mounted tree: refused");
    g_loom_ga_deny_tree = 1;
    for (u32 i = 0; i < 6; i++)
        loom_tree_leg(l, ops[i], 1, 0, 3, i < 4 ? 0 : i == 4 ? 4 : 2, "none in the covered one: no matter");
    g_loom_ga_deny_tree = 0;
    TEST_EXPECT_EQ(unmount(g, t[2]), 0, "the second handle's is taken away");
    TEST_EXPECT_EQ(unmount(g, t[1]), 0, "and the first's");
    loom_tree_leg(l, LOOM_OP_MKDIR, 1, 0, 1, 0, "the directory itself again");

    // A union of 3 and 4, where 4 takes creates.
    TEST_EXPECT_EQ(mount(g, t[3], t[1], MREPL), 0, "a union's first member");
    TEST_EXPECT_EQ(mount(g, t[4], t[1], MAFTER | MCREATE), 0, "and its second");
    loom_tree_leg(l, LOOM_OP_MKDIR, 1, 0, 4, 0, "a new name goes where creates go");
    loom_tree_leg(l, LOOM_OP_LINK, 1, 0, 4, 2, "a link too");
    loom_tree_leg(l, LOOM_OP_UNLINKAT, 1, 0, 3, 0, "both have the name: the first loses it");
    g_loom_bare = 1u << 3;
    loom_tree_leg(l, LOOM_OP_UNLINKAT, 1, 0, 4, 0, "the second alone has it: the second loses it");
    loom_tree_leg(l, LOOM_OP_RENAMEAT, 0, 0, 4, 4, "a rename in the union stays in the member that has it");
    loom_tree_leg(l, LOOM_OP_RENAMEAT, 1, 0, 4, 2, "and one out of it takes it from there");
    g_loom_bare = 1u << 3 | 1u << 4;
    loom_tree_leg(l, LOOM_OP_UNLINKAT, 1, -(s32)T_E_NOENT, 0, 0, "neither has it: ENOENT");
    g_loom_bare = 0;
    TEST_EXPECT_EQ(unmount(g, t[1]), 0, "one member goes");
    TEST_EXPECT_EQ(unmount(g, t[1]), 0, "and the other");

    // Beside a peer that changes the point all the time a rename ends: done in one of the two
    // trees, or, where the peer keeps step, EBUSY with nothing sent.
    u32 gave_up = 0, odd = 0;
    g_restless.pt = t[1]; g_restless.tree[0] = t[3]; g_restless.tree[1] = t[4];
    for (g_restless.step = 1; g_restless.step <= 6; g_restless.step++) {
        g_restless.looks = 0;
        g_loom_wire_tree[0] = 0;
        mount_look_hook_for_test(g, loom_restless);
        s32 got = loom_dm_submit(l, LOOM_OP_RENAMEAT, 6, 0, 3, 0, 1);
        mount_look_hook_for_test(NULL, NULL);
        const u32 in = g_loom_wire_tree[0];
        if (got == -(s32)T_E_BUSY && in == 0) gave_up++;
        else if (got != 0 || (in != 3 && in != 4)) odd++;
    }
    TEST_EXPECT_EQ((u64)odd, 0ull, "a restless peer: a rename is done in one tree or gives up");
    TEST_ASSERT(gave_up > 0, "in step with it a rename answers EBUSY");
    TEST_EXPECT_EQ(unmount(g, t[1]), 0, "the peer's last tree goes");
    TEST_EXPECT_EQ((u64)p9_session_n_bound_fids(&fx_client()->session), (u64)fids, "no op left a fid");
    TEST_EXPECT_EQ((u64)t[1]->ref, (u64)held[0], "the registered directory's references are what they were");
    TEST_EXPECT_EQ((u64)t[2]->ref, (u64)held[1], "and the second handle's");

    TEST_EXPECT_EQ(mount(g, rd, t[1], MREPL), 0, "another Dev's directory on it");
    loom_tree_leg(l, LOOM_OP_MKDIR, 1, -(s32)T_E_OPNOTSUPP, 0, 0, "the ring cannot do it there");
    loom_tree_leg(l, LOOM_OP_RENAMEAT, 1, -(s32)T_E_XDEV, 0, 0, "and a rename has two devices");

    TEST_EXPECT_EQ((u64)l->async_inflight, 0ull, "every op reaped");
    burrow_unref(b);
    loom_unref(l);
    loom_test_ident_drop(who);
    spoor_clunk(rd);
    for (u32 i = 1; i < 5; i++) spoor_clunk(t[i]);
    spoor_clunk(root);
    loom_ga_reset();
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// An SQPOLL ring refuses the six ops (-EOPNOTSUPP): its kthread submits, and the
// parent stat may be a wire RPC a hung server never answers -- the kthread would
// then never reach its stop flag and loom_free's join would hang the owner's
// exit. The identity is the creator's own and the dir its own 0755 dir, so the
// refusal is the ring's mode, not the DAC. Something is mounted on the dir, and no
// walk comes: the thread does not resolve either.
void test_9p_client_loom_dirmut_sqpoll(void) {
    loom_ga_reset();
    loom_ga_dir(0755u, 0x1234u, 0x5678u);
    struct Spoor *root = loom_mut_open();
    TEST_ASSERT(root != NULL, "capture client + root");
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->principal_id = 0x1234u; p->primary_gid = 0x5678u; p->caps = 0;
    struct Spoor *tree = loom_tree(root, 3);
    p->territory = territory_alloc();
    TEST_ASSERT(tree != NULL && p->territory != NULL && mount(p->territory, tree, root, MREPL) == 0,
                "a tree is mounted on the directory");

    struct loom_params kp;
    hidx_t fd = -1;
    TEST_EXPECT_EQ(sys_loom_setup_for_proc(p, 8, LOOM_SETUP_SQPOLL, &kp, &fd), 0,
                   "SQPOLL setup");
    struct Handle hh;
    TEST_ASSERT(handle_get(p, fd, &hh) == 0, "handle_get(loom fd)");
    struct Loom *l = (struct Loom *)hh.obj;
    TEST_ASSERT(l->sqpoll != NULL, "SQPOLL kthread spawned");
    TEST_ASSERT(l->ident == p && l->ident_pid == p->pid,
                "setup bound the creator as the 8.5.1 identity");
    loom_install_test_handle(l, 0, root, RIGHT_READ | RIGHT_WRITE);
    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    bkva[0] = 'a'; bkva[1] = 'b'; bkva[2] = 'c';

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);
    cl_stage_mut(l, 0, LOOM_OP_MKDIR, 0, 0, /*len=*/3, /*bidx=*/0, 0, 0755u, 0, 0,
                 0x5A00000000000001ULL);
    const u32 walks = g_loom_walks;
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);
    TEST_EXPECT_EQ(sys_loom_enter_for_proc(p, fd, 0, 0, 0), 0,
                   "ENTER on SQPOLL only wakes the kthread");
    bool posted = false;
    for (u32 round = 0; round < 100000u; round++) {
        if (__atomic_load_n(&h->cq_tail, __ATOMIC_ACQUIRE) >= 1u) { posted = true; break; }
        sched();
    }
    TEST_ASSERT(posted, "the kthread posted the MKDIR's CQE");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)(s64)(-(s32)T_E_OPNOTSUPP),
                   "SQPOLL MKDIR -> -EOPNOTSUPP");
    TEST_EXPECT_EQ((u64)g_loom_wire_mut, (u64)0, "nothing reached the wire");
    TEST_EXPECT_EQ((u64)(g_loom_walks - walks), 0ull, "and the poll thread asked no server");

    handle_put(&hh);
    burrow_unref(b);
    test_proc_free_drained(p);                                    // last handle -> loom_free joins
    spoor_clunk(tree);
    spoor_clunk(root);
    loom_ga_reset();
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// The create ops' SQE gid: 0 is the directory's group (IDENTITY-DESIGN 3.5 F-5),
// which here is neither the creator's primary group (0x5678) nor its
// supplementary one; any other value must be a group the creator is in unless it
// holds chown-any authority (CAP_HOSTOWNER or CAP_CHOWN) -- perm_wstat_check's
// chgrp rule applied at birth. The wire gid is the RESOLVED one. MKDIR/SYMLINK
// carry it in _resv1[2], MKNOD in `offset`.
void test_9p_client_loom_create_gid(void) {
    loom_ga_reset();
    loom_ga_dir(0755u, 0x1234u, 0x6789u);
    struct Spoor *root = loom_mut_open();
    TEST_ASSERT(root != NULL, "capture client + root");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    loom_install_test_handle(l, 0, root, RIGHT_READ | RIGHT_WRITE);
    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    const char *nm = "abcdef";
    for (u32 i = 0; i < 6; i++) bkva[i] = (u8)nm[i];
    struct Proc *who = loom_test_ident(l, 0x1234u, 0x5678u, 0);
    TEST_ASSERT(who != NULL, "bind the creator");
    who->supp_gids[0] = 0x4444u;
    who->supp_gid_count = 1;

    // MKDIR (gid in _resv1[2]).
    TEST_EXPECT_EQ((u64)loom_dm_submit(l, LOOM_OP_MKDIR, 3, 0, 0755u, 0, 0), (u64)0, "gid 0");
    TEST_EXPECT_EQ((u64)g_loom_wire_gid, (u64)0x6789u, "gid 0 -> the directory's group on the wire");
    g_loom_ga_gid = 0x678Au;                         // the control: the directory's group moves
    TEST_EXPECT_EQ((u64)loom_dm_submit(l, LOOM_OP_MKDIR, 3, 0, 0755u, 0, 0), (u64)0,
                   "gid 0, another group");
    TEST_EXPECT_EQ((u64)g_loom_wire_gid, (u64)0x678Au, "and the wire gid follows it");
    g_loom_ga_valid_clear = P9_GETATTR_GID;          // a stat that names no group
    TEST_EXPECT_EQ((u64)loom_dm_submit(l, LOOM_OP_MKDIR, 3, 0, 0755u, 0, 0), (u64)0,
                   "gid 0, no group reported");
    g_loom_ga_valid_clear = 0;
    g_loom_ga_gid = 0x6789u;
    TEST_EXPECT_EQ((u64)g_loom_wire_gid, (u64)GID_INVALID, "passes none on");
    TEST_EXPECT_EQ((u64)loom_dm_submit(l, LOOM_OP_MKDIR, 3, 0, 0755u, 0x4444u, 0), (u64)0,
                   "a supplementary group");
    TEST_EXPECT_EQ((u64)g_loom_wire_gid, (u64)0x4444u, "the supplementary group on the wire");
    g_loom_wire_gid = 0xDEADBEEFu;
    loom_dm_leg(l, LOOM_OP_MKDIR, 3, 0, 0755u, 0x3333u, 0, -(s32)T_E_ACCES,
                "MKDIR into a group the creator is not in -> -EACCES");
    TEST_EXPECT_EQ((u64)g_loom_wire_gid, (u64)0xDEADBEEFu, "no create carried the refused gid");
    loom_dm_leg(l, LOOM_OP_MKDIR, 3, 0, 0755u, 0x100005678ull, 0, -(s32)T_E_INVAL,
                "a gid wider than u32 -> -EINVAL (never truncated onto the wire)");
    who->caps = CAP_CHOWN;
    TEST_EXPECT_EQ((u64)loom_dm_submit(l, LOOM_OP_MKDIR, 3, 0, 0755u, 0x3333u, 0), (u64)0,
                   "CAP_CHOWN: any group");
    TEST_EXPECT_EQ((u64)g_loom_wire_gid, (u64)0x3333u, "the chosen group on the wire");
    who->caps = CAP_HOSTOWNER;
    TEST_EXPECT_EQ((u64)loom_dm_submit(l, LOOM_OP_MKDIR, 3, 0, 0755u, 0x3434u, 0), (u64)0,
                   "CAP_HOSTOWNER: any group");
    TEST_EXPECT_EQ((u64)g_loom_wire_gid, (u64)0x3434u, "the chosen group on the wire");
    who->caps = 0;

    // SYMLINK (gid in _resv1[2]; _resv1[1] is the name split).
    TEST_EXPECT_EQ((u64)loom_dm_submit(l, LOOM_OP_SYMLINK, 6, 0, 3, 0, 0), (u64)0, "SYMLINK gid 0");
    TEST_EXPECT_EQ((u64)g_loom_wire_gid, (u64)0x6789u, "SYMLINK: the directory's group on the wire");
    loom_dm_leg(l, LOOM_OP_SYMLINK, 6, 0, 3, 0x3333u, 0, -(s32)T_E_ACCES,
                "SYMLINK into a foreign group -> -EACCES");

    // MKNOD (gid in `offset`; _resv1[1..3] are mode/major/minor).
    TEST_EXPECT_EQ((u64)loom_dm_submit(l, LOOM_OP_MKNOD, 3, 0, 0010644u, 0, 0), (u64)0,
                   "MKNOD gid 0");
    TEST_EXPECT_EQ((u64)g_loom_wire_gid, (u64)0x6789u, "MKNOD: the directory's group on the wire");
    TEST_EXPECT_EQ((u64)loom_dm_submit(l, LOOM_OP_MKNOD, 3, 0x4444u, 0010644u, 0, 0), (u64)0,
                   "MKNOD into a supplementary group");
    TEST_EXPECT_EQ((u64)g_loom_wire_gid, (u64)0x4444u, "MKNOD: the supplementary group on the wire");
    loom_dm_leg(l, LOOM_OP_MKNOD, 3, 0x3333u, 0010644u, 0, 0, -(s32)T_E_ACCES,
                "MKNOD into a foreign group -> -EACCES");

    // The create mode: rwx only, as the sync create sends it. The 0755 legs are
    // the control one variable away -- a plain mode crosses unchanged. M8's
    // umask and bound are set aside (mask 0, a 0777 parent), so these legs pin
    // only the rwx-only rule; loom_create_mode pins M8.
    (void)proc_umask_exchange(who, 0);
    loom_ga_dir(0777u, 0x1234u, 0x5678u);
    TEST_EXPECT_EQ((u64)loom_dm_submit(l, LOOM_OP_MKDIR, 3, 0, 0755u, 0, 0), (u64)0, "MKDIR 0755");
    TEST_EXPECT_EQ((u64)g_loom_wire_mode, (u64)0755u, "MKDIR: a plain mode crosses unchanged");
    TEST_EXPECT_EQ((u64)loom_dm_submit(l, LOOM_OP_MKDIR, 3, 0, 07777u, 0, 0), (u64)0, "MKDIR 07777");
    TEST_EXPECT_EQ((u64)g_loom_wire_mode, (u64)0777u,
                   "MKDIR: setuid/setgid/sticky never reach the wire");
    TEST_EXPECT_EQ((u64)loom_dm_submit(l, LOOM_OP_MKDIR, 3, 0, 0x10000000ull | 0755u, 0, 0), (u64)0,
                   "MKDIR with high garbage");
    TEST_EXPECT_EQ((u64)g_loom_wire_mode, (u64)0755u, "MKDIR: bits past 0777 never reach the wire");
    TEST_EXPECT_EQ((u64)loom_dm_submit(l, LOOM_OP_MKNOD, 3, 0, 0010755u, 0, 0), (u64)0, "MKNOD 0755");
    TEST_EXPECT_EQ((u64)g_loom_wire_mode, (u64)0010755u, "MKNOD: the type + a plain mode cross");
    TEST_EXPECT_EQ((u64)loom_dm_submit(l, LOOM_OP_MKNOD, 3, 0, 0016755u, 0, 0), (u64)0, "MKNOD 06755");
    TEST_EXPECT_EQ((u64)g_loom_wire_mode, (u64)0010755u,
                   "MKNOD: the type survives, setuid/setgid/sticky do not");

    burrow_unref(b);
    loom_unref(l);
    spoor_clunk(root);
    loom_test_ident_drop(who);
    loom_ga_reset();
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// One GETATTR on handle 0 into buffer 0 at `off`; returns the CQE result.
static s32 loom_ga_submit(struct Loom *l, u64 off) {
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);
    u32 tail = __atomic_load_n(&h->sq_tail, __ATOMIC_ACQUIRE);
    cl_stage_rw(l, tail & h->sq_mask, LOOM_OP_GETATTR, /*handle=*/0, P9_GETATTR_BASIC,
                (u32)sizeof(struct p9_attr), /*bidx=*/0, off, 0x6A77000000000000ULL | tail);
    __atomic_store_n(&h->sq_tail, tail + 1u, __ATOMIC_RELEASE);
    u32 ct = __atomic_load_n(&h->cq_tail, __ATOMIC_ACQUIRE);
    (void)loom_enter(l, 1, 1, 0);
    if (__atomic_load_n(&h->cq_tail, __ATOMIC_ACQUIRE) == ct) return 0x7FFFFFFF;
    s32 r = cqes[ct & h->cq_mask].result;
    __atomic_store_n(&h->cq_head, ct + 1u, __ATOMIC_RELEASE);
    return r;
}

// The identity cape (IDENTITY-DESIGN 3.2) on the Loom surface. The directory is
// the operator's failing case: a private 0700 one owned by a HOST's ids (501:20,
// a Mac's). Uncaped, it refuses the guest creator and GETATTR reports the host's
// owner; caped, the parent check reads the caped stat, a create sends P9_NOGID
// and refuses a named group (a chgrp, which the cape refuses), and GETATTR hands
// userspace the caped owner, marked valid even when the server left it out.
void test_9p_client_loom_cape(void) {
    for (int caped = 0; caped <= 1; caped++) {
        loom_ga_reset();
        loom_ga_dir(0700u, 501u, 20u);
        struct Spoor *root = loom_mut_open();
        TEST_ASSERT(root != NULL, "capture client + root");
        if (caped) p9_client_set_cape(fx_client(), 0x1234u, 0x5678u);   // before any stat
        struct Loom *l = loom_create(8, 16, false);
        TEST_ASSERT(l != NULL, "loom_create");
        loom_install_test_handle(l, 0, root, RIGHT_READ | RIGHT_WRITE);
        struct Burrow *b; u8 *bkva;
        loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
        const char *nm = "abcdef";
        for (u32 i = 0; i < 6; i++) bkva[i] = (u8)nm[i];
        struct Proc *who = loom_test_ident(l, 0x1234u, 0x5678u, 0);
        TEST_ASSERT(who != NULL, "bind the creator (the mounter)");
        struct p9_attr *a = (struct p9_attr *)(bkva + 512);

        if (!caped) {
            DM_MKDIR(l, -(s32)T_E_ACCES, "uncaped: a host-owned 0700 dir refuses the guest");
            TEST_EXPECT_EQ((u64)loom_ga_submit(l, 512), (u64)sizeof(struct p9_attr),
                           "uncaped GETATTR");
            TEST_EXPECT_EQ((u64)a->uid, (u64)501u, "uncaped GETATTR: the host's uid");
            TEST_EXPECT_EQ((u64)a->gid, (u64)20u, "uncaped GETATTR: the host's gid");
        } else {
            DM_MKDIR(l, 0, "caped: the mounter owns the dir");
            TEST_EXPECT_EQ((u64)g_loom_wire_gid, (u64)P9_NOGID,
                           "caped MKDIR: the server keeps its own group");
            g_loom_wire_gid = 0xDEADBEEFu;
            loom_dm_leg(l, LOOM_OP_MKDIR, 3, 0, 0755u, 0x5678u, 0, -(s32)T_E_ACCES,
                        "caped: naming a group, even the primary, is a refused chgrp");
            TEST_EXPECT_EQ((u64)g_loom_wire_gid, (u64)0xDEADBEEFu, "no create carried it");
            DM_SYMLINK(l, 0, "caped SYMLINK");
            TEST_EXPECT_EQ((u64)g_loom_wire_gid, (u64)P9_NOGID, "caped SYMLINK: gid (u32)-1");
            DM_MKNOD(l, 0, "caped MKNOD");
            TEST_EXPECT_EQ((u64)g_loom_wire_gid, (u64)P9_NOGID, "caped MKNOD: gid (u32)-1");
            DM_UNLINKAT(l, 0, "caped UNLINKAT: the owner's W|X");

            g_loom_ga_valid_clear = P9_GETATTR_UID | P9_GETATTR_GID;
            TEST_EXPECT_EQ((u64)loom_ga_submit(l, 512), (u64)sizeof(struct p9_attr),
                           "caped GETATTR");
            g_loom_ga_valid_clear = 0;
            TEST_EXPECT_EQ((u64)a->uid, (u64)0x1234u, "caped GETATTR: the mounter's uid");
            TEST_EXPECT_EQ((u64)a->gid, (u64)0x5678u, "caped GETATTR: the mounter's gid");
            TEST_EXPECT_EQ((u64)(a->valid & (P9_GETATTR_UID | P9_GETATTR_GID)),
                           (u64)(P9_GETATTR_UID | P9_GETATTR_GID),
                           "caped GETATTR: the owner marked valid though the server left it out");
            TEST_EXPECT_EQ((u64)a->mode, (u64)(T_S_IFDIR | 0700u), "caped GETATTR: the server's mode");
        }

        burrow_unref(b);
        loom_unref(l);
        spoor_clunk(root);
        loom_test_ident_drop(who);
        loom_ga_reset();
        p9_client_destroy(fx_client());
        p9_loopback_destroy(&g_loopback);
    }
}

// LOOM.md 8.5.1 (audit F1): a mutation op's names get the sync twins' component
// rule -- 1..255 bytes, no '/' or NUL, not "." or ".." -- checked on the kernel
// copy the wire carries, before any stat. SYMLINK's TARGET is a path and may
// hold '/'. Every op's refusals sit beside the same op on a clean name.
static void loom_nm_leg(struct Loom *l, u8 *bkva, u8 opcode, const char *region,
                        u32 len, u64 r1, u64 r3, s32 want, const char *what) {
    for (u32 i = 0; i < len; i++) bkva[i] = (u8)region[i];
    loom_dm_leg(l, opcode, len, 0, r1, 0, r3, want, what);
}
#define NM(op, nm, len, r1, r3, want) \
    loom_nm_leg(l, bkva, LOOM_OP_##op, nm, len, r1, r3, want, #op " " #nm " -> " #want)

void test_9p_client_loom_dirmut_names(void) {
    loom_ga_reset();
    loom_ga_dir(0755u, 0x1234u, 0x5678u);
    struct Spoor *root = loom_mut_open();
    TEST_ASSERT(root != NULL, "capture client + root");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    loom_install_test_handle(l, 0, root, RIGHT_READ | RIGHT_WRITE);
    loom_install_test_handle(l, 1, root, RIGHT_READ | RIGHT_WRITE);
    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    struct Proc *who = loom_test_ident(l, 0x1234u, 0x5678u, 0);
    TEST_ASSERT(who != NULL, "bind the owner");
    const s32 INVAL = -(s32)T_E_INVAL;
    const s32 ACCES = -(s32)T_E_ACCES;

    NM(MKDIR,    "a/b",  3, 0755u,    0, INVAL);
    NM(MKDIR,    ".",    1, 0755u,    0, INVAL);
    NM(MKDIR,    "..",   2, 0755u,    0, INVAL);
    NM(MKDIR,    "a\0b", 3, 0755u,    0, INVAL);
    NM(MKDIR,    "abc",  3, 0755u,    0, 0);
    NM(MKNOD,    "a/b",  3, 0010644u, 0, INVAL);
    NM(MKNOD,    "..",   2, 0010644u, 0, INVAL);
    NM(MKNOD,    "abc",  3, 0010644u, 0, 0);
    NM(UNLINKAT, "a/b",  3, 0,        0, INVAL);
    NM(UNLINKAT, ".",    1, 0,        0, INVAL);
    NM(UNLINKAT, "..",   2, 0,        0, INVAL);
    NM(UNLINKAT, "a\0b", 3, 0,        0, INVAL);
    NM(UNLINKAT, "abc",  3, 0,        0, 0);
    NM(LINK,     "a/b",  3, 0,        1, INVAL);
    NM(LINK,     "..",   2, 0,        1, INVAL);
    NM(LINK,     "abc",  3, 0,        1, 0);
    // Two-name ops split at r1: SYMLINK's name, then its target (a path).
    NM(SYMLINK,  "a/bt",     4, 3, 0, INVAL);
    NM(SYMLINK,  "..t",      3, 2, 0, INVAL);
    NM(SYMLINK,  "ok../x/y", 8, 2, 0, 0);
    NM(RENAMEAT, "..b",      3, 2, 1, INVAL);
    NM(RENAMEAT, "ax/y",     4, 1, 1, INVAL);
    NM(RENAMEAT, "a.",       2, 1, 1, INVAL);
    NM(RENAMEAT, "ab",       2, 1, 1, 0);
    // The length bound: 256 bytes is one past SYS_WALK_OPEN_NAME_MAX.
    for (u32 i = 0; i < 256; i++) bkva[i] = (u8)'x';
    loom_dm_leg(l, LOOM_OP_MKDIR, 256, 0, 0755u, 0, 0, INVAL, "MKDIR a 256-byte name -> INVAL");
    loom_dm_leg(l, LOOM_OP_MKDIR, 255, 0, 0755u, 0, 0, 0,     "MKDIR a 255-byte name -> 0");
    // The two-name spans: RENAMEAT copies both names (up to 2 x 255 bytes), SYMLINK
    // only its name -- the target is a path and stays in the buffer.
    for (u32 i = 0; i < 511; i++) bkva[i] = (u8)'x';
    loom_dm_leg(l, LOOM_OP_RENAMEAT, 510, 0, 255, 0, 1, 0,     "RENAMEAT two 255-byte names -> 0");
    loom_dm_leg(l, LOOM_OP_RENAMEAT, 511, 0, 255, 0, 1, INVAL, "RENAMEAT a 256-byte new name -> INVAL");
    loom_dm_leg(l, LOOM_OP_SYMLINK,  300, 0, 255, 0, 0, 0,     "SYMLINK a 255-byte name, 45-byte target -> 0");
    loom_dm_leg(l, LOOM_OP_SYMLINK,  300, 0, 256, 0, 0, INVAL, "SYMLINK a 256-byte name -> INVAL");
    // The name is judged before the identity: with no creator bound, a bad name
    // is still -EINVAL, and the clean one is the -EACCES the gate answers.
    l->ident = NULL;
    NM(MKDIR,    "a/b",  3, 0755u,    0, INVAL);
    NM(MKDIR,    "abc",  3, 0755u,    0, ACCES);
    l->ident = who;

    burrow_unref(b);
    loom_unref(l);
    spoor_clunk(root);
    loom_test_ident_drop(who);
    loom_ga_reset();
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}
#undef NM

// M7 (IDENTITY-DESIGN 9.7; LOOM.md 8.5.1): MKDIR, MKNOD and SYMLINK are
// admitted only to a principal at one of the session's two ends, before the
// parent's stat, whether or not the Dev enforces rwx and whatever the creator's
// DAC override. The creator owns its 0755 directory, so the DAC admits every
// leg and only M7 can refuse; each refusal sits beside an admitted control one
// variable away. UNLINKAT, RENAMEAT and LINK make no new file and are untouched.
void test_9p_client_loom_create_session_ends(void) {
    loom_ga_reset();
    loom_ga_dir(0755u, 0x1234u, 0x5678u);
    struct Spoor *root = loom_mut_open();
    TEST_ASSERT(root != NULL, "capture client + root");
    u32 sub_fid = P9_NOFID;
    struct Spoor *sub = loom_walk_sub(root, &sub_fid);
    TEST_ASSERT(sub != NULL, "a second directory Spoor");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    loom_install_test_handle(l, 0, root, RIGHT_READ | RIGHT_WRITE);
    loom_install_test_handle(l, 1, sub,  RIGHT_READ | RIGHT_WRITE);
    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    const char *nm = "abcdef";
    for (u32 i = 0; i < 6; i++) bkva[i] = (u8)nm[i];
    struct Proc *who = loom_test_ident(l, 0x1234u, 0x5678u, 0);
    TEST_ASSERT(who != NULL, "bind the owner");

    // (1) The creator is the client end: every create reaches the wire.
    loom_admit(0x1234u);
    DM_MKDIR(l,   0, "client end: MKDIR reaches the wire");
    DM_MKNOD(l,   0, "client end: MKNOD reaches the wire");
    DM_SYMLINK(l, 0, "client end: SYMLINK reaches the wire");

    // (2) At neither end: each create refuses with nothing on the wire, and the
    // three mutations that make no new file still reach it.
    p9_client_set_ends(fx_client(), 0x2222u, 0x3333u);
    DM_MKDIR(l,    -(s32)T_E_ACCES, "neither end: MKDIR -EACCES");
    DM_MKNOD(l,    -(s32)T_E_ACCES, "neither end: MKNOD -EACCES");
    DM_SYMLINK(l,  -(s32)T_E_ACCES, "neither end: SYMLINK -EACCES");
    DM_UNLINKAT(l, 0, "neither end: UNLINKAT is not a create");
    DM_RENAMEAT(l, 0, "neither end: RENAMEAT is not a create");
    DM_LINK(l,     0, "neither end: LINK makes no new file");

    // (3) The server end admits, as the client end does.
    p9_client_set_ends(fx_client(), 0x2222u, 0x1234u);
    DM_MKDIR(l, 0, "server end: MKDIR reaches the wire");

    // (4) The DAC override is not an end.
    p9_client_set_ends(fx_client(), 0x2222u, 0x3333u);
    who->caps = CAP_DAC_OVERRIDE;
    DM_MKDIR(l, -(s32)T_E_ACCES, "CAP_DAC_OVERRIDE at neither end: -EACCES");

    // (4b) It is admitted where both ends are the system, as the host owner is, and
    // only there. No other right is, though the parent's mode lets this creator write.
    p9_client_set_ends(fx_client(), PRINCIPAL_SYSTEM, PRINCIPAL_SYSTEM);
    DM_MKDIR(l,   0, "DAC override, both ends the system: MKDIR reaches the wire");
    DM_MKNOD(l,   0, "DAC override, both ends the system: MKNOD reaches the wire");
    DM_SYMLINK(l, 0, "DAC override, both ends the system: SYMLINK reaches the wire");
    who->caps = CAP_HOSTOWNER;
    DM_MKDIR(l,   0, "host owner, both ends the system: MKDIR reaches the wire");
    who->caps = CAP_CHOWN | CAP_KILL | CAP_POST_SERVICE | CAP_POWER;
    DM_MKDIR(l, -(s32)T_E_ACCES, "imperium's other rights, both ends the system: -EACCES");
    p9_client_set_ends(fx_client(), PRINCIPAL_SYSTEM, 0x3333u);
    who->caps = CAP_DAC_OVERRIDE;
    DM_MKDIR(l, -(s32)T_E_ACCES, "DAC override, a home's session: -EACCES");
    who->caps = 0;

    // (5) A session never stamped admits no create; and PRINCIPAL_INVALID never
    // matches an end, even an unstamped one, under a parent the DAC opens to all.
    p9_client_set_ends(fx_client(), PRINCIPAL_INVALID, PRINCIPAL_INVALID);
    DM_MKDIR(l, -(s32)T_E_ACCES, "unstamped session: -EACCES");
    loom_ga_dir(0777u, 0x1234u, 0x5678u);
    who->principal_id = PRINCIPAL_INVALID;
    DM_MKDIR(l, -(s32)T_E_ACCES, "a PRINCIPAL_INVALID creator matches no end");
    who->principal_id = 0x1234u;
    loom_ga_dir(0755u, 0x1234u, 0x5678u);

    // (6) Decided where the Dev enforces no rwx too, where no stat is taken: a
    // copy of dev9p with perm_enforced false (a byte loop, not a struct copy: the
    // kernel has no memcpy), its refusal beside its control. Each answer is read
    // before root's Dev is restored and asserted only after (TEST_EXPECT_EQ
    // returns).
    struct Dev d9;
    volatile u8 *dst = (volatile u8 *)&d9;
    const u8 *src = (const u8 *)&dev9p;
    for (u64 i = 0; i < sizeof d9; i++) dst[i] = src[i];
    d9.perm_enforced = false;
    struct Dev *real = root->dev;
    root->dev = &d9;
    p9_client_set_ends(fx_client(), 0x2222u, 0x3333u);
    u32 w0 = g_loom_wire_mut;
    s32 refused = loom_dm_submit(l, LOOM_OP_MKDIR, 3, 0, 0755u, 0, 0);
    u32 w1 = g_loom_wire_mut;
    loom_admit(0x1234u);
    s32 admitted = loom_dm_submit(l, LOOM_OP_MKDIR, 3, 0, 0755u, 0, 0);
    u32 w2 = g_loom_wire_mut;
    root->dev = real;
    TEST_EXPECT_EQ((u64)(s64)refused, (u64)(s64)(-(s32)T_E_ACCES),
                   "no rwx enforcement, neither end: MKDIR -EACCES");
    TEST_EXPECT_EQ((u64)(w1 - w0), 0ull, "no rwx enforcement: the refusal sent nothing");
    TEST_EXPECT_EQ((u64)(s64)admitted, 0ull, "no rwx enforcement, client end: reaches the wire");
    TEST_EXPECT_EQ((u64)(w2 - w1), 1ull, "no rwx enforcement: the admitted MKDIR went out");

    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "every op reaped");
    burrow_unref(b);
    loom_unref(l);
    spoor_clunk(sub);
    spoor_clunk(root);
    loom_test_ident_drop(who);
    loom_ga_reset();
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// One MKDIR or MKNOD asking `asked`; expect it admitted and `want` on the wire.
static void loom_mode_leg(struct Loom *l, u8 opcode, u32 asked, u32 want,
                          const char *what) {
    g_loom_wire_mode = 0xDEADBEEFu;
    s32 r = loom_dm_submit(l, opcode, 3, 0, asked, 0, 0);
    TEST_EXPECT_EQ((u64)(s64)r, 0ull, what);
    TEST_EXPECT_EQ((u64)g_loom_wire_mode, (u64)want, what);
}

// M8 (IDENTITY-DESIGN 9.7; LOOM.md 8.5.1): MKDIR's and MKNOD's rwx on the wire
// are the asked bits less the creator's umask, bounded by the parent's mode
// where the Dev enforces rwx, and MKNOD keeps its type. Each leg differs from a
// neighbour in one input; the parent's mode is the fake directory's.
void test_9p_client_loom_create_mode(void) {
    loom_ga_reset();
    loom_ga_dir(0777u, 0x1234u, 0x5678u);
    struct Spoor *root = loom_mut_open();
    TEST_ASSERT(root != NULL, "capture client + root");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    loom_install_test_handle(l, 0, root, RIGHT_READ | RIGHT_WRITE);
    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    bkva[0] = 'a'; bkva[1] = 'b'; bkva[2] = 'c';
    struct Proc *who = loom_test_ident(l, 0x1234u, 0x5678u, 0);
    TEST_ASSERT(who != NULL, "bind the owner, the client end");
    TEST_EXPECT_EQ((u64)proc_umask(who), (u64)PROC_UMASK_DEFAULT, "a fresh creator's mask is 0022");

    // (1) The control: no mask and a 0777 parent, so the asked rwx cross.
    (void)proc_umask_exchange(who, 0);
    loom_mode_leg(l, LOOM_OP_MKDIR, 0777u,    0777u,    "mask 0, parent 0777: MKDIR 0777 crosses");
    loom_mode_leg(l, LOOM_OP_MKNOD, 0010666u, 0010666u, "mask 0, parent 0777: MKNOD 0666 crosses");
    // (2) The umask alone.
    (void)proc_umask_exchange(who, 027u);
    loom_mode_leg(l, LOOM_OP_MKDIR, 0777u,    0750u,    "mask 027: MKDIR 0777 -> 0750");
    loom_mode_leg(l, LOOM_OP_MKNOD, 0010666u, 0010640u, "mask 027: MKNOD 0666 -> 0640, the type kept");
    // (3) The bound alone: a directory's rwx are ANDed with the parent's; a
    // file's rw bits are, and its x bits pass.
    (void)proc_umask_exchange(who, 0);
    loom_ga_dir(0750u, 0x1234u, 0x5678u);
    loom_mode_leg(l, LOOM_OP_MKDIR, 0777u,    0750u,    "parent 0750: MKDIR 0777 -> 0750");
    loom_mode_leg(l, LOOM_OP_MKNOD, 0010777u, 0010751u, "parent 0750: MKNOD 0777 -> 0751");
    // (4) Both, and Plan 9's executable in a private directory.
    (void)proc_umask_exchange(who, 022u);
    loom_ga_dir(0700u, 0x1234u, 0x5678u);
    loom_mode_leg(l, LOOM_OP_MKDIR, 0755u,    0700u,    "mask 022, parent 0700: MKDIR 0755 -> 0700");
    loom_mode_leg(l, LOOM_OP_MKNOD, 0010755u, 0010711u, "mask 022, parent 0700: MKNOD 0755 -> 0711");
    // An MKNOD whose type is a directory takes a directory's bound: beside the
    // FIFO above, only the type differs, and the x bits no longer pass.
    loom_mode_leg(l, LOOM_OP_MKNOD, 0040755u, 0040700u, "mask 022, parent 0700: MKNOD dir 0755 -> 0700");

    // (5) No bound where the Dev enforces no rwx: the same 0700 parent and the
    // umask alone. Read before root's Dev is restored, asserted after.
    struct Dev d9;
    volatile u8 *dst = (volatile u8 *)&d9;
    const u8 *src = (const u8 *)&dev9p;
    for (u64 i = 0; i < sizeof d9; i++) dst[i] = src[i];
    d9.perm_enforced = false;
    struct Dev *real = root->dev;
    root->dev = &d9;
    g_loom_wire_mode = 0xDEADBEEFu;
    s32 r = loom_dm_submit(l, LOOM_OP_MKDIR, 3, 0, 0777u, 0, 0);
    u32 m = g_loom_wire_mode;
    root->dev = real;
    TEST_EXPECT_EQ((u64)(s64)r, 0ull, "no rwx enforcement: MKDIR reaches the wire");
    TEST_EXPECT_EQ((u64)m, (u64)0755u, "no rwx enforcement: the umask alone, 0777 -> 0755");

    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "every op reaped");
    burrow_unref(b);
    loom_unref(l);
    spoor_clunk(root);
    loom_test_ident_drop(who);
    loom_ga_reset();
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// Submit-time rejections for the mutation ops -- the rights gate + the
// memory-safety guards, all inline (no op goes async):
//   (1) MKDIR on a RIGHT_READ-only dir -> -EACCES (mirrors the create gate);
//   (2) RENAMEAT with a second-handle index out of range -> -EINVAL;
//   (3) SYMLINK with name_len (_resv1[1]) > the pinned span -> -EINVAL (the
//       two-name split overrun guard);
//   (4) SETATTR with a span shorter than struct p9_setattr -> -EINVAL.
void test_9p_client_loom_mutation_rejects(void) {
    drive_client_open(fx_client(), &g_loopback);   // canonical responder
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    rights_t rt = RIGHT_READ;            // READ-only: a mutation op is denied
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register read-only handle");

    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    cl_stage_mut(l, 0, LOOM_OP_MKDIR, 0, 0, /*len=*/4, /*bidx=*/0, 0, 0755u, 0, 0, 0x1u);
    cl_stage_mut(l, 1, LOOM_OP_RENAMEAT, 0, 0, /*len=*/4, /*bidx=*/0, 0,
                 /*oldname_len=*/2, 0, /*fid2=*/LOOM_MAX_REG_HANDLES, 0x2u);
    cl_stage_mut(l, 2, LOOM_OP_SYMLINK, 0, 0, /*len=*/4, /*bidx=*/0, 0,
                 /*name_len=*/9, 0, 0, 0x3u);   // name_len > span
    cl_stage_mut(l, 3, LOOM_OP_SETATTR, 0, 0, /*len=*/8, /*bidx=*/0, 0, 0, 0, 0, 0x4u);
    __atomic_store_n(&h->sq_tail, 4u, __ATOMIC_RELEASE);

    int n = loom_enter(l, 4, 0, LOOM_ENTER_NONBLOCK);
    TEST_EXPECT_EQ(n, 4, "four SQEs consumed (all rejected inline)");
    TEST_EXPECT_EQ((u64)(s64)cqes[0].result, (u64)(s64)(-(s32)T_E_ACCES),
                   "MKDIR without RIGHT_WRITE -> -EACCES");
    TEST_EXPECT_EQ((u64)(s64)cqes[1].result, (u64)(s64)(-(s32)T_E_INVAL),
                   "RENAMEAT bad second-handle index -> -EINVAL");
    TEST_EXPECT_EQ((u64)(s64)cqes[2].result, (u64)(s64)(-(s32)T_E_INVAL),
                   "SYMLINK name_len > span -> -EINVAL (overrun guard)");
    TEST_EXPECT_EQ((u64)(s64)cqes[3].result, (u64)(s64)(-(s32)T_E_INVAL),
                   "SETATTR span < struct -> -EINVAL");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "no op ever went in flight");
    TEST_ASSERT(l->inflight_ops == NULL, "no async container allocated");

    burrow_unref(b);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// =============================================================================
// Loom-6c: multi-in-flight. The single-slot p9_loopback refuses a second send
// while a reply is undrained, so it can hold only ONE 9P RPC in flight -- the
// reason the prior Loom tests are single-op / synthetic-NOP and the multi-in-
// flight window stayed reasoned-by-inspection, never test-reproduced (the gap the
// Loom audits carried since #841). The queueing p9_mq_loopback (a byte FIFO that
// stages N replies) closes it: these tests submit N async ops that ALL go in
// flight at once, then complete them all -- driving the multi-entry inflight_ops
// list, async_inflight > 1, the fan-in waiter's borrow-guard across a real
// pump, and the multi-entry loom_reap_terminal. The borrow-guard balance is
// asserted deterministically by "the registered Spoor frees exactly once" -- a
// missing guard clunk would leak it (delta 0), a double would have freed it early.
// (The CONCURRENT two-thread reap-vs-pump race + cross-Proc death is the Loom-6d
// native-driver + restored-TSan harness; here the single elected reader drains a
// deterministically-staged multi-in-flight queue.)
// =============================================================================
static struct p9_mq_loopback *fx_mq(void) {
    static void *slot;
    return test_fixture(&slot, sizeof(struct p9_mq_loopback));
}

// N FSYNC ops, all in flight, then all completed. Each Tfsync carries a distinct
// tag; the queueing transport stages N Rfsync; the elected reader demuxes each to
// its op by tag and posts N CQEs. Asserts every op completed exactly once (a
// bitmask over the echoed user_data) + the multi-op reap + the pin balance.
void test_9p_client_loom_multi_inflight_e2e(void) {
    int rc = p9_mq_loopback_init(fx_mq(), canonical_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "mq loopback init");
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_mq_loopback_ops_for(fx_mq()), fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init over mq transport");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0),
                   0, "handshake over mq transport");

    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p spoor");

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    const u32 N = 6;            // <= cq_entries (16); all admit, all in flight at once
    const u64 base = 0xA1F00000ULL;
    for (u32 i = 0; i < N; i++)
        cl_stage_sqe(l, i, LOOM_OP_FSYNC, /*handle=*/0, /*len=datasync*/0, base + i);
    __atomic_store_n(&h->sq_tail, N, __ATOMIC_RELEASE);

    int n = loom_enter(l, /*to_submit=*/N, /*min_complete=*/N, /*flags=*/0);
    TEST_EXPECT_EQ(n, (int)N, "all N SQEs consumed in one enter");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)N, "N CQEs posted (all in-flight ops completed)");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "all ops reaped");
    TEST_ASSERT(l->inflight_ops == NULL, "all async containers reclaimed");
    // Each op completed EXACTLY once: collect the echoed user_data into a bitmask.
    // A lost reply (demux miss) leaves a bit clear; a double-complete is caught by
    // cq_tail == N above (no extra CQE).
    u32 seen = 0;
    for (u32 i = 0; i < N; i++) {
        u64 ud = cqes[i].user_data;
        TEST_ASSERT(ud >= base && ud < base + N, "CQE user_data in the submitted range");
        TEST_EXPECT_EQ((u64)(s64)cqes[i].result, (u64)0, "fsync success -> result 0");
        seen |= (1u << (u32)(ud - base));
    }
    TEST_EXPECT_EQ((u64)seen, (u64)((1u << N) - 1u),
                   "every one of the N distinct ops completed exactly once (tag-demux)");

    // Pin balance: the registered ref + each of the N in-flight op pins + every
    // borrow-guard ref taken during the pump must all be released. The dev9p root
    // Spoor frees EXACTLY once at loom_unref -- a leaked guard ref would prevent it.
    u64 freed0 = spoor_total_freed();
    loom_unref(l);
    TEST_EXPECT_EQ(spoor_total_freed() - freed0, (u64)1,
                   "dev9p root spoor freed once (all pins + borrow-guards balanced)");
    p9_client_destroy(fx_client());
    p9_mq_loopback_destroy(fx_mq());
}

// Vote 13 (specs/poll_defer.tla): a transport walk a client op reaches under
// c->lock runs after the release. The mq transport's send stages its reply and
// walks the ready list; with more hooks listed than one batch holds, the batch
// hook runs between two batches and sees whether c->lock is held.
#define CL_DEFER_HOOKS (POLL_WAKE_BATCH + 4u)
static struct Rendez      g_cl_defer_r[CL_DEFER_HOOKS];
static struct poll_waiter g_cl_defer_pw[CL_DEFER_HOOKS];
static u32  g_cl_defer_batches;
static bool g_cl_defer_locked;

static void cl_defer_batch(struct poll_waiter_list *l) {
    if (l != &fx_mq()->ready_list) return;
    g_cl_defer_batches++;
    if (__atomic_load_n(&fx_client()->lock.value, __ATOMIC_RELAXED)) g_cl_defer_locked = true;
}

void test_9p_client_transport_walk_runs_after_the_client_lock(void) {
    TEST_EXPECT_EQ(p9_mq_loopback_init(fx_mq(), canonical_responder, NULL), 0, "mq loopback init");
    TEST_EXPECT_EQ(p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                                  p9_mq_loopback_ops_for(fx_mq()), fx_recv_buf(), CLIENT_FRAME),
                   0, "client init over mq transport");
    for (u32 i = 0; i < CL_DEFER_HOOKS; i++) {
        rendez_init(&g_cl_defer_r[i]);
        poll_waiter_init(&g_cl_defer_pw[i], &g_cl_defer_r[i]);
        poll_waiter_list_register(&fx_mq()->ready_list, &g_cl_defer_pw[i]);
    }
    g_cl_defer_batches = 0;
    g_cl_defer_locked  = false;
    g_poll_wake_batch_hook = cl_defer_batch;
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    int rc = p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0);
    g_poll_wake_batch_hook = NULL;
    TEST_EXPECT_EQ(rc, 0, "handshake over mq transport");
    TEST_ASSERT(g_cl_defer_batches > 0, "the sends' walks ran in batches (the probe saw them)");
    TEST_ASSERT(!g_cl_defer_locked, "and every batch ran with c->lock released");
    u32 reached = 0;
    for (u32 i = 0; i < CL_DEFER_HOOKS; i++) reached += g_cl_defer_pw[i].ready ? 1u : 0u;
    TEST_EXPECT_EQ(reached, CL_DEFER_HOOKS, "every listed hook was reached");
    for (u32 i = 0; i < CL_DEFER_HOOKS; i++) poll_waiter_list_unregister(&g_cl_defer_pw[i]);
    p9_client_destroy(fx_client());
    p9_mq_loopback_destroy(fx_mq());
}

// N READ ops in flight at once, each into a distinct slice of ONE registered
// buffer. The queueing transport replies Rread("hello") to each; the elected
// reader copies each payload into its op's pinned slice at completion. Drives the
// completion-time wire->buffer copy (loom_payload_result) under multi-in-flight:
// N independent buffer pins, N copies, each clamped to its slice -- and asserts no
// crosstalk (each slice gets its own "hello", the inter-slice gap stays poison).
void test_9p_client_loom_multi_inflight_read_e2e(void) {
    int rc = p9_mq_loopback_init(fx_mq(), canonical_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "mq loopback init");
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_mq_loopback_ops_for(fx_mq()), fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init over mq transport");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0),
                   0, "handshake over mq transport");

    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register dev9p spoor");

    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    int hc0 = burrow_handle_count(b);
    for (u32 i = 0; i < 64; i++) bkva[i] = 0xAA;     // poison the whole region

    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);

    const u32 N = 4;
    const u32 STRIDE = 8;       // distinct 8-byte slices (5-byte "hello" + a poison gap)
    const u64 base = 0xBEAD0000ULL;
    for (u32 i = 0; i < N; i++)
        cl_stage_rw(l, i, LOOM_OP_READ, /*handle=*/0, /*offset=*/0, /*count=*/5,
                    /*bidx=*/0, /*buf_off=*/(u64)i * STRIDE, base + i);
    __atomic_store_n(&h->sq_tail, N, __ATOMIC_RELEASE);

    int n = loom_enter(l, N, N, 0);
    TEST_EXPECT_EQ(n, (int)N, "all N READ SQEs consumed");
    TEST_EXPECT_EQ((u64)l->cq_tail, (u64)N, "N CQEs posted");
    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "all ops reaped");
    for (u32 i = 0; i < N; i++) {
        u64 ud = cqes[i].user_data;
        TEST_ASSERT(ud >= base && ud < base + N, "CQE user_data in range");
        TEST_EXPECT_EQ((u64)(s64)cqes[i].result, (u64)5, "each READ copied 5 bytes");
    }
    // Each slice got its own "hello"; the inter-slice gap stayed poison (no copy
    // crosstalk between the N concurrent in-flight buffer pins).
    for (u32 i = 0; i < N; i++) {
        u8 *s = bkva + (u32)i * STRIDE;
        TEST_ASSERT(s[0]=='h' && s[1]=='e' && s[2]=='l' && s[3]=='l' && s[4]=='o',
                    "slice received its own Rread payload");
        TEST_EXPECT_EQ((u64)s[5], (u64)0xAA, "inter-slice gap unmodified (no copy overrun)");
    }
    TEST_EXPECT_EQ(burrow_handle_count(b), hc0, "all N buffer pins balanced (released at reap)");

    burrow_unref(b);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_mq_loopback_destroy(fx_mq());
}

// FID-LIFECYCLE async-clunk F1 regression (the arc audit): a >64-fd async-close
// BURST with NO interleaved sync op must NOT leak bound fids. Pre-fix, the tag
// pool (64 slots) filled with undrained ownerless Rclunks; alloc_tag then failed
// and p9_session_send_clunk returned BEFORE fid_unbind, so closes 65..N left
// their fids bound forever (-> fid-table exhaustion -> a shared-mount DoS).
// The mq transport stages every unread Rclunk (a single-slot loopback cannot),
// so the pool genuinely fills; the wait before the build
// (client_await_frame_locked) pumps one
// ownerless reply to free a tag before each over-full send. NON-VACUOUS: with
// the drain reverted, n_bound_fids stays at 1 + (N - 64) instead of 1.
void test_9p_client_async_clunk_burst_no_fid_leak(void) {
    int rc = p9_mq_loopback_init(fx_mq(), canonical_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "mq loopback init");
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_mq_loopback_ops_for(fx_mq()), fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init over mq transport");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname),
                                       aname, sizeof(aname), 0),
                   0, "handshake");
    // Baseline: only the root fid is bound.
    TEST_EXPECT_EQ((u64)p9_session_n_bound_fids(&fx_client()->session), (u64)1,
                   "baseline: root bound");

    // The op share at TP_POOL: the table could grow past a burst of N, but the
    // share cannot, so the burst's last clunks find it full.
    fx_client()->session.ops_max = TP_POOL;
    // Bind N > TP_POOL distinct fids (each Twalk is a sync op that drains its
    // own Rwalk, so the pool is EMPTY before the burst).
    const u32 N = 70;
    u32 fids[70];
    for (u32 i = 0; i < N; i++) {
        struct p9_qid q;
        const u8 nm[] = {'f'};
        TEST_EXPECT_EQ(p9_client_walk_one(fx_client(), /*src=*/0, &fids[i],
                                          nm, sizeof(nm), &q), 0, "walk binds a fid");
    }
    TEST_EXPECT_EQ((u64)p9_session_n_bound_fids(&fx_client()->session), (u64)(N + 1),
                   "N + root fids bound");

    // THE BURST: async-clunk all N with NO interleaved sync op. Closes 65..N hit
    // a full share; the F1 drain must free a tag for each.
    for (u32 i = 0; i < N; i++)
        TEST_EXPECT_EQ(p9_client_clunk_async(fx_client(), fids[i]), 0,
                       "async clunk succeeds (drains the full pool)");

    // Every burst-closed fid is UNBOUND -> back to the root-only baseline. A leak
    // would leave (N - TP_POOL) fids bound.
    TEST_EXPECT_EQ((u64)p9_session_n_bound_fids(&fx_client()->session), (u64)1,
                   "all burst-closed fids unbound (no F1 leak)");

    p9_client_destroy(fx_client());
    p9_mq_loopback_destroy(fx_mq());
}

// A wait that parks where it should read would park the suite's only thread with
// no verdict, so the full-pool and full-table walks below run on a thread of
// their own, bounded by the soft budget; one still waiting then is killed. A
// thread not done after the kill leaves the client up for the runner's sweep,
// which ends it (test_9p_client_end_waits) or stops the suite.
static struct test_dying g_fw;
static struct test_dying g_jn;      // joined_leg's first walker
static int               g_fw_rc;
static u16               g_fw_nwqid;
static u32               g_fw_fid = P9_NOFID;   // the number the walker's walk bound
static void full_fid_walker(void *arg) {
    (void)arg;
    const u8 nm[] = {'f'};
    struct p9_qid q;
    g_fw_rc = p9_client_walk_one(fx_client(), 0, &g_fw_fid, nm, sizeof(nm), &q);
}

static void full_pool_walker(void *arg) {
    (void)arg;
    const u8 nm[] = {'f'};
    struct p9_qid q;
    g_fw_rc = p9_client_walk_one(fx_client(), 0, &g_fw_fid, nm, sizeof(nm), &q);
}

static void full_fid_walkgetattr_walker(void *arg) {
    (void)arg;
    const u8 nm[] = {'g'};
    const u8 *names[1] = { nm };
    const size_t lens[1] = { sizeof(nm) };
    struct p9_qid qids[1];
    struct p9_attr attrs[1];
    g_fw_nwqid = 0;
    g_fw_rc = p9_client_walkgetattr(fx_client(), 0, &g_fw_fid, P9_GETATTR_BASIC,
                                    1, names, lens, &g_fw_nwqid, qids, attrs);
}

// True when fn returned within the budget. *started: the thread ran; *quiet: no
// thread of ours is left inside the client (never started, or done). A walker
// still up here is a premise red, never quiet; the runner's sweep ends every
// one between tests or stops the suite, so none should reach this.
static bool fw_bounded(void (*fn)(void *arg), bool *started, bool *quiet) {
    g_fw_rc = 0x7fffffff;
    g_fw_fid = P9_NOFID;
    *started = false;
    *quiet = false;
    if (g_fw.proc) return false;
    *started = test_dying_start(&g_fw, fn, NULL, /*dead_now=*/false);
    *quiet = !*started;
    if (!*started) return false;
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
    bool returned = test_dying_done(&g_fw);
    if (!returned) test_dying_kill(&g_fw);
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
    *quiet = test_dying_done(&g_fw);
    if (*quiet) test_dying_reap(&g_fw);
    return returned;
}

// The tag-pool shortage (ARCH 21.11 part 3): with the op share full of ownerless
// Rclunks -- a close burst past the share drains one and sends one per close --
// and a mount no pump serves, nothing reads them. A sync op that then needs a
// tag must get one -- the ready replies free tags -- never fail -EIO for a
// shortage. The mq transport stages every Rclunk unread, as a pipe server's
// replies wait in s2c. The share is TP_POOL, the old pool; the table can grow,
// so only the share is full. Values are taken before the teardown, so a failing
// leg still releases the client.
void test_9p_client_full_pool_sync_op_gets_a_tag(void) {
    int rc = p9_mq_loopback_init(fx_mq(), canonical_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "mq loopback init");
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_mq_loopback_ops_for(fx_mq()), fx_recv_buf(), CLIENT_FRAME);
    if (rc != 0) { p9_mq_loopback_destroy(fx_mq()); TEST_ASSERT(false, "client init over mq"); }
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    int hs = p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0);
    fx_client()->session.ops_max = TP_POOL;

    const u32 N = FULL_POOL_N;
    const u8 nm[] = {'f'};
    struct p9_qid q;
    u32 fids[FULL_POOL_N];
    u32 walked = 0, clunked = 0;
    for (u32 i = 0; hs == 0 && i < N; i++)
        if (p9_client_walk_one(fx_client(), 0, &fids[walked], nm, sizeof(nm), &q) == 0) walked++;
    for (u32 i = 0; walked == N && i < N; i++)
        if (p9_client_clunk_async(fx_client(), fids[i]) == 0) clunked++;
    u64 held = (u64)p9_session_inflight(&fx_client()->session);
    // Only on the control's premise, and on a thread of its own (see fw_bounded).
    bool started = false, quiet = true;
    bool returned = walked == N && clunked == N && held == TP_POOL &&
                    fw_bounded(full_pool_walker, &started, &quiet);
    int  wrc  = returned ? g_fw_rc : 0x7fffffff;
    bool live = !fx_client()->dead;
    if (quiet) {
        p9_client_destroy(fx_client());
        p9_mq_loopback_destroy(fx_mq());
    }

    TEST_EXPECT_EQ(hs, 0, "handshake");
    TEST_EXPECT_EQ((u64)walked, (u64)N, "N fids bound");
    TEST_EXPECT_EQ((u64)clunked, (u64)N, "the burst's clunks all sent");
    TEST_EXPECT_EQ(held, (u64)TP_POOL, "control: the burst left the share full of ownerless Rclunks");
    TEST_ASSERT(started, "premise: the walker thread started");
    TEST_ASSERT(returned, "the sync walk returns: it reads the waiting replies rather than parking");
    TEST_EXPECT_EQ((u64)(s64)wrc, 0ull,
        "a sync walk on a full share gets a tag from the waiting replies -- not -EIO");
    TEST_ASSERT(live, "the session lives");
}

// =============================================================================
// ARCH 21.12: the fid table. The root plus `used` - 1 walks fill it with bound
// fids. The mq transport stages every Rclunk unread, as a server's replies wait
// in s2c while no thread waits on the session.
//
// A walk is limited by its Proc's class (part 6). This thread is kproc's, exempt:
// its limit is the cap, P9_SESSION_FIDS_MAX. A walker on a thread of its own
// runs in a fresh Proc, which is not exempt: its limit is the reserve boundary,
// FULL_FID_USER, and there it waits only for the slots of requests of Procs that
// are not exempt -- so a close it must wait for is sent as such a Proc's
// (p9_client_clunk_async_for, exempt false), and the room it sees is asked for
// that class.
// =============================================================================

#define FULL_FID_USER  (P9_SESSION_FIDS_MAX - P9_FID_RESERVE)

// The first fids the fill bound, in the order walked.
#define FULL_FID_FIRST 8u
static u32 g_ff_fid[FULL_FID_FIRST];

static u32 full_fid_fill(u32 used) {
    const u8 nm[] = {'f'};
    struct p9_qid q;
    u32 walked = 0;
    for (u32 i = 0; i < FULL_FID_FIRST; i++) g_ff_fid[i] = P9_NOFID;
    for (u32 i = 1; i < used; i++) {
        u32 f = P9_NOFID;
        if (p9_client_walk_one(fx_client(), 0, &f, nm, sizeof(nm), &q) != 0) continue;
        if (walked < FULL_FID_FIRST) g_ff_fid[walked] = f;
        walked++;
    }
    return walked;
}

static int full_fid_up(void) {
    if (p9_mq_loopback_init(fx_mq(), canonical_responder, NULL) != 0) return -1;
    if (p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                       p9_mq_loopback_ops_for(fx_mq()), fx_recv_buf(), CLIENT_FRAME) != 0) {
        p9_mq_loopback_destroy(fx_mq());
        return -1;
    }
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    return p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0) == 0 ? 0 : 1;
}

static bool p9_ops_live(void);   // with the op-thread slots, below

static void full_fid_down(int up) {
    if (up < 0 || p9_ops_live()) return;        // an op thread unreaped keeps it
    p9_client_destroy(fx_client());
    p9_mq_loopback_destroy(fx_mq());
}

// The measured wedge: a process's closes leave their slots reserved with the
// Rclunks unread, and nothing waits on the session. A walk that then finds the
// table full must read them and get a slot. As built it failed -EIO at once,
// reading nothing, and so did every walk after it.
void test_9p_client_full_fid_walk_reads_owed_clunks(void) {
    int up = full_fid_up();
    u32 walked = up == 0 ? full_fid_fill(FULL_FID_USER) : 0;
    const u32 K = FULL_FID_FIRST;
    u32 clunked = 0;
    for (u32 i = 0; walked == FULL_FID_USER - 1 && i < K; i++)
        if (p9_client_clunk_async_for(fx_client(), g_ff_fid[i], /*exempt=*/false) == 0) clunked++;
    enum p9_slot_room before = up == 0 ? p9_session_slot_room(&fx_client()->session, false)
                                       : P9_SLOT_FREE;
    u64 reserved = up == 0 ? (u64)p9_session_n_reserved_slots(&fx_client()->session) : 0;
    // Only on the control's premise: with the slots staged rather than owed the walk
    // would park for a push that no thread here makes. On a thread of its own (see
    // fw_bounded), so a walk that parks on owed slots fails here.
    bool started = false, quiet = true;
    bool returned = clunked == K && before == P9_SLOT_OWED &&
                    fw_bounded(full_fid_walker, &started, &quiet);
    int wrc = returned ? g_fw_rc : 0x7fffffff;
    u64 after = wrc == 0 ? (u64)p9_session_n_reserved_slots(&fx_client()->session) : 1;
    bool live = up == 0 && !fx_client()->dead;
    if (quiet) full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_EXPECT_EQ((u64)walked, (u64)(FULL_FID_USER - 1), "the table filled with bound fids");
    TEST_EXPECT_EQ((u64)clunked, (u64)K, "the async clunks all sent");
    TEST_EXPECT_EQ((u64)before, (u64)P9_SLOT_OWED,
        "control: the table is full and the clunks' slots are reserved");
    TEST_EXPECT_EQ(reserved, (u64)K, "control: K Rclunks owed, none read");
    TEST_ASSERT(started, "premise: the walker thread started");
    TEST_ASSERT(returned, "the walk returns: it reads the owed Rclunks rather than parking");
    TEST_EXPECT_EQ((u64)(s64)wrc, 0ull,
        "a walk on a full table reads the owed Rclunks and gets a slot -- not -EIO");
    TEST_EXPECT_EQ(after, 0ull, "every owed Rclunk was read (the rest ahead of the Rwalk)");
    TEST_ASSERT(live, "the session lives");
}

// At the reserve boundary a user's walk waits only for users' replies (vote
// M95): with only the TCB's Rclunks owed it is refused -ENFILE at once and reads
// none of them. One user's close later the same walk waits, reads the replies
// and gets a slot.
void test_9p_client_full_fid_boundary_skips_tcb_replies(void) {
    int up = full_fid_up();
    u32 walked = up == 0 ? full_fid_fill(FULL_FID_USER) : 0;
    struct p9_session *s = &fx_client()->session;
    const u32 K = 4;
    u32 clunked = 0;
    for (u32 i = 0; walked == FULL_FID_USER - 1 && i < K; i++)
        if (p9_client_clunk_async_for(fx_client(), g_ff_fid[i], /*exempt=*/true) == 0) clunked++;
    bool premise = clunked == K;
    enum p9_slot_room user = premise ? p9_session_slot_room(s, false) : P9_SLOT_FREE;
    u64 owed = premise ? (u64)p9_session_n_reserved_slots(s) : 0;
    u64 users = premise ? (u64)p9_session_n_reserved_nonexempt(s) : 1;
    bool started = false, quiet = true;
    bool returned = user == P9_SLOT_FULL && fw_bounded(full_fid_walker, &started, &quiet);
    int erc = returned ? g_fw_rc : 0x7fffffff;
    u32 efid = g_fw_fid;
    u64 unread = returned ? (u64)p9_session_n_reserved_slots(s) : 0;
    int crc = quiet && erc == -P9_E_NFILE
            ? p9_client_clunk_async_for(fx_client(), g_ff_fid[K], /*exempt=*/false) : 0x7fffffff;
    enum p9_slot_room then = crc == 0 ? p9_session_slot_room(s, false) : P9_SLOT_FREE;
    bool started2 = false, quiet2 = true;
    bool returned2 = then == P9_SLOT_OWED && fw_bounded(full_fid_walker, &started2, &quiet2);
    int wrc = returned2 ? g_fw_rc : 0x7fffffff;
    bool bound = wrc == 0 && g_fw_fid != P9_NOFID && p9_session_fid_bound(s, g_fw_fid);
    bool live = up == 0 && !fx_client()->dead;
    if (quiet && quiet2) full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_EXPECT_EQ((u64)walked, (u64)(FULL_FID_USER - 1), "the table filled to the reserve boundary");
    TEST_EXPECT_EQ((u64)clunked, (u64)K, "the TCB's async clunks all sent");
    TEST_EXPECT_EQ((u64)user, (u64)P9_SLOT_FULL,
        "control: at the boundary a user has nothing to wait for");
    TEST_EXPECT_EQ(owed, (u64)K, "control: K Rclunks owed");
    TEST_EXPECT_EQ(users, 0ull, "control: none of them a user's");
    TEST_ASSERT(started, "premise: the walker thread started");
    TEST_ASSERT(returned, "the walk returns");
    TEST_EXPECT_EQ((u64)(s64)erc, (u64)(s64)-P9_E_NFILE,
        "a user's walk at the boundary is -ENFILE at once while only the TCB's replies are owed");
    TEST_EXPECT_EQ((u64)efid, (u64)P9_NOFID, "the refused walk names no fid");
    TEST_EXPECT_EQ(unread, (u64)K, "and it read none of the TCB's replies");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "a user's async close");
    TEST_EXPECT_EQ((u64)then, (u64)P9_SLOT_OWED, "control: now a user's reply is owed");
    TEST_ASSERT(started2, "premise: the second walker thread started");
    TEST_ASSERT(returned2, "the walk returns: it reads the owed replies rather than parking");
    TEST_EXPECT_EQ((u64)(s64)wrc, 0ull, "the same walk now waits for the user's Rclunk and gets a slot");
    TEST_ASSERT(bound, "the slot it took is bound");
    TEST_ASSERT(live, "the session lives");
}

// ARCH 21.12 part 5: a Proc's walks hold at most PROC_FID_SHARE slots. Past it a
// walk is -EMFILE at once, before the table is read, and sends nothing -- here
// with the table also at the walker's limit, where the table's answer would be
// -ENFILE. A walk the server binds nothing for (a partial walk) and a close's
// build each give their charge back, the close before its Rclunk is read, so
// the next walk waits for that Rclunk and gets a slot. The destroy drops the
// rest, each slot's reference on the record with it.
static struct FidPayer *g_sw_payer;
static u32 g_sw_walked, g_sw_first, g_sw_efid, g_sw_pfid;
static u32 g_sw_n_walks, g_sw_n_partial, g_sw_n_refused, g_sw_n_clunk, g_sw_n_last;
static int g_sw_prc, g_sw_erc, g_sw_crc, g_sw_wrc;
static u16 g_sw_pnwqid;
static u64 g_sw_inflight;
static u32 share_count(void) {
    return g_sw_payer ? __atomic_load_n(&g_sw_payer->count, __ATOMIC_RELAXED) : 0xffffffffu;
}
static void share_walker(void *arg) {
    (void)arg;
    const u8 nm[] = {'s'};
    const u8 *names[2] = { nm, nm };
    const size_t lens[2] = { sizeof(nm), sizeof(nm) };
    struct p9_qid q, qs[2];
    g_sw_payer = proc_fid_payer(current_thread()->proc);
    if (!g_sw_payer) return;
    for (u32 i = 0; i + 1 < PROC_FID_SHARE; i++) {
        u32 f = P9_NOFID;
        if (p9_client_walk_one(fx_client(), 0, &f, nm, sizeof(nm), &q) != 0) return;
        if (g_sw_walked++ == 0) g_sw_first = f;
    }
    g_sw_n_walks = share_count();
    g_sw_prc = p9_client_walk(fx_client(), 0, &g_sw_pfid, 2, names, lens, &g_sw_pnwqid, qs);
    g_sw_n_partial = share_count();
    u32 f = P9_NOFID;
    if (p9_client_walk_one(fx_client(), 0, &f, nm, sizeof(nm), &q) != 0) return;
    g_sw_walked++;
    g_sw_erc = p9_client_walk_one(fx_client(), 0, &g_sw_efid, nm, sizeof(nm), &q);
    g_sw_inflight = (u64)p9_session_inflight(&fx_client()->session);
    g_sw_n_refused = share_count();
    g_sw_crc = p9_client_clunk_async(fx_client(), g_sw_first);
    g_sw_n_clunk = share_count();
    u32 last = P9_NOFID;
    g_sw_wrc = p9_client_walk_one(fx_client(), 0, &last, nm, sizeof(nm), &q);
    g_sw_n_last = share_count();
}

void test_9p_client_fid_share_walk_past_share_is_emfile(void) {
    int up = full_fid_up();
    // The exempt fill leaves the walker's share to reach the reserve boundary.
    u32 filled = up == 0 ? full_fid_fill(FULL_FID_USER - PROC_FID_SHARE) : 0;
    u64 unpaired0 = fid_payer_unpaired();
    g_sw_payer = NULL;
    g_sw_walked = 0; g_sw_first = P9_NOFID; g_sw_efid = 0; g_sw_pfid = 0; g_sw_pnwqid = 0;
    g_sw_prc = g_sw_erc = g_sw_crc = g_sw_wrc = 0x7fffffff;
    g_sw_inflight = 1;
    bool started = false, quiet = true;
    bool returned = filled == FULL_FID_USER - PROC_FID_SHARE - 1 &&
                    fw_bounded(share_walker, &started, &quiet);
    // The walker's Proc is freed: the slots it bound hold the record now.
    struct FidPayer *fp = returned ? g_sw_payer : NULL;
    if (fp) fid_payer_ref(fp);
    u32 refs = fp ? __atomic_load_n(&fp->refs, __ATOMIC_RELAXED) : 0;
    bool live = up == 0 && !fx_client()->dead;
    if (quiet) full_fid_down(up);
    u32 refs_after = fp ? __atomic_load_n(&fp->refs, __ATOMIC_RELAXED) : 0;
    if (fp) fid_payer_unref(fp);
    u64 unpaired = fid_payer_unpaired() - unpaired0;

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_EXPECT_EQ((u64)filled, (u64)(FULL_FID_USER - PROC_FID_SHARE - 1), "the exempt fill");
    TEST_ASSERT(started, "premise: the walker thread started");
    TEST_ASSERT(returned, "the walker returns");
    TEST_ASSERT(fp != NULL, "the walker's Proc has a record");
    TEST_EXPECT_EQ((u64)g_sw_walked, (u64)PROC_FID_SHARE, "its share of walks bound");
    TEST_EXPECT_EQ((u64)g_sw_n_walks, (u64)(PROC_FID_SHARE - 1), "each counted");
    TEST_EXPECT_EQ((u64)(s64)g_sw_prc, 0ull, "a partial walk returns");
    TEST_EXPECT_EQ((u64)g_sw_pnwqid, 1ull, "control: the server walked one name of two");
    TEST_EXPECT_EQ((u64)g_sw_pfid, (u64)P9_NOFID, "control: and bound nothing");
    TEST_EXPECT_EQ((u64)g_sw_n_partial, (u64)(PROC_FID_SHARE - 1),
        "a walk the server binds nothing for gives its charge back");
    TEST_EXPECT_EQ((u64)(s64)g_sw_erc, (u64)(s64)-P9_E_MFILE,
        "past the share a walk is -EMFILE, not the table's -ENFILE");
    TEST_EXPECT_EQ((u64)g_sw_efid, (u64)P9_NOFID, "the refused walk names no fid");
    TEST_EXPECT_EQ(g_sw_inflight, 0ull, "the refused walk sent nothing");
    TEST_EXPECT_EQ((u64)g_sw_n_refused, (u64)PROC_FID_SHARE, "and changed no count");
    TEST_EXPECT_EQ((u64)(s64)g_sw_crc, 0ull, "an async close");
    TEST_EXPECT_EQ((u64)g_sw_n_clunk, (u64)(PROC_FID_SHARE - 1),
        "the close's build gives the charge back, its Rclunk unread");
    TEST_EXPECT_EQ((u64)(s64)g_sw_wrc, 0ull,
        "the next walk waits for the Rclunk and gets a slot -- not -EMFILE");
    TEST_EXPECT_EQ((u64)g_sw_n_last, (u64)PROC_FID_SHARE, "charged again");
    TEST_EXPECT_EQ((u64)refs, (u64)PROC_FID_SHARE + 1u, "each bound slot holds the record, and the test");
    TEST_EXPECT_EQ((u64)refs_after, 1ull, "the destroy dropped every slot's charge");
    TEST_EXPECT_EQ(unpaired, 0ull, "with no broken pairing");
    TEST_ASSERT(live, "the session lives");
}

// A slot is charged to its walk's Proc's record -- the exempt test thread's too,
// outside its share (vote M96) -- until its Tclunk's build; a session that dies
// drops every charge left, since no Tclunk follows.
void test_9p_client_fid_share_ends_with_the_session(void) {
    int up = full_fid_up();
    struct p9_session *s = &fx_client()->session;
    struct FidPayer *mine = proc_fid_payer(current_thread()->proc);
    const u8 nm[] = {'e'};
    struct p9_qid q;
    u32 f[3] = { P9_NOFID, P9_NOFID, P9_NOFID };
    int rc = up;
    for (u32 i = 0; rc == 0 && i < 3; i++)
        rc = p9_client_walk_one(fx_client(), 0, &f[i], nm, sizeof(nm), &q);
    bool share0 = true, ignored;
    void *p0 = rc == 0 ? p9_session_fid_payer_for_test(s, f[0], &share0) : NULL;
    int crc = p0 ? p9_client_clunk_async(fx_client(), f[0]) : 0x7fffffff;
    void *clunked = crc == 0 ? p9_session_fid_payer_for_test(s, f[0], &ignored) : (void *)s;
    void *p1 = rc == 0 ? p9_session_fid_payer_for_test(s, f[1], &ignored) : NULL;
    if (up == 0) p9_client_mark_devgone(fx_client());
    void *p1d = rc == 0 ? p9_session_fid_payer_for_test(s, f[1], &ignored) : (void *)s;
    void *p2d = rc == 0 ? p9_session_fid_payer_for_test(s, f[2], &ignored) : (void *)s;
    full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_ASSERT(mine != NULL, "the test thread's Proc has a record");
    TEST_EXPECT_EQ((u64)(s64)rc, 0ull, "three walks bound");
    TEST_ASSERT(p0 == mine, "a slot is charged to its walk's Proc's record");
    TEST_ASSERT(!share0, "an exempt walk's slot is outside the share");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "an async close");
    TEST_ASSERT(clunked == NULL, "the Tclunk's build drops the charge, its Rclunk unread");
    TEST_ASSERT(p1 == mine, "control: the other slots are still charged");
    TEST_ASSERT(p1d == NULL && p2d == NULL, "a dead session drops every charge left");
}

// The walk-getattr call site (a new fid): on a full table it reads the owed
// Rclunk and gets a slot, as p9_client_walk does. As built it failed -EIO.
void test_9p_client_full_fid_walkgetattr_reads_owed_clunk(void) {
    int up = full_fid_up();
    u32 walked = up == 0 ? full_fid_fill(FULL_FID_USER) : 0;
    int crc = walked == FULL_FID_USER - 1
            ? p9_client_clunk_async_for(fx_client(), g_ff_fid[0], /*exempt=*/false) : 0x7fffffff;
    enum p9_slot_room before = crc == 0 ? p9_session_slot_room(&fx_client()->session, false)
                                        : P9_SLOT_FREE;
    bool started = false, quiet = true;
    bool returned = before == P9_SLOT_OWED &&
                    fw_bounded(full_fid_walkgetattr_walker, &started, &quiet);
    int wrc = returned ? g_fw_rc : 0x7fffffff;
    bool bound = wrc == 0 && g_fw_fid != P9_NOFID &&
                 p9_session_fid_bound(&fx_client()->session, g_fw_fid);
    bool live = up == 0 && !fx_client()->dead;
    if (quiet) full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_EXPECT_EQ((u64)walked, (u64)(FULL_FID_USER - 1), "the table filled with bound fids");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "an async close: its Rclunk staged unread");
    TEST_EXPECT_EQ((u64)before, (u64)P9_SLOT_OWED, "control: the table is full, one reply owed");
    TEST_ASSERT(started, "premise: the walker thread started");
    TEST_ASSERT(returned, "the walk-getattr returns: it reads the owed Rclunk rather than parking");
    TEST_EXPECT_EQ((u64)(s64)wrc, 0ull, "a walk-getattr naming a new fid reads it and gets a slot -- not -EIO");
    TEST_EXPECT_EQ((u64)g_fw_nwqid, 1ull, "the full walk");
    TEST_ASSERT(bound, "the new fid is bound");
    TEST_ASSERT(live, "the session lives");
}

// The runner's sweep must kill and reap the walker before this suite's release
// destroys the client: one a failing test leaves up would otherwise have the
// client destroyed under it. Driven in the runner's order, with a walker that
// waits only for its kill.
static volatile bool g_fw_saw_client;
static void fw_sweep_sleeper(void *arg) {
    (void)arg;
    while (!__atomic_load_n(&current_thread()->proc->group_exit_msg, __ATOMIC_ACQUIRE)) sched();
    g_fw_saw_client = fx_client()->magic == P9_CLIENT_MAGIC;
}

void test_9p_client_release_sweeps_the_walker(void) {
    int up = full_fid_up();
    g_fw_saw_client = false;
    bool started = up == 0 && !g_fw.proc &&
                   test_dying_start(&g_fw, fw_sweep_sleeper, NULL, /*dead_now=*/false);
    const char *stranded = started ? test_dying_sweep(NULL, NULL) : NULL;
    bool swept = started && !g_fw.proc;
    bool left  = started && !g_fw.proc && test_9p_client_release();
    bool gone  = fx_client()->magic != P9_CLIENT_MAGIC;
    if (started && g_fw.proc) {                      // not swept: taken down here
        test_dying_kill(&g_fw);
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
        if (test_dying_done(&g_fw)) test_dying_reap(&g_fw);
    }
    if (!left && !g_fw.proc) full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_ASSERT(started, "premise: the walker thread started");
    TEST_ASSERT(swept, "the runner's sweep killed and reaped the walker");
    TEST_ASSERT(stranded == NULL, "and left nothing stranded");
    TEST_ASSERT(left, "the release found the fixture up");
    TEST_ASSERT(g_fw_saw_client, "the walker finished before the client went");
    TEST_ASSERT(gone, "then the release destroyed the client");
}

// A walker its kill does not end (a lost death check) gets the sweep's second
// ender, this suite's: the client marked device-gone, which ends every wait on
// the dead latch. Driven in the runner's order, with a walker that ignores its
// kill and waits only for the latch: it must finish, and be reaped, before the
// client goes.
static void fw_deaf_sleeper(void *arg) {
    (void)arg;
    while (!__atomic_load_n(&fx_client()->dead, __ATOMIC_ACQUIRE)) sched();
    g_fw_saw_client = fx_client()->magic == P9_CLIENT_MAGIC;
}

void test_9p_client_release_ends_a_kill_deaf_walker(void) {
    int up = full_fid_up();
    g_fw_saw_client = false;
    bool started = up == 0 && !g_fw.proc &&
                   test_dying_start(&g_fw, fw_deaf_sleeper, NULL, /*dead_now=*/false);
    g_test_yield_budget_ns = TEST_RUNS_OUT_NS;       // the kill ends nothing here; the sweep's next wait is a full one
    const char *stranded = started ? test_dying_sweep(NULL, NULL) : NULL;
    g_test_yield_budget_ns = TEST_YIELD_BUDGET_NS;
    bool swept = started && !g_fw.proc;
    if (started && g_fw.proc) {                      // not swept: ended and taken down here
        p9_client_mark_devgone(fx_client());
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
        if (test_dying_done(&g_fw)) test_dying_reap(&g_fw);
    }
    bool left  = started && !g_fw.proc && test_9p_client_release();
    bool gone  = fx_client()->magic != P9_CLIENT_MAGIC;
    if (!left && !g_fw.proc) full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_ASSERT(started, "premise: the walker thread started");
    TEST_ASSERT(swept, "the sweep ended the kill-deaf walker and reaped it");
    TEST_ASSERT(stranded == NULL, "and left nothing stranded");
    TEST_ASSERT(left, "the release found the fixture up");
    TEST_ASSERT(g_fw_saw_client, "the walker finished before the client went");
    TEST_ASSERT(gone, "then the release destroyed the client");
}

// Every slot bound: no reply would free one, so the walk fails -ENFILE at once
// and sends nothing. One sync close later the same walk gets its slot.
void test_9p_client_full_fid_table_is_enfile(void) {
    int up = full_fid_up();
    u32 walked = up == 0 ? full_fid_fill(P9_SESSION_FIDS_MAX) : 0;
    bool full = walked == P9_SESSION_FIDS_MAX - 1;
    enum p9_slot_room before = full ? p9_session_slot_room(&fx_client()->session, true)
                                    : P9_SLOT_FREE;
    const u8 nm[] = {'f'};
    struct p9_qid q;
    u32 efid = 0, wfid = P9_NOFID;
    int erc = full ? p9_client_walk_one(fx_client(), 0, &efid, nm, sizeof(nm), &q)
                   : 0x7fffffff;
    u64 inflight = full ? (u64)p9_session_inflight(&fx_client()->session) : 1;
    int crc = full ? p9_client_clunk(fx_client(), g_ff_fid[0]) : 0x7fffffff;
    int wrc = crc == 0 ? p9_client_walk_one(fx_client(), 0, &wfid, nm, sizeof(nm), &q)
                       : 0x7fffffff;
    bool live = up == 0 && !fx_client()->dead;
    full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_EXPECT_EQ((u64)walked, (u64)(P9_SESSION_FIDS_MAX - 1), "the table filled with bound fids");
    TEST_EXPECT_EQ((u64)before, (u64)P9_SLOT_FULL, "control: every slot bound, none reserved");
    TEST_EXPECT_EQ((u64)(s64)erc, (u64)(s64)-P9_E_NFILE, "a walk on a table of bound fids is -ENFILE");
    TEST_EXPECT_EQ((u64)efid, (u64)P9_NOFID, "the refused walk names no fid");
    TEST_EXPECT_EQ(inflight, 0ull, "the refused walk sent nothing");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "a sync close");
    TEST_EXPECT_EQ((u64)(s64)wrc, 0ull, "after the close the same walk gets a slot");
    TEST_EXPECT_EQ((u64)wfid, (u64)g_ff_fid[0], "the slot its Rclunk freed");
    TEST_ASSERT(live, "the session lives");
}

static int g_full_fid_async_status;
static void full_fid_async_done(struct p9_rpc *rpc, int status, struct p9_dispatch_result *dr) {
    (void)rpc;
    (void)dr;
    g_full_fid_async_status = status;
}

// A Loom walk cannot wait for a slot in the build: -ENFILE with every slot
// bound, the retryable -EAGAIN while a reply owed would free one (the wire marks
// it a local refusal). Nothing is built either way. READY holds a queued walk
// back while a slot is owed, so IO reads the reply first; Loom walks run only on
// a private session, whose fids its 64 nodes bound, so this shared client is the
// one place the arm can be met.
void test_9p_client_full_fid_async_walk_refusals(void) {
    int up = full_fid_up();
    u32 walked = up == 0 ? full_fid_fill(P9_SESSION_FIDS_MAX) : 0;
    bool full = walked == P9_SESSION_FIDS_MAX - 1;
    struct loom_service_wire w;
    for (size_t i = 0; i < sizeof(w); i++) ((u8 *)&w)[i] = 0;
    w.kind = P9_TWALK;
    w.fid = 0;
    w.exempt = true;           // this thread's class, so its limit is the cap
    w.component_len = 1;
    w.component[0] = 'f';
    struct p9_rpc rpc;
    for (size_t i = 0; i < sizeof(rpc); i++) ((u8 *)&rpc)[i] = 0;
    rpc.on_complete = full_fid_async_done;

    g_full_fid_async_status = 0x7fffffff;
    int nrc = full ? loom_private_wire_submit(fx_client(), &rpc, &w) : 0x7fffffff;
    int nst = g_full_fid_async_status;
    bool nbuilt = w.built;
    int crc = full ? p9_client_clunk_async(fx_client(), g_ff_fid[0]) : 0x7fffffff;
    enum p9_slot_room owed = crc == 0 ? p9_session_slot_room(&fx_client()->session, true)
                                      : P9_SLOT_FREE;
    g_full_fid_async_status = 0x7fffffff;
    int arc = crc == 0 ? loom_private_wire_submit(fx_client(), &rpc, &w) : 0x7fffffff;
    int ast = g_full_fid_async_status;
    bool again = w.local_again;
    u64 inflight = crc == 0 ? (u64)p9_session_inflight(&fx_client()->session) : 0;
    bool live = up == 0 && !fx_client()->dead;
    full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_EXPECT_EQ((u64)walked, (u64)(P9_SESSION_FIDS_MAX - 1), "the table filled with bound fids");
    TEST_EXPECT_EQ((u64)(s64)nrc, (u64)(s64)-P9_E_NFILE, "an async walk on a table of bound fids: -ENFILE");
    TEST_EXPECT_EQ((u64)(s64)nst, (u64)(s64)-P9_E_NFILE, "its completion carries -ENFILE");
    TEST_ASSERT(!nbuilt, "nothing was built");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "an async close: its Rclunk staged unread");
    TEST_EXPECT_EQ((u64)owed, (u64)P9_SLOT_OWED, "control: a slot reserved for an owed reply");
    TEST_EXPECT_EQ((u64)(s64)arc, (u64)(s64)-P9_E_AGAIN, "an async walk while a reply is owed: -EAGAIN");
    TEST_EXPECT_EQ((u64)(s64)ast, (u64)(s64)-P9_E_AGAIN, "its completion carries -EAGAIN");
    TEST_ASSERT(again, "the wire marks it a local refusal (retryable)");
    TEST_EXPECT_EQ(inflight, 1ull, "only the clunk is in flight");
    TEST_ASSERT(live, "the session lives");
}

static u32 payer_count(const struct FidPayer *fp) {
    return fp ? __atomic_load_n(&fp->count, __ATOMIC_RELAXED) : 0xffffffffu;
}

// A Loom walk's slot is charged to the payer the wire carries, not to the thread
// that builds it (ARCH 21.12 part 5): taken with the slot, given back by a build
// that fails after it and by the fid's Tclunk, and refused EMFILE at the share
// before anything is built.
void test_9p_client_async_walk_charges_its_payer(void) {
    int up = full_fid_up();
    struct p9_session *s = &fx_client()->session;
    struct Proc *p = proc_alloc();
    struct FidPayer *fp = p ? proc_fid_payer(p) : NULL;
    struct loom_service_wire w;
    for (size_t i = 0; i < sizeof(w); i++) ((u8 *)&w)[i] = 0;
    w.kind = P9_TWALK;
    w.payer = fp;
    w.component_len = 1;
    w.component[0] = 'f';
    struct p9_rpc rpc;
    for (size_t i = 0; i < sizeof(rpc); i++) ((u8 *)&rpc)[i] = 0;
    rpc.on_complete = full_fid_async_done;
    bool ready = up == 0 && fp != NULL;

    // A source the session never bound: the build fails with the charge taken.
    w.fid = 77;
    int brc = ready ? loom_private_wire_submit(fx_client(), &rpc, &w) : 0x7fffffff;
    u32 after_failed = payer_count(fp);
    u32 refs_failed = fp ? __atomic_load_n(&fp->refs, __ATOMIC_RELAXED) : 0;

    // Accepted: the slot is the payer's from the build.
    w.fid = 0;
    g_full_fid_async_status = 0x7fffffff;
    int orc = ready ? loom_private_wire_submit(fx_client(), &rpc, &w) : 0x7fffffff;
    u32 in_flight = payer_count(fp);
    // A sync op reads the Rwalk before its own reply.
    u32 other = P9_NOFID;
    struct p9_qid q;
    const u8 nm[] = {'g'};
    int src = orc == 0 ? p9_client_walk_one(fx_client(), 0, &other, nm, sizeof(nm), &q) : 0x7fffffff;
    int ost = g_full_fid_async_status;
    bool share = false;
    void *who = src == 0 ? p9_session_fid_payer_for_test(s, w.new_fid, &share) : NULL;
    u32 bound = payer_count(fp);
    int crc = src == 0 ? p9_client_clunk_async_for(fx_client(), w.new_fid, false) : 0x7fffffff;
    u32 clunked = payer_count(fp);

    // At the share.
    u32 filled = 0;
    while (ready && payer_count(fp) < PROC_FID_SHARE && fid_payer_charge(fp, true) == 0) filled++;
    size_t used0 = p9_session_n_bound_fids(s) + p9_session_n_reserved_slots(s);
    g_full_fid_async_status = 0x7fffffff;
    int mrc = crc == 0 ? loom_private_wire_submit(fx_client(), &rpc, &w) : 0x7fffffff;
    int mst = g_full_fid_async_status;
    bool mbuilt = w.built;
    bool again = w.local_again;
    size_t used1 = p9_session_n_bound_fids(s) + p9_session_n_reserved_slots(s);
    u32 at = payer_count(fp);
    for (u32 i = 0; i < filled; i++) fid_payer_uncharge(fp, true);
    bool live = up == 0 && !fx_client()->dead;
    full_fid_down(up);
    if (p) { p->state = PROC_STATE_ZOMBIE; proc_free(p); }

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_ASSERT(fp != NULL, "premise: another Proc's payer");
    TEST_ASSERT(brc < 0 && brc != -P9_E_MFILE, "a walk from a fid never bound is not built");
    TEST_EXPECT_EQ((u64)after_failed, 0ull, "the failed build gives its charge back");
    TEST_EXPECT_EQ((u64)refs_failed, 1ull, "and the slot's reference with it");
    TEST_EXPECT_EQ((u64)(s64)orc, 0ull, "a walk is accepted");
    TEST_EXPECT_EQ((u64)in_flight, 1ull, "charged once at its build");
    TEST_EXPECT_EQ((u64)(s64)src, 0ull, "control: a sync walk reads its reply");
    TEST_EXPECT_EQ((u64)(s64)ost, 0ull, "it completes");
    TEST_ASSERT(who == fp && share, "the bound slot names the wire's payer, counted in its share");
    TEST_EXPECT_EQ((u64)bound, 1ull, "and is still one charge: the sync walk's is this thread's Proc's");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "its Tclunk is built");
    TEST_EXPECT_EQ((u64)clunked, 0ull, "and gives the charge back");
    TEST_EXPECT_EQ((u64)filled, (u64)PROC_FID_SHARE, "control: the share filled");
    TEST_EXPECT_EQ((u64)(s64)mrc, (u64)(s64)-P9_E_MFILE, "at the share the walk is refused EMFILE");
    TEST_EXPECT_EQ((u64)(s64)mst, (u64)(s64)-P9_E_MFILE, "its completion carries EMFILE");
    TEST_ASSERT(!mbuilt && !again, "nothing is built, and nothing says to try again");
    TEST_EXPECT_EQ((u64)used1, (u64)used0, "no slot is taken");
    TEST_EXPECT_EQ((u64)at, (u64)PROC_FID_SHARE, "and the count stands at the share");
    TEST_ASSERT(live, "the session lives");
}

// =============================================================================
// #349: a transiently-FULL c2s ring is flow-control, NOT session death. Under
// #841 pipelining + concurrent large frames the kernel->server c2s ring can fill
// momentarily; pre-fix, srvconn collapsed ring-full to -1 and client_run marked
// the WHOLE session dead -- killing every in-flight op, including a peer's text
// page-in (the go-build snare:bus + EIO cascade). A full ring is back-pressure:
// a sender asks for room before it builds (client_await_frame_locked) and, told
// no, drains the reply path (pumps itself when there is no reader, else parks)
// until there is room -- the session stays live.
//
// This drives the FAITHFUL production shape on the mq transport (eagain_budget):
// a PRIOR op A (async Tclunk) is in flight with its Rclunk queued; a sync op B
// (Twalk) is told once that there is no room; B self-pumps -> drains A's reply
// (completing A) -> asks again -> B succeeds. Both complete, the session is never
// marked dead. A B that pushed without asking would be refused, which ends the
// session: B would return -P9_E_IO and A complete with it.
// =============================================================================
void test_9p_client_send_backpressure_self_pump(void) {
    int rc = p9_mq_loopback_init(fx_mq(), canonical_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "mq loopback init");
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_mq_loopback_ops_for(fx_mq()), fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init over mq transport");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0),
                   0, "handshake over mq transport");

    // The async-op completion records into a Loom CQ (reuse the proven harness).
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");

    // Bind a fid so op A (an async Tclunk of it) is well-formed.
    u32 fid_a = P9_NOFID;
    TEST_EXPECT_EQ(p9_client_walk_one(fx_client(), 0, &fid_a, (const u8 *)"f", 1, NULL), 0,
                   "walk binds a fid (sync; drains clean)");

    // Op A: async Tclunk(fid_a). Its Rclunk is queued in the FIFO and A stays in
    // flight (no reader has pumped) -- the prior op whose reply B's self-pump drains.
    g_async_op.loom           = l;
    g_async_op.user_data      = 0xA0A0A0A0ULL;
    g_async_op.last_result    = 0x7fffffff;
    g_async_op.completed      = false;
    g_async_op.rpc.on_complete = test_async_on_complete;
    rc = p9_client_submit_async(fx_client(), &g_async_op.rpc, test_build_clunk, &fid_a);
    TEST_EXPECT_EQ(rc, 0, "submit_async(clunk A): A in flight, its reply queued");
    TEST_ASSERT(!g_async_op.completed, "A not completed before B's self-pump drains it");

    // Full until one reply has been read: a transiently-full-but-alive ring.
    p9_mq_loopback_set_eagain_budget(fx_mq(), 1);

    // Op B: sync Twalk. No room -> it pumps (drains A's Rclunk, completing A) ->
    // asks again -> builds, and completes.
    u32 fid_b = P9_NOFID;
    rc = p9_client_walk_one(fx_client(), 0, &fid_b, (const u8 *)"g", 1, NULL);
    TEST_EXPECT_EQ(rc, 0, "sync op B survives c2s back-pressure (self-pump, then room)");

    TEST_EXPECT_EQ((u64)p9_mq_loopback_eagain_budget(fx_mq()), (u64)0,
                   "the reply it read made the room");
    TEST_ASSERT(fx_mq()->refusals > 0, "op B was told that there was no room");
    TEST_ASSERT(g_async_op.completed, "op A completed (its reply drained by B's self-pump)");
    TEST_EXPECT_EQ((u64)(s64)g_async_op.last_result, (u64)0,
                   "op A completed with SUCCESS, not -EIO (the session never died)");
    TEST_ASSERT(!fx_client()->dead, "session stayed LIVE through the back-pressure");

    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_mq_loopback_destroy(fx_mq());
}

// =============================================================================
// #349 R2-F1: the send-flow park is MULTI-WAITER. N Procs share one dev9p client
// (docs/reference/47-9p-client.md), so N senders can be back-pressured at once
// and park concurrently. The original fix parked them on a single `Rendez`, which
// extincts on the 2nd sleeper (rendez.h "Extincts on second sleeper") -- an
// unprivileged SMP panic on exactly the #349 workload (parallel writers filling
// the shared c2s while a third op reads). The fix parks each on its OWN stack
// Rendez via a poll_waiter on c->send_waiters_list; the reader's
// client_send_progress_signal wakes them ALL.
//
// This deterministically exercises the multi-waiter wake the park branch relies
// on: register 2 send-waiters, then run the client_send_progress_signal body
// (bump the generation + wake the list) and assert BOTH are woken with NO
// extinction -- the structural guard against the F1 single-waiter regression (a
// single Rendez could not even hold the 2nd register). The full concurrent
// park->retry->complete loop needs 2 live threads racing the shared client (the
// SMP-gate workload + the deterministic multi-thread harness owed since
// #841/#845/Loom); here the multi-waiter mechanism itself is proven directly.
// =============================================================================
void test_9p_client_send_backpressure_multi_waiter(void) {
    int rc = p9_mq_loopback_init(fx_mq(), canonical_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "mq loopback init");
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_mq_loopback_ops_for(fx_mq()), fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init (send_waiters_list initialized)");

    // Two concurrent back-pressured senders, each parked on its OWN stack Rendez
    // via a hook on the shared send-waiter list. A single Rendez would extinct at
    // the 2nd register/sleeper; the poll_waiter_list holds N.
    struct Rendez      r1, r2;
    struct poll_waiter pw1, pw2;
    rendez_init(&r1);
    rendez_init(&r2);
    poll_waiter_init(&pw1, &r1);
    poll_waiter_init(&pw2, &r2);
    u64 gen = fx_client()->send_progress;
    poll_waiter_list_register(&fx_client()->send_waiters_list, &pw1);
    poll_waiter_list_register(&fx_client()->send_waiters_list, &pw2);
    fx_client()->send_waiters = 2;

    // A reader makes progress -- the client_send_progress_signal body: bump the
    // generation, then wake EVERY parked sender. No extinction => the multi-waiter
    // holds 2; both `ready` => both woken; the bumped generation => each parked
    // sender's send_wait_cond (send_progress != gen) would now flip true on retry.
    fx_client()->send_progress++;
    poll_waiter_list_wake(&fx_client()->send_waiters_list);
    bool moved = fx_client()->send_progress != gen;

    poll_waiter_list_unregister(&pw1);
    poll_waiter_list_unregister(&pw2);
    fx_client()->send_waiters = 0;

    p9_client_destroy(fx_client());
    p9_mq_loopback_destroy(fx_mq());
    TEST_ASSERT(pw1.ready, "sender 1 woken by the shared-list wake");
    TEST_ASSERT(pw2.ready, "sender 2 woken (no single-waiter extinction at the 2nd parker)");
    TEST_ASSERT(moved, "progress generation advanced (the park cond would flip)");
}

// =============================================================================
// #375: every frame is built in the SHARED c->out_buf, and a sender that waits
// for room drops c->lock, so a peer may build ITS frame there meanwhile. A frame
// built before the wait would be gone: an equal-length peer frame (two
// msize-clamped flush Twrites -- the dominant concurrent cold-build shape) went
// out as a clean DUPLICATE with the waiting frame LOST, whose second reply landed
// on the freed-then-reused tag as a WRONG reply -- an Rlerror parses cleanly for
// ANY op (9P has no per-tag wire generation), so a stray Rlerror(ENOENT) poisoned
// a live Twalkgetattr into a persistent negative dentry (the task-#50 S3 ENOENT
// cluster + write-EIO). So the wait comes first (ARCH 21.13).
//
// This test models the peer write DETERMINISTICALLY, single-threaded: the mq
// scribble knob overwrites out_buf during the recv that the self-pump makes with
// the lock dropped (exactly where a peer would build). A sender that had built
// before it waited would push the scribble: the op fails and the session dies.
// =============================================================================
void test_9p_client_room_wait_comes_before_the_build(void) {
    int rc = p9_mq_loopback_init(fx_mq(), canonical_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "mq loopback init");
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_mq_loopback_ops_for(fx_mq()), fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init over mq transport");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0),
                   0, "handshake over mq transport");

    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");

    // Op A: async Tclunk whose Rclunk stays queued -- the reply op B's self-pump
    // will drain with the lock dropped (as in the self_pump test).
    u32 fid_a = P9_NOFID;
    TEST_EXPECT_EQ(p9_client_walk_one(fx_client(), 0, &fid_a, (const u8 *)"f", 1, NULL), 0,
                   "walk binds a fid (sync; drains clean)");
    g_async_op.loom            = l;
    g_async_op.user_data       = 0xB5B5B5B5ULL;
    g_async_op.last_result     = 0x7fffffff;
    g_async_op.completed       = false;
    g_async_op.rpc.on_complete = test_async_on_complete;
    rc = p9_client_submit_async(fx_client(), &g_async_op.rpc, test_build_clunk, &fid_a);
    TEST_EXPECT_EQ(rc, 0, "submit_async(clunk A): A in flight, its reply queued");

    // No room until one reply has been read, and the peer's write: the recv of B's
    // self-pump overwrites the head of the SHARED out_buf, as a peer's build would.
    p9_mq_loopback_set_eagain_budget(fx_mq(), 1);
    p9_mq_loopback_arm_scribble(fx_mq(), fx_client()->out_buf, 64, 1);

    // Op B: sync Twalk. No room -> self-pump (drops c->lock; the recv fires the
    // scribble and drains A's Rclunk) -> room -> build and push.
    u32 fid_b = P9_NOFID;
    rc = p9_client_walk_one(fx_client(), 0, &fid_b, (const u8 *)"g", 1, NULL);
    TEST_EXPECT_EQ(rc, 0, "op B survives a peer that builds in out_buf during its wait (#375)");

    TEST_EXPECT_EQ((u64)p9_mq_loopback_eagain_budget(fx_mq()), (u64)0,
                   "the reply it read made the room");
    TEST_EXPECT_EQ((u64)p9_mq_loopback_scribble_armed(fx_mq()), (u64)0,
                   "the peer-write model actually fired");
    TEST_ASSERT(g_async_op.completed, "op A completed (its reply drained by B's self-pump)");
    TEST_ASSERT(!fx_client()->dead, "session stayed LIVE (no clobbered frame reached the wire)");

    p9_mq_loopback_arm_scribble(fx_mq(), NULL, 0, 0);
    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_mq_loopback_destroy(fx_mq());
}

// #53 regression (revert-probing): an abandon whose Tflush hits transient c2s
// back-pressure (EAGAIN) must NOT latch the SHARED session dead -- it rolls
// the flush back to the pre-#845 ownerless reclaim, and the session stays
// fully usable: the orphan reply drains ownerlessly on the next op's reader
// and the tag pool is restored. Pre-fix, the single EAGAIN marked the whole
// session dead (every peer mount's op then failed -P9_E_IO) -- the #349
// collapse on a different send path.
void test_9p_client_abandon_async_eagain_keeps_session_alive(void) {
    int rc = p9_mq_loopback_init(fx_mq(), canonical_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "mq loopback init");
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_mq_loopback_ops_for(fx_mq()), fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init over mq transport");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname),
                                       aname, sizeof(aname), 0),
                   0, "handshake over mq transport");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");

    // An async op in flight: the mq transport stages its Rgetattr in the ring
    // (undrained -- nothing pumps), so the op is still registered at abandon.
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL),
                   0, "walk root -> a new fid");
    g_async_op.loom        = l;
    g_async_op.user_data   = 0x53535353;
    g_async_op.last_result = 0x7fffffff;
    g_async_op.completed   = false;
    g_async_op.rpc.on_complete = test_async_on_complete;
    rc = p9_client_submit_async(fx_client(), &g_async_op.rpc, test_build_getattr, &fid);
    TEST_EXPECT_EQ(rc, 0, "submit_async succeeds (op in flight)");
    u16 vt = g_async_op.rpc.tag;

    // The abandon's Tflush hits a transiently-full ring: ONE EAGAIN.
    p9_mq_loopback_set_eagain_budget(fx_mq(), 1);
    p9_client_abandon_async(fx_client(), &g_async_op.rpc);
    TEST_EXPECT_EQ((u64)p9_mq_loopback_eagain_budget(fx_mq()), (u64)0,
                   "the flush send consumed the EAGAIN");

    // The #53 core: back-pressure is NOT a break.
    TEST_ASSERT(!fx_client()->dead, "session ALIVE after EAGAIN'd abandon flush");
    TEST_ASSERT(!g_async_op.completed, "abandoned op fired no completion");
    // The rollback restored the pre-#845 shape: the victim tag is still
    // ACTIVE (reserved against reuse until its late reply) and NOT
    // awaiting_flush; the never-sent flush tag was freed.
    TEST_EXPECT_EQ((u64)p9_session_inflight(&fx_client()->session), (u64)1,
                   "victim active; flush tag freed");
    TEST_ASSERT(p9_session_entry(&fx_client()->session, vt)->active, "victim still reserved");
    TEST_ASSERT(!p9_session_entry(&fx_client()->session, vt)->awaiting_flush,
                "victim not awaiting_flush (rolled back)");

    // The ownerless reclaim + live-session proof: a fresh sync op on the SAME
    // session pumps the orphan Rgetattr (clearing the victim tag) and completes.
    u32 fresh = P9_NOFID;
    TEST_EXPECT_EQ(p9_client_walk_one(fx_client(), 0, &fresh, (const u8 *)"g", 1, NULL),
                   0, "a fresh op completes on the still-live session");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&fx_client()->session), (u64)0,
                   "orphan reply drained ownerlessly; tag pool restored");

    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_mq_loopback_destroy(fx_mq());
}

// A full send ring on an ASYNC submit is back-pressure, not a break -- the rule
// the abandon Tflush keeps too (a sync op waits instead). The
// transport pushed zero bytes, so the op completes with the retryable
// -P9_E_AGAIN, it is taken back whole -- the tag, and the fid this Tclunk
// unbound at build, which the server still holds -- and the SHARED session
// keeps serving; resubmitted, the same op goes out. A latched-dead session here
// would fail every op of every Proc that resolves through it.
void test_9p_client_async_send_eagain_keeps_session_alive(void) {
    int rc = p9_mq_loopback_init(fx_mq(), canonical_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "mq loopback init");
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_mq_loopback_ops_for(fx_mq()), fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init over mq transport");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname),
                                       aname, sizeof(aname), 0),
                   0, "handshake over mq transport");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");

    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL),
                   0, "walk root -> a new fid");
    size_t idle  = p9_session_inflight(&fx_client()->session);
    size_t bound = p9_session_n_bound_fids(&fx_client()->session);
    g_async_op.loom            = l;
    g_async_op.user_data       = 0xA6A6A6A6ULL;
    g_async_op.last_result     = 0x7fffffff;
    g_async_op.completed       = false;
    g_async_op.rpc.on_complete = test_async_on_complete;

    p9_mq_loopback_set_eagain_budget(fx_mq(), 1);
    rc = p9_client_submit_async(fx_client(), &g_async_op.rpc, test_build_clunk, &fid);
    TEST_EXPECT_EQ((u64)p9_mq_loopback_eagain_budget(fx_mq()), (u64)0,
                   "the async send met the full ring");
    TEST_EXPECT_EQ((u64)(s64)rc, (u64)(s64)-P9_E_AGAIN,
                   "submit_async returns the retryable -P9_E_AGAIN");
    TEST_ASSERT(g_async_op.completed, "the op completed");
    TEST_EXPECT_EQ((u64)(s64)g_async_op.last_result, (u64)(s64)-P9_E_AGAIN,
                   "its completion carries -P9_E_AGAIN, not a dead session's -EIO");
    TEST_ASSERT(!fx_client()->dead, "the shared session stays LIVE");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&fx_client()->session), (u64)idle,
                   "the never-sent tag is reclaimed");
    TEST_EXPECT_EQ((u64)p9_session_n_bound_fids(&fx_client()->session), (u64)bound,
                   "the never-sent Tclunk's fid is bound again (the server still holds it)");

    g_async_op.last_result = 0x7fffffff;
    g_async_op.completed   = false;
    rc = p9_client_submit_async(fx_client(), &g_async_op.rpc, test_build_clunk, &fid);
    TEST_EXPECT_EQ(rc, 0, "resubmitted, the same op goes out");
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "its reply is demuxed");
    TEST_ASSERT(g_async_op.completed, "the resubmitted op completed");
    TEST_EXPECT_EQ((u64)(s64)g_async_op.last_result, (u64)0, "with success");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&fx_client()->session), (u64)idle,
                   "the tag pool is back to idle");

    loom_unref(l);
    p9_client_destroy(fx_client());
    p9_mq_loopback_destroy(fx_mq());
}

// A full async share is a shortage, not a failure: an ASYNC submit that finds
// the share held sends nothing and completes with the retryable -P9_E_AGAIN (a
// full pool's used to be -EIO, which a poll reported as a socket error), and
// once a reply frees a tag the same op goes out. The share is TP_POOL; the mq
// transport stages every unread reply, so TP_POOL unpumped async ops genuinely
// hold it, while the op share keeps room for the ops a thread waits on. The submit
// itself reads what is there first (refused_submit_reads_first), unless another
// thread is reading.
static struct test_async_op *pool_ops(void) {
    static void *slot;
    return test_fixture(&slot, TP_POOL * sizeof(struct test_async_op));
}
static u32                  g_pool_fids[TP_POOL + 1];

static void test_async_record(struct p9_rpc *rpc, int status,
                              struct p9_dispatch_result *dr) {
    struct test_async_op *op = (struct test_async_op *)rpc;   // rpc is first
    (void)dr;
    op->last_result = (s32)status;
    op->completed   = true;
}

void test_9p_client_async_full_tag_pool_is_eagain(void) {
    int rc = p9_mq_loopback_init(fx_mq(), canonical_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "mq loopback init");
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_mq_loopback_ops_for(fx_mq()), fx_recv_buf(), CLIENT_FRAME);
    TEST_EXPECT_EQ(rc, 0, "client init over mq transport");
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    TEST_EXPECT_EQ(p9_client_handshake(fx_client(), uname, sizeof(uname),
                                       aname, sizeof(aname), 0),
                   0, "handshake over mq transport");
    fx_client()->session.async_max = TP_POOL;

    const u32 N = TP_POOL;
    for (u32 i = 0; i <= N; i++) {
        g_pool_fids[i] = P9_NOFID;
        TEST_EXPECT_EQ(p9_client_walk_one(fx_client(), 0, &g_pool_fids[i],
                                          (const u8 *)"f", 1, NULL),
                       0, "walk binds a fid (sync; drains its own reply)");
    }
    for (u32 i = 0; i < N; i++) {
        pool_ops()[i].loom            = NULL;
        pool_ops()[i].last_result     = 0x7fffffff;
        pool_ops()[i].completed       = false;
        pool_ops()[i].rpc.on_complete = test_async_record;
        TEST_EXPECT_EQ(p9_client_submit_async(fx_client(), &pool_ops()[i].rpc,
                                              test_build_clunk, &g_pool_fids[i]),
                       0, "an async clunk goes out; its reply stays unpumped");
    }
    TEST_ASSERT(!p9_session_async_room(&fx_client()->session, P9_GROW_RECLAIM), "the async share is full");
    TEST_ASSERT(p9_session_has_free_tag(&fx_client()->session), "the op share is not");

    u64 sends = fx_mq()->sends;
    g_async_op.loom            = NULL;
    g_async_op.last_result     = 0x7fffffff;
    g_async_op.completed       = false;
    g_async_op.rpc.on_complete = test_async_record;
    fx_client()->reader_active = true;    // the replies are another reader's
    rc = p9_client_submit_async(fx_client(), &g_async_op.rpc, test_build_clunk,
                                &g_pool_fids[N]);
    fx_client()->reader_active = false;
    TEST_EXPECT_EQ((u64)(s64)rc, (u64)(s64)-P9_E_AGAIN,
                   "a submit that finds the async share full returns -P9_E_AGAIN");
    TEST_ASSERT(g_async_op.completed, "the op completed");
    TEST_EXPECT_EQ((u64)(s64)g_async_op.last_result, (u64)(s64)-P9_E_AGAIN,
                   "its completion carries -P9_E_AGAIN, not -EIO");
    TEST_EXPECT_EQ(fx_mq()->sends, sends, "nothing was sent");
    TEST_ASSERT(!fx_client()->dead, "the session stays LIVE");

    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "one staged reply is demuxed");
    TEST_ASSERT(p9_session_async_room(&fx_client()->session, P9_GROW_RECLAIM), "its share is free again");
    g_async_op.last_result = 0x7fffffff;
    g_async_op.completed   = false;
    rc = p9_client_submit_async(fx_client(), &g_async_op.rpc, test_build_clunk,
                                &g_pool_fids[N]);
    TEST_EXPECT_EQ(rc, 0, "with a tag free, the same op goes out");

    for (u32 i = 0; i < N; i++)
        TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "drain a staged reply");
    u32 ok = 0;
    for (u32 i = 0; i < N; i++)
        if (pool_ops()[i].completed && pool_ops()[i].last_result == 0) ok++;
    TEST_EXPECT_EQ((u64)ok, (u64)N, "every pool op completed with success");
    TEST_ASSERT(g_async_op.completed, "the resubmitted op completed");
    TEST_EXPECT_EQ((u64)(s64)g_async_op.last_result, (u64)0, "with success");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&fx_client()->session), (u64)0,
                   "the tag pool is empty");
    TEST_EXPECT_EQ((u64)fx_client()->session.n_async, (u64)0, "no async op is counted");

    p9_client_destroy(fx_client());
    p9_mq_loopback_destroy(fx_mq());
}

// =============================================================================
// FID-LIFECYCLE section 9: a Tclunk that could not be sent leaves its fid
// bound, for the closer; a Tclunk is never flushed; a flushed or abandoned
// walk's late reply binds its new fid and hands it to the orphan sink.
//
// A dying sender is a thread of a real Proc (kproc never dies), killed the way
// the group-terminate cascade kills a peer: group_exit_msg, then a wake of the
// Rendez it sleeps on, read under its wait_lock (proc_interrupt_terminate_wake's
// per-peer body) -- without the cascade's broadcast IPI, which would wake the
// idle secondaries (test_rendez_death_interrupts_sleep).
//
// The mq transport's recv never blocks, so no thread can sit in it as the
// elected reader. A test that needs a sender parked behind a reader holds the
// reader role itself (reader_active), as a peer blocked in recv would.
// =============================================================================

#define DY_CLUNK_ASYNC  1
#define DY_CLUNK_SYNC   2
#define DY_WALK         3
#define DY_READ         4
#define DY_CLUNK_NOWAIT 5
#define DY_WRITE        6
#define DY_WEFT         7

static struct test_dying g_dy;
static struct {
    int  op;
    u32  fid;
    u32  walked;      // the number a DY_WALK bound, or P9_NOFID
    int  rc;
    bool noted;       // the op runs as a call on signal(7)'s list, SIGCHLD caught
    bool setup_ok;
    bool marked;      // the call's mark as the op returned: the kernel may re-issue it
    u32  claim;       // the claim it held then
    u8   data[16];
    struct p9_weft_geom geom;   // what a DY_WEFT was answered
} g_dyop;

static const struct viv_ksigaction g_dy_hand = { .handler = 0x4000u, .flags = 0,
                                                 .restorer = 0, .mask = 0 };

// A Linux phenotype whose SIGCHLD has a handler (proc_free frees the sigtab).
static bool dy_catch_child_exit(struct Proc *p) {
    p->sigtab = (struct viv_sigtab *)kzalloc(sizeof(struct viv_sigtab), 0);
    if (!p->sigtab) return false;
    p->phenotype = PHENO_LINUX;
    return viv_sigtab_set(p->sigtab, VIV_SIGNOTE_CHILD_EXIT, &g_dy_hand);
}

static void dy_run(void *arg) {
    (void)arg;
    int rc = -1;
    if (g_dyop.noted) {
        // The thread sets up its own Proc before the op, so the post that
        // follows the park sees it.
        g_dyop.setup_ok = dy_catch_child_exit(current_thread()->proc);
        current_thread()->note_interruptible = true;
    }
    if (g_dyop.op == DY_CLUNK_ASYNC)
        rc = p9_client_clunk_async(fx_client(), g_dyop.fid);
    else if (g_dyop.op == DY_CLUNK_SYNC)
        rc = p9_client_clunk(fx_client(), g_dyop.fid);
    else if (g_dyop.op == DY_CLUNK_NOWAIT)
        rc = p9_client_clunk_nowait(fx_client(), g_dyop.fid);
    else if (g_dyop.op == DY_WALK)
        rc = p9_client_walk_one(fx_client(), 0, &g_dyop.walked, (const u8 *)"w", 1, NULL);
    else if (g_dyop.op == DY_WEFT)
        rc = p9_client_weft(fx_client(), g_dyop.fid, &g_dyop.geom);
    else if (g_dyop.op == DY_WRITE) {
        u32 acc = 0;
        rc = p9_client_write(fx_client(), g_dyop.fid, 0, 16, g_dyop.data, &acc);
    } else if (g_dyop.op == DY_READ) {
        u32 got = 0;
        rc = p9_client_read(fx_client(), g_dyop.fid, 0, (u32)sizeof(g_dyop.data),
                            g_dyop.data, &got);
        if (rc == 0) rc = (int)got;
    }
    g_dyop.marked = current_thread()->note_call_unwound;
    g_dyop.claim  = current_thread()->note_claim;
    g_dyop.rc = rc;
}

static bool dy_launch(int op, u32 fid, bool dying, bool noted) {
    g_dyop.op       = op;
    g_dyop.fid      = fid;
    g_dyop.walked   = P9_NOFID;
    g_dyop.rc       = 0x7fffffff;
    g_dyop.noted    = noted;
    g_dyop.setup_ok = false;
    g_dyop.marked   = false;
    g_dyop.claim    = 0xffffffffu;
    for (u32 i = 0; i < sizeof(g_dyop.data); i++) g_dyop.data[i] = 0;
    g_dyop.geom.share_id = 0;
    return test_dying_start(&g_dy, dy_run, NULL, dying);
}

// Run `op` on a thread of a fresh Proc; `dying` publishes its death first.
static bool dy_start(int op, u32 fid, bool dying) {
    return dy_launch(op, fid, dying, /*noted=*/false);
}

// As dy_start, for a Linux-phenotype thread in a call a caught note may
// interrupt (a SIGCHLD handler, note_interruptible).
static bool dy_start_noted(int op, u32 fid) {
    return dy_launch(op, fid, /*dying=*/false, /*noted=*/true);
}

// The server's view: every request it received, in order. With g_rec_clunk_err
// it answers a Tclunk with an Rlerror, as a server may while it clunks the fid.
// It answers the T-type g_rec_bad_reply_to with a reply no parser accepts.
#define DY_REC_MAX  256u
static u32  g_rec_n;
static u8   g_rec_type[DY_REC_MAX];
static bool g_rec_clunk_err;
static u8   g_rec_bad_reply_to;
static u8   g_rec_hold;         // a T-type the server holds unanswered (until flushed)
static bool g_rec_read_err;     // answer a Tread with an Rlerror (g_rlerror_ecode)
static u16  g_rec_last_tag;     // the tag of the last request it received

static int recording_responder(void *ctx, const u8 *req, size_t req_len,
                               u8 *resp, size_t resp_cap) {
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(req, req_len, &size, &type, &tag) != 0)
        return canonical_responder(ctx, req, req_len, resp, resp_cap);
    if (g_rec_n < DY_REC_MAX) g_rec_type[g_rec_n++] = type;
    g_rec_last_tag = tag;
    if (g_rec_hold != 0 && type == g_rec_hold) return 0;   // no reply queued
    if (g_rec_bad_reply_to != 0 && type == g_rec_bad_reply_to) {
        // Two body bytes: an Rlerror carries four, an Rflush none, and an
        // Rwalk's count reads 65535.
        if (resp_cap < 9) return -1;
        u8 r = type == P9_TCLUNK ? P9_RLERROR : (u8)(type + 1);
        const u8 bad[9] = {9, 0, 0, 0, r, (u8)tag, (u8)(tag >> 8), 0xff, 0xff};
        for (u32 i = 0; i < 9; i++) resp[i] = bad[i];
        return 9;
    }
    if ((type == P9_TCLUNK && g_rec_clunk_err) || (type == P9_TREAD && g_rec_read_err))
        return rlerror_responder(ctx, req, req_len, resp, resp_cap);
    return canonical_responder(ctx, req, req_len, resp, resp_cap);
}

static u32 rec_count(u8 type) {
    u32 n = 0;
    for (u32 i = 0; i < g_rec_n; i++)
        if (g_rec_type[i] == type) n++;
    return n;
}

static int dy_client_open(void) {
    g_rec_n            = 0;
    g_rec_clunk_err    = false;
    g_rec_read_err     = false;
    g_rec_bad_reply_to = 0;
    g_rec_hold         = 0;
    if (p9_mq_loopback_init(fx_mq(), recording_responder, NULL) != 0) return -1;
    if (p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                       p9_mq_loopback_ops_for(fx_mq()),
                       fx_recv_buf(), CLIENT_FRAME) != 0) return -1;
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    return p9_client_handshake(fx_client(), uname, sizeof(uname),
                               aname, sizeof(aname), 0);
}

static void dy_client_close(void) {
    if (p9_ops_live()) return;                  // an op thread unreaped keeps it
    p9_client_destroy(fx_client());
    p9_mq_loopback_destroy(fx_mq());
}

static void dy_hold_reader(bool held) {
    spin_lock(&fx_client()->lock);
    fx_client()->reader_active = held;
    spin_unlock(&fx_client()->lock);
}

// Walk a new fid, its number stored in *fid; 1 if it bound.
static u32 dy_bind(u32 *fid) {
    return p9_client_walk_one(fx_client(), 0, fid, (const u8 *)"f", 1, NULL) == 0 ? 1u : 0u;
}

// The number the walk in flight took at its build, or P9_NOFID with none.
static u32 dy_walk_slot(void) {
    u32 fid = P9_NOFID;
    struct p9_outstanding *e;
    spin_lock(&fx_client()->lock);
    for (u32 t = 0; (e = p9_session_next_active(&fx_client()->session, &t)) != NULL; t++)
        if (fid == P9_NOFID && (e->kind == P9_TWALK || e->kind == P9_TWALKGETATTR))
            fid = e->new_fid;
    spin_unlock(&fx_client()->lock);
    return fid;
}

static u32 dy_count_abandoned(void) {
    u32 n = 0;
    struct p9_outstanding *e;
    spin_lock(&fx_client()->lock);
    for (u32 t = 0; (e = p9_session_next_active(&fx_client()->session, &t)) != NULL; t++)
        if (e->abandoned) n++;
    spin_unlock(&fx_client()->lock);
    return n;
}

// A thread already dying when it asks to clunk is refused before the Tclunk
// is built: -P9_E_AGAIN, nothing on the wire, the fid still bound for the
// closer. Before the closer the build unbound the fid, the send was refused,
// and the server kept the fid until the session ended.
void test_9p_client_clunk_dying_keeps_fid_bound(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fids[2] = { P9_NOFID, P9_NOFID };
    TEST_EXPECT_EQ(dy_bind(&fids[0]) + dy_bind(&fids[1]), 2u, "walks bind two fids");
    u64 sends = fx_mq()->sends;

    static const int ops[2]  = { DY_CLUNK_ASYNC, DY_CLUNK_SYNC };
    for (int i = 0; i < 2; i++) {
        TEST_ASSERT(dy_start(ops[i], fids[i], /*dying=*/true), "dying sender");
        TEST_YIELD_UNTIL(test_dying_done(&g_dy));
        test_dying_reap(&g_dy);
        TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)(s64)-P9_E_AGAIN,
                       "a dying clunk is refused with -P9_E_AGAIN");
        TEST_ASSERT(p9_session_fid_bound(&fx_client()->session, fids[i]),
                    "the fid is still bound");
        TEST_EXPECT_EQ((u64)p9_session_inflight(&fx_client()->session), (u64)0,
                       "no tag held");
        TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&fx_client()->session), (u64)0,
                       "no slot held");
    }
    TEST_EXPECT_EQ(fx_mq()->sends, sends, "no Tclunk reached the wire");
    TEST_ASSERT(!fx_client()->dead, "the session stays live");

    // What the closer does: a live thread sends both.
    TEST_EXPECT_EQ(p9_client_clunk_async(fx_client(), fids[0]), 0, "live async clunk");
    TEST_EXPECT_EQ(p9_client_clunk(fx_client(), fids[1]), 0, "live sync clunk");
    TEST_ASSERT(!p9_session_fid_bound(&fx_client()->session, fids[0]) &&
                !p9_session_fid_bound(&fx_client()->session, fids[1]), "both clunked");
    TEST_EXPECT_EQ((u64)rec_count(P9_TCLUNK), (u64)2, "the server saw both Tclunks");
    dy_client_close();
}

// One thread's reply read by another: it is in the waiter's memory before the
// reader's own reply, or any later one, lands on the frame it came in.
void test_9p_client_reader_delivers_anothers_bytes(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "a fid");
    dy_hold_reader(true);
    TEST_ASSERT(dy_start(DY_READ, fid, /*dying=*/false), "a reading thread");
    TEST_YIELD_UNTIL(test_dying_parked(&g_dy) &&
                     p9_session_inflight(&fx_client()->session) == 1);
    TEST_EXPECT_EQ((u64)rec_count(P9_TREAD), (u64)1, "its Tread is answered, and nobody reads");
    dy_hold_reader(false);

    u8 target[8] = { 0 };
    u16 target_len = sizeof(target);
    int rc = p9_client_readlink(fx_client(), fid, target, &target_len);
    TEST_YIELD_UNTIL(test_dying_done(&g_dy));
    test_dying_reap(&g_dy);
    TEST_EXPECT_EQ(rc, 0, "the reader's own call");
    TEST_ASSERT(target_len == 4 && target[0] == '/' && target[3] == 'p', "with its own bytes");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)5, "the other's read ends with its count");
    TEST_ASSERT(g_dyop.data[0] == 'h' && g_dyop.data[1] == 'e' && g_dyop.data[4] == 'o' &&
                g_dyop.data[5] == 0, "and its bytes, not the later frame's");
    dy_client_close();
}

// A reader that was killed has returned, and what it read into is somebody else's by
// now: the answer that comes late does not go there.
void test_9p_client_late_reply_finds_no_memory(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "a fid");
    dy_hold_reader(true);
    TEST_ASSERT(dy_start(DY_READ, fid, /*dying=*/false), "a reading thread");
    TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && rec_count(P9_TREAD) == 1);
    test_dying_kill(&g_dy);
    TEST_YIELD_UNTIL(test_dying_done(&g_dy));
    test_dying_reap(&g_dy);
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)(s64)-P9_E_IO, "its read failed");
    for (u32 i = 0; i < sizeof(g_dyop.data); i++) g_dyop.data[i] = 0xA5;
    dy_hold_reader(false);
    int  late = p9_client_reader_pump_ready(fx_client()), flushed = p9_client_reader_pump_ready(fx_client());
    bool alone = true;
    for (u32 i = 0; i < sizeof(g_dyop.data); i++) alone = alone && g_dyop.data[i] == 0xA5;
    TEST_EXPECT_EQ(late, 1, "the late Rread");
    TEST_ASSERT(alone, "writes nothing where its reader had asked for it");
    TEST_EXPECT_EQ(flushed, 1, "the Rflush");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&fx_client()->session), (u64)0, "and the tags are free");
    TEST_ASSERT(!fx_client()->dead, "the session stays live");
    dy_client_close();
}

// A clunk that dies while it waits for room has built nothing: -P9_E_AGAIN, no
// tag and no slot held at any time, and its fid bound throughout, for the closer.
// Sync and async.
void test_9p_client_clunk_killed_while_parked(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fids[2] = { P9_NOFID, P9_NOFID };
    TEST_EXPECT_EQ(dy_bind(&fids[0]) + dy_bind(&fids[1]), 2u, "walks bind two fids");

    static const int ops[2]  = { DY_CLUNK_ASYNC, DY_CLUNK_SYNC };
    for (int i = 0; i < 2; i++) {
        u64 sends = fx_mq()->sends, refusals = fx_mq()->refusals;
        dy_hold_reader(true);
        p9_mq_loopback_set_eagain_budget(fx_mq(), 1);  // the Tclunk meets a full c2s ring
        TEST_ASSERT(dy_start(ops[i], fids[i], /*dying=*/false), "sender");
        TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && fx_client()->send_waiters == 1);
        TEST_ASSERT(p9_session_fid_bound(&fx_client()->session, fids[i]),
                    "nothing is built while it waits: the fid is bound");
        TEST_EXPECT_EQ((u64)p9_session_inflight(&fx_client()->session), (u64)0, "it holds no tag");
        TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&fx_client()->session), (u64)0,
                       "and no slot");
        test_dying_kill(&g_dy);
        TEST_YIELD_UNTIL(test_dying_done(&g_dy));
        test_dying_reap(&g_dy);
        dy_hold_reader(false);
        TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)(s64)-P9_E_AGAIN,
                       "not sent: -P9_E_AGAIN");
        TEST_ASSERT(p9_session_fid_bound(&fx_client()->session, fids[i]),
                    "the fid is bound still");
        TEST_EXPECT_EQ((u64)p9_session_inflight(&fx_client()->session), (u64)0,
                       "the tag is free");
        TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&fx_client()->session), (u64)0,
                       "no slot held");
        TEST_ASSERT(fx_mq()->refusals > refusals, "it met the full ring");
        TEST_EXPECT_EQ(fx_mq()->sends, sends, "nothing reached the wire");
    }
    p9_mq_loopback_set_eagain_budget(fx_mq(), 0);
    TEST_ASSERT(!fx_client()->dead, "the session stays live");
    TEST_EXPECT_EQ(p9_client_clunk_async(fx_client(), fids[0]), 0, "live async clunk");
    TEST_EXPECT_EQ(p9_client_clunk(fx_client(), fids[1]), 0, "live sync clunk");
    TEST_EXPECT_EQ((u64)rec_count(P9_TCLUNK), (u64)2, "the server saw both Tclunks");
    dy_client_close();
}

// ARCH 21.12: a fid queued to the closer is owed no reply until its Tclunk is on
// the wire, and its closer may wait for room as long as the server does not read.
// A walk on the full table parks meanwhile and leaves the reader's role alone, and the
// end of the queuing without a Tclunk (its closer gave up: here it is killed) wakes it:
// every slot is bound, -ENFILE.
void test_9p_client_full_fid_staged_slot_parks(void) {
    int up = full_fid_up();
    u32 walked = up == 0 ? full_fid_fill(FULL_FID_USER) : 0;
    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_ASSERT(walked == FULL_FID_USER - 1, "the table filled with bound fids");
    u64 sends = fx_mq()->sends, refusals = fx_mq()->refusals;

    TEST_EXPECT_EQ(p9_client_fid_queue(fx_client(), g_ff_fid[0], /*exempt=*/false), 0, "queued");
    dy_hold_reader(true);                            // the closer parks rather than pumps
    p9_mq_loopback_set_eagain_budget(fx_mq(), 1);      // its Tclunk meets a full c2s ring
    TEST_ASSERT(dy_start(DY_CLUNK_ASYNC, g_ff_fid[0], /*dying=*/false), "closer");
    TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && fx_client()->send_waiters == 1);
    refusals = fx_mq()->refusals - refusals;
    p9_mq_loopback_set_eagain_budget(fx_mq(), 0);      // room for the walk; the closer sleeps on
    enum p9_slot_room staged = p9_session_slot_room(&fx_client()->session, false);
    u64 reserved = (u64)p9_session_n_reserved_slots(&fx_client()->session);
    dy_hold_reader(false);                           // no reader: a walk that reads elects itself
    g_fw_rc = 0x7fffffff;
    g_fw_fid = P9_NOFID;
    TEST_ASSERT(test_dying_start(&g_fw, full_fid_walker, NULL, /*dead_now=*/false), "walker");
    TEST_YIELD_UNTIL((test_dying_parked(&g_fw) && fx_client()->send_waiters == 2) ||
                     test_dying_done(&g_fw));
    bool parked = !test_dying_done(&g_fw);
    test_dying_kill(&g_dy);
    TEST_YIELD_UNTIL(test_dying_done(&g_dy));
    p9_client_fid_unqueue(fx_client(), g_ff_fid[0]); // as the closer's server does (closer_serve)
    TEST_YIELD_UNTIL(test_dying_done(&g_fw));
    test_dying_reap(&g_dy);
    test_dying_reap(&g_fw);
    u64 reserved_after = (u64)p9_session_n_reserved_slots(&fx_client()->session);
    bool bound = p9_session_fid_bound(&fx_client()->session, g_ff_fid[0]);
    bool live = !fx_client()->dead;
    u64 sent = fx_mq()->sends - sends;
    full_fid_down(up);

    TEST_ASSERT(refusals > 0, "control: the closer met the full ring");
    TEST_EXPECT_EQ((u64)staged, (u64)P9_SLOT_STAGED,
        "control: the table is full and all that could free a slot is a queued fid");
    TEST_EXPECT_EQ(reserved, 0ull, "control: its closer holds no reservation while it waits");
    TEST_ASSERT(parked, "the walk parks while no reply is owed -- it does not read");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)(s64)-P9_E_AGAIN, "the closer sent nothing");
    TEST_EXPECT_EQ((u64)(s64)g_fw_rc, (u64)(s64)-P9_E_NFILE,
        "the end of the queuing wakes the walk: every slot bound, -ENFILE");
    TEST_ASSERT(bound, "the closer's fid is bound");
    TEST_EXPECT_EQ(reserved_after, 0ull, "no slot reserved");
    TEST_EXPECT_EQ(sent, 0ull, "nothing reached the wire");
    TEST_ASSERT(live, "the session lives");
}

// A clunk that finds the tag pool full drains replies until a tag frees. One
// that dies while parked there has built nothing, so its fid is still bound,
// and it is told -P9_E_AGAIN -- not -P9_E_IO, which would strand the fid.
void test_9p_client_clunk_killed_in_tag_drain(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    fx_client()->session.ops_max = TP_POOL;
    const u32 n = TP_POOL;
    u32 fids[TP_POOL + 1];
    u32 bound = 0;
    for (u32 i = 0; i <= n; i++) bound += dy_bind(&fids[i]);
    TEST_EXPECT_EQ(bound, n + 1, "walks bind n + 1 fids");
    for (u32 i = 0; i < n; i++)
        TEST_EXPECT_EQ(p9_client_clunk_async(fx_client(), fids[i]), 0, "fill the op share");
    TEST_ASSERT(!p9_session_has_free_tag(&fx_client()->session), "the op share is full");
    u64 sends = fx_mq()->sends;

    dy_hold_reader(true);
    TEST_ASSERT(dy_start(DY_CLUNK_ASYNC, fids[n], /*dying=*/false), "sender");
    TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && fx_client()->send_waiters == 1);
    test_dying_kill(&g_dy);
    TEST_YIELD_UNTIL(test_dying_done(&g_dy));
    test_dying_reap(&g_dy);
    dy_hold_reader(false);
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)(s64)-P9_E_AGAIN,
                   "a death in the tag drain is -P9_E_AGAIN");
    TEST_ASSERT(p9_session_fid_bound(&fx_client()->session, fids[n]), "the fid is still bound");
    TEST_EXPECT_EQ(fx_mq()->sends, sends, "nothing was sent");

    TEST_EXPECT_EQ(p9_client_clunk_async(fx_client(), fids[n]), 0,
                   "a live clunk drains a reply, then sends");
    TEST_ASSERT(!p9_session_fid_bound(&fx_client()->session, fids[n]), "clunked");
    TEST_ASSERT(!fx_client()->dead, "the session stays live");
    dy_client_close();
}

// A clunk from a thread no death reaches (dec-2026-10-07-exit-close, part A)
// never waits for its server. On a full op share it is refused before the
// build, the fid still bound for the closer, where a clunk that may wait
// drains for a tag: with the reader held, that one would park.
void test_9p_client_nowait_clunk_full_share_defers(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    fx_client()->session.ops_max = TP_POOL;
    const u32 n = TP_POOL;
    u32 fids[TP_POOL + 1];
    u32 bound = 0;
    for (u32 i = 0; i <= n; i++) bound += dy_bind(&fids[i]);
    TEST_EXPECT_EQ(bound, n + 1, "walks bind n + 1 fids");
    for (u32 i = 0; i < n; i++)
        TEST_EXPECT_EQ(p9_client_clunk_async(fx_client(), fids[i]), 0, "fill the op share");
    TEST_ASSERT(!p9_session_has_free_tag(&fx_client()->session), "the op share is full");
    u64 sends = fx_mq()->sends;

    // The reader is held and the thread reaped before any assert: a clunk
    // that waited (the RED case) is killed out of its park here.
    dy_hold_reader(true);
    bool started = dy_start(DY_CLUNK_NOWAIT, fids[n], /*dying=*/false);
    TEST_YIELD_UNTIL_SOFT(!started || test_dying_done(&g_dy));
    bool returned = started && test_dying_done(&g_dy);
    if (started && !returned) {
        test_dying_kill(&g_dy);
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_dy));
    }
    if (started) test_dying_reap(&g_dy);
    dy_hold_reader(false);
    int  rc   = g_dyop.rc;
    bool held = p9_session_fid_bound(&fx_client()->session, fids[n]);
    u64  sent = fx_mq()->sends - sends;
    // The control, one variable away: a clunk that may wait drains, then sends.
    int  wrc     = p9_client_clunk_async(fx_client(), fids[n]);
    bool clunked = !p9_session_fid_bound(&fx_client()->session, fids[n]);
    dy_client_close();

    TEST_ASSERT(started, "sender");
    TEST_ASSERT(returned, "the clunk returned without waiting for a tag");
    TEST_EXPECT_EQ((u64)(s64)rc, (u64)(s64)-P9_E_AGAIN, "refused: -P9_E_AGAIN");
    TEST_ASSERT(held, "the fid is still bound, for the closer");
    TEST_EXPECT_EQ(sent, 0ull, "nothing was sent");
    TEST_EXPECT_EQ((u64)(s64)wrc, 0ull, "a clunk that may wait drains a reply, then sends");
    TEST_ASSERT(clunked, "clunked");
}

// The same on a full request ring: it is refused before the build -- -P9_E_AGAIN,
// no tag taken, the fid still bound -- where a clunk that may wait parks for room.
void test_9p_client_nowait_clunk_full_ring_defers(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
    u64 sends = fx_mq()->sends, refusals = fx_mq()->refusals;

    dy_hold_reader(true);
    p9_mq_loopback_set_eagain_budget(fx_mq(), 1);  // the Tclunk meets a full c2s ring
    bool started = dy_start(DY_CLUNK_NOWAIT, fid, /*dying=*/false);
    TEST_YIELD_UNTIL_SOFT(!started || test_dying_done(&g_dy));
    bool returned = started && test_dying_done(&g_dy);
    if (started && !returned) {
        test_dying_kill(&g_dy);
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_dy));
    }
    if (started) test_dying_reap(&g_dy);
    dy_hold_reader(false);
    int  rc       = g_dyop.rc;
    bool held     = p9_session_fid_bound(&fx_client()->session, fid);
    u64  inflight = (u64)p9_session_inflight(&fx_client()->session);
    u64  reserved = (u64)p9_session_n_reserved_slots(&fx_client()->session);
    refusals      = fx_mq()->refusals - refusals;
    p9_mq_loopback_set_eagain_budget(fx_mq(), 0);
    u64  sent     = fx_mq()->sends - sends;
    int  wrc      = p9_client_clunk_async(fx_client(), fid);
    u64  tclunks  = (u64)rec_count(P9_TCLUNK);
    dy_client_close();

    TEST_ASSERT(started, "sender");
    TEST_ASSERT(returned, "the clunk returned without waiting for ring space");
    TEST_EXPECT_EQ((u64)(s64)rc, (u64)(s64)-P9_E_AGAIN, "refused: -P9_E_AGAIN");
    TEST_ASSERT(held, "the fid is still bound, for the closer");
    TEST_EXPECT_EQ(inflight, 0ull, "no tag held");
    TEST_EXPECT_EQ(reserved, 0ull, "no slot held");
    TEST_ASSERT(refusals > 0, "it met the full ring");
    TEST_EXPECT_EQ(sent, 0ull, "nothing reached the wire");
    TEST_EXPECT_EQ((u64)(s64)wrc, 0ull, "a clunk that may wait sends it");
    TEST_EXPECT_EQ(tclunks, 1ull, "the server saw one Tclunk");
}

// A Tclunk is never flushed (flush(5)): a flush the server honours would
// cancel the clunk, and the fid -- unbound at the build -- would stay live on
// the server with nobody left to clunk it. A sync clunk whose waiter dies
// leaves its Tclunk in flight without an owner, and the Rclunk drains
// ownerless like an asynchronous clunk's.
void test_9p_client_clunk_dying_waiter_sends_no_flush(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");

    dy_hold_reader(true);
    TEST_ASSERT(dy_start(DY_CLUNK_SYNC, fid, /*dying=*/false), "sender");
    TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && rec_count(P9_TCLUNK) == 1);
    test_dying_kill(&g_dy);
    TEST_YIELD_UNTIL(test_dying_done(&g_dy));
    test_dying_reap(&g_dy);
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)0, "the Tclunk is on the wire: it will happen");
    TEST_EXPECT_EQ((u64)rec_count(P9_TFLUSH), (u64)0, "a Tclunk is never flushed");
    TEST_ASSERT(!p9_session_fid_bound(&fx_client()->session, fid), "unbound at the build");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&fx_client()->session), (u64)1,
                   "the Tclunk is in flight without an owner");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&fx_client()->session), (u64)1,
                   "it keeps its slot until the Rclunk");

    dy_hold_reader(false);
    u64 oc = fx_client()->demux_orphan_clunk;
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "the Rclunk drains");
    TEST_EXPECT_EQ(fx_client()->demux_orphan_clunk, oc + 1, "as an ownerless Rclunk");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&fx_client()->session), (u64)0, "tag freed");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&fx_client()->session), (u64)0,
                   "slot released");
    TEST_EXPECT_EQ(fx_client()->demux_orphan, (u64)0, "no unexplained frame");
    TEST_ASSERT(!fx_client()->dead, "the session stays live");
    dy_client_close();
}

static u32 g_sink_n;
static u32 g_sink_fid;

static int test_orphan_sink(void *arg, u32 fid, bool exempt) {
    (void)arg;
    (void)exempt;
    g_sink_n++;
    g_sink_fid = fid;
    return 0;
}

// flush(5): a walk whose owner died is flushed, and a reply that arrives
// before the Rflush is honoured. The late Rwalk binds the walk's new fid,
// which nobody owns, so the client hands it to the orphan sink -- the closer,
// in production (p9_attached_root_spoor installs it).
void test_9p_client_flushed_walk_late_reply_to_sink(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    g_sink_n   = 0;
    g_sink_fid = P9_NOFID;
    p9_client_set_orphan_sink(fx_client(), test_orphan_sink, NULL);

    dy_hold_reader(true);
    TEST_ASSERT(dy_start(DY_WALK, P9_NOFID, /*dying=*/false), "walker");
    TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && rec_count(P9_TWALK) == 1);
    u32 wfid = dy_walk_slot();
    TEST_ASSERT(wfid != P9_NOFID, "the walk in flight holds its number");
    test_dying_kill(&g_dy);
    TEST_YIELD_UNTIL(test_dying_done(&g_dy));
    test_dying_reap(&g_dy);
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)(s64)-P9_E_IO, "the dead owner's walk failed");
    TEST_EXPECT_EQ((u64)rec_count(P9_TFLUSH), (u64)1, "and was flushed");
    TEST_ASSERT(!p9_session_fid_bound(&fx_client()->session, wfid), "its Rwalk is still queued");

    dy_hold_reader(false);
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "the late Rwalk");
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "the Rflush");
    TEST_ASSERT(p9_session_fid_bound(&fx_client()->session, wfid),
                "the late Rwalk is honoured: the walk's fid bound");
    TEST_EXPECT_EQ((u64)g_sink_n, (u64)1, "the fid went to the orphan sink");
    TEST_EXPECT_EQ((u64)g_sink_fid, (u64)wfid, "the walk's fid");
    TEST_EXPECT_EQ(fx_client()->orphan_handed, (u64)1, "counted as handed");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&fx_client()->session), (u64)0, "tags freed");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&fx_client()->session), (u64)0,
                   "no slot held");
    TEST_EXPECT_EQ(fx_client()->demux_orphan, (u64)0, "no unexplained frame");

    TEST_EXPECT_EQ(p9_client_clunk_async(fx_client(), wfid), 0, "the closer's clunk");
    dy_client_close();
}

// An op that mutates loses its owner: the server may have run it, or may yet,
// nobody will invalidate for it, and the client cannot name what it touched.
#define DY_QID 0x700u
static u8 g_dy_page[LARDER_PAGE_SIZE];

static void dy_larder_fill(void) {
    struct larder *l = &fx_client()->larder;
    u64 seq = larder_gen_snapshot(l);
    struct t_stat st;
    for (size_t i = 0; i < sizeof(st); i++) ((u8 *)&st)[i] = 0;
    st.mode = 0644; st.qid_path = DY_QID; st.size = LARDER_PAGE_SIZE;
    larder_attr_install(l, seq, DY_QID, /*cvers=*/1, &st, NULL);
    larder_dentry_install(l, seq, 0x500, "f", 1, DY_QID, /*negative=*/false);
    larder_page_install(l, seq, DY_QID, 0, /*cvers=*/1, g_dy_page, LARDER_PAGE_SIZE);
}

// How much of dy_larder_fill still serves: 3 for all, 0 for none.
static u32 dy_larder_entries(void) {
    struct larder *l = &fx_client()->larder;
    struct t_stat st;
    u64 seq, child;
    u32 n = 0;
    if (larder_attr_serve(l, DY_QID, &st, &seq)) n++;
    if (larder_dentry_lookup(l, 0x500, "f", 1, &child)) n++;
    if (larder_pages_cover(l, DY_QID, /*cvers=*/1, LARDER_PAGE_SIZE)) n++;
    return n;
}

void test_9p_client_dying_mutator_forgets_larder(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
    dy_larder_fill();
    TEST_EXPECT_EQ(dy_larder_entries(), 3u, "the fixture serves all three kinds");

    // A read leaves the cache alone: the control, one variable away.
    dy_hold_reader(true);
    TEST_ASSERT(dy_start(DY_READ, fid, /*dying=*/false), "a reader");
    TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && rec_count(P9_TREAD) == 1);
    test_dying_kill(&g_dy);
    TEST_YIELD_UNTIL(test_dying_done(&g_dy));
    test_dying_reap(&g_dy);
    dy_hold_reader(false);
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "the late Rread");
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "its Rflush");
    TEST_EXPECT_EQ(dy_larder_entries(), 3u, "a killed read forgets nothing");

    // A write: gone at the kill, and a fill in flight from before it installs
    // nothing. Filled again in the window, gone again at the late reply. The
    // Rflush behind that reply has nothing more to do.
    dy_hold_reader(true);
    TEST_ASSERT(dy_start(DY_WRITE, fid, /*dying=*/false), "a writer");
    TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && rec_count(P9_TWRITE) == 1);
    TEST_EXPECT_EQ(dy_larder_entries(), 3u, "the write is in flight, its owner alive");
    u64 seq0 = larder_gen_snapshot(&fx_client()->larder);
    test_dying_kill(&g_dy);
    TEST_YIELD_UNTIL(test_dying_done(&g_dy));
    test_dying_reap(&g_dy);
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)(s64)-P9_E_IO, "the dead owner's write failed");
    TEST_EXPECT_EQ(dy_larder_entries(), 0u, "the kill forgets every entry");
    struct t_stat st;
    for (size_t i = 0; i < sizeof(st); i++) ((u8 *)&st)[i] = 0;
    st.mode = 0644; st.qid_path = DY_QID;
    larder_attr_install(&fx_client()->larder, seq0, DY_QID, 1, &st, NULL);
    u64 sq;
    TEST_ASSERT(!larder_attr_serve(&fx_client()->larder, DY_QID, &st, &sq),
                "and a fill read before it installs nothing");
    dy_larder_fill();
    TEST_EXPECT_EQ(dy_larder_entries(), 3u, "a fill after the kill installs");
    dy_hold_reader(false);
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "the late Rwrite");
    TEST_EXPECT_EQ(dy_larder_entries(), 0u, "says the write ran: forgotten again");
    dy_larder_fill();
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "its Rflush");
    TEST_EXPECT_EQ(dy_larder_entries(), 3u, "finds nothing more to do");

    // The server never answers the write, and answers the flush.
    g_rec_hold = P9_TWRITE;
    u32 w0 = rec_count(P9_TWRITE);
    dy_hold_reader(true);
    TEST_ASSERT(dy_start(DY_WRITE, fid, /*dying=*/false), "a second writer");
    TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && rec_count(P9_TWRITE) == w0 + 1);
    test_dying_kill(&g_dy);
    TEST_YIELD_UNTIL(test_dying_done(&g_dy));
    test_dying_reap(&g_dy);
    dy_larder_fill();
    dy_hold_reader(false);
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "the lone Rflush");
    TEST_EXPECT_EQ(dy_larder_entries(), 0u, "forgets what was filled before it");
    g_rec_hold = 0;

    TEST_EXPECT_EQ(fx_client()->demux_orphan, (u64)0, "no unexplained frame");
    TEST_ASSERT(!fx_client()->dead, "the session stays live");
    TEST_EXPECT_EQ(p9_client_clunk_async(fx_client(), fid), 0, "a live clunk");
    dy_client_close();
}

// A walk whose owner died and whose Tflush met a full c2s ring is abandoned
// without a flush (#53). Its late reply frees the tag and binds the fid all
// the same. No sink is installed here, so the client keeps the fid: it dies
// with the session.
void test_9p_client_abandoned_walk_late_reply_kept(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");

    dy_hold_reader(true);
    TEST_ASSERT(dy_start(DY_WALK, P9_NOFID, /*dying=*/false), "walker");
    TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && rec_count(P9_TWALK) == 1);
    u32 wfid = dy_walk_slot();
    TEST_ASSERT(wfid != P9_NOFID, "the walk in flight holds its number");
    p9_mq_loopback_set_eagain_budget(fx_mq(), 1);  // the owner's Tflush meets a full ring
    test_dying_kill(&g_dy);
    TEST_YIELD_UNTIL(test_dying_done(&g_dy));
    test_dying_reap(&g_dy);
    TEST_EXPECT_EQ((u64)p9_mq_loopback_eagain_budget(fx_mq()), (u64)0,
                   "the Tflush met the full ring");
    TEST_EXPECT_EQ((u64)rec_count(P9_TFLUSH), (u64)0, "no Tflush reached the server");
    TEST_EXPECT_EQ((u64)dy_count_abandoned(), (u64)1, "the walk is abandoned");

    dy_hold_reader(false);
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "the late Rwalk");
    TEST_ASSERT(p9_session_fid_bound(&fx_client()->session, wfid), "the late Rwalk bound the walk's fid");
    TEST_EXPECT_EQ(fx_client()->orphan_kept, (u64)1, "with no sink the fid is kept");
    TEST_EXPECT_EQ(fx_client()->orphan_handed, (u64)0, "and not handed");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&fx_client()->session), (u64)0, "tag freed");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&fx_client()->session), (u64)0,
                   "no slot held");
    TEST_EXPECT_EQ(fx_client()->demux_orphan, (u64)0, "no unexplained frame");

    TEST_EXPECT_EQ(p9_client_clunk_async(fx_client(), wfid), 0, "a live clunk");
    dy_client_close();
}

// A Tclunk is never flushed, however its owner goes. An asynchronous one that
// is abandoned stays in flight without an owner, like p9_client_clunk_async's,
// and its Rclunk drains ownerless. A flush the server honoured would cancel
// the clunk, and the fid -- unbound at the build -- would stay on the server.
static bool          g_dy_fired;
static struct p9_rpc g_dy_rpc;

static void dy_on_complete(struct p9_rpc *rpc, int status,
                           struct p9_dispatch_result *dr) {
    (void)rpc; (void)status; (void)dr;
    g_dy_fired = true;
}

void test_9p_client_abandoned_async_clunk_not_flushed(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
    g_dy_fired = false;
    for (size_t i = 0; i < sizeof(g_dy_rpc); i++) ((u8 *)&g_dy_rpc)[i] = 0;
    g_dy_rpc.on_complete = dy_on_complete;
    TEST_EXPECT_EQ(p9_client_submit_async(fx_client(), &g_dy_rpc, test_build_clunk, &fid), 0,
                   "an async Tclunk in flight");
    p9_client_abandon_async(fx_client(), &g_dy_rpc);
    TEST_EXPECT_EQ((u64)rec_count(P9_TFLUSH), (u64)0, "an abandoned Tclunk is not flushed");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&fx_client()->session), (u64)1,
                   "the Tclunk alone is in flight");
    TEST_ASSERT(!p9_session_fid_bound(&fx_client()->session, fid), "unbound at the build");

    u64 oc = fx_client()->demux_orphan_clunk;
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "the Rclunk drains");
    TEST_EXPECT_EQ(fx_client()->demux_orphan_clunk, oc + 1, "as an ownerless Rclunk");
    TEST_ASSERT(!g_dy_fired, "the abandoned op completes nothing");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&fx_client()->session), (u64)0, "tag freed");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&fx_client()->session), (u64)0,
                   "slot released");
    TEST_EXPECT_EQ(fx_client()->demux_orphan, (u64)0, "no unexplained frame");
    TEST_ASSERT(!fx_client()->dead, "the session stays live");
    dy_client_close();
}

// A server may answer a Tclunk with an Rlerror; the fid is clunked all the
// same. For a Tclunk without an owner that reply is the clunk's, not a stray:
// it frees the tag and the slot, and it is not reported as an ownerless frame.
void test_9p_client_clunk_rlerror_drains_as_clunk(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
    g_rec_clunk_err = true;
    TEST_EXPECT_EQ(p9_client_clunk_async(fx_client(), fid), 0, "an async Tclunk");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&fx_client()->session), (u64)1,
                   "it keeps its slot until the reply");

    u64 oc = fx_client()->demux_orphan_clunk;
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "the Rlerror drains");
    TEST_EXPECT_EQ(fx_client()->demux_orphan_clunk, oc + 1, "as the clunk's reply");
    TEST_EXPECT_EQ(fx_client()->demux_orphan, (u64)0, "not as an unexplained frame");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&fx_client()->session), (u64)0, "tag freed");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&fx_client()->session), (u64)0,
                   "slot released");
    TEST_ASSERT(!p9_session_fid_bound(&fx_client()->session, fid), "the fid is gone");
    TEST_ASSERT(!fx_client()->dead, "the session stays live");
    g_rec_clunk_err = false;
    dy_client_close();
}

// A reply that fails to parse, to a Tclunk nobody owns, leaves its tag and slot
// held. The session fails closed, as it does for an owned op's; before, the
// ownerless arm dropped the failure and the slot leaked without a word.
void test_9p_client_clunk_malformed_reply_fails_closed(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
    g_rec_bad_reply_to = P9_TCLUNK;
    TEST_EXPECT_EQ(p9_client_clunk_async(fx_client(), fid), 0, "an async Tclunk");

    u64 oc = fx_client()->demux_orphan_clunk;
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "the malformed Rlerror");
    TEST_EXPECT_EQ(fx_client()->demux_orphan_clunk, oc + 1, "reached the clunk's arm");
    TEST_ASSERT(fx_client()->dead, "the session failed closed");
    TEST_EXPECT_EQ(fx_client()->demux_orphan, (u64)0, "no unexplained frame");
    g_rec_bad_reply_to = 0;
    dy_client_close();
}

// So can the late reply of a walk abandoned without a flush: it is dispatched
// against the walk's tag, and a failure leaves that tag held.
void test_9p_client_abandoned_walk_malformed_late_reply_fails_closed(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    g_rec_bad_reply_to = P9_TWALK;

    dy_hold_reader(true);
    TEST_ASSERT(dy_start(DY_WALK, P9_NOFID, /*dying=*/false), "walker");
    TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && rec_count(P9_TWALK) == 1);
    u32 wfid = dy_walk_slot();
    TEST_ASSERT(wfid != P9_NOFID, "the walk in flight holds its number");
    p9_mq_loopback_set_eagain_budget(fx_mq(), 1);  // the owner's Tflush meets a full ring
    test_dying_kill(&g_dy);
    TEST_YIELD_UNTIL(test_dying_done(&g_dy));
    test_dying_reap(&g_dy);
    TEST_EXPECT_EQ((u64)p9_mq_loopback_eagain_budget(fx_mq()), (u64)0,
                   "the Tflush met the full ring");
    TEST_EXPECT_EQ((u64)rec_count(P9_TFLUSH), (u64)0, "the walk is abandoned unflushed");

    dy_hold_reader(false);
    u64 ol = fx_client()->demux_orphan_late;
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "the malformed late Rwalk");
    TEST_EXPECT_EQ(fx_client()->demux_orphan_late, ol + 1, "reached the late arm");
    TEST_ASSERT(fx_client()->dead, "the session failed closed");
    TEST_ASSERT(!p9_session_fid_bound(&fx_client()->session, wfid), "it bound nothing");
    TEST_EXPECT_EQ(fx_client()->orphan_kept + fx_client()->orphan_handed, (u64)0, "no orphan fid");
    TEST_EXPECT_EQ(fx_client()->demux_orphan, (u64)0, "no unexplained frame");
    g_rec_bad_reply_to = 0;
    dy_client_close();
}

// An over-count is malformed too, and an abandoned walk's late reply fails closed.
void test_9p_client_abandoned_walk_overcount_fails_closed(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    g_walk_overcount = 4;
    g_walk_overcounts_sent = 0;

    dy_hold_reader(true);
    TEST_ASSERT(dy_start(DY_WALK, P9_NOFID, /*dying=*/false), "walker");
    TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && rec_count(P9_TWALK) == 1);
    u32 wfid = dy_walk_slot();
    TEST_ASSERT(wfid != P9_NOFID, "the walk in flight holds its number");
    p9_mq_loopback_set_eagain_budget(fx_mq(), 1);  // the owner's Tflush meets a full ring
    test_dying_kill(&g_dy);
    TEST_YIELD_UNTIL(test_dying_done(&g_dy));
    test_dying_reap(&g_dy);
    TEST_EXPECT_EQ((u64)rec_count(P9_TFLUSH), (u64)0, "the walk is abandoned unflushed");

    dy_hold_reader(false);
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "the over-counted late Rwalk");
    TEST_EXPECT_EQ(g_walk_overcounts_sent, 1u, "the server over-counted");
    TEST_ASSERT(fx_client()->dead, "the session failed closed");
    TEST_ASSERT(!p9_session_fid_bound(&fx_client()->session, wfid), "it bound nothing");
    TEST_EXPECT_EQ(fx_client()->orphan_kept + fx_client()->orphan_handed, (u64)0, "no orphan fid");
    g_walk_overcount = 0;
    dy_client_close();
}

// And so can an Rflush: one that fails to parse frees neither the flush's tag
// nor the flushed walk's. The late Rwalk before it is well formed and absorbed.
void test_9p_client_flush_malformed_reply_fails_closed(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    g_rec_bad_reply_to = P9_TFLUSH;

    dy_hold_reader(true);
    TEST_ASSERT(dy_start(DY_WALK, P9_NOFID, /*dying=*/false), "walker");
    TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && rec_count(P9_TWALK) == 1);
    test_dying_kill(&g_dy);
    TEST_YIELD_UNTIL(test_dying_done(&g_dy));
    test_dying_reap(&g_dy);
    TEST_EXPECT_EQ((u64)rec_count(P9_TFLUSH), (u64)1, "the walk was flushed");

    dy_hold_reader(false);
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "the late Rwalk");
    TEST_ASSERT(!fx_client()->dead, "a well-formed late reply is absorbed");
    u64 of = fx_client()->demux_orphan_flush;
    TEST_EXPECT_EQ(p9_client_reader_pump_ready(fx_client()), 1, "the malformed Rflush");
    TEST_EXPECT_EQ(fx_client()->demux_orphan_flush, of + 1, "reached the flush's arm");
    TEST_ASSERT(fx_client()->dead, "the session failed closed");
    TEST_EXPECT_EQ(fx_client()->demux_orphan, (u64)0, "no unexplained frame");
    g_rec_bad_reply_to = 0;
    dy_client_close();
}

// =============================================================================
// flush(5) on a caught-note unwind (ARCH 8.8.3, 21.10). A thread that LIVES
// sends its Tflush and waits, killable only, for the first answer: a reply
// that beats the Rflush is honoured and the call completes with it; an Rflush
// that comes first cancels the op (-P9_E_INTR); a death in that wait drops the
// registration and leaves both answers to drain ownerless, as #845 does.
//
// The op runs on a Linux-phenotype thread in a call on signal(7)'s list, and
// the note is a child_exit its SIGCHLD handler catches, posted through the
// exit path's own code (the rendez.caught_wake_* shape). The test holds the
// reader role, so the op parks as a non-reader and only the note's wake ends
// its first wait. Each leg finishes and reaps its thread before it asserts
// anything, so a RED run leaks no parked thread.
// =============================================================================

// A child's exit posts child_exit to `par`, through the exit path's own code.
static void dy_post_child_exit(struct Proc *par) {
    struct Proc *kid = proc_alloc();
    if (!kid) return;
    kid->parent = par;   // the notify reads only parent, pid and exit_status
    irq_state_t s = proc_table_lock_acquire();
    proc_exit_notify_parent_locked(kid);
    proc_table_lock_release(s);
    kid->parent = NULL;
    test_proc_free_drained(kid);
}

// Park the noted op behind the held reader, post the caught note, and report
// whether the op then sent a Tflush and went on waiting (instead of returning).
static bool dy_note_and_flush(u8 op_type, bool *parked) {
    TEST_YIELD_UNTIL_SOFT(test_dying_parked(&g_dy) && rec_count(op_type) == 1);
    *parked = test_dying_parked(&g_dy) && !test_dying_done(&g_dy);
    if (!*parked) return false;
    dy_post_child_exit(g_dy.proc);
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_dy) ||
                          (rec_count(P9_TFLUSH) == 1 && test_dying_parked(&g_dy)));
    return rec_count(P9_TFLUSH) == 1 && !test_dying_done(&g_dy);
}

// End an op thread whatever state a leg left it in, then reap it. A thread
// still waiting after the budget is killed, and *killed says so.
static void dy_finish_of(struct test_dying *d, bool *killed) {
    TEST_YIELD_UNTIL_SOFT(test_dying_done(d));
    *killed = !test_dying_done(d);
    if (*killed) {
        test_dying_kill(d);
        TEST_YIELD_UNTIL_SOFT(test_dying_done(d));
    }
    if (test_dying_done(d)) test_dying_reap(d); // else the runner's sweep ends it
}

static void dy_finish(bool *killed) { dy_finish_of(&g_dy, killed); }

static bool fill_console_ring(u32 cap) {
    static u8 spaces[512];
    for (u32 i = 0; i < sizeof spaces; i++) spaces[i] = (u8)' ';
    for (u32 left = cap; left; left -= (u32)sizeof spaces) (void)cons_output_write(spaces, (long)sizeof spaces);
    return cons_test_tx_ring_count() == cap;
}

static u32 g_shares_n;
static u64 g_share_id;

static int test_share_sink(void *arg, u64 share_id) {
    (void)arg;
    g_shares_n++;
    g_share_id = share_id;
    return 0;
}

// A server that answers a Tweft twice.
static int weft_twice_responder(void *ctx, const u8 *req, size_t req_len,
                                u8 *resp, size_t resp_cap) {
    int n = recording_responder(ctx, req, req_len, resp, resp_cap);
    if (n < (int)P9_HDR_LEN || resp[4] != P9_RWEFT || 2u * (size_t)n > resp_cap) return n;
    for (int i = 0; i < n; i++) resp[n + i] = resp[i];
    return 2 * n;
}

// The server registers a share and names it in its Rweft. An asker that died first never
// claims it, so the client hands it on: flushed or not, once, and only what a whole Rweft
// named. The asker that lives keeps its answer. A second answer offers nothing, whoever had
// the first, for a server could go on for ever.
void test_9p_client_late_weft_share_to_sink(void) {
    enum { FLUSHED, UNFLUSHED, MALFORMED, NO_SINK, NO_SERVER, AGAIN, NOTED, LIVES, LEGS };
    static const char *const what[LEGS] = {
        "a flushed Tweft's share is handed on", "and that of one abandoned without a flush",
        "no share is named by an Rweft that no parser takes", "without a sink it is counted as kept",
        "a server that the kernel does not know offers none", "answered twice, it is handed on once",
        "the asker that a note woke has the first answer, and nobody the second",
        "the asker that lives has it",
    };
    for (int leg = 0; leg < LEGS; leg++) {
        TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
        g_shares_n = 0;
        g_share_id = 0;
        if (leg != NO_SINK)   p9_client_set_share_sink(fx_client(), test_share_sink, NULL);
        if (leg != NO_SERVER) p9_client_set_server(fx_client(), 1);
        if (leg == MALFORMED) g_rec_bad_reply_to = P9_TWEFT;
        const bool twice = leg == AGAIN || leg == NOTED, has = leg == NOTED || leg == LIVES;
        if (twice) fx_mq()->responder = weft_twice_responder;

        dy_hold_reader(true);
        TEST_ASSERT(leg == NOTED ? dy_start_noted(DY_WEFT, 0) : dy_start(DY_WEFT, 0, /*dying=*/false), "an asker");
        bool parked = true, waits = true;
        if (leg == NOTED) waits = dy_note_and_flush(P9_TWEFT, &parked);
        else              TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && rec_count(P9_TWEFT) == 1);
        if (leg == UNFLUSHED) p9_mq_loopback_set_eagain_budget(fx_mq(), 1);
        if (!has) {
            test_dying_kill(&g_dy);
            TEST_YIELD_UNTIL(test_dying_done(&g_dy));
        }
        const u32 before = g_shares_n;
        dy_hold_reader(false);
        const int answer = p9_client_reader_pump_ready(fx_client());
        bool killed;
        dy_finish(&killed);
        const int second = twice ? p9_client_reader_pump_ready(fx_client()) : 1;
        const int flush  = leg == UNFLUSHED || leg == LIVES ? 1 : p9_client_reader_pump_ready(fx_client());
        const u32 flushes  = rec_count(P9_TFLUSH);
        const u64 inflight = p9_session_inflight(&fx_client()->session);
        const u64 handed   = fx_client()->shares_handed, kept = fx_client()->shares_kept;
        const u64 strays   = fx_client()->demux_orphan;
        const bool dead    = fx_client()->dead;
        dy_client_close();

        const bool goes = leg == FLUSHED || leg == UNFLUSHED || leg == AGAIN;
        TEST_ASSERT(parked && waits, "a note wakes the asker, which flushes and waits");
        TEST_EXPECT_EQ(answer, 1, "the Rweft");
        TEST_EXPECT_EQ(second, 1, "and the same again");
        TEST_EXPECT_EQ(flush, 1, "the Rflush");
        TEST_EXPECT_EQ((u64)flushes, (u64)(leg != UNFLUSHED && leg != LIVES), "a Tflush where one could leave");
        TEST_EXPECT_EQ((u64)before, (u64)0, "nothing before the answer came");
        TEST_EXPECT_EQ((u64)g_shares_n, (u64)goes, what[leg]);
        TEST_EXPECT_EQ(g_share_id, goes ? 0x1122334455667788ull : 0ull, "the share it named");
        TEST_EXPECT_EQ(handed, (u64)goes, "counted as handed on");
        TEST_EXPECT_EQ(kept, (u64)(leg == NO_SINK), "counted as kept");
        TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, has ? (u64)0 : (u64)(s64)-P9_E_IO, "the asker's answer");
        TEST_EXPECT_EQ(g_dyop.geom.share_id, has ? 0x1122334455667788ull : 0ull, "and its share");
        TEST_ASSERT(!killed, "it ended by itself");
        TEST_EXPECT_EQ(inflight, (u64)0, "tags freed");
        TEST_EXPECT_EQ(strays, (u64)0, "no unexplained frame");
        TEST_ASSERT(!dead, "the session stays live");
    }
}

// The first share that stays with its server is told on the serial line, once. If the console
// has no room for it, the next one is the first.
void test_9p_client_kept_share_is_told_once(void) {
    static const u8 line[] = "9p: a late share stays with its server, id=1234605616436508552\r\n";
    enum { NO_ROOM, TOLD, QUIET, ASKERS };
    static u8 held[128];
    const u32 cap = cons_test_tx_ring_capacity(), n = sizeof line - 1;
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    p9_client_set_server(fx_client(), 1);
    u32  lines[ASKERS] = { 0 }, same = 0;
    bool told[ASKERS] = { false }, full = false, slow = false;
    for (int i = 0; i < ASKERS && !slow; i++) {
        dy_hold_reader(true);
        TEST_ASSERT(dy_start(DY_WEFT, 0, /*dying=*/false), "an asker");
        TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && rec_count(P9_TWEFT) == (u32)i + 1u);
        test_dying_kill(&g_dy);
        TEST_YIELD_UNTIL(test_dying_done(&g_dy));
        (void)cons_kernel_flush();
        uart_test_tx_stall(true);
        if (i == NO_ROOM) full = fill_console_ring(cap);
        dy_hold_reader(false);
        for (int f = 0; f < 2; f++) (void)p9_client_reader_pump_ready(fx_client());   // the Rweft, the Rflush
        told[i]  = fx_client()->share_told;
        lines[i] = cons_test_tx_ring_count();
        if (i == TOLD) (void)cons_test_tx_ring_peek(held, sizeof held);
        cons_test_tx_ring_free(cap, true);
        uart_test_tx_stall(false);
        dy_finish(&slow);
    }
    const u64 kept = fx_client()->shares_kept;
    dy_client_close();
    const int again = dy_client_open();          // the same storage
    const bool told_anew = fx_client()->share_told;
    dy_client_close();
    while (same < n && held[same] == line[same]) same++;

    TEST_ASSERT(!slow && full, "three askers ended, and the ring was full for the first");
    TEST_EXPECT_EQ(kept, (u64)ASKERS, "each share is counted");
    TEST_ASSERT(!told[NO_ROOM] && lines[NO_ROOM] == cap, "one that found no room is not told");
    TEST_ASSERT(told[TOLD] && lines[TOLD] == n, "the one after it is");
    TEST_EXPECT_EQ(same, n, "in these words");
    TEST_ASSERT(told[QUIET] && lines[QUIET] == 0u, "and no other");
    TEST_ASSERT(again == 0 && !told_anew, "the next client has a line of its own");
}

// The server had already answered the read, so its Rread comes before the
// Rflush: the read returns its bytes, not EINTR, and its tag stays reserved
// until the Rflush frees it.
void test_9p_client_note_flush_honours_late_read(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");

    dy_hold_reader(true);
    TEST_ASSERT(dy_start_noted(DY_READ, fid), "reader");
    bool parked;
    bool waited = dy_note_and_flush(P9_TREAD, &parked);
    dy_hold_reader(false);
    int  pr = p9_client_reader_pump_ready(fx_client());          // the Rread
    bool killed;
    dy_finish(&killed);
    u64  mid      = p9_session_inflight(&fx_client()->session);
    u64  late     = fx_client()->demux_orphan_late;
    int  pf       = p9_client_reader_pump_ready(fx_client());    // the Rflush
    u64  end      = p9_session_inflight(&fx_client()->session);
    u64  honoured = fx_client()->flush_honoured;
    u64  cancel   = fx_client()->flush_cancelled;
    u64  orphan   = fx_client()->demux_orphan;
    bool dead     = fx_client()->dead;
    dy_client_close();

    TEST_ASSERT(g_dyop.setup_ok, "a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(parked, "the read parked behind the held reader");
    TEST_ASSERT(waited, "the interrupted read waits for its Tflush's answer");
    TEST_EXPECT_EQ(pr, 1, "the Rread, before the Rflush");
    TEST_ASSERT(!killed, "the read returned on its own");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)5,
                   "flush(5): a reply that beats the Rflush is honoured -- the bytes, not EINTR");
    TEST_ASSERT(g_dyop.data[0] == 'h' && g_dyop.data[4] == 'o', "the bytes the server sent");
    TEST_ASSERT(!g_dyop.marked, "the reply answered the call: nothing to re-issue");
    TEST_EXPECT_EQ(honoured, (u64)1, "counted as honoured");
    TEST_EXPECT_EQ(late, (u64)0, "not absorbed as an ownerless late reply");
    TEST_EXPECT_EQ(mid, (u64)2, "its tag stays reserved until the Rflush (I-10)");
    TEST_EXPECT_EQ(pf, 1, "the Rflush");
    TEST_EXPECT_EQ(end, (u64)0, "the Rflush frees both tags");
    TEST_EXPECT_EQ(cancel, (u64)0, "nothing cancelled");
    TEST_EXPECT_EQ(orphan, (u64)0, "no unexplained frame");
    TEST_ASSERT(!dead, "the session stays live");
}

// A caught note on a write whose reply beats its Rflush: the owner has its answer
// and invalidates for itself, so nothing is lost and nothing is forgotten.
void test_9p_client_note_flush_live_mutator_keeps_larder(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
    dy_larder_fill();

    dy_hold_reader(true);
    TEST_ASSERT(dy_start_noted(DY_WRITE, fid), "writer");
    bool parked;
    bool waited = dy_note_and_flush(P9_TWRITE, &parked);
    dy_hold_reader(false);
    int  pr = p9_client_reader_pump_ready(fx_client());          // the Rwrite
    bool killed;
    dy_finish(&killed);
    u32  mid = dy_larder_entries();
    int  pf  = p9_client_reader_pump_ready(fx_client());         // the Rflush
    u32  end = dy_larder_entries();
    u64  honoured = fx_client()->flush_honoured;
    bool dead     = fx_client()->dead;
    dy_client_close();

    TEST_ASSERT(g_dyop.setup_ok, "a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(parked, "the write parked behind the held reader");
    TEST_ASSERT(waited, "the interrupted write waits for its Tflush's answer");
    TEST_EXPECT_EQ(pr, 1, "the Rwrite, before the Rflush");
    TEST_ASSERT(!killed, "the write returned on its own");
    TEST_EXPECT_EQ(honoured, (u64)1, "counted as honoured");
    TEST_EXPECT_EQ(mid, 3u, "its reply forgets nothing");
    TEST_EXPECT_EQ(pf, 1, "the Rflush");
    TEST_EXPECT_EQ(end, 3u, "nor does its Rflush: the owner never left");
    TEST_ASSERT(!dead, "the session stays live");
}

// A death in the flush wait of a write: no reply will tell anyone what the op did,
// so the cache goes at the death, before the Rflush.
void test_9p_client_note_flush_death_forgets_larder(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    __atomic_store_n(&fx_client()->cacheable, true, __ATOMIC_RELAXED);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
    dy_larder_fill();
    g_rec_hold = P9_TWRITE;

    dy_hold_reader(true);
    TEST_ASSERT(dy_start_noted(DY_WRITE, fid), "writer");
    bool parked;
    bool waited = dy_note_and_flush(P9_TWRITE, &parked);
    u32  before = dy_larder_entries();
    if (waited) test_dying_kill(&g_dy);
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_dy));
    bool died  = test_dying_done(&g_dy);
    u32  after = dy_larder_entries();
    dy_hold_reader(false);
    int  pf = p9_client_reader_pump_ready(fx_client());          // the Rflush
    bool killed;
    dy_finish(&killed);
    g_rec_hold = 0;
    bool dead = fx_client()->dead;
    dy_client_close();

    TEST_ASSERT(g_dyop.setup_ok, "a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(parked, "the write parked behind the held reader");
    TEST_ASSERT(waited, "the interrupted write waits for its Tflush's answer");
    TEST_EXPECT_EQ(before, 3u, "its note forgot nothing");
    TEST_ASSERT(died, "the kill ends the flush wait");
    TEST_EXPECT_EQ(after, 0u, "the death forgot every entry, with the Rflush still to come");
    TEST_EXPECT_EQ(pf, 1, "the Rflush");
    TEST_ASSERT(!dead, "the session stays live");
}

// The server holds the read and answers the flush: the Rflush comes first, the
// op was cancelled, and only then does the read return -P9_E_INTR. Until then a
// reply could still act on the read's fid, so the fid is not clunked under it.
void test_9p_client_note_flush_rflush_first_cancels(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
    g_rec_hold = P9_TREAD;

    dy_hold_reader(true);
    TEST_ASSERT(dy_start_noted(DY_READ, fid), "reader");
    bool parked;
    bool waited  = dy_note_and_flush(P9_TREAD, &parked);
    u64  waiting = p9_session_inflight(&fx_client()->session);
    int  ck_wait = waited ? p9_client_clunk_async(fx_client(), fid) : 0;
    bool kept    = p9_session_fid_bound(&fx_client()->session, fid);
    dy_hold_reader(false);
    int  pf = p9_client_reader_pump_ready(fx_client());          // the Rflush
    bool killed;
    dy_finish(&killed);
    u64  end      = p9_session_inflight(&fx_client()->session);
    int  ck_done  = p9_client_clunk_async(fx_client(), fid);
    int  pc       = ck_done == 0 ? p9_client_reader_pump_ready(fx_client()) : 0;  // the Rclunk
    u64  after    = p9_session_inflight(&fx_client()->session);
    u64  honoured = fx_client()->flush_honoured;
    u64  cancel   = fx_client()->flush_cancelled;
    u64  orphan   = fx_client()->demux_orphan;
    bool dead     = fx_client()->dead;
    dy_client_close();

    TEST_ASSERT(g_dyop.setup_ok, "a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(parked, "the read parked behind the held reader");
    TEST_ASSERT(waited, "the interrupted read waits for its Tflush's answer");
    TEST_EXPECT_EQ(waiting, (u64)2, "the read's tag and the flush's are in flight");
    TEST_EXPECT_EQ(ck_wait, -P9_E_IO, "while its owner waits, the read's fid is not clunked");
    TEST_ASSERT(kept, "and stays bound");
    TEST_EXPECT_EQ(pf, 1, "the Rflush");
    TEST_ASSERT(!killed, "the Rflush ended the wait");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)(s64)-P9_E_INTR,
                   "an Rflush that comes first cancels the read: -EINTR");
    TEST_ASSERT(g_dyop.marked, "the unwind cancelled it: a call the kernel may re-issue");
    TEST_EXPECT_EQ(cancel, (u64)1, "counted as cancelled");
    TEST_EXPECT_EQ(honoured, (u64)0, "nothing honoured");
    TEST_EXPECT_EQ(end, (u64)0, "the Rflush freed both tags");
    TEST_EXPECT_EQ(ck_done, 0, "cancelled, the read no longer holds its fid: the clunk goes out");
    TEST_EXPECT_EQ(pc, 1, "the Rclunk");
    TEST_EXPECT_EQ(after, (u64)0, "the Rclunk freed its tag");
    TEST_EXPECT_EQ(orphan, (u64)0, "no unexplained frame");
    TEST_ASSERT(!dead, "the session stays live");
}

// A thread-directed note unwinds with no claim (notes_direct_caught). The Rflush still
// cancels the op, and the mark is what says so: dev9p's write-back asks it.
void test_9p_client_note_flush_direct_note_marks(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
    g_rec_hold = P9_TREAD;

    dy_hold_reader(true);
    TEST_ASSERT(dy_start_noted(DY_READ, fid), "reader");
    TEST_YIELD_UNTIL_SOFT(test_dying_parked(&g_dy) && rec_count(P9_TREAD) == 1);
    bool parked = test_dying_parked(&g_dy) && !test_dying_done(&g_dy);
    int  pn = parked ? proc_note_thread(g_dy.proc, g_dy.tid, NOTE_NAME_CHILD_EXIT, NULL) : -1;
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_dy) ||
                          (rec_count(P9_TFLUSH) == 1 && test_dying_parked(&g_dy)));
    bool waited = rec_count(P9_TFLUSH) == 1 && !test_dying_done(&g_dy);
    dy_hold_reader(false);
    int  pf = p9_client_reader_pump_ready(fx_client());          // the Rflush
    bool killed;
    dy_finish(&killed);
    u64  cancel = fx_client()->flush_cancelled;
    dy_client_close();

    TEST_ASSERT(g_dyop.setup_ok, "a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(parked, "the read parked behind the held reader");
    TEST_EXPECT_EQ(pn, 0, "the note went to that thread");
    TEST_ASSERT(waited, "the interrupted read waits for its Tflush's answer");
    TEST_EXPECT_EQ(pf, 1, "the Rflush");
    TEST_ASSERT(!killed, "the Rflush ended the wait");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)(s64)-P9_E_INTR, "cancelled: -EINTR");
    TEST_EXPECT_EQ(cancel, (u64)1, "counted as cancelled");
    TEST_EXPECT_EQ(g_dyop.claim, 0u, "the note took no claim");
    TEST_ASSERT(g_dyop.marked, "and the mark says the unwind cancelled the op");
}

// The server's own Rlerror(EINTR) beats the flush. The value is what a cancel answers,
// and it is the server's error: an SA_RESTART row must not re-issue the call for it.
void test_9p_client_note_flush_server_eintr_stands(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
    g_rec_read_err  = true;
    g_rlerror_ecode = P9_E_INTR;

    dy_hold_reader(true);
    TEST_ASSERT(dy_start_noted(DY_READ, fid), "reader");
    bool parked;
    bool waited = dy_note_and_flush(P9_TREAD, &parked);
    dy_hold_reader(false);
    int  pr = p9_client_reader_pump_ready(fx_client());          // the Rlerror
    bool killed;
    dy_finish(&killed);
    int  pf = p9_client_reader_pump_ready(fx_client());          // the Rflush
    u64  honoured = fx_client()->flush_honoured;
    u64  cancel   = fx_client()->flush_cancelled;
    u64  orphan   = fx_client()->demux_orphan;
    dy_client_close();
    g_rlerror_ecode = 2;

    TEST_ASSERT(g_dyop.setup_ok, "a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(parked, "the read parked behind the held reader");
    TEST_ASSERT(waited, "the interrupted read waits for its Tflush's answer");
    TEST_EXPECT_EQ(pr, 1, "the Rlerror, before the Rflush");
    TEST_ASSERT(!killed, "the read returned on its own");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)(s64)-P9_E_INTR, "the server's answer stands");
    TEST_ASSERT(!g_dyop.marked, "and it is no call for the kernel to re-issue");
    TEST_EXPECT_EQ(pf, 1, "the Rflush");
    TEST_EXPECT_EQ(honoured, (u64)1, "counted as honoured");
    TEST_EXPECT_EQ(cancel, (u64)0, "nothing cancelled");
    TEST_EXPECT_EQ(orphan, (u64)0, "no unexplained frame");
}

// A death in the flush wait abandons the op as #845 does: the Tflush is already
// on the wire, so nothing more is sent, and its Rflush drains ownerless.
void test_9p_client_note_flush_death_abandons(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
    g_rec_hold = P9_TREAD;

    dy_hold_reader(true);
    TEST_ASSERT(dy_start_noted(DY_READ, fid), "reader");
    bool parked;
    bool waited = dy_note_and_flush(P9_TREAD, &parked);
    if (waited) test_dying_kill(&g_dy);
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_dy));
    bool died   = test_dying_done(&g_dy);
    u32  sends  = rec_count(P9_TFLUSH);
    // With its owner gone the op's fid is the closer's, before the Rflush lands.
    int  ck     = died ? p9_client_clunk_async(fx_client(), fid) : -1;
    dy_hold_reader(false);
    u64  of     = fx_client()->demux_orphan_flush;
    int  pf     = p9_client_reader_pump_ready(fx_client());      // the Rflush
    int  pc     = p9_client_reader_pump_ready(fx_client());      // the Rclunk
    bool killed;
    dy_finish(&killed);
    u64  flushed = fx_client()->demux_orphan_flush - of;
    u64  end     = p9_session_inflight(&fx_client()->session);
    u64  cancel  = fx_client()->flush_cancelled;
    u64  orphan  = fx_client()->demux_orphan;
    bool dead    = fx_client()->dead;
    dy_client_close();

    TEST_ASSERT(g_dyop.setup_ok, "a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(parked, "the read parked behind the held reader");
    TEST_ASSERT(waited, "the interrupted read waits for its Tflush's answer");
    TEST_ASSERT(died, "the kill ends the flush wait");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)(s64)-P9_E_IO, "a death is -EIO, as #845");
    TEST_EXPECT_EQ((u64)sends, (u64)1, "no second Tflush");
    TEST_EXPECT_EQ(ck, 0, "its owner gone, the op's fid is clunked before the Rflush");
    TEST_EXPECT_EQ(pf, 1, "the Rflush");
    TEST_EXPECT_EQ(pc, 1, "the Rclunk");
    TEST_EXPECT_EQ(flushed, (u64)1, "drained ownerless");
    TEST_EXPECT_EQ(cancel, (u64)0, "no waiter left to cancel");
    TEST_EXPECT_EQ(end, (u64)0, "the Rflush freed both tags");
    TEST_EXPECT_EQ(orphan, (u64)0, "no unexplained frame");
    TEST_ASSERT(!dead, "the session stays live");
}

// The flush wait can hold the reader role: handed it, the interrupted walk
// reads its own Rwalk, honours it -- the walk's caller gets its fid, not the
// closer -- and leaves the Rflush to the next reader.
void test_9p_client_note_flush_reader_honours_walk(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    g_sink_n   = 0;
    g_sink_fid = P9_NOFID;
    p9_client_set_orphan_sink(fx_client(), test_orphan_sink, NULL);

    dy_hold_reader(true);
    TEST_ASSERT(dy_start_noted(DY_WALK, P9_NOFID), "walker");
    bool parked;
    bool waited = dy_note_and_flush(P9_TWALK, &parked);
    dy_hold_reader(false);
    p9_client_handoff_reader(fx_client());                      // to the walk itself
    bool killed;
    dy_finish(&killed);
    bool bound    = p9_session_fid_bound(&fx_client()->session, g_dyop.walked);
    u64  mid      = p9_session_inflight(&fx_client()->session);
    u64  honoured = fx_client()->flush_honoured;
    int  pf       = p9_client_reader_pump_ready(fx_client());    // the Rflush
    u64  end      = p9_session_inflight(&fx_client()->session);
    u32  sink_n   = g_sink_n;
    u64  orphan   = fx_client()->demux_orphan;
    bool dead     = fx_client()->dead;
    int  clunk    = p9_client_clunk_async(fx_client(), g_dyop.walked);
    dy_client_close();

    TEST_ASSERT(g_dyop.setup_ok, "a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(parked, "the walk parked behind the held reader");
    TEST_ASSERT(waited, "the interrupted walk waits for its Tflush's answer");
    TEST_ASSERT(!killed, "the walk returned on its own");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)0, "flush(5): the walk completes");
    TEST_ASSERT(bound, "its fid is bound");
    TEST_EXPECT_EQ((u64)sink_n, (u64)0, "the walk's caller holds the fid, not the closer");
    TEST_EXPECT_EQ(honoured, (u64)1, "counted as honoured");
    TEST_EXPECT_EQ(mid, (u64)2, "its tag stays reserved until the Rflush");
    TEST_EXPECT_EQ(pf, 1, "the Rflush, left for the next reader");
    TEST_EXPECT_EQ(end, (u64)0, "both tags freed");
    TEST_EXPECT_EQ(orphan, (u64)0, "no unexplained frame");
    TEST_ASSERT(!dead, "the session stays live");
    TEST_EXPECT_EQ(clunk, 0, "the walk's fid clunks");
}

// Fill the tag pool with `n` never-sent fsyncs on the root fid, the way a busy
// shared session holds its tags; dy_unfill_pool takes them back. The table is
// capped at TP_POOL tags first, so once it is full neither an op nor a Tflush
// finds a tag: a reserved table's state (ARCH 21.11 part 2), the only one in which
// a Tflush still waits for a tag.
static u32 dy_fill_tags(u32 n, u16 *tags);

static u32 dy_fill_pool(u32 n, u16 *tags) {
    spin_lock(&fx_client()->lock);
    fx_client()->session.tag_limit = TP_POOL;
    spin_unlock(&fx_client()->lock);
    return dy_fill_tags(n, tags);
}

// The fill alone: the table may grow, so it holds `n` op tags and no more.
static u32 dy_fill_tags(u32 n, u16 *tags) {
    static u8 frame[64];
    u32 got = 0;
    spin_lock(&fx_client()->lock);
    for (u32 i = 0; i < n; i++) {
        int len = p9_session_send_fsync(&fx_client()->session, frame, sizeof(frame), 0, 0);
        if (len <= 0) break;
        u32 sz; u8 ty; u16 t;
        if (p9_peek_header(frame, (size_t)len, &sz, &ty, &t) < 0) break;
        tags[got++] = t;
    }
    spin_unlock(&fx_client()->lock);
    return got;
}

static void dy_unfill_pool(u32 n, const u16 *tags) {
    spin_lock(&fx_client()->lock);
    for (u32 i = 0; i < n; i++) (void)p9_session_retract_unsent(&fx_client()->session, tags[i]);
    spin_unlock(&fx_client()->lock);
}

// A full tag pool and no reader: the interrupted read cannot stage its Tflush,
// so it pumps for a tag -- and the frame it pumps is its own Rread. The reply
// beat the flush outright: the read returns its bytes, no Tflush goes out, and
// the read stops pumping at its answer (on the mq loopback one more read finds
// the queue empty, an EOF that kills the session).
void test_9p_client_note_flush_full_pool_own_reply(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
    u16 tags[TP_POOL];
    u32 filled = dy_fill_pool(TP_POOL - 1, tags);

    dy_hold_reader(true);
    bool started = dy_start_noted(DY_READ, fid);
    TEST_YIELD_UNTIL_SOFT(!started ||
                          (test_dying_parked(&g_dy) && rec_count(P9_TREAD) == 1));
    bool parked = started && test_dying_parked(&g_dy) && !test_dying_done(&g_dy);
    bool full   = !p9_session_has_free_tag(&fx_client()->session);
    dy_hold_reader(false);                     // nobody reads: the read pumps itself
    if (parked) dy_post_child_exit(g_dy.proc);
    bool killed = false;
    if (started) dy_finish(&killed);
    u32  flushes = rec_count(P9_TFLUSH);
    bool dead    = fx_client()->dead;
    dy_unfill_pool(filled, tags);
    u64  end     = p9_session_inflight(&fx_client()->session);
    dy_client_close();

    TEST_EXPECT_EQ((u64)filled, (u64)(TP_POOL - 1), "63 tags held");
    TEST_ASSERT(g_dyop.setup_ok, "a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(parked, "the read parked behind the held reader");
    TEST_ASSERT(full, "with the read's own tag the pool is full");
    TEST_ASSERT(!killed, "the read returned on its own");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)5,
                   "its own reply, pumped while it waited for a tag, completes it");
    TEST_EXPECT_EQ((u64)flushes, (u64)0, "no Tflush was owed: the reply came first");
    TEST_ASSERT(!dead, "the read stopped pumping at its answer");
    TEST_EXPECT_EQ(end, (u64)0, "every tag freed");
}

// The flush wait holds the reader role and the Rflush comes first: handed the
// role, the interrupted read reads the Rflush for its own op, which cancels it.
// The read stops reading there (on the mq loopback one more read finds the
// queue empty, an EOF that kills the session) and returns -P9_E_INTR.
void test_9p_client_note_flush_reader_rflush_first(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
    g_rec_hold = P9_TREAD;

    dy_hold_reader(true);
    TEST_ASSERT(dy_start_noted(DY_READ, fid), "reader");
    bool parked;
    bool waited = dy_note_and_flush(P9_TREAD, &parked);
    dy_hold_reader(false);
    p9_client_handoff_reader(fx_client());                      // to the read itself
    bool killed;
    dy_finish(&killed);
    u64  end      = p9_session_inflight(&fx_client()->session);
    u64  honoured = fx_client()->flush_honoured;
    u64  cancel   = fx_client()->flush_cancelled;
    u64  orphan   = fx_client()->demux_orphan;
    bool dead     = fx_client()->dead;
    dy_client_close();

    TEST_ASSERT(g_dyop.setup_ok, "a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(parked, "the read parked behind the held reader");
    TEST_ASSERT(waited, "the interrupted read waits for its Tflush's answer");
    TEST_ASSERT(!killed, "the Rflush it read ended the wait");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)(s64)-P9_E_INTR,
                   "the Rflush the read demuxed itself cancels it: -EINTR");
    TEST_EXPECT_EQ(cancel, (u64)1, "counted as cancelled");
    TEST_EXPECT_EQ(honoured, (u64)0, "nothing honoured");
    TEST_EXPECT_EQ(end, (u64)0, "the Rflush freed both tags");
    TEST_EXPECT_EQ(orphan, (u64)0, "no unexplained frame");
    TEST_ASSERT(!dead, "the read stopped reading at its Rflush");
}

// The interrupted read waits for room for its Tflush and parks for progress. The
// pump that wakes it demuxes the read's own Rread. With the answer in hand no flush
// is owed: none is built, and the read completes with its bytes as an ordinary
// reply, its tag freed at once.
void test_9p_client_note_flush_reply_beats_unsent_flush(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");

    dy_hold_reader(true);
    bool started = dy_start_noted(DY_READ, fid);
    TEST_YIELD_UNTIL_SOFT(!started ||
                          (test_dying_parked(&g_dy) && rec_count(P9_TREAD) == 1));
    bool parked = started && test_dying_parked(&g_dy) && !test_dying_done(&g_dy);
    u64 refusals = fx_mq()->refusals;
    p9_mq_loopback_set_eagain_budget(fx_mq(), 1);  // the Tflush meets a full ring
    if (parked) dy_post_child_exit(g_dy.proc);
    TEST_YIELD_UNTIL_SOFT(!parked || test_dying_done(&g_dy) ||
                          (fx_client()->send_waiters == 1 && test_dying_parked(&g_dy)));
    bool on_list = parked && fx_client()->send_waiters == 1 && !test_dying_done(&g_dy);
    refusals     = fx_mq()->refusals - refusals;
    u64  staged  = p9_session_inflight(&fx_client()->session);
    dy_hold_reader(false);
    int  pr = on_list ? p9_client_reader_pump_ready(fx_client()) : 0;   // the Rread
    bool killed = false;
    if (started) dy_finish(&killed);
    p9_mq_loopback_set_eagain_budget(fx_mq(), 0);
    u64  end      = p9_session_inflight(&fx_client()->session);
    u32  flushes  = rec_count(P9_TFLUSH);
    u64  honoured = fx_client()->flush_honoured;
    u64  late     = fx_client()->demux_orphan_late;
    u64  cancel   = fx_client()->flush_cancelled;
    u64  orphan   = fx_client()->demux_orphan;
    bool dead     = fx_client()->dead;
    dy_client_close();

    TEST_ASSERT(g_dyop.setup_ok, "a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(parked, "the read parked behind the held reader");
    TEST_ASSERT(on_list, "interrupted, it parks for room for its Tflush");
    TEST_ASSERT(refusals > 0, "the ring was full");
    TEST_EXPECT_EQ(staged, (u64)1, "no flush is staged while it waits: the read's tag alone");
    TEST_EXPECT_EQ(pr, 1, "the pump demuxes the read's own Rread");
    TEST_ASSERT(!killed, "the pump's departure woke the flush");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)5,
                   "flush(5): the reply that came before the Tflush left completes the read");
    TEST_ASSERT(g_dyop.data[0] == 'h' && g_dyop.data[4] == 'o', "the bytes the server sent");
    TEST_EXPECT_EQ((u64)flushes, (u64)0, "no Tflush went out");
    TEST_EXPECT_EQ(honoured, (u64)0, "an ordinary reply: nothing awaited an Rflush");
    TEST_EXPECT_EQ(end, (u64)0, "the tag freed at once");
    TEST_EXPECT_EQ(late, (u64)0, "not absorbed as an ownerless late reply");
    TEST_EXPECT_EQ(cancel, (u64)0, "nothing cancelled");
    TEST_EXPECT_EQ(orphan, (u64)0, "no unexplained frame");
    TEST_ASSERT(!dead, "the session stays live");
}

// A full tag pool and a busy reader: the interrupted read parks for progress.
// The reader is a pump (p9_client_reader_pump_ready, as the SQPOLL and
// dev9p-poll kthreads run it) and the frame it demuxes is the read's own Rread,
// which wakes only the read's rendez -- not the send list the read sleeps on.
// The pump must signal progress when it departs, or the read sleeps on with its
// answer in hand.
void test_9p_client_note_flush_pump_wakes_parked_flush(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
    u16 tags[TP_POOL];
    u32 filled = dy_fill_pool(TP_POOL - 1, tags);

    dy_hold_reader(true);
    bool started = dy_start_noted(DY_READ, fid);
    TEST_YIELD_UNTIL_SOFT(!started ||
                          (test_dying_parked(&g_dy) && rec_count(P9_TREAD) == 1));
    bool parked = started && test_dying_parked(&g_dy) && !test_dying_done(&g_dy);
    if (parked) dy_post_child_exit(g_dy.proc);
    TEST_YIELD_UNTIL_SOFT(!parked || test_dying_done(&g_dy) ||
                          (fx_client()->send_waiters == 1 && test_dying_parked(&g_dy)));
    bool on_list = parked && fx_client()->send_waiters == 1 && !test_dying_done(&g_dy);
    dy_hold_reader(false);
    int  pr = on_list ? p9_client_reader_pump_ready(fx_client()) : 0;   // the Rread
    bool killed = false;
    if (started) dy_finish(&killed);
    u32  flushes = rec_count(P9_TFLUSH);
    bool dead    = fx_client()->dead;
    dy_unfill_pool(filled, tags);
    u64  end     = p9_session_inflight(&fx_client()->session);
    dy_client_close();

    TEST_EXPECT_EQ((u64)filled, (u64)(TP_POOL - 1), "63 tags held");
    TEST_ASSERT(g_dyop.setup_ok, "a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(parked, "the read parked behind the held reader");
    TEST_ASSERT(on_list, "interrupted, it parks for a tag on the send list");
    TEST_EXPECT_EQ(pr, 1, "the pump demuxes the read's own Rread");
    TEST_ASSERT(!killed, "the pump's departure woke the read");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)5, "and its reply completes it");
    TEST_EXPECT_EQ((u64)flushes, (u64)0, "no Tflush was owed");
    TEST_ASSERT(!dead, "the session stays live");
    TEST_EXPECT_EQ(end, (u64)0, "every tag freed");
}

// A second op beside the one under test: a plain read on its own thread.
static struct test_dying g_dyx;
static struct { u32 fid; int rc; } g_dyxop;

static void dyx_run(void *arg) {
    (void)arg;
    u8  buf[16];
    u32 got = 0;
    int rc = p9_client_read(fx_client(), g_dyxop.fid, 0, (u32)sizeof(buf), buf, &got);
    g_dyxop.rc = rc == 0 ? (int)got : rc;
}

static bool dyx_start(u32 fid) {
    g_dyxop.fid = fid;
    g_dyxop.rc  = 0x7fffffff;
    return test_dying_start(&g_dyx, dyx_run, NULL, /*dead_now=*/false);
}

// Under the client lock: the lowest tag above `after` with a registered op,
// and the tag of the op designated to read next; -1 for none.
static int dy_registered_tag_above(int after) {
    int t = -1;
    struct p9_outstanding *e;
    spin_lock(&fx_client()->lock);
    for (u32 i = (u32)(after + 1); t < 0 &&
         (e = p9_session_next_active(&fx_client()->session, &i)) != NULL; i++)
        if (e->owner) t = (int)i;
    spin_unlock(&fx_client()->lock);
    return t;
}

static int dy_designated_tag(void) {
    int t = -1;
    struct p9_outstanding *e;
    spin_lock(&fx_client()->lock);
    for (u32 i = 0; t < 0 && (e = p9_session_next_active(&fx_client()->session, &i)) != NULL; i++)
        if (e->owner && ((struct p9_rpc *)e->owner)->be_reader) t = (int)i;
    spin_unlock(&fx_client()->lock);
    return t;
}

// The reader role never goes to an op still getting its frame onto the wire:
// that thread sleeps on the send list, where a designation cannot reach it,
// and a stop or a death there would take the role with it. The interrupted
// walk S (held by the server) stages its Tflush on a full pool and parks on the
// send list; beside it the read X waits in client_wait with its reply queued.
// S holds the lower tag, so a handoff that ignored `sending` would pick it and
// strand X. Designated, X reads its reply; the tag X frees lets S send its
// Tflush, and S then reads its own Rflush.
void test_9p_client_note_flush_handoff_skips_staging(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 xfid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&xfid), 1u, "walk binds a fid");
    g_rec_hold = P9_TWALK;
    u16 tags[TP_POOL];
    u32 filled = dy_fill_pool(TP_POOL - 2, tags);

    dy_hold_reader(true);
    bool started = dy_start_noted(DY_WALK, P9_NOFID);
    TEST_YIELD_UNTIL_SOFT(!started ||
                          (test_dying_parked(&g_dy) && rec_count(P9_TWALK) == 2));
    int  s_tag     = dy_registered_tag_above(-1);
    u32  s_fid     = dy_walk_slot();
    bool x_started = started && dyx_start(xfid);
    TEST_YIELD_UNTIL_SOFT(!x_started ||
                          (test_dying_parked(&g_dyx) && rec_count(P9_TREAD) == 1));
    int  x_tag = dy_registered_tag_above(s_tag);
    bool full  = !p9_session_has_free_tag(&fx_client()->session);
    bool both  = x_started && test_dying_parked(&g_dy) && test_dying_parked(&g_dyx) &&
                 !test_dying_done(&g_dy) && !test_dying_done(&g_dyx);
    if (both) dy_post_child_exit(g_dy.proc);
    TEST_YIELD_UNTIL_SOFT(!both || test_dying_done(&g_dy) ||
                          (fx_client()->send_waiters == 1 && test_dying_parked(&g_dy)));
    bool staging = both && fx_client()->send_waiters == 1 && !test_dying_done(&g_dy);
    dy_hold_reader(false);
    int des = -1;
    if (staging) {
        p9_client_handoff_reader(fx_client());                  // as a departing reader does
        des = dy_designated_tag();
    }
    bool x_killed = false, s_killed = false;
    if (x_started) dy_finish_of(&g_dyx, &x_killed);
    if (started) dy_finish(&s_killed);
    bool bound = p9_session_fid_bound(&fx_client()->session, s_fid);
    bool dead  = fx_client()->dead;
    dy_unfill_pool(filled, tags);
    u64  end   = p9_session_inflight(&fx_client()->session);
    dy_client_close();

    TEST_EXPECT_EQ((u64)filled, (u64)(TP_POOL - 2), "62 tags held");
    TEST_ASSERT(g_dyop.setup_ok, "a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(both, "both ops parked behind the held reader");
    TEST_ASSERT(s_tag >= 0 && x_tag > s_tag, "the interrupted walk holds the lower tag");
    TEST_ASSERT(full, "the pool is full");
    TEST_ASSERT(staging, "interrupted, the walk parks on the send list to stage its Tflush");
    // X may take the role and consume its flag before it is read; the op still
    // sending, never woken by a designation, would keep it.
    TEST_ASSERT(des != s_tag, "the handoff does not designate the op still sending");
    TEST_ASSERT(!x_killed, "the read took the role and read its own reply");
    TEST_EXPECT_EQ((u64)(s64)g_dyxop.rc, (u64)5, "the read completes with the server's bytes");
    TEST_ASSERT(!s_killed, "the walk sent its Tflush once a tag freed");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)(s64)-P9_E_INTR,
                   "and read its own Rflush first: -EINTR");
    TEST_ASSERT(s_fid != P9_NOFID, "the walk in flight held its number");
    TEST_ASSERT(!bound, "the cancelled walk bound nothing");
    TEST_ASSERT(!dead, "the session stays live");
    TEST_EXPECT_EQ(end, (u64)0, "every tag freed");
}

// The same for a sender that waits for room: the read S finds the ring full and
// parks on the send list with nothing registered and no tag, while the read X,
// which found room, waits in client_wait with its reply queued. Designated, X
// reads its reply and leaves; S then builds, sends and reads its own.
void test_9p_client_handoff_skips_send_parked(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 sfid = P9_NOFID, xfid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&sfid) + dy_bind(&xfid), 2u, "walks bind two fids");
    u64 refusals = fx_mq()->refusals;

    dy_hold_reader(true);
    p9_mq_loopback_set_eagain_budget(fx_mq(), 1);  // S's Tread meets a full ring
    bool started = dy_start(DY_READ, sfid, /*dying=*/false);
    TEST_YIELD_UNTIL_SOFT(!started || test_dying_done(&g_dy) ||
                          (fx_client()->send_waiters == 1 && test_dying_parked(&g_dy)));
    bool s_parked  = started && fx_client()->send_waiters == 1 && !test_dying_done(&g_dy);
    refusals       = fx_mq()->refusals - refusals;
    u64  s_holds   = p9_session_inflight(&fx_client()->session);
    int  s_tag     = dy_registered_tag_above(-1);
    p9_mq_loopback_set_eagain_budget(fx_mq(), 0);  // room for X; S sleeps on
    bool x_started = s_parked && dyx_start(xfid);
    TEST_YIELD_UNTIL_SOFT(!x_started ||
                          (test_dying_parked(&g_dyx) && rec_count(P9_TREAD) == 1));
    bool x_parked = x_started && test_dying_parked(&g_dyx) && !test_dying_done(&g_dyx);
    int  x_tag    = dy_registered_tag_above(-1);
    bool s_slept  = s_parked && fx_client()->send_waiters == 1 && !test_dying_done(&g_dy);
    dy_hold_reader(false);
    int des = -1;
    if (x_parked) {
        p9_client_handoff_reader(fx_client());                  // as a departing reader does
        des = dy_designated_tag();
    }
    bool x_killed = false, s_killed = false;
    if (x_started) dy_finish_of(&g_dyx, &x_killed);
    if (started) dy_finish(&s_killed);
    bool dead = fx_client()->dead;
    u64  end  = p9_session_inflight(&fx_client()->session);
    dy_client_close();

    TEST_ASSERT(s_parked, "S parks on the full send ring");
    TEST_ASSERT(refusals > 0, "told that there is no room");
    TEST_EXPECT_EQ(s_holds, (u64)0, "S holds no tag while it waits");
    TEST_ASSERT(s_tag < 0, "and nothing of it is registered");
    TEST_ASSERT(x_parked, "X parked behind the held reader");
    TEST_ASSERT(s_slept, "S waits still: a peer's push frees no room");
    TEST_ASSERT(x_tag >= 0, "X's read is registered");
    TEST_ASSERT(des < 0 || des == x_tag, "the handoff designates X, who may have taken the role");
    TEST_ASSERT(!x_killed, "X took the role and read its own reply");
    TEST_EXPECT_EQ((u64)(s64)g_dyxop.rc, (u64)5, "X completes with the server's bytes");
    TEST_ASSERT(!s_killed, "S sent once X left, and read its own reply");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)5, "S completes with the server's bytes");
    TEST_ASSERT(!dead, "the session stays live");
    TEST_EXPECT_EQ(end, (u64)0, "every tag freed");
}

// The interrupted walk A finds the pool full and no reader, so it pumps one
// frame -- the read Y's Rread -- and the pump applies it, freeing Y's tag (ARCH
// 21.11 part 4). A stages its Tflush on that tag instead of reading again (on
// the mq loopback one more read finds the queue empty, an EOF that kills the
// session) and reads its own Rflush first.
void test_9p_client_note_flush_staging_takes_pumped_tag(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 yfid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&yfid), 1u, "walk binds a fid");
    g_rec_hold = P9_TWALK;
    u16 tags[TP_POOL];
    u32 filled = dy_fill_pool(TP_POOL - 2, tags);

    dy_hold_reader(true);
    bool y_started = dyx_start(yfid);
    TEST_YIELD_UNTIL_SOFT(!y_started ||
                          (test_dying_parked(&g_dyx) && rec_count(P9_TREAD) == 1));
    bool started = y_started && dy_start_noted(DY_WALK, P9_NOFID);
    TEST_YIELD_UNTIL_SOFT(!started ||
                          (test_dying_parked(&g_dy) && rec_count(P9_TWALK) == 2));
    u32  a_fid = dy_walk_slot();
    bool full = !p9_session_has_free_tag(&fx_client()->session);
    bool both = started && test_dying_parked(&g_dy) && test_dying_parked(&g_dyx) &&
                !test_dying_done(&g_dy) && !test_dying_done(&g_dyx);
    dy_hold_reader(false);                     // no reader, and nobody designated
    if (both) dy_post_child_exit(g_dy.proc);
    bool a_killed = false, y_killed = false;
    if (started) dy_finish(&a_killed);
    if (y_started) dy_finish_of(&g_dyx, &y_killed);
    u32  flushes = rec_count(P9_TFLUSH);
    bool bound   = p9_session_fid_bound(&fx_client()->session, a_fid);
    bool dead    = fx_client()->dead;
    dy_unfill_pool(filled, tags);
    u64  end     = p9_session_inflight(&fx_client()->session);
    dy_client_close();

    TEST_EXPECT_EQ((u64)filled, (u64)(TP_POOL - 2), "62 tags held");
    TEST_ASSERT(g_dyop.setup_ok, "a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(both, "both ops parked behind the held reader");
    TEST_ASSERT(full, "the pool is full");
    TEST_ASSERT(!a_killed, "the pump freed Y's tag for the walk");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)(s64)-P9_E_INTR,
                   "the walk sent its Tflush on the tag Y freed and read its Rflush first");
    TEST_EXPECT_EQ((u64)flushes, (u64)1, "one Tflush went out");
    TEST_ASSERT(!y_killed, "Y completed");
    TEST_EXPECT_EQ((u64)(s64)g_dyxop.rc, (u64)5, "Y completes with the server's bytes");
    TEST_ASSERT(a_fid != P9_NOFID, "the walk in flight held its number");
    TEST_ASSERT(!bound, "the cancelled walk bound nothing");
    TEST_ASSERT(!dead, "no read past Y's reply: the session stays live");
    TEST_EXPECT_EQ(end, (u64)0, "every tag freed");
}

// The same for the async clunk's tag drain (FID-LIFECYCLE section 9): it finds
// the pool full and no reader, pumps the read Y's Rread, which frees Y's tag,
// and sends on it instead of reading again.
void test_9p_client_async_clunk_drain_takes_pumped_tag(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 yfid = P9_NOFID, cfid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&yfid) + dy_bind(&cfid), 2u, "walks bind two fids");
    u16 tags[TP_POOL];
    u32 filled = dy_fill_pool(TP_POOL - 1, tags);

    dy_hold_reader(true);
    bool y_started = dyx_start(yfid);
    TEST_YIELD_UNTIL_SOFT(!y_started ||
                          (test_dying_parked(&g_dyx) && rec_count(P9_TREAD) == 1));
    bool y_parked = y_started && test_dying_parked(&g_dyx) && !test_dying_done(&g_dyx);
    bool full     = !p9_session_has_free_tag(&fx_client()->session);
    dy_hold_reader(false);                     // no reader, and nobody designated
    bool started = y_parked && dy_start(DY_CLUNK_ASYNC, cfid, /*dying=*/false);
    bool c_killed = false, y_killed = false;
    if (started) dy_finish(&c_killed);
    if (y_started) dy_finish_of(&g_dyx, &y_killed);
    u32  clunks = rec_count(P9_TCLUNK);
    bool bound  = p9_session_fid_bound(&fx_client()->session, cfid);
    bool dead   = fx_client()->dead;
    int  pc     = dead ? 0 : p9_client_reader_pump_ready(fx_client());   // the Rclunk
    dy_unfill_pool(filled, tags);
    u64  end    = p9_session_inflight(&fx_client()->session);
    dy_client_close();

    TEST_EXPECT_EQ((u64)filled, (u64)(TP_POOL - 1), "63 tags held");
    TEST_ASSERT(y_parked, "Y parked behind the held reader");
    TEST_ASSERT(full, "the pool is full");
    TEST_ASSERT(started, "the clunk ran");
    TEST_ASSERT(!c_killed, "the pump freed Y's tag for the clunk");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)0, "the Tclunk went out on the tag Y freed");
    TEST_EXPECT_EQ((u64)clunks, (u64)1, "one Tclunk");
    TEST_ASSERT(!bound, "its fid unbound");
    TEST_ASSERT(!y_killed, "Y completed");
    TEST_EXPECT_EQ((u64)(s64)g_dyxop.rc, (u64)5, "Y completes with the server's bytes");
    TEST_ASSERT(!dead, "no read past Y's reply: the session stays live");
    TEST_EXPECT_EQ(pc, 1, "the Rclunk drains ownerless");
    TEST_EXPECT_EQ(end, (u64)0, "every tag freed");
}

// =============================================================================
// 9P waiters and stops (DEBUG-FS-DESIGN 5c.6, the 2026-09-30 amendment). A
// thread waiting in the client for someone else's reading is stopped the way a
// debugger or ^Z stops it. Every reply must still get a reader, and neither the
// reader handoff nor a tag drainer may count on a thread parked for a stop.
// =============================================================================

// Stop or resume a test thread's Proc through the kernel's own entry points:
// the debugger's axis, or the job axis (^Z, /proc suspend).
static void dy_stop(struct test_dying *d, bool job) {
    irq_state_t s = proc_table_lock_acquire();
    if (job) (void)proc_job_stop_proc(d->proc);
    else     proc_debug_stop_deliver(d->proc);
    proc_table_lock_release(s);
}

static void dy_resume(struct test_dying *d, bool job) {
    irq_state_t s = proc_table_lock_acquire();
    if (job) proc_job_cont_proc(d->proc);
    else     proc_debug_resume(d->proc);
    proc_table_lock_release(s);
}

// Parked for a stop: asleep on its own debug_rendez.
static bool dy_stop_parked(const struct test_dying *d) {
    struct test_thread_view v = test_thread_view(d->proc, d->tid);
    return v.present && v.state == THREAD_SLEEPING && v.on_debug_rendez;
}

// A stop that clears and comes back before its thread runs leaves only the
// flag moving: set it alone, with no wake, and the parked thread stays parked.
static void dy_stop_flag(struct test_dying *d, bool job, u32 v) {
    __atomic_store_n(job ? &d->proc->job_stop_req : &d->proc->debug_stop_req, v,
                     __ATOMIC_RELEASE);
}

// ARCH 21.12: a staged wait ends on the push. The closer of a queued fid is stopped
// while it waits for room, and a walk on the full table parks without reading. The
// resumed closer pushes the Tclunk, and nothing else moves on the session:
// the push's own signal must wake the walk to read the Rclunk. A push that
// marked its slot without signalling left the walk asleep with a reply owed.
void test_9p_client_full_fid_push_wakes_staged_walk(void) {
    int up = full_fid_up();
    u32 walked = up == 0 ? full_fid_fill(FULL_FID_USER) : 0;
    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_ASSERT(walked == FULL_FID_USER - 1, "the table filled with bound fids");
    u64 sends = fx_mq()->sends;

    TEST_EXPECT_EQ(p9_client_fid_queue(fx_client(), g_ff_fid[0], /*exempt=*/false), 0, "queued");
    dy_hold_reader(true);                            // the closer parks rather than pumps
    p9_mq_loopback_set_eagain_budget(fx_mq(), 0xffffffffu);   // the ring is full, and stays so
    TEST_ASSERT(dy_start(DY_CLUNK_ASYNC, g_ff_fid[0], /*dying=*/false), "closer");
    TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && fx_client()->send_waiters == 1);
    dy_stop(&g_dy, /*job=*/false);                   // the stop unwinds its park; it asks
    TEST_YIELD_UNTIL(dy_stop_parked(&g_dy));         // again, in vain, and parks stopped
    p9_mq_loopback_set_eagain_budget(fx_mq(), 0);      // the ring has room
    enum p9_slot_room staged = p9_session_slot_room(&fx_client()->session, false);
    u64 held = (u64)p9_session_n_reserved_slots(&fx_client()->session);
    dy_hold_reader(false);                           // no reader: a walk that reads elects itself
    g_fw_rc = 0x7fffffff;
    g_fw_fid = P9_NOFID;
    TEST_ASSERT(test_dying_start(&g_fw, full_fid_walker, NULL, /*dead_now=*/false), "walker");
    TEST_YIELD_UNTIL((test_dying_parked(&g_fw) && fx_client()->send_waiters == 1) ||
                     test_dying_done(&g_fw));
    bool parked = !test_dying_done(&g_fw);
    dy_resume(&g_dy, /*job=*/false);                 // its push is the walk's only wake
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
    bool woke = test_dying_done(&g_fw);
    if (!woke) test_dying_kill(&g_fw);
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw) && test_dying_done(&g_dy));
    bool reaped = test_dying_done(&g_fw) && test_dying_done(&g_dy);
    if (reaped) { test_dying_reap(&g_dy); test_dying_reap(&g_fw); }
    u64 reserved = (u64)p9_session_n_reserved_slots(&fx_client()->session);
    u64 unsent_after = (u64)p9_session_n_unsent_slots(&fx_client()->session);
    bool bound = g_fw_fid != P9_NOFID && p9_session_fid_bound(&fx_client()->session, g_fw_fid);
    // The Rclunk frees the closer's number, the table's one free slot, and the
    // walk takes it: the lowest free.
    bool clunked = g_fw_fid == g_ff_fid[0];
    bool live = !fx_client()->dead;
    u64 sent = fx_mq()->sends - sends;
    if (reaped) full_fid_down(up);

    TEST_EXPECT_EQ((u64)staged, (u64)P9_SLOT_STAGED,
        "control: all that could free a slot is the stopped closer's queued fid");
    TEST_EXPECT_EQ(held, 0ull, "control: a stopped closer that waited holds no reservation");
    TEST_ASSERT(parked, "control: the walk parks while no reply is owed");
    TEST_ASSERT(woke, "the closer's push wakes the walk");
    TEST_EXPECT_EQ((u64)(s64)g_fw_rc, 0ull, "the walk reads the Rclunk and binds its fid");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, 0ull, "the closer's Tclunk went out");
    TEST_ASSERT(reaped, "both threads finished");
    TEST_ASSERT(bound, "the walk's fid is bound");
    TEST_ASSERT(clunked, "the closer's fid was clunked: the walk took its number");
    TEST_EXPECT_EQ(reserved, 0ull, "no slot reserved");
    TEST_EXPECT_EQ(unsent_after, 0ull, "no unsent reservation");
    TEST_EXPECT_EQ(sent, 2ull, "one Tclunk and one Twalk reached the wire");
    TEST_ASSERT(live, "the session lives");
}

// ARCH 21.12: a slot wait that meets a stop parks for it holding nothing, and
// looks at the room again on the resume. The walk waits on a full table whose
// one hope is a queued fid whose closer waits for room, and is stopped (^Z): it leaves
// the send list and sleeps on its debug_rendez. While it is stopped a clunk's
// push wakes the closer, which pushes too, and the stopped walk sends nothing.
// Resumed, it finds two replies owed, reads one and binds its fid. A wait that
// ignored the stop unwound its park at once, every time, and ran on stopped.
void test_9p_client_full_fid_slot_wait_stop_parks(void) {
    int up = full_fid_up();
    u32 walked = up == 0 ? full_fid_fill(FULL_FID_USER) : 0;
    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_ASSERT(walked == FULL_FID_USER - 1, "the table filled with bound fids");
    u64 sends = fx_mq()->sends;

    TEST_EXPECT_EQ(p9_client_fid_queue(fx_client(), g_ff_fid[0], /*exempt=*/false), 0, "queued");
    dy_hold_reader(true);                            // the closer parks rather than pumps
    p9_mq_loopback_set_eagain_budget(fx_mq(), 1);      // its Tclunk meets a full ring
    TEST_ASSERT(dy_start(DY_CLUNK_ASYNC, g_ff_fid[0], /*dying=*/false), "closer");
    TEST_YIELD_UNTIL(test_dying_parked(&g_dy) && fx_client()->send_waiters == 1);
    p9_mq_loopback_set_eagain_budget(fx_mq(), 0);      // room again; the closer sleeps on
    enum p9_slot_room staged = p9_session_slot_room(&fx_client()->session, false);
    dy_hold_reader(false);
    g_fw_rc = 0x7fffffff;
    g_fw_fid = P9_NOFID;
    TEST_ASSERT(test_dying_start(&g_fw, full_fid_walker, NULL, /*dead_now=*/false), "walker");
    TEST_YIELD_UNTIL((test_dying_parked(&g_fw) && fx_client()->send_waiters == 2) ||
                     test_dying_done(&g_fw));
    bool parked = !test_dying_done(&g_fw);
    dy_stop(&g_fw, /*job=*/true);                    // ^Z: the stop unwinds its park
    TEST_YIELD_UNTIL_SOFT(dy_stop_parked(&g_fw));
    bool stopped = dy_stop_parked(&g_fw);
    u64 waiters_stopped = (u64)fx_client()->send_waiters;
    // A Proc's close, as the walk at its boundary waits for; its push wakes the closer.
    int crc = p9_client_clunk_async_for(fx_client(), g_ff_fid[1], /*exempt=*/false);
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_dy) && dy_stop_parked(&g_fw));
    bool closer_done = test_dying_done(&g_dy);
    bool still_stopped = dy_stop_parked(&g_fw) && !test_dying_done(&g_fw);
    enum p9_slot_room owed = p9_session_slot_room(&fx_client()->session, false);
    u64 sent_stopped = fx_mq()->sends - sends;
    dy_resume(&g_fw, /*job=*/true);
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
    bool woke = test_dying_done(&g_fw);
    if (!woke) test_dying_kill(&g_fw);
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw) && test_dying_done(&g_dy));
    bool reaped = test_dying_done(&g_fw) && test_dying_done(&g_dy);
    if (reaped) { test_dying_reap(&g_dy); test_dying_reap(&g_fw); }
    u64 reserved = (u64)p9_session_n_reserved_slots(&fx_client()->session);
    u64 unsent_after = (u64)p9_session_n_unsent_slots(&fx_client()->session);
    bool bound = g_fw_fid != P9_NOFID && p9_session_fid_bound(&fx_client()->session, g_fw_fid);
    // Both Rclunks free their numbers; the walk takes one of the two, the lowest
    // free when it builds, and the other stays free.
    bool clunked = (g_fw_fid == g_ff_fid[0] &&
                    !p9_session_fid_bound(&fx_client()->session, g_ff_fid[1])) ||
                   (g_fw_fid == g_ff_fid[1] &&
                    !p9_session_fid_bound(&fx_client()->session, g_ff_fid[0]));
    bool live = !fx_client()->dead;
    u64 sent = fx_mq()->sends - sends;
    if (reaped) full_fid_down(up);

    TEST_EXPECT_EQ((u64)staged, (u64)P9_SLOT_STAGED,
        "control: all that could free a slot is a queued fid whose closer waits for room");
    TEST_ASSERT(parked, "control: the walk parks while no reply is owed");
    TEST_ASSERT(stopped, "the stopped walk parks for the stop, on its debug_rendez");
    TEST_EXPECT_EQ(waiters_stopped, 1ull, "it left the send list: the closer alone waits there");
    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "control: the second fid's Tclunk went out");
    TEST_ASSERT(closer_done, "control: that push woke the closer, which pushed");
    TEST_EXPECT_EQ((u64)owed, (u64)P9_SLOT_OWED, "control: both Rclunks owed, unread");
    TEST_ASSERT(still_stopped, "the walk stays stopped with replies owed");
    TEST_EXPECT_EQ(sent_stopped, 2ull, "the stopped walk sent nothing: two Tclunks on the wire");
    TEST_ASSERT(woke, "the resume ends the wait");
    TEST_EXPECT_EQ((u64)(s64)g_fw_rc, 0ull, "the resumed walk reads an owed Rclunk and binds its fid");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, 0ull, "the closer's Tclunk went out");
    TEST_ASSERT(reaped, "both threads finished");
    TEST_ASSERT(bound, "the walk's fid is bound");
    TEST_ASSERT(clunked, "both fids were clunked: the walk took one's number, the other is free");
    TEST_EXPECT_EQ(reserved, 0ull, "no slot reserved");
    TEST_EXPECT_EQ(unsent_after, 0ull, "no unsent reservation");
    TEST_EXPECT_EQ(sent, 3ull, "two Tclunks and one Twalk reached the wire");
    TEST_ASSERT(live, "the session lives");
}

// =============================================================================
// ARCH 21.13: room before the frame.
// =============================================================================

// A write as long as the session's longest frame, on its own thread.
#define RW_MSIZE (128u * 1024u)
static struct { u32 fid, count, accepted; const u8 *data; int rc; u64 free_before; } g_rwop;

static void rw_run(void *arg) {
    (void)arg;
    g_rwop.free_before = phys_free_pages();     // past what the thread itself took
    g_rwop.rc = p9_client_write(fx_client(), g_rwop.fid, 0, g_rwop.count, g_rwop.data,
                                &g_rwop.accepted);
}

// The recording server, which takes the message size it is offered: the canonical one
// answers 8192 to everybody.
static int rw_responder(void *ctx, const u8 *req, size_t req_len, u8 *resp, size_t resp_cap) {
    int n = recording_responder(ctx, req, req_len, resp, resp_cap);
    if (n >= (int)P9_HDR_LEN + 4 && resp[4] == P9_RVERSION)
        for (u32 i = 0; i < 4; i++) resp[P9_HDR_LEN + i] = req[P9_HDR_LEN + i];
    return n;
}

// The same client with long frames, its receive buffer the scratch's.
static int rw_client_open(u8 *recv) {
    g_rec_n = 0;
    g_rec_clunk_err = g_rec_read_err = false;
    g_rec_bad_reply_to = g_rec_hold = 0;
    if (p9_mq_loopback_init(fx_mq(), rw_responder, NULL) != 0) return -1;
    if (p9_client_init(fx_client(), /*root_fid=*/0, RW_MSIZE, p9_mq_loopback_ops_for(fx_mq()),
                       recv, RW_MSIZE) != 0) return -1;
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    return p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0);
}

// Tell the parked senders that something changed, as a departing reader does.
static void rw_progress(void) {
    spin_lock(&fx_client()->lock);
    fx_client()->send_progress++;
    poll_waiter_list_wake(&fx_client()->send_waiters_list);
    spin_unlock(&fx_client()->lock);
}

// Parked on the send list for the `parks`th time or later.
static bool rw_parked(const struct test_dying *d, u64 parks) {
    return !test_dying_done(d) && test_dying_parked(d) &&
           fx_client()->send_waiters == 1 && fx_client()->send_parks >= parks;
}

// A sender that lacks both a tag and room gets them in either order, and sends only
// with both. Between the two, with its thread asleep both times, it holds what it
// held before: no tag and no memory -- a copy of its frame would be 128 KiB, and a
// program chooses how many of its threads wait.
void test_9p_client_waiting_sender_holds_nothing(void) {
    u8 *mem = test_scratch(RW_MSIZE);
    if (!mem) return;
    for (u32 room_first = 0; room_first < 2; room_first++) {
        TEST_EXPECT_EQ(rw_client_open(mem), 0, "a session of long frames");
        u32 fid = P9_NOFID;
        TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
        u16 tags[TP_POOL];
        u32 filled = dy_fill_pool(TP_POOL, tags);
        g_rwop.fid = fid; g_rwop.count = RW_MSIZE; g_rwop.data = mem;
        g_rwop.accepted = 0; g_rwop.rc = 0x7fffffff;
        u64 sends = fx_mq()->sends, parks = fx_client()->send_parks;
        dy_hold_reader(true);
        p9_mq_loopback_set_eagain_budget(fx_mq(), 0xffffffffu);
        bool started = test_dying_start(&g_dy, rw_run, NULL, /*dead_now=*/false);
        TEST_YIELD_UNTIL_SOFT(!started || rw_parked(&g_dy, parks + 1));
        bool waits = started && rw_parked(&g_dy, parks + 1);
        u64  free0 = phys_free_pages();
        // The first of the two: it looks again, and waits for the other.
        if (room_first) p9_mq_loopback_set_eagain_budget(fx_mq(), 0);
        else            dy_unfill_pool(1, tags);
        rw_progress();
        TEST_YIELD_UNTIL_SOFT(!waits || rw_parked(&g_dy, parks + 2));
        bool still = waits && rw_parked(&g_dy, parks + 2);
        u64  free1 = phys_free_pages();
        u64  held  = p9_session_inflight(&fx_client()->session);
        u64  early = fx_mq()->sends - sends;
        // The second.
        if (room_first) dy_unfill_pool(1, tags);
        else            p9_mq_loopback_set_eagain_budget(fx_mq(), 0);
        dy_hold_reader(false);
        rw_progress();
        bool killed = false;
        if (started) dy_finish(&killed);
        u64  sent = fx_mq()->sends - sends;
        bool dead = fx_client()->dead;
        dy_unfill_pool(filled - 1, tags + 1);
        u64  end  = p9_session_inflight(&fx_client()->session);
        dy_client_close();
        TEST_EXPECT_EQ((u64)filled, (u64)TP_POOL, "premise: every tag is taken");
        TEST_ASSERT(waits, "a write that lacks a tag and room waits");
        TEST_ASSERT(still, room_first ? "with room alone it waits for a tag"
                                      : "with a tag alone it waits for room");
        TEST_EXPECT_EQ(early, 0ull, "nothing sent");
        TEST_EXPECT_EQ(held, (u64)(TP_POOL - (room_first ? 0u : 1u)), "it holds no tag");
        const u64 half = RW_MSIZE / PAGE_SIZE / 2;
        TEST_ASSERT(free0 + half > g_rwop.free_before, "lacking both, it holds no copy of its frame");
        TEST_ASSERT(free1 + half > g_rwop.free_before, "nor lacking one");
        TEST_ASSERT(!killed && g_rwop.rc == 0, "with both it is sent and answered");
        TEST_EXPECT_EQ(sent, 1ull, "once");
        TEST_EXPECT_EQ(g_rwop.accepted, RW_MSIZE - 23u, "as long as the session allows");
        TEST_ASSERT(!dead && end == 0ull, "the session lives, every tag free");
    }
}

// A sender stopped while it waits (^Z) is in nobody's way: with one tag in the
// share, a peer gets that tag and the room, and is answered. Resumed, the sender
// has its turn.
void test_9p_client_stopped_waiting_sender_is_passed(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 sfid = P9_NOFID, xfid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&sfid) + dy_bind(&xfid), 2u, "walks bind two fids");
    fx_client()->session.ops_max = 1;
    dy_hold_reader(true);
    p9_mq_loopback_set_eagain_budget(fx_mq(), 0xffffffffu);
    bool started = dy_start(DY_READ, sfid, /*dying=*/false);
    TEST_YIELD_UNTIL_SOFT(!started || rw_parked(&g_dy, 1));
    bool waits = started && rw_parked(&g_dy, 1);
    if (waits) dy_stop(&g_dy, /*job=*/true);
    TEST_YIELD_UNTIL_SOFT(!waits || dy_stop_parked(&g_dy));
    bool stopped = waits && dy_stop_parked(&g_dy);
    dy_hold_reader(false);
    p9_mq_loopback_set_eagain_budget(fx_mq(), 0);
    bool x_started = stopped && dyx_start(xfid);
    bool x_killed  = false;
    if (x_started) dy_finish_of(&g_dyx, &x_killed);
    bool still = stopped && dy_stop_parked(&g_dy);
    u32  reads = rec_count(P9_TREAD);
    if (started) dy_resume(&g_dy, /*job=*/true);
    bool killed = false;
    if (started) dy_finish(&killed);
    bool dead = fx_client()->dead;
    u64  end  = p9_session_inflight(&fx_client()->session);
    dy_client_close();
    TEST_ASSERT(waits, "premise: a read waits for room");
    TEST_ASSERT(stopped, "stopped there, it parks");
    TEST_ASSERT(x_started && !x_killed && g_dyxop.rc == 5, "a peer has the one tag, and its answer");
    TEST_ASSERT(still, "while the first is stopped");
    TEST_EXPECT_EQ((u64)reads, 1ull, "with nothing sent");
    TEST_ASSERT(!killed && g_dyop.rc == 5, "resumed, it is sent and answered");
    TEST_ASSERT(!dead && end == 0ull, "the session lives, every tag free");
}

// A walk found a tag and room and waits for a fid slot, which drops the lock. By the
// time a slot is free the ring is full again: it waits for room once more, holding no
// slot either, and is not pushed into a full ring, which would end the session.
void test_9p_client_slot_wait_asks_for_room_again(void) {
    int up = full_fid_up();
    u32 walked = up == 0 ? full_fid_fill(FULL_FID_USER) : 0;
    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_ASSERT(walked == FULL_FID_USER - 1, "the table filled with bound fids");
    u64 sends = fx_mq()->sends;
    // A queued fid is a slot to hope for, and no reply is owed: the walk parks.
    TEST_EXPECT_EQ(p9_client_fid_queue(fx_client(), g_ff_fid[0], /*exempt=*/false), 0, "queued");
    dy_hold_reader(true);
    u64 parks = fx_client()->send_parks;
    g_fw_rc = 0x7fffffff;
    g_fw_fid = P9_NOFID;
    TEST_ASSERT(test_dying_start(&g_fw, full_fid_walker, NULL, /*dead_now=*/false), "walker");
    TEST_YIELD_UNTIL_SOFT(rw_parked(&g_fw, parks + 1));
    bool waits_slot = rw_parked(&g_fw, parks + 1);
    // A slot comes free, and the ring is full.
    p9_mq_loopback_set_eagain_budget(fx_mq(), 0xffffffffu);
    u64 refusals = fx_mq()->refusals;
    spin_lock(&fx_client()->lock);
    int freed = p9_session_free_fid_for_test(&fx_client()->session, g_ff_fid[1]);
    spin_unlock(&fx_client()->lock);
    rw_progress();
    TEST_YIELD_UNTIL_SOFT(!waits_slot || test_dying_done(&g_fw) || rw_parked(&g_fw, parks + 2));
    bool waits_room = waits_slot && rw_parked(&g_fw, parks + 2);
    refusals = fx_mq()->refusals - refusals;
    u64 held  = (u64)p9_session_n_reserved_slots(&fx_client()->session);
    u64 early = fx_mq()->sends - sends;
    p9_mq_loopback_set_eagain_budget(fx_mq(), 0);
    dy_hold_reader(false);
    rw_progress();
    bool killed = false;
    dy_finish_of(&g_fw, &killed);
    u64  sent = fx_mq()->sends - sends;
    bool live = !fx_client()->dead;
    full_fid_down(up);
    TEST_ASSERT(waits_slot, "premise: the walk waits for a slot");
    TEST_EXPECT_EQ(freed, 0, "premise: one comes free");
    TEST_ASSERT(waits_room && refusals > 0, "with a slot and no room it waits for room");
    TEST_EXPECT_EQ(held, 0ull, "holding no slot");
    TEST_EXPECT_EQ(early, 0ull, "with nothing sent");
    TEST_ASSERT(!killed && g_fw_rc == 0, "with room it is sent and answered");
    TEST_EXPECT_EQ(sent, 1ull, "once");
    TEST_ASSERT(live, "the session lives");
}

// Somebody else writes into the client's ring between the look for room and the
// push. On a pipe mount its attacher can. The frame then has a tag and no way out,
// so the session ends as on any broken stream: the op fails, and so does the one
// that waits beside it. The stand-in for the stranger is a look that says yes over
// a ring that is full.
static bool rw_says_room(void *ctx, size_t need, struct poll_waiter *pw) {
    (void)ctx; (void)need; (void)pw;
    return true;
}

void test_9p_client_stranger_in_the_ring_ends_the_session(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID, xfid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid) + dy_bind(&xfid), 2u, "walks bind two fids");
    dy_hold_reader(true);
    bool x_started = dyx_start(xfid);
    TEST_YIELD_UNTIL_SOFT(!x_started ||
                          (test_dying_parked(&g_dyx) && rec_count(P9_TREAD) == 1));
    bool x_waits = x_started && test_dying_parked(&g_dyx) && !test_dying_done(&g_dyx);
    u64  sends   = fx_mq()->sends;
    fx_client()->transport.ops.send_ready = rw_says_room;
    p9_mq_loopback_set_eagain_budget(fx_mq(), 1);
    int  rc   = p9_client_fsync(fx_client(), fid, 0);
    bool dead = fx_client()->dead;
    u64  sent = fx_mq()->sends - sends;
    int  next = p9_client_fsync(fx_client(), fid, 0);
    dy_hold_reader(false);
    bool x_killed = false;
    if (x_started) dy_finish_of(&g_dyx, &x_killed);
    p9_mq_loopback_set_eagain_budget(fx_mq(), 0);
    dy_client_close();
    TEST_ASSERT(x_waits, "premise: a peer waits for its answer");
    TEST_EXPECT_EQ(rc, -P9_E_IO, "the op whose frame was refused fails");
    TEST_EXPECT_EQ(sent, 0ull, "with nothing on the wire");
    TEST_ASSERT(dead, "and the session is dead");
    TEST_EXPECT_EQ(next, -P9_E_IO, "for the next op too");
    TEST_ASSERT(!x_killed && g_dyxop.rc == -P9_E_IO, "and for the peer, at once");
}

// Every kind of request, with names as long as names get: each asks for at least
// the room its frame takes (the push asserts it), and reaches the server.
static u32 g_all_type[256];
static u32 g_all_longest;
static int all_responder(void *ctx, const u8 *req, size_t req_len, u8 *resp, size_t resp_cap) {
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(req, req_len, &size, &type, &tag) != 0) return -1;
    g_all_type[type]++;
    if (req_len > g_all_longest) g_all_longest = (u32)req_len;
    if (type == P9_TVERSION || type == P9_TATTACH)
        return canonical_responder(ctx, req, req_len, resp, resp_cap);
    if (resp_cap < 11) return -1;
    const u8 no[11] = { 11, 0, 0, 0, P9_RLERROR, (u8)tag, (u8)(tag >> 8), 2, 0, 0, 0 };
    for (u32 i = 0; i < sizeof(no); i++) resp[i] = no[i];
    return (int)sizeof(no);
}

static int all_ops_open(u32 msize, size_t aname_len) {
    static u8 aname[255];
    for (u32 i = 0; i < sizeof(aname); i++) aname[i] = 'a';
    for (u32 i = 0; i < 256; i++) g_all_type[i] = 0;
    g_all_longest = 0;
    if (p9_mq_loopback_init(fx_mq(), all_responder, NULL) != 0) return -1;
    if (p9_client_init(fx_client(), /*root_fid=*/0, msize, p9_mq_loopback_ops_for(fx_mq()),
                       fx_recv_buf(), CLIENT_FRAME) != 0) return -1;
    return p9_client_handshake(fx_client(), aname, sizeof(aname), aname, aname_len, 0);
}

// flush(5) is for a server that keeps the reply, so an interrupted read whose Tflush
// meets a full ring must see the room itself: the server reads its requests here and
// answers none. Once behind a reader, and once with the reader's role, which it gets
// when that reader leaves; it is counted among the waiting there too.
struct fr_seen { bool ok, parked, waits, listed, killed, dead; u32 early, flushes; int rc; u64 end; };

static struct fr_seen flush_on_room(bool reads) {
    struct fr_seen r = { .rc = 0x7fffffff };
    u32 fid = P9_NOFID;
    if (dy_client_open() != 0) return r;
    bool bound = dy_bind(&fid) == 1u;
    g_rec_hold = P9_TREAD;
    dy_hold_reader(true);
    bool started = bound && dy_start_noted(DY_READ, fid);
    TEST_YIELD_UNTIL_SOFT(!started || (test_dying_parked(&g_dy) && rec_count(P9_TREAD) == 1));
    r.parked = started && test_dying_parked(&g_dy) && !test_dying_done(&g_dy);
    p9_mq_loopback_set_eagain_budget(fx_mq(), 0xffffffffu);        // full, and stays so
    if (r.parked) dy_post_child_exit(g_dy.proc);
    TEST_YIELD_UNTIL_SOFT(!r.parked || test_dying_done(&g_dy) ||
                          (fx_client()->send_waiters == 1 && test_dying_parked(&g_dy)));
    r.waits = r.parked && fx_client()->send_waiters == 1 && !test_dying_done(&g_dy);
    if (r.waits && reads) {
        dy_hold_reader(false);
        rw_progress();
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_dy) ||
                              (fx_client()->reader_active && test_dying_parked(&g_dy)));
        r.waits = fx_client()->reader_active && !test_dying_done(&g_dy);
    }
    struct p9_client_ctl snap;
    p9_client_ctl_snapshot(fx_client(), &snap);
    r.listed = snap.send_waiters == 1u;
    r.early  = rec_count(P9_TFLUSH);
    if (r.waits) p9_mq_loopback_make_room(fx_mq());
    TEST_YIELD_UNTIL_SOFT(!r.waits || rec_count(P9_TFLUSH) != r.early);
    r.flushes = rec_count(P9_TFLUSH);
    if (!reads) {
        dy_hold_reader(false);
        if (r.flushes == 1u) (void)p9_client_reader_pump_ready(fx_client());   // the Rflush
    }
    if (started) dy_finish(&r.killed);
    r.rc   = g_dyop.rc;
    r.end  = p9_session_inflight(&fx_client()->session);
    r.dead = fx_client()->dead;
    r.ok   = g_dyop.setup_ok;
    dy_client_close();
    return r;
}

void test_9p_client_flush_goes_once_there_is_room(void) {
    struct fr_seen behind = flush_on_room(false), reads = flush_on_room(true);
    TEST_ASSERT(behind.ok && reads.ok, "a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(behind.parked && reads.parked, "premise: the read waits for an answer that is held");
    TEST_ASSERT(behind.waits, "premise: interrupted, it parks for room for its Tflush");
    TEST_ASSERT(reads.waits, "premise: or takes the reader's role and waits for it there");
    TEST_EXPECT_EQ((u64)(behind.early + reads.early), 0ull, "premise: no Tflush in a full ring");
    TEST_ASSERT(behind.listed, "a parked waiter is listed");
    TEST_ASSERT(reads.listed, "and so is one that reads");
    TEST_EXPECT_EQ((u64)behind.flushes, 1ull, "room alone sends the parked one's Tflush");
    TEST_EXPECT_EQ((u64)reads.flushes, 1ull, "and the reading one's");
    TEST_ASSERT(!behind.killed && !reads.killed, "both reads returned on their own");
    TEST_EXPECT_EQ((u64)(s64)behind.rc, (u64)(s64)-P9_E_INTR, "cancelled: -P9_E_INTR");
    TEST_EXPECT_EQ((u64)(s64)reads.rc, (u64)(s64)-P9_E_INTR, "and so the other");
    TEST_EXPECT_EQ(behind.end + reads.end, 0ull, "every tag free");
    TEST_ASSERT(!behind.dead && !reads.dead, "both sessions live");
}

// A slot can come back with no reply: a held one that its walk did not need. Here the
// table is full but for one that a clunk will free once the server answers it, and the
// walk W, with no reader to wait behind, waits for that answer itself. The slot that
// is given back meanwhile is W's, though the server says nothing.
void test_9p_client_slot_given_back_wakes_a_reading_walk(void) {
    int up = full_fid_up();
    u32 walked = up == 0 ? full_fid_fill(FULL_FID_USER) : 0;
    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_ASSERT(walked == FULL_FID_USER - 1, "the table filled with bound fids");
    struct p9_walk_hold h = { .fid = P9_NOFID };
    int made = p9_client_clunk(fx_client(), g_ff_fid[0]);
    int held = p9_client_walk_hold(fx_client(), &h);
    g_rec_n    = 0;
    g_rec_hold = P9_TCLUNK;
    fx_mq()->responder = recording_responder;
    // A Proc's close: at its boundary the walk waits for such alone.
    int owed = p9_client_clunk_async_for(fx_client(), g_ff_fid[1], /*exempt=*/false);
    enum p9_slot_room room = p9_session_slot_room(&fx_client()->session, false);
    g_fw_rc  = 0x7fffffff;
    g_fw_fid = P9_NOFID;
    bool started = test_dying_start(&g_fw, full_fid_walker, NULL, /*dead_now=*/false);
    TEST_YIELD_UNTIL_SOFT(!started || test_dying_done(&g_fw) ||
                          (test_dying_parked(&g_fw) && fx_client()->reader_active));
    bool reads = started && !test_dying_done(&g_fw) && fx_client()->reader_active;
    u32  slot  = h.fid;
    p9_client_walk_unhold(fx_client(), &h);
    TEST_YIELD_UNTIL_SOFT(!started || test_dying_done(&g_fw));
    bool woke = started && test_dying_done(&g_fw);
    if (started) {
        if (!woke) test_dying_kill(&g_fw);
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
        if (test_dying_done(&g_fw)) test_dying_reap(&g_fw);
    }
    bool live = !fx_client()->dead;
    g_rec_hold = 0;
    full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)made, 0ull, "premise: a slot is freed");
    TEST_ASSERT(held == 0 && slot != P9_NOFID, "premise: and held");
    TEST_EXPECT_EQ((u64)(s64)owed, 0ull, "premise: a clunk that the server does not answer");
    TEST_EXPECT_EQ((u64)room, (u64)P9_SLOT_OWED, "premise: the table is full with one reply owed");
    TEST_ASSERT(reads, "premise: the walk waits for that reply as the reader");
    TEST_ASSERT(woke, "the slot given back ends its wait, with no reply");
    TEST_EXPECT_EQ((u64)(s64)g_fw_rc, 0ull, "it binds its fid");
    TEST_EXPECT_EQ((u64)g_fw_fid, (u64)slot, "in that slot");
    TEST_ASSERT(live, "the session lives");
}

void test_9p_client_every_op_asks_for_its_room(void) {
    static u8 name[255];
    static struct p9_attr attrs[P9_MAX_WALK];
    static u8 out[64];
    const u8 *names[P9_MAX_WALK];
    size_t    lens[P9_MAX_WALK];
    for (u32 i = 0; i < sizeof(name); i++) name[i] = (u8)('a' + i % 26u);
    for (u32 i = 0; i < P9_MAX_WALK; i++) { names[i] = name; lens[i] = sizeof(name); }
    TEST_EXPECT_EQ(all_ops_open(8192, 255), 0, "the longest names an attach has here");
    struct p9_client *c = fx_client();
    struct p9_qid qids[P9_MAX_WALK];
    struct p9_statfs sf;
    struct p9_getlock gl;
    struct p9_weft_geom geom;
    struct p9_attr attr;
    struct p9_setattr set;
    for (size_t i = 0; i < sizeof(set); i++) ((u8 *)&set)[i] = 0xff;
    u32 nf = P9_NOFID, n = 0;
    u16 nq = 0, tl = sizeof(out);
    u8  st = 0;
    const u8 types[] = { P9_TWALK, P9_TWALKGETATTR, P9_TLOPEN, P9_TLCREATE, P9_TREAD, P9_TWRITE,
                         P9_TGETATTR, P9_TSETATTR, P9_TREADDIR, P9_TSTATFS, P9_TFSYNC, P9_TLOCK,
                         P9_TGETLOCK, P9_TWEFT, P9_TWEFTIO, P9_TREADLINK, P9_TMKDIR,
                         P9_TRENAMEAT, P9_TUNLINKAT };
    int rcs[sizeof(types)] = {
        p9_client_walk(c, 0, &nf, P9_MAX_WALK, names, lens, &nq, qids),
        p9_client_walkgetattr(c, 0, &nf, P9_GETATTR_BASIC, P9_MAX_WALK, names, lens, &nq, qids, attrs),
        p9_client_lopen(c, 0, 0, &qids[0], &n),
        p9_client_lcreate(c, 0, name, sizeof(name), 0, 0644, 0, &qids[0], &n),
        p9_client_read(c, 0, 0, sizeof(out), out, &n),
        p9_client_write(c, 0, 0, sizeof(name), name, &n),
        p9_client_getattr(c, 0, P9_GETATTR_BASIC, &attr),
        p9_client_setattr(c, 0, &set),
        p9_client_readdir(c, 0, 0, sizeof(out), out, &n),
        p9_client_statfs(c, 0, &sf),
        p9_client_fsync(c, 0, 0),
        p9_client_lock(c, 0, P9_LOCK_TYPE_WRLCK, 0, 0, 0, name, sizeof(name), &st),
        p9_client_getlock(c, 0, P9_LOCK_TYPE_WRLCK, 0, 0, name, sizeof(name), &gl),
        p9_client_weft(c, 0, &geom),
        p9_client_weftio(c, 0, 0, 1, 0, &n),
        p9_client_readlink(c, 0, out, &tl),
        p9_client_mkdir(c, 0, name, sizeof(name), 0755, 0, &qids[0]),
        p9_client_renameat(c, 0, name, sizeof(name), 0, name, sizeof(name)),
        p9_client_unlinkat(c, 0, name, sizeof(name), 0),
    };
    u32 once = 0, refused = 0;
    for (u32 i = 0; i < sizeof(types); i++) {
        if (g_all_type[types[i]] == 1u) once++;
        if (rcs[i] == -2) refused++;
    }
    u32  longest = g_all_longest;
    bool live    = !c->dead;
    dy_client_close();
    TEST_EXPECT_EQ(once, (u32)sizeof(types), "each kind reached the server, once");
    TEST_EXPECT_EQ(refused, (u32)sizeof(types), "and had the server's answer");
    TEST_ASSERT(longest >= P9_MAX_WALK * 257u, "premise: a walk of sixteen long names among them");
    TEST_ASSERT(live, "the session lives");

    // A session of a pipe's size: the same walk would make a longer frame than its
    // ring ever takes. It is refused before it is built, and the rest goes on.
    TEST_EXPECT_EQ(all_ops_open(4096, 1), 0, "a session of 4 KiB frames");
    int  over  = p9_client_walk(c, 0, &nf, P9_MAX_WALK, names, lens, &nq, qids);
    u32  walks = g_all_type[P9_TWALK];
    int  under = p9_client_walk(c, 0, &nf, P9_MAX_WALK - 1, names, lens, &nq, qids);
    u32  then  = g_all_type[P9_TWALK];
    u64  tags  = p9_session_inflight(&c->session);
    live = !c->dead;
    dy_client_close();
    TEST_EXPECT_EQ(over, -P9_E_IO, "a frame longer than the session's is refused");
    TEST_EXPECT_EQ(walks, 0u, "with nothing sent");
    TEST_ASSERT(under == -2 && then == 1u, "control: one name less goes out");
    TEST_ASSERT(live && tags == 0ull, "the session lives, with no tag lost");
}

// ARCH 21.12: the session's death ends a slot wait. The walk waits on a full
// table behind the reader (held here) for an owed Rclunk, and the session dies:
// the walk answers -EIO at once, having built and sent nothing. A wait that did
// not look for the death unwound its park at once, every time, and went on
// waiting for a reader a dead session never has.
void test_9p_client_full_fid_slot_wait_session_death(void) {
    int up = full_fid_up();
    u32 walked = up == 0 ? full_fid_fill(FULL_FID_USER) : 0;
    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_ASSERT(walked == FULL_FID_USER - 1, "the table filled with bound fids");
    u64 sends = fx_mq()->sends;

    // A Proc's close, as the walk at its boundary waits for; its Rclunk is owed, unread.
    int crc = p9_client_clunk_async_for(fx_client(), g_ff_fid[0], /*exempt=*/false);
    enum p9_slot_room owed = p9_session_slot_room(&fx_client()->session, false);
    dy_hold_reader(true);                            // the walk parks behind the reader
    g_fw_rc = 0x7fffffff;
    g_fw_fid = P9_NOFID;
    TEST_ASSERT(test_dying_start(&g_fw, full_fid_walker, NULL, /*dead_now=*/false), "walker");
    TEST_YIELD_UNTIL((test_dying_parked(&g_fw) && fx_client()->send_waiters == 1) ||
                     test_dying_done(&g_fw));
    bool parked = !test_dying_done(&g_fw);
    p9_client_mark_devgone(fx_client());              // the session dies
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
    bool ended = test_dying_done(&g_fw);
    int  rc = g_fw_rc;
    if (!ended) test_dying_kill(&g_fw);
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
    bool reaped = test_dying_done(&g_fw);
    if (reaped) test_dying_reap(&g_fw);
    dy_hold_reader(false);
    bool dead = fx_client()->dead;
    u64 sent = fx_mq()->sends - sends;
    if (reaped) full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "control: the first fid's Tclunk went out");
    TEST_EXPECT_EQ((u64)owed, (u64)P9_SLOT_OWED, "control: the table is full, its Rclunk owed");
    TEST_ASSERT(parked, "control: the walk parks behind the reader");
    TEST_ASSERT(dead, "control: the session is dead");
    TEST_ASSERT(ended, "the session's death ends the wait");
    TEST_EXPECT_EQ((u64)(s64)rc, (u64)(s64)-P9_E_IO, "the walk answers -EIO");
    TEST_ASSERT(reaped, "the walk finished");
    TEST_EXPECT_EQ(sent, 1ull, "the walk sent nothing: only the Tclunk reached the wire");
}

// ARCH 21.12: a slot wait is killable. The walk waits on a full table behind
// the reader (held here) for an owed Rclunk, and its Proc is killed: it answers
// -EIO having built and sent nothing, it leaves the send list, and the table is
// as it was. A wait that did not look for its own death parked again and again
// for a reply it will never use.
void test_9p_client_full_fid_slot_wait_caller_death(void) {
    int up = full_fid_up();
    u32 walked = up == 0 ? full_fid_fill(FULL_FID_USER) : 0;
    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_ASSERT(walked == FULL_FID_USER - 1, "the table filled with bound fids");
    u64 sends = fx_mq()->sends;

    // A Proc's close, as the walk at its boundary waits for; its Rclunk is owed, unread.
    int crc = p9_client_clunk_async_for(fx_client(), g_ff_fid[0], /*exempt=*/false);
    enum p9_slot_room owed = p9_session_slot_room(&fx_client()->session, false);
    dy_hold_reader(true);                            // the walk parks behind the reader
    g_fw_rc = 0x7fffffff;
    g_fw_fid = P9_NOFID;
    TEST_ASSERT(test_dying_start(&g_fw, full_fid_walker, NULL, /*dead_now=*/false), "walker");
    TEST_YIELD_UNTIL((test_dying_parked(&g_fw) && fx_client()->send_waiters == 1) ||
                     test_dying_done(&g_fw));
    bool parked = !test_dying_done(&g_fw);
    test_dying_kill(&g_fw);                          // its Proc dies
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
    bool ended = test_dying_done(&g_fw);
    int  rc = g_fw_rc;
    u64  waiters = (u64)fx_client()->send_waiters;
    enum p9_slot_room after = p9_session_slot_room(&fx_client()->session, false);
    u64  sent_dead = fx_mq()->sends - sends;
    dy_hold_reader(false);                           // a wait still running may read now
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
    if (!test_dying_done(&g_fw)) p9_client_mark_devgone(fx_client());
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
    bool reaped = test_dying_done(&g_fw);
    if (reaped) test_dying_reap(&g_fw);
    bool live = !fx_client()->dead;
    if (reaped) full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)crc, 0ull, "control: the first fid's Tclunk went out");
    TEST_EXPECT_EQ((u64)owed, (u64)P9_SLOT_OWED, "control: the table is full, its Rclunk owed");
    TEST_ASSERT(parked, "control: the walk parks behind the reader");
    TEST_ASSERT(ended, "the death ends the wait");
    TEST_EXPECT_EQ((u64)(s64)rc, (u64)(s64)-P9_E_IO, "the dead walk answers -EIO");
    TEST_EXPECT_EQ(waiters, 0ull, "it left the send list");
    TEST_EXPECT_EQ((u64)after, (u64)P9_SLOT_OWED, "the table is as it was: the Rclunk still owed");
    TEST_EXPECT_EQ(sent_dead, 1ull, "the dead walk sent nothing");
    TEST_ASSERT(reaped, "the walk finished");
    TEST_ASSERT(live, "the session lives");
}

// The read X waits behind the held reader with its Rread queued and is stopped
// there (^Z). The reader departs with nobody to designate, and X resumes. X
// must then take the role and read its own reply. Parked in place, it re-checked
// only its own sleep condition and slept on with its answer unread.
void test_9p_client_stopped_waiter_elects_on_resume(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");

    dy_hold_reader(true);
    bool started = dyx_start(fid);
    TEST_YIELD_UNTIL_SOFT(!started ||
                          (test_dying_parked(&g_dyx) && rec_count(P9_TREAD) == 1));
    bool waiting = started && test_dying_parked(&g_dyx) && !test_dying_done(&g_dyx);
    if (waiting) dy_stop(&g_dyx, /*job=*/true);
    TEST_YIELD_UNTIL_SOFT(!waiting || dy_stop_parked(&g_dyx));
    bool stopped = waiting && dy_stop_parked(&g_dyx);
    dy_hold_reader(false);
    p9_client_handoff_reader(fx_client());                  // as a departing reader does
    int des = dy_designated_tag();
    if (started) dy_resume(&g_dyx, /*job=*/true);
    bool killed = false;
    if (started) dy_finish_of(&g_dyx, &killed);
    bool dead = fx_client()->dead;
    u64  end  = p9_session_inflight(&fx_client()->session);
    dy_client_close();

    TEST_ASSERT(waiting, "the read waits behind the held reader");
    TEST_ASSERT(stopped, "stopped (^Z), it parks");
    TEST_EXPECT_EQ((u64)(s64)des, (u64)(s64)-1, "nobody is designated to read");
    TEST_ASSERT(!killed, "resumed, it takes the role and reads its own reply");
    TEST_EXPECT_EQ((u64)(s64)g_dyxop.rc, (u64)5, "the read completes with the server's bytes");
    TEST_ASSERT(!dead, "the session stays live");
    TEST_EXPECT_EQ(end, (u64)0, "every tag freed");
}

// The read X is stopped behind the held reader and resumed while that reader
// still holds the role, so X sleeps on its rpc again as a plain waiter. When
// the reader departs, the handoff must designate X. Had the resume left X
// marked stop-parked, the handoff would skip it and its reply would sit unread.
void test_9p_client_resumed_waiter_is_designated(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");

    dy_hold_reader(true);
    bool started = dyx_start(fid);
    TEST_YIELD_UNTIL_SOFT(!started ||
                          (test_dying_parked(&g_dyx) && rec_count(P9_TREAD) == 1));
    bool waiting = started && test_dying_parked(&g_dyx) && !test_dying_done(&g_dyx);
    if (waiting) dy_stop(&g_dyx, /*job=*/true);
    TEST_YIELD_UNTIL_SOFT(!waiting || dy_stop_parked(&g_dyx));
    bool stopped = waiting && dy_stop_parked(&g_dyx);
    if (stopped) dy_resume(&g_dyx, /*job=*/true);
    TEST_YIELD_UNTIL_SOFT(!stopped || test_dying_done(&g_dyx) ||
                          (test_dying_parked(&g_dyx) && !dy_stop_parked(&g_dyx)));
    bool resleeps = stopped && test_dying_parked(&g_dyx) && !dy_stop_parked(&g_dyx) &&
                    !test_dying_done(&g_dyx);
    dy_hold_reader(false);
    p9_client_handoff_reader(fx_client());                  // as a departing reader does
    bool killed = false;
    if (started) dy_finish_of(&g_dyx, &killed);
    bool dead = fx_client()->dead;
    u64  end  = p9_session_inflight(&fx_client()->session);
    dy_client_close();

    TEST_ASSERT(waiting, "the read waits behind the held reader");
    TEST_ASSERT(stopped, "stopped (^Z), it parks");
    TEST_ASSERT(resleeps, "resumed while the reader still reads, it sleeps on its rpc again");
    // Nothing else wakes X: nobody reads its reply, and the session stays up.
    TEST_ASSERT(!killed, "designated, it takes the role and reads its own reply");
    TEST_EXPECT_EQ((u64)(s64)g_dyxop.rc, (u64)5, "the read completes with the server's bytes");
    TEST_ASSERT(!dead, "the session stays live");
    TEST_EXPECT_EQ(end, (u64)0, "every tag freed");
}

// The reader applies a reply when it reads it (ARCH 21.11 part 4), so a stopped
// owner holds no tag. The read Y takes the pool's last tag, waits behind the
// held reader and is stopped (^Z); its Rread is read while it is stopped. Its tag
// is free at once -- the async clunk C goes out on it with Y still stopped --
// and Y, resumed, returns the bytes the reader applied for it.
void test_9p_client_stopped_owner_reply_frees_tag(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 yfid = P9_NOFID, cfid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&yfid) + dy_bind(&cfid), 2u, "walks bind two fids");
    u16 tags[TP_POOL];
    u32 filled = dy_fill_pool(TP_POOL - 1, tags);

    dy_hold_reader(true);
    bool y_started = dyx_start(yfid);
    TEST_YIELD_UNTIL_SOFT(!y_started ||
                          (test_dying_parked(&g_dyx) && rec_count(P9_TREAD) == 1));
    bool y_waiting = y_started && test_dying_parked(&g_dyx) && !test_dying_done(&g_dyx);
    bool full      = !p9_session_has_free_tag(&fx_client()->session);
    if (y_waiting) dy_stop(&g_dyx, /*job=*/false);
    TEST_YIELD_UNTIL_SOFT(!y_waiting || dy_stop_parked(&g_dyx));
    bool y_stopped = y_waiting && dy_stop_parked(&g_dyx);
    dy_hold_reader(false);
    int  py    = y_stopped ? p9_client_reader_pump_ready(fx_client()) : 0;   // Y's Rread
    bool freed = y_stopped && p9_session_has_free_tag(&fx_client()->session);
    u64  held  = p9_session_inflight(&fx_client()->session);
    int  cc    = freed ? p9_client_clunk_async(fx_client(), cfid) : -1;      // C
    bool y_killed = false;
    if (y_started) dy_resume(&g_dyx, /*job=*/false);
    if (y_started) dy_finish_of(&g_dyx, &y_killed);
    bool dead = fx_client()->dead;
    int  pc   = (!dead && cc == 0) ? p9_client_reader_pump_ready(fx_client()) : 0;  // C's Rclunk
    dy_unfill_pool(filled, tags);
    u64  end  = p9_session_inflight(&fx_client()->session);
    dy_client_close();

    TEST_EXPECT_EQ((u64)filled, (u64)(TP_POOL - 1), "63 tags held");
    TEST_ASSERT(y_waiting, "Y waits behind the held reader");
    TEST_ASSERT(full, "Y's read took the last tag");
    TEST_ASSERT(y_stopped, "stopped, Y parks");
    TEST_EXPECT_EQ(py, 1, "Y's Rread is read while Y is stopped");
    TEST_ASSERT(freed, "Y's tag is free while Y is stopped: the reader applied its reply");
    TEST_EXPECT_EQ(held, (u64)(TP_POOL - 1), "only the filler holds tags");
    TEST_EXPECT_EQ(cc, 0, "C goes out on Y's tag with Y still stopped");
    TEST_ASSERT(!y_killed, "Y completed once resumed");
    TEST_EXPECT_EQ((u64)(s64)g_dyxop.rc, (u64)5, "Y returns the bytes the reader applied for it");
    TEST_ASSERT(!dead, "the session stays live");
    TEST_EXPECT_EQ(pc, 1, "C's Rclunk drains ownerless");
    TEST_EXPECT_EQ(end, (u64)0, "every tag freed");
}

// The same for an owner stopped while it waits to stage a flush(5) Tflush: the
// interrupted read S finds the pool full (the clunk C took the last tag) and the
// reader held, parks on the send list, and is stopped there (^Z). Its Rread is
// read while it is stopped: the reader applies it, so S's tag is free at once
// and no Tflush is owed; resumed, S returns the read's bytes.
void test_9p_client_note_flush_stopped_staging_reply_frees_tag(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 sfid = P9_NOFID, cfid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&sfid) + dy_bind(&cfid), 2u, "walks bind two fids");
    u16 tags[TP_POOL];
    u32 filled = dy_fill_pool(TP_POOL - 2, tags);

    dy_hold_reader(true);
    bool started = dy_start_noted(DY_READ, sfid);                         // S
    TEST_YIELD_UNTIL_SOFT(!started ||
                          (test_dying_parked(&g_dy) && rec_count(P9_TREAD) == 1));
    bool parked = started && test_dying_parked(&g_dy) && !test_dying_done(&g_dy);
    int  cc     = parked ? p9_client_clunk_async(fx_client(), cfid) : -1;   // C
    bool full   = !p9_session_has_free_tag(&fx_client()->session);
    if (parked && full) dy_post_child_exit(g_dy.proc);
    TEST_YIELD_UNTIL_SOFT(!parked || !full || test_dying_done(&g_dy) ||
                          (fx_client()->send_waiters == 1 && test_dying_parked(&g_dy)));
    bool staging = parked && full && fx_client()->send_waiters == 1 && !test_dying_done(&g_dy);
    if (staging) dy_stop(&g_dy, /*job=*/true);
    TEST_YIELD_UNTIL_SOFT(!staging || dy_stop_parked(&g_dy));
    bool s_stopped = staging && dy_stop_parked(&g_dy);
    dy_hold_reader(false);
    int  ps    = s_stopped ? p9_client_reader_pump_ready(fx_client()) : 0;  // S's Rread
    bool freed = s_stopped && p9_session_has_free_tag(&fx_client()->session);
    bool s_killed = false;
    if (started) dy_resume(&g_dy, /*job=*/true);
    if (started) dy_finish(&s_killed);
    u32  flushes = rec_count(P9_TFLUSH);
    bool dead    = fx_client()->dead;
    int  pc      = (!dead && cc == 0) ? p9_client_reader_pump_ready(fx_client()) : 0;  // C's Rclunk
    dy_unfill_pool(filled, tags);
    u64  end     = p9_session_inflight(&fx_client()->session);
    dy_client_close();

    TEST_EXPECT_EQ((u64)filled, (u64)(TP_POOL - 2), "62 tags held");
    TEST_ASSERT(g_dyop.setup_ok, "a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(parked, "S waits behind the held reader");
    TEST_EXPECT_EQ(cc, 0, "C takes the last tag");
    TEST_ASSERT(full, "the pool is full");
    TEST_ASSERT(staging, "interrupted, S parks on the send list to stage its Tflush");
    TEST_ASSERT(s_stopped, "stopped (^Z) there, S parks");
    TEST_EXPECT_EQ(ps, 1, "S's Rread is read while S is stopped");
    TEST_ASSERT(freed, "S's tag is free while S is stopped: the reader applied its reply");
    TEST_ASSERT(!s_killed, "S completed once resumed");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)5, "its reply beat the flush: the read's bytes");
    TEST_EXPECT_EQ((u64)flushes, (u64)0, "no Tflush went out");
    TEST_ASSERT(!dead, "the session stays live");
    TEST_EXPECT_EQ(pc, 1, "C's Rclunk drains ownerless");
    TEST_EXPECT_EQ(end, (u64)0, "every tag freed");
}

// The reads Y (lower tag) and X wait behind the held reader, their replies
// queued. Y is stopped, and its stop clears and comes back without Y running. A
// departing reader that read Y's flag in between designated Y -- a wake that
// landed on nothing, since Y sleeps on its debug_rendez -- and X, never
// designated, slept on with nobody reading.
void test_9p_client_handoff_skips_restopped_owner(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 yfid = P9_NOFID, xfid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&yfid) + dy_bind(&xfid), 2u, "walks bind two fids");

    dy_hold_reader(true);
    bool y_started = dy_start(DY_READ, yfid, /*dying=*/false);            // Y
    TEST_YIELD_UNTIL_SOFT(!y_started ||
                          (test_dying_parked(&g_dy) && rec_count(P9_TREAD) == 1));
    int  y_tag     = dy_registered_tag_above(-1);
    bool x_started = y_started && dyx_start(xfid);                        // X
    TEST_YIELD_UNTIL_SOFT(!x_started ||
                          (test_dying_parked(&g_dyx) && rec_count(P9_TREAD) == 2));
    int  x_tag = dy_registered_tag_above(y_tag);
    bool both  = x_started && test_dying_parked(&g_dy) && test_dying_parked(&g_dyx) &&
                 !test_dying_done(&g_dy) && !test_dying_done(&g_dyx);
    if (both) dy_stop(&g_dy, /*job=*/false);
    TEST_YIELD_UNTIL_SOFT(!both || dy_stop_parked(&g_dy));
    bool y_stopped = both && dy_stop_parked(&g_dy);
    if (y_started) dy_stop_flag(&g_dy, /*job=*/false, 0u);               // the stop clears
    dy_hold_reader(false);
    p9_client_handoff_reader(fx_client());                  // as a departing reader does
    int des = dy_designated_tag();
    if (y_started) dy_stop_flag(&g_dy, /*job=*/false, 1u);               // and comes back
    bool x_killed = false, y_killed = false;
    if (x_started) dy_finish_of(&g_dyx, &x_killed);
    if (y_started) dy_resume(&g_dy, /*job=*/false);
    if (y_started) dy_finish(&y_killed);
    bool dead = fx_client()->dead;
    u64  end  = p9_session_inflight(&fx_client()->session);
    dy_client_close();

    TEST_ASSERT(both, "both reads wait behind the held reader");
    TEST_ASSERT(y_tag >= 0 && x_tag > y_tag, "Y holds the lower tag");
    TEST_ASSERT(y_stopped, "stopped, Y parks");
    // X may take the role and consume its flag before it is read.
    TEST_ASSERT(des != y_tag, "the parked owner is not designated");
    TEST_ASSERT(!x_killed, "X took the role and read its reply");
    TEST_EXPECT_EQ((u64)(s64)g_dyxop.rc, (u64)5, "X completes with the server's bytes");
    TEST_ASSERT(!y_killed, "Y completed once resumed");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)5, "Y completes with the server's bytes");
    TEST_ASSERT(!dead, "the session stays live");
    TEST_EXPECT_EQ(end, (u64)0, "every tag freed");
}

// A Loom ring, with the buffer Burrow a test installed in it (may be NULL),
// that a test leaves up because an op thread it left unreaped sleeps on it.
// This suite's release frees them, after the runner's sweep. A test leaves at
// most one and the release runs after every test; past the bound one leaks,
// never freed under its thread.
static struct { struct Loom *l; struct Burrow *b; } g_kept_rings[4];
static u32 g_kept_nrings;

static void p9_keep_ring(struct Loom *l, struct Burrow *b) {
    if (g_kept_nrings == sizeof(g_kept_rings) / sizeof(g_kept_rings[0])) return;
    g_kept_rings[g_kept_nrings].l = l;
    g_kept_rings[g_kept_nrings].b = b;
    g_kept_nrings++;
}

// A Loom ENTER whose pump finds the reader role held sleeps for a CQE. On a
// shared client that reader may be another Proc's sync op, which reads only
// until its own reply and hands the role only to sync ops. The test holds the
// role while the ENTER submits a READ and sleeps, then leaves the way such a
// reader does, with the READ's Rread still queued: the ENTER must wake and read
// it. Before, it slept until unrelated sync traffic happened to read it.
static struct test_dying g_dle;
static struct { struct Loom *l; int n; } g_dleop;

static void dle_run(void *arg) {
    (void)arg;
    g_dleop.n = loom_enter(g_dleop.l, 1, 1, 0);
}

void test_9p_client_loom_enter_wakes_when_role_frees(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    TEST_ASSERT(sp != NULL, "dev9p_attach_client");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create(8,16)");
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    TEST_ASSERT(loom_register_handles(l, &sp, &rt, 1) == 0, "register the dev9p spoor");
    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    for (u32 i = 0; i < 8; i++) bkva[i] = 0xAA;
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);
    cl_stage_rw(l, 0, LOOM_OP_READ, /*handle=*/0, /*offset=*/0, /*count=*/5,
                /*bidx=*/0, /*buf_off=*/0, 0xFEED000000000005ULL);
    __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);

    dy_hold_reader(true);                         // a reader that is not the ENTER's
    g_dleop.l = l;
    g_dleop.n = -2;
    bool started = test_dying_start(&g_dle, dle_run, NULL, /*dead_now=*/false);
    TEST_YIELD_UNTIL_SOFT(!started || test_dying_done(&g_dle) ||
                          (test_dying_parked(&g_dle) && rec_count(P9_TREAD) == 1));
    bool asleep = started && test_dying_parked(&g_dle) && !test_dying_done(&g_dle);
    dy_hold_reader(false);
    p9_client_handoff_reader(fx_client());          // it leaves; no sync op to designate
    bool killed = false;
    if (started) dy_finish_of(&g_dle, &killed);
    u32  cq   = l->cq_tail;
    u64  ud   = cqes[0].user_data;
    s64  res  = (s64)cqes[0].result;
    bool read = bkva[0] == 'h' && bkva[4] == 'o';
    bool dead = fx_client()->dead;
    if (g_dle.proc) p9_keep_ring(l, b);         // a thread unreaped sleeps on them
    else {
        burrow_unref(b);
        loom_unref(l);
    }
    dy_client_close();

    TEST_ASSERT(asleep, "the ENTER sleeps behind the held reader");
    TEST_ASSERT(!killed, "the reader's departure woke it");
    TEST_EXPECT_EQ((u64)(s64)g_dleop.n, (u64)1, "one SQE consumed");
    TEST_EXPECT_EQ((u64)cq, (u64)1, "one CQE posted");
    TEST_EXPECT_EQ(ud, 0xFEED000000000005ULL, "user_data echoed");
    TEST_EXPECT_EQ((u64)res, (u64)5, "READ result = 5 bytes read");
    TEST_ASSERT(read, "the Rread payload reached the registered buffer");
    TEST_ASSERT(!dead, "the session stays live");
}

// Two clients behind one ring (LOOM.md 8.6, the 2026-10-06 amendment). The
// ring's newest op rides a client whose reader role another thread holds and
// never reads with; an older op rides a second client whose reply is already
// queued. The ENTER reads for every client it waits on, so it reads the second
// client's reply and returns while the first stays held. Before, it pumped only
// the newest op's client, slept on that client's role, and the second client's
// reply stayed unread for as long as the role was held.
static void *fx_client2_slot;
static struct p9_client *fx_client2(void) {
    return test_fixture(&fx_client2_slot, sizeof(struct p9_client));
}

static struct p9_mq_loopback *fx_mq2(void) {
    static void *slot;
    return test_fixture(&slot, sizeof(struct p9_mq_loopback));
}
#define RECV_BUF2_SIZE 8192u
static u8 *fx_recv_buf2(void) {
    static void *slot;
    return test_fixture(&slot, RECV_BUF2_SIZE);
}
static struct test_dying g_dle2;
static struct { struct Loom *l; int n; } g_dle2op;

static void dle2_run(void *arg) {
    (void)arg;
    g_dle2op.n = loom_enter(g_dle2op.l, 2, 1, 0);
}

static int cl2_open(void) {
    if (p9_mq_loopback_init(fx_mq2(), canonical_responder, NULL) != 0) return -1;
    if (p9_client_init(fx_client2(), /*root_fid=*/0, /*msize=*/8192,
                       p9_mq_loopback_ops_for(fx_mq2()),
                       fx_recv_buf2(), RECV_BUF2_SIZE) != 0) return -1;
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    return p9_client_handshake(fx_client2(), uname, sizeof(uname),
                               aname, sizeof(aname), 0);
}

static void cl2_close(void) {
    if (p9_ops_live()) return;                  // an op thread unreaped keeps it
    p9_client_destroy(fx_client2());
    p9_mq_loopback_destroy(fx_mq2());
}

// One leg: client 1 (fx_client()) held, its op newest; client 2's reply queued.
// `cap` is the fan-in test cap (0 = the full set). Returns through *out.
// A fan-in waiter keeps its whole set on the stack (LOOM_FANIN_MAX entries,
// whatever the number of clients), so its depth is measured, not argued: the
// waiter thread's watermark after it ran, plus what an IRQ adds to a syscall
// stack (ARCH 8.12 "The kernel stack: MEASURED", 1728 B) and an allowance for
// the syscall entry frames a test thread does not carry, must fit THREAD_KSTACK_SIZE.
// The allowance is measured by ARCH 8.12's method (-fstack-usage, the kernel's
// own flags): exception_sync_lower_el 112 + syscall_dispatch 144 +
// sys_loom_enter_handler 80 + sys_loom_enter_for_proc 80 = 416 B, the 288 B SVC
// context being already in the IRQ figure.
#define LOOM_KSTACK_IRQ    1728u
#define LOOM_KSTACK_ENTRY  1024u

struct two_client_out {
    bool started, returned, killed, dead1, dead2;
    u32  kstack;                  // the ENTER thread's watermark
    int  n;
    u32  cq_first;
    u64  ud_first;
    s64  res_first;
    u32  cq_end;
};
static void two_client_leg(u32 cap, struct two_client_out *o) {
    *o = (struct two_client_out){0};
    struct Spoor *sp1 = dev9p_attach_client(fx_client(), 0);
    struct Spoor *sp2 = dev9p_attach_client(fx_client2(), 0);
    struct Loom *l = (sp1 && sp2) ? loom_create(8, 16, false) : NULL;
    struct Spoor *sps[2] = { sp2, sp1 };
    rights_t rts[2] = { RIGHT_READ | RIGHT_WRITE, RIGHT_READ | RIGHT_WRITE };
    if (!l || loom_register_handles(l, sps, rts, 2) != 0) {
        if (l) loom_unref(l);
        return;
    }
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);
    // SQE 0 -> client 2 (the older op); SQE 1 -> client 1 (the newest, the
    // in-flight list's head).
    cl_stage_sqe(l, 0, LOOM_OP_FSYNC, /*handle=*/0, /*datasync*/0, 0xB0B0000000000002ULL);
    cl_stage_sqe(l, 1, LOOM_OP_FSYNC, /*handle=*/1, /*datasync*/0, 0xA0A0000000000001ULL);
    __atomic_store_n(&h->sq_tail, 2u, __ATOMIC_RELEASE);

    __atomic_store_n(&g_loom_fanin_test_cap, cap, __ATOMIC_RELEASE);
    dy_hold_reader(true);                         // client 1: held, never read
    g_dle2op.l = l;
    g_dle2op.n = -2;
    o->started = test_dying_start(&g_dle2, dle2_run, NULL, /*dead_now=*/false);
    TEST_YIELD_UNTIL_SOFT(!o->started || test_dying_done(&g_dle2));
    o->returned  = o->started && test_dying_done(&g_dle2);
    o->kstack    = o->returned ? g_dle2.kstack : 0u;
    o->cq_first  = l->cq_tail;
    o->ud_first  = cqes[0].user_data;
    o->res_first = (s64)cqes[0].result;
    // Let client 1 go and drain its reply, then end the thread either way.
    dy_hold_reader(false);
    p9_client_handoff_reader(fx_client());
    if (o->started) dy_finish_of(&g_dle2, &o->killed);
    __atomic_store_n(&g_loom_fanin_test_cap, 0u, __ATOMIC_RELEASE);
    o->n = g_dle2op.n;
    (void)p9_client_reader_pump_ready(fx_client());   // client 1's Rfsync, if unread
    o->cq_end = l->cq_tail;
    o->dead1  = fx_client()->dead;
    o->dead2  = fx_client2()->dead;
    if (g_dle2.proc) p9_keep_ring(l, NULL);     // a thread unreaped sleeps on it
    else loom_unref(l);
}

void test_9p_client_loom_enter_reads_every_client(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client 1 over mq");
    TEST_EXPECT_EQ(cl2_open(), 0, "client 2 over mq");
    struct two_client_out o;
    two_client_leg(0, &o);
    cl2_close();
    dy_client_close();

    TEST_ASSERT(o.started, "the ENTER thread started");
    TEST_ASSERT(o.returned, "the ENTER returned while client 1's role stayed held");
    TEST_ASSERT(!o.killed, "nothing had to kill it");
    TEST_EXPECT_EQ((u64)(s64)o.n, (u64)2, "both SQEs consumed");
    TEST_EXPECT_EQ((u64)o.cq_first, (u64)1, "one CQE when it returned");
    TEST_EXPECT_EQ(o.ud_first, 0xB0B0000000000002ULL, "client 2's op completed first");
    TEST_EXPECT_EQ((u64)o.res_first, (u64)0, "fsync success");
    TEST_EXPECT_EQ((u64)o.cq_end, (u64)2, "client 1's op completed once released");
    TEST_ASSERT(!o.dead1 && !o.dead2, "both sessions stay live");
    TEST_ASSERT(o.kstack > 0u &&
                o.kstack + LOOM_KSTACK_IRQ + LOOM_KSTACK_ENTRY <= THREAD_KSTACK_SIZE,
                "the ENTER's stack fits with a syscall entry and an IRQ on top");
}

// More clients in flight than the fan-in set holds (a re-register with ops in
// flight): the set is partial, so the waiter rescans on a timer from a rotating
// cursor. The cap of 1 leaves client 2 out of the first set -- its reply has no
// hook to wake the ENTER -- and the rescan must still find it.
void test_9p_client_loom_enter_partial_set_rescans(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client 1 over mq");
    TEST_EXPECT_EQ(cl2_open(), 0, "client 2 over mq");
    struct two_client_out o;
    two_client_leg(1, &o);
    cl2_close();
    dy_client_close();

    TEST_ASSERT(o.started, "the ENTER thread started");
    TEST_ASSERT(o.returned, "the rescan found client 2's reply");
    TEST_ASSERT(!o.killed, "nothing had to kill it");
    TEST_EXPECT_EQ(o.ud_first, 0xB0B0000000000002ULL, "client 2's op completed first");
    TEST_EXPECT_EQ((u64)o.cq_end, (u64)2, "client 1's op completed once released");
    TEST_ASSERT(!o.dead1 && !o.dead2, "both sessions stay live");
    TEST_ASSERT(o.kstack > 0u &&
                o.kstack + LOOM_KSTACK_IRQ + LOOM_KSTACK_ENTRY <= THREAD_KSTACK_SIZE,
                "the ENTER's stack, through its timed rescan, fits with an entry and an IRQ");
}

// A sibling's submit lands between the waiter's client hooks and its CQ hook,
// the window two threads of the ring's Proc can fill. The waiter has hooked
// only client 1, whose role is held; the sibling's op rides client 2, whose
// reply is queued at once, and the sibling does not wait. The waiter must see
// the new op and read it. Before, a submit moved nothing the waiter
// re-samples, so it slept hooked on client 1 alone with client 2's reply
// unread. Observed first, judged after the teardown.
static void dle1_run(void *arg) {
    (void)arg;
    g_dle2op.n = loom_enter(g_dle2op.l, 1, 1, 0);
}

void test_9p_client_loom_enter_sees_a_sibling_submit(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client 1 over mq");
    TEST_EXPECT_EQ(cl2_open(), 0, "client 2 over mq");
    struct Spoor *sp1 = dev9p_attach_client(fx_client(), 0);
    struct Spoor *sp2 = dev9p_attach_client(fx_client2(), 0);
    struct Loom *l = (sp1 && sp2) ? loom_create(8, 16, false) : NULL;
    struct Spoor *sps[2] = { sp2, sp1 };
    rights_t rts[2] = { RIGHT_READ | RIGHT_WRITE, RIGHT_READ | RIGHT_WRITE };
    bool up = l && loom_register_handles(l, sps, rts, 2) == 0;
    bool started = false, stalled = false, returned = false, killed = false;
    int  sib = -1;
    u32  cq_first = 0, cq_end = 0;
    u64  ud_first = 0;
    if (up) {
        struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
        struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);
        cl_stage_sqe(l, 0, LOOM_OP_FSYNC, /*handle=*/1, /*datasync*/0, 0xA0A0000000000001ULL);
        __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);
        dy_hold_reader(true);                         // client 1: held, never read
        __atomic_store_n(&g_loom_fanin_test_stall, 1u, __ATOMIC_RELEASE);
        g_dle2op.l = l;
        g_dle2op.n = -2;
        started = test_dying_start(&g_dle2, dle1_run, NULL, /*dead_now=*/false);
        TEST_YIELD_UNTIL_SOFT(!started || test_dying_done(&g_dle2) ||
                              __atomic_load_n(&g_loom_fanin_test_stalled, __ATOMIC_ACQUIRE));
        stalled = __atomic_load_n(&g_loom_fanin_test_stalled, __ATOMIC_ACQUIRE) != 0u;
        // The sibling: client 2's op, submitted without waiting.
        cl_stage_sqe(l, 1, LOOM_OP_FSYNC, /*handle=*/0, /*datasync*/0, 0xB0B0000000000002ULL);
        __atomic_store_n(&h->sq_tail, 2u, __ATOMIC_RELEASE);
        sib = loom_enter(l, 1, 0, 0);
        __atomic_store_n(&g_loom_fanin_test_stall, 0u, __ATOMIC_RELEASE);
        TEST_YIELD_UNTIL_SOFT(!started || test_dying_done(&g_dle2));
        returned = started && test_dying_done(&g_dle2);
        cq_first = l->cq_tail;
        ud_first = cqes[0].user_data;
        // Let client 1 go and drain its reply, then end the thread either way.
        dy_hold_reader(false);
        p9_client_handoff_reader(fx_client());
        if (started) dy_finish_of(&g_dle2, &killed);
        (void)p9_client_reader_pump_ready(fx_client());
        (void)p9_client_reader_pump_ready(fx_client2());
        cq_end = l->cq_tail;
    }
    __atomic_store_n(&g_loom_fanin_test_stall, 0u, __ATOMIC_RELEASE);
    if (l && g_dle2.proc) p9_keep_ring(l, NULL); // a thread unreaped sleeps on it
    else if (l) loom_unref(l);
    else {                                      // no ring: no thread was started
        if (sp1) spoor_clunk(sp1);
        if (sp2) spoor_clunk(sp2);
    }
    cl2_close();
    dy_client_close();

    TEST_ASSERT(up, "two clients registered on one ring");
    TEST_ASSERT(started, "the ENTER thread started");
    TEST_ASSERT(stalled, "the ENTER stopped between its client hooks and its CQ hook");
    TEST_EXPECT_EQ((u64)(s64)sib, (u64)1, "the sibling submitted one SQE");
    TEST_ASSERT(returned, "the ENTER read the sibling's op while client 1 stayed held");
    TEST_ASSERT(!killed, "nothing had to kill it");
    TEST_EXPECT_EQ((u64)cq_first, (u64)1, "one CQE when it returned");
    TEST_EXPECT_EQ(ud_first, 0xB0B0000000000002ULL, "the sibling's op completed first");
    TEST_EXPECT_EQ((u64)cq_end, (u64)2, "client 1's op completed once released");
}

// A pump reads only what is waiting. One kthread pumps every QTPOLL session in
// the system, and any process can serve a 9P mount over pipes, so a server
// that sends a reply's header and stops must not hold the pump inside the
// frame: the pump returns, the header stays with the client, and the next
// pump finishes the frame when the rest arrives. Before, the pump read on
// into the body; over this FIFO an empty read is an EOF, so it killed the
// session (over a pipe it slept, pipe.transport_reads_now_without_sleeping).
static void dy_inject(const u8 *b, u32 n) {
    spin_lock(&fx_mq()->lock);
    for (u32 i = 0; i < n; i++) fx_mq()->ring[fx_mq()->tail + i] = b[i];
    fx_mq()->tail += n;
    spin_unlock(&fx_mq()->lock);
    poll_waiter_list_wake(&fx_mq()->ready_list);
}

void test_9p_client_pump_ready_never_waits_inside_a_frame(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"f", 1, NULL);
    g_rec_hold = P9_TGETATTR;                       // the server answers by hand
    g_pump_rpc.on_complete = pump_async_on_complete;
    g_pump_async_completed = false;
    int sub = p9_client_submit_async(fx_client(), &g_pump_rpc, test_build_getattr, &fid);
    // Its answer, an Rlerror: 11 bytes, the 7-byte header first.
    u8 frame[11] = { 11, 0, 0, 0, (u8)P9_RLERROR,
                     (u8)g_rec_last_tag, (u8)(g_rec_last_tag >> 8), 2, 0, 0, 0 };
    dy_inject(frame, 7u);
    int first = p9_client_reader_pump_ready(fx_client());
    u32 kept = fx_client()->rx_got;
    bool done_early = g_pump_async_completed;
    dy_inject(frame + 7, 4u);
    int second = p9_client_reader_pump_ready(fx_client());
    u32 kept_after = fx_client()->rx_got;
    bool dead = fx_client()->dead;
    dy_client_close();

    TEST_EXPECT_EQ((u64)(s64)sub, 0ULL, "a Tgetattr went out, held by the server");
    TEST_EXPECT_EQ((u64)(s64)first, (u64)(s64)P9_PUMP_IDLE,
                   "the pump came back with nothing demuxed yet");
    TEST_EXPECT_EQ((u64)kept, 7ULL, "the header stays with the client");
    TEST_ASSERT(!done_early, "the op waits for the rest of its reply");
    TEST_EXPECT_EQ((u64)(s64)second, (u64)(s64)P9_PUMP_PROGRESS,
                   "the next pump finishes the frame");
    TEST_ASSERT(g_pump_async_completed && g_pump_async_result < 0,
                "the op completes with the server's error");
    TEST_EXPECT_EQ((u64)kept_after, 0ULL, "nothing of the frame is left behind");
    TEST_ASSERT(!dead, "the session lives");
}

// A frame that answers nobody is told on the serial line, for four of a client. One that the
// console had no room for is none of the four.
void test_9p_client_frame_for_nobody_is_told_four_times(void) {
    static const u8 line[] = "9p: ownerless frame tag=5 type=51 orphans=2\r\n";
    static u8 held[256];
    const u32 cap = cons_test_tx_ring_capacity(), n = sizeof line - 1;
    const u8 frame[7] = { 7, 0, 0, 0, (u8)P9_RFSYNC, 5, 0 };
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    const u64 before = fx_client()->demux_orphan;
    (void)cons_kernel_flush();
    uart_test_tx_stall(true);
    const bool full = fill_console_ring(cap);
    dy_inject(frame, sizeof frame);
    (void)p9_client_reader_pump_ready(fx_client());
    const u32 told_full = fx_client()->demux_orphan_told;
    cons_test_tx_ring_free(cap, true);
    for (int i = 0; i < 6; i++) {
        dy_inject(frame, sizeof frame);
        (void)p9_client_reader_pump_ready(fx_client());
    }
    const u32 lines = cons_test_tx_ring_count();
    (void)cons_test_tx_ring_peek(held, sizeof held);
    cons_test_tx_ring_free(cap, true);
    uart_test_tx_stall(false);
    const u64 seen = fx_client()->demux_orphan - before;
    const bool dead = fx_client()->dead;
    const u32 told = fx_client()->demux_orphan_told;
    dy_client_close();
    const int again = dy_client_open();          // the same storage
    const u32 told_anew = fx_client()->demux_orphan_told;
    dy_client_close();
    u32 same = 0;
    while (same < n && held[same] == line[same]) same++;

    TEST_ASSERT(full && !dead, "the ring was full, and the session lives");
    TEST_EXPECT_EQ(seen, 7ULL, "each of them is counted");
    TEST_EXPECT_EQ(told_full, 0u, "one that found no room is not told");
    TEST_EXPECT_EQ(lines, 4u * n, "four of the six after it are");
    TEST_EXPECT_EQ(same, n, "each a line of its own");
    TEST_ASSERT(told == 4u && again == 0 && told_anew == 0u, "the next client has four of its own");
}

// A server that answers a request it was never sent, on the tag that a waiting
// clunk will take next: the lowest free one. The clunk reads it while it waits for
// room, with nothing built, so the reply answers nobody. It is dropped and counted,
// and the Tclunk that goes out afterwards on that tag has an answer of its own. A
// clunk that held the tag while it waited would have it freed with the frame still
// to send (I-10).
void test_9p_client_guessed_reply_to_a_waiting_clunk_answers_nobody(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
    u64 refusals = fx_mq()->refusals;
    u64 idle     = p9_session_inflight(&fx_client()->session);
    const u8 rclunk[7] = { 7, 0, 0, 0, (u8)P9_RCLUNK, 0, 0 };
    dy_inject(rclunk, (u32)sizeof(rclunk));
    p9_mq_loopback_set_eagain_budget(fx_mq(), 1);  // no room until a reply is read
    int  rc      = p9_client_clunk_async(fx_client(), fid);
    refusals     = fx_mq()->refusals - refusals;
    u64  orphans = fx_client()->demux_orphan;
    bool dead    = fx_client()->dead;
    u32  tclunks = rec_count(P9_TCLUNK);
    u16  tag     = g_rec_last_tag;
    u64  owed    = p9_session_inflight(&fx_client()->session);
    int  own     = p9_client_reader_pump_ready(fx_client());
    u64  clunks  = fx_client()->demux_orphan_clunk;
    u64  end     = p9_session_inflight(&fx_client()->session);
    dy_client_close();
    TEST_EXPECT_EQ(idle, 0ull, "premise: no tag in use");
    TEST_ASSERT(refusals > 0, "premise: the clunk was told that there is no room");
    TEST_EXPECT_EQ(orphans, 1ull, "the guessed reply answers nobody, and is counted");
    TEST_ASSERT(!dead, "the session lives");
    TEST_EXPECT_EQ(rc, 0, "the clunk goes out");
    TEST_EXPECT_EQ((u64)tclunks, 1ull, "as one Tclunk");
    TEST_EXPECT_EQ((u64)tag, 0ull, "premise: on the tag that was guessed");
    TEST_EXPECT_EQ(owed, 1ull, "still owed its answer");
    TEST_ASSERT(own == 1 && clunks == 1ull, "which comes, and is the clunk's");
    TEST_EXPECT_EQ(end, 0ull, "and frees the tag");
}

// The same for a flush(5) Tflush that waits for room: the interrupted read has
// staged none when it reads the reply on the tag it would take, so that reply
// answers nobody. Its Tflush goes out afterwards, and that one's own Rflush cancels
// the read.
void test_9p_client_note_guessed_reply_to_a_waiting_flush_answers_nobody(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(dy_bind(&fid), 1u, "walk binds a fid");
    g_rec_hold = P9_TREAD;                       // the read's own reply never comes
    dy_hold_reader(true);
    bool started = dy_start_noted(DY_READ, fid);
    TEST_YIELD_UNTIL_SOFT(!started ||
                          (test_dying_parked(&g_dy) && rec_count(P9_TREAD) == 1));
    bool parked  = started && test_dying_parked(&g_dy) && !test_dying_done(&g_dy);
    u16  rtag    = g_rec_last_tag;
    const u8 rflush[7] = { 7, 0, 0, 0, (u8)P9_RFLUSH, 1, 0 };
    dy_inject(rflush, (u32)sizeof(rflush));
    u64 refusals = fx_mq()->refusals;
    p9_mq_loopback_set_eagain_budget(fx_mq(), 1);  // no room until a reply is read
    dy_hold_reader(false);                       // nobody reads: the read does, for its flush
    if (parked) dy_post_child_exit(g_dy.proc);
    bool killed = false;
    if (started) dy_finish(&killed);
    refusals     = fx_mq()->refusals - refusals;
    g_rec_hold   = 0;
    u16  ftag    = g_rec_last_tag;
    u32  flushes = rec_count(P9_TFLUSH);
    u64  orphans = fx_client()->demux_orphan;
    u64  cancel  = fx_client()->flush_cancelled;
    u64  end     = p9_session_inflight(&fx_client()->session);
    bool dead    = fx_client()->dead;
    dy_client_close();
    TEST_ASSERT(g_dyop.setup_ok, "premise: a Linux phenotype whose SIGCHLD is caught");
    TEST_ASSERT(parked, "premise: the read parked behind the held reader");
    TEST_EXPECT_EQ((u64)rtag, 0ull, "premise: the read has the lowest tag");
    TEST_ASSERT(refusals > 0, "premise: its Tflush was told that there is no room");
    TEST_EXPECT_EQ(orphans, 1ull, "the guessed Rflush answers nobody, and is counted");
    TEST_ASSERT(!dead, "the session lives");
    TEST_ASSERT(!killed, "the read ended by itself");
    TEST_EXPECT_EQ((u64)flushes, 1ull, "one Tflush went out");
    TEST_EXPECT_EQ((u64)ftag, 1ull, "premise: on the tag that was guessed");
    TEST_EXPECT_EQ((u64)(s64)g_dyop.rc, (u64)(s64)-P9_E_INTR, "and its own Rflush cancels the read");
    TEST_EXPECT_EQ(cancel, 1ull, "counted once");
    TEST_EXPECT_EQ(end, 0ull, "both tags freed");
}

// #898 over a FIFO: a reply that arrived before the teardown but was never read
// is discarded ownerless once the abandon has cleared its tag -- it must not
// complete into the freed container -- and the Rflush behind it frees the tag.
// Over the single-slot loopback the unread reply refuses the Tflush, so
// loom_quiesce_abandons_inflight never reaches a late reply.
void test_9p_client_loom_quiesce_drains_the_late_reply(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    struct Loom *l = sp ? loom_create(8, 16, false) : NULL;
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    bool up = l && loom_register_handles(l, &sp, &rt, 1) == 0;
    int n = -1;
    u16 tag = 0;
    if (up) {
        struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
        g_rec_hold = P9_TFSYNC;                     // the server answers it by hand
        cl_stage_sqe(l, 0, LOOM_OP_FSYNC, 0, 0, 0x5252525252525252ULL);
        __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);
        n = loom_enter(l, 1, 0, LOOM_ENTER_NONBLOCK);
        tag = g_rec_last_tag;
        // Its reply arrives, and nothing reads it before the ring goes.
        const u8 rfsync[7] = { 7, 0, 0, 0, (u8)P9_RFSYNC, (u8)tag, (u8)(tag >> 8) };
        dy_inject(rfsync, 7u);
    }
    u64 destroyed0 = loom_total_destroyed();
    if (l) loom_unref(l);
    u64 destroyed = loom_total_destroyed() - destroyed0;
    u32 flushes = rec_count(P9_TFLUSH);
    u32 frames = 0;
    for (u32 i = 0; i < 8u; i++) {
        if (p9_client_reader_pump_ready(fx_client()) != P9_PUMP_PROGRESS) break;
        frames++;
    }
    spin_lock(&fx_client()->lock);
    struct p9_outstanding *te = p9_session_entry(&fx_client()->session, tag);
    bool tag_held = te && te->active;
    spin_unlock(&fx_client()->lock);
    bool dead = fx_client()->dead;
    dy_client_close();

    TEST_ASSERT(up, "an FSYNC ring over the mq client");
    TEST_EXPECT_EQ((u64)(s64)n, 1ULL, "one SQE submitted");
    TEST_EXPECT_EQ(destroyed, 1ULL, "the ring freed with the op in flight");
    TEST_EXPECT_EQ((u64)flushes, 1ULL, "the abandon flushed the op");
    TEST_ASSERT(frames >= 2u, "the late reply and the Rflush both drained");
    TEST_ASSERT(!tag_held, "the Rflush freed the tag");
    TEST_ASSERT(!dead, "the session lives");
}

// An SQPOLL ring's op rides a client whose reader role another thread holds and
// never reads with. The kthread may not read that reply, so it hooks the role
// and parks: asleep, never run, for as long as the role stays held. The role's
// release wakes it to read the reply. Before, the pump reported the role busy
// and the kthread yielded and pumped again, a CPU spent on a reply it could
// not read. Everything is observed first and judged after the teardown, so a
// failure leaves no kthread hooked on the client the runner destroys.
void test_9p_client_loom_sqpoll_parks_on_a_held_role(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    struct Proc  *p  = sp ? proc_alloc() : NULL;
    struct loom_params kp;
    hidx_t fd = -1;
    struct Handle hh;
    bool got = p && sys_loom_setup_for_proc(p, 8, LOOM_SETUP_SQPOLL, &kp, &fd) == 0 &&
               handle_get(p, fd, &hh) == 0;
    struct Loom *l = got ? (struct Loom *)hh.obj : NULL;
    bool ring_up = l && l->sqpoll;
    bool parked = false, stayed = false, posted = false;
    u64  runs = ~0ull;
    s64  res  = -1;
    u32  kdepth = 0;
    if (ring_up) {
        loom_install_test_handle(l, 0, sp, RIGHT_READ | RIGHT_WRITE);
        struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
        struct loom_cqe *cqes = (struct loom_cqe *)(l->ring_kva + l->cqe_off);
        struct Thread *kt = l->sqpoll;
        dy_hold_reader(true);
        cl_stage_sqe(l, 0, LOOM_OP_FSYNC, /*handle=*/0, /*datasync*/0, 0xC0C0000000000003ULL);
        __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);
        (void)sys_loom_enter_for_proc(p, fd, 0, 0, 0);    // wakes the kthread
        // The Tfsync is out and its reply queued: from here the kthread has
        // nothing it may read.
        TEST_YIELD_UNTIL_SOFT(rec_count(P9_TFSYNC) == 1u && fx_mq()->tail != fx_mq()->head &&
                              __atomic_load_n(&kt->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING);
        parked = rec_count(P9_TFSYNC) == 1u && fx_mq()->tail != fx_mq()->head &&
                 __atomic_load_n(&kt->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING;
        if (parked) {
            u64 n0 = __atomic_load_n(&kt->nsched, __ATOMIC_ACQUIRE);
            u64 t0 = timer_now_ns();
            TEST_YIELD_UNTIL_SOFT(timer_now_ns() >= t0 + 50ull * 1000ull * 1000ull);
            runs   = __atomic_load_n(&kt->nsched, __ATOMIC_ACQUIRE) - n0;
            stayed = __atomic_load_n(&kt->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING &&
                     __atomic_load_n(&h->cq_tail, __ATOMIC_ACQUIRE) == 0u;
        }
        dy_hold_reader(false);
        p9_client_handoff_reader(fx_client());              // the role comes free
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&h->cq_tail, __ATOMIC_ACQUIRE) >= 1u);
        posted = __atomic_load_n(&h->cq_tail, __ATOMIC_ACQUIRE) >= 1u;
        res    = (s64)cqes[0].result;
        kdepth = thread_kstack_used(kt, NULL);            // parked, hooked, then read
    }
    if (got) handle_put(&hh);
    if (p) {
        test_proc_free_drained(p);                     // the last handle: loom_free joins the kthread
    }
    if (sp) spoor_clunk(sp);
    dy_client_close();

    TEST_ASSERT(ring_up, "SQPOLL ring with its kthread");
    TEST_ASSERT(parked, "the kthread parked, the op's client role held");
    TEST_ASSERT(stayed, "and stayed parked, the reply unread");
    TEST_EXPECT_EQ(runs, (u64)0, "never ran while the role stayed held");
    TEST_ASSERT(posted, "the role's release woke it to read the reply");
    TEST_EXPECT_EQ((u64)res, (u64)0, "fsync success");
    TEST_ASSERT(kdepth > 0u && kdepth + LOOM_KSTACK_IRQ <= THREAD_KSTACK_SIZE,
                "the kthread's stack fits with an IRQ on top");
}

// What an op does for a ring tells the ring's sleepers, also where no completion comes of it: it
// goes in flight, it completes, and with the chain's last entry gone nothing more can.
static bool lts_answer(void) {
    const u8 rfsync[7] = { 7, 0, 0, 0, (u8)P9_RFSYNC, (u8)g_rec_last_tag, (u8)(g_rec_last_tag >> 8) };
    dy_inject(rfsync, 7u);
    return p9_client_reader_pump_ready(fx_client()) == P9_PUMP_PROGRESS;
}

void test_9p_client_loom_each_step_tells_the_sleepers(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    struct Spoor *sp = dev9p_attach_client(fx_client(), 0);
    struct Loom *l = sp ? loom_create(8, 16, false) : NULL;
    rights_t rt = RIGHT_READ | RIGHT_WRITE;
    const bool up = l && loom_register_handles(l, &sp, &rt, 1) == 0;
    bool sent = false, went = false, came = false, over = false, read1 = false, read2 = false;
    u32  tail[4] = { 99, 99, 99, 99 };
    if (up) {
        struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
        struct loom_sqe *sqes = (struct loom_sqe *)(l->ring_kva + l->sqe_off);
        struct test_ear ear;
        g_rec_hold = P9_TFSYNC;                     // the server answers by hand
        cl_stage_sqe(l, 0, LOOM_OP_FSYNC, 0, 0, 0x5353535353535353ULL);
        __atomic_store_n(&h->sq_tail, 1u, __ATOMIC_RELEASE);
        test_ear_on(&ear, &l->cq_waiters);
        sent    = loom_enter(l, 1, 0, LOOM_ENTER_NONBLOCK) == 1;
        went    = test_ear_off(&ear);
        tail[0] = l->cq_tail;

        test_ear_on(&ear, &l->cq_waiters);
        read1   = lts_answer();
        came    = test_ear_off(&ear);
        tail[1] = l->cq_tail;

        cl_stage_sqe(l, 1, LOOM_OP_FSYNC, 0, 0, 0x5454545454545454ULL);
        sqes[1].flags = LOOM_SQE_DRAIN;
        __atomic_store_n(&h->sq_tail, 2u, __ATOMIC_RELEASE);
        (void)loom_enter(l, 1, 0, LOOM_ENTER_NONBLOCK);
        read2   = lts_answer();
        tail[2] = l->cq_tail;
        test_ear_on(&ear, &l->cq_waiters);
        (void)loom_enter(l, 0, 0, LOOM_ENTER_NONBLOCK);
        over    = test_ear_off(&ear);
        tail[3] = l->cq_tail;
    }
    if (l) loom_unref(l);
    dy_client_close();

    TEST_ASSERT(up && sent, "an FSYNC ring over the mq client");
    TEST_ASSERT(tail[0] == 0 && went, "an op in flight has posted nothing, and a sleeper hears of it");
    TEST_ASSERT(read1 && tail[1] == 1 && came, "its completion is told");
    TEST_ASSERT(read2 && tail[2] == 2, "control: a DRAIN op completes in the chain");
    TEST_ASSERT(tail[3] == 2 && over, "its entry given back posts nothing, and is told");
}

// A session that dies tells who waits for its reader's role, which nobody will hand on now.
void test_9p_client_death_tells_the_role_waiters(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    struct Rendez r;
    struct p9_reader_hook hook;
    rendez_init(&r);
    poll_waiter_init(&hook.pw, &r);
    hook.place = P9_HOOK_NONE;
    dy_hold_reader(true);
    const int  slept  = p9_client_reader_hook(fx_client(), &hook);
    const bool queued = hook.place == P9_HOOK_ROLE && !hook.pw.ready;
    p9_client_mark_devgone(fx_client());
    const bool told = __atomic_load_n(&hook.pw.ready, __ATOMIC_ACQUIRE);
    p9_client_reader_unhook(fx_client(), &hook);
    dy_hold_reader(false);
    dy_client_close();
    TEST_ASSERT(slept != 0 && queued, "the role is held: the hook waits for it");
    TEST_ASSERT(told, "the session's death tells it");
}

// The op threads the runner's sweep may find still running after their test:
// each sleeps in fx_client() or fx_client2(), or in a Loom ENTER over them, all of
// which this suite's release frees after the sweep has reaped it
// (test_dying_sweep).
bool test_9p_client_owns_thread(const struct test_dying *d) {
    return d == &g_dy || d == &g_dyx || d == &g_dle || d == &g_dle2 || d == &g_fw || d == &g_jn;
}

// Whether an op thread is still unreaped: what it sleeps in -- a client, its
// transport, a Loom ring -- stays up until the runner's sweep has reaped it,
// and this suite's release frees them then.
static bool p9_ops_live(void) {
    return g_dy.proc || g_dyx.proc || g_dle.proc || g_dle2.proc || g_fw.proc || g_jn.proc;
}

// The sweep's second ender for those threads, whichever one: both clients
// marked device-gone, which ends every wait on the dead latch.
void test_9p_client_end_waits(const struct test_dying *d) {
    (void)d;
    p9_client_mark_devgone(fx_client());
    p9_client_mark_devgone(fx_client2());
}

// The Loom fan-in knobs, which the runner clears with its other knobs, before
// its sweep: a thread held at the stall is deaf to its kill and to the dead
// latch. Returns whether either was left set.
bool test_9p_client_release_knobs(void) {
    bool cap   = __atomic_exchange_n(&g_loom_fanin_test_cap, 0u, __ATOMIC_ACQ_REL) != 0u;
    bool stall = __atomic_exchange_n(&g_loom_fanin_test_stall, 0u, __ATOMIC_ACQ_REL) != 0u;
    return cap || stall;
}

// The runner's release, after every test (test.c) and after the runner's sweep,
// which has ended and reaped every op thread a failing test left, or stopped the
// suite: nothing still sleeps in what this frees. A test that fails before its
// last lines leaves the client and its transports open, and the next test's open
// would re-init them. The rings kept for an unreaped op thread go first: freeing
// a ring quiesces its ops in flight on a client, which a client's destroy
// requires. Returns whether anything was left up.
bool test_9p_client_release(void) {
    bool left = false;
    for (u32 i = 0; i < g_kept_nrings; i++) {
        left = true;
        if (g_kept_rings[i].b) burrow_unref(g_kept_rings[i].b);
        loom_unref(g_kept_rings[i].l);
        g_kept_rings[i].l = NULL;
        g_kept_rings[i].b = NULL;
    }
    g_kept_nrings = 0;
    if (fx_client()->magic == P9_CLIENT_MAGIC) {
        left = true;
        p9_client_destroy(fx_client());
    }
    if (g_loopback.magic == P9_LOOPBACK_MAGIC) {
        left = true;
        p9_loopback_destroy(&g_loopback);
    }
    if (fx_mq()->magic == P9_MQ_LOOPBACK_MAGIC) {
        left = true;
        p9_mq_loopback_destroy(fx_mq());
    }
    if (fx_client2()->magic == P9_CLIENT_MAGIC) {
        left = true;
        p9_client_destroy(fx_client2());
    }
    if (fx_mq2()->magic == P9_MQ_LOOPBACK_MAGIC) {
        left = true;
        p9_mq_loopback_destroy(fx_mq2());
    }
    return left;
}

// ARCH 21.11 part 1: a close burst past the old 64-tag pool fills nothing now.
// The table grows a chunk and every clunk of the burst goes out at once, none
// drained, and a sync op then takes a tag at once -- its reader drains the
// burst's replies on the way to its own. The mq transport stages every Rclunk
// unread, as a pipe server's replies wait in s2c. Values are taken before the
// teardown, so a failing leg still releases the client.
void test_9p_client_tag_table_grows(void) {
    int rc = p9_mq_loopback_init(fx_mq(), canonical_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "mq loopback init");
    rc = p9_client_init(fx_client(), /*root_fid=*/0, /*msize=*/8192,
                        p9_mq_loopback_ops_for(fx_mq()), fx_recv_buf(), CLIENT_FRAME);
    if (rc != 0) { p9_mq_loopback_destroy(fx_mq()); TEST_ASSERT(false, "client init over mq"); }
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    int hs = p9_client_handshake(fx_client(), uname, sizeof(uname), aname, sizeof(aname), 0);

    const u32 N = TP_POOL + 6;
    const u8 nm[] = {'f'};
    struct p9_qid q;
    u32 fids[TP_POOL + 6];
    u32 walked = 0, clunked = 0;
    for (u32 i = 0; hs == 0 && i < N; i++)
        if (p9_client_walk_one(fx_client(), 0, &fids[walked], nm, sizeof(nm), &q) == 0) walked++;
    for (u32 i = 0; walked == N && i < N; i++)
        if (p9_client_clunk_async(fx_client(), fids[i]) == 0) clunked++;
    u64 held    = (u64)p9_session_inflight(&fx_client()->session);
    u32 chunks  = fx_client()->session.n_chunks;
    u64 drained = fx_client()->demux_orphan_clunk;
    u32 wfid    = P9_NOFID;
    int wrc     = (walked == N && clunked == N)
                    ? p9_client_walk_one(fx_client(), 0, &wfid, nm, sizeof(nm), &q) : 0x7fffffff;
    u64 end     = (u64)p9_session_inflight(&fx_client()->session);
    bool live   = !fx_client()->dead;
    p9_client_destroy(fx_client());
    p9_mq_loopback_destroy(fx_mq());

    TEST_EXPECT_EQ(hs, 0, "handshake");
    TEST_EXPECT_EQ((u64)walked, (u64)N, "N fids bound");
    TEST_EXPECT_EQ((u64)clunked, (u64)N, "the burst's clunks all sent");
    TEST_EXPECT_EQ(drained, 0ull, "none of them waited on a drained reply");
    TEST_EXPECT_EQ(held, (u64)N, "every clunk holds its own tag");
    TEST_EXPECT_EQ((u64)chunks, 3ull, "the table grew twice: ops hold at most half of it");
    TEST_EXPECT_EQ((u64)(s64)wrc, 0ull, "a sync walk then completes");
    TEST_EXPECT_EQ(end, 0ull, "and its reader drained the burst's replies");
    TEST_ASSERT(live, "the session lives");
}

// ARCH 21.11 part 2 at the #845 abandon: a walk holding the last op tag of a
// full share dies. Its Tflush still finds a tag -- ops hold at most half of the
// table -- and goes out, so the walk is abandoned the flushed way, its tag freed by
// the Rflush, never the flush-less way whose tag waits on a reply the server may
// never send. The late Rwalk is honoured (flush(5)); the fid it binds is kept.
void test_9p_client_abandon_flush_fits_full_share(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    fx_client()->session.ops_max = TP_POOL;
    u16 tags[TP_POOL];
    u32 filled = dy_fill_tags(TP_POOL - 1, tags);

    dy_hold_reader(true);
    bool started = dy_start(DY_WALK, P9_NOFID, /*dying=*/false);
    TEST_YIELD_UNTIL_SOFT(!started ||
                          (test_dying_parked(&g_dy) && rec_count(P9_TWALK) == 1));
    u32  wfid   = dy_walk_slot();
    bool parked = started && test_dying_parked(&g_dy) && !test_dying_done(&g_dy);
    bool full   = !p9_session_has_free_tag(&fx_client()->session);
    if (started) {
        test_dying_kill(&g_dy);
        TEST_YIELD_UNTIL(test_dying_done(&g_dy));
        test_dying_reap(&g_dy);
    }
    u32 flushes   = rec_count(P9_TFLUSH);
    u32 abandoned = dy_count_abandoned();
    u32 chunks    = fx_client()->session.n_chunks;
    dy_hold_reader(false);
    int late      = p9_client_reader_pump_ready(fx_client());   // the Rwalk
    int rflush    = p9_client_reader_pump_ready(fx_client());   // the Rflush
    dy_unfill_pool(filled, tags);
    u64 end       = p9_session_inflight(&fx_client()->session);
    bool kept     = p9_session_fid_bound(&fx_client()->session, wfid);
    int  clunk    = kept ? p9_client_clunk_async(fx_client(), wfid) : -1;
    bool dead     = fx_client()->dead;
    dy_client_close();

    TEST_EXPECT_EQ((u64)filled, (u64)(TP_POOL - 1), "63 op tags held");
    TEST_ASSERT(parked, "the walk parked behind the held reader");
    TEST_ASSERT(full, "with the walk's tag the op share is full");
    TEST_EXPECT_EQ((u64)flushes, 1ull, "the dying walk's Tflush went out");
    TEST_EXPECT_EQ((u64)abandoned, 0ull, "no flush-less abandon");
    TEST_EXPECT_EQ((u64)chunks, 2ull, "in the half of the table that ops leave");
    TEST_EXPECT_EQ(late, 1, "the late Rwalk is read");
    TEST_EXPECT_EQ(rflush, 1, "then the Rflush");
    TEST_EXPECT_EQ(end, 0ull, "which freed the walk's tag and its own");
    TEST_ASSERT(kept, "the honoured late Rwalk bound the walk's fid");
    TEST_EXPECT_EQ(clunk, 0, "and it clunks");
    TEST_ASSERT(!dead, "the session stays live");
}

// A user's session whose table may not grow, for the pool is full. One thread asks for a
// tag with ops at half of the table, or for a fid with every slot taken and a clunk owed:
// it waits, and goes on when there is memory again, though nothing on the session tells it
// so. The TCB's walk is not refused memory and does not wait; its clunk is as anybody's.
// `ask` is an op sent as a poll's snapshot is, which is refused where a walk would wait.
// `limited`: the pool has memory, and the account that all of it falls on has a limit.
struct mw_leg { u32 principal; bool reader_held, clunk, fids, kill, stop, ask, limited; };
static struct { struct mw_leg leg; struct MemoryAccount *account; u32 fid; int rc; bool there, go; } g_mw;
static bool mw_limit(struct MemoryAccount *a, u64 pages) {
    u64 lim[ACCOUNT_CLASSES];
    for (unsigned c = 0; c < ACCOUNT_CLASSES; c++) lim[c] = ACCOUNT_LIMIT_NONE;
    lim[CLASS_ALLOC] = pages << PAGE_SHIFT;
    return account_set_limits(a, lim) == 0;
}
static void mw_run(void *arg) {
    (void)arg;
    current_thread()->proc->principal_id = g_mw.leg.principal;
    if (g_mw.account) test_proc_adopt(current_thread()->proc, g_mw.account);
    __atomic_store_n(&g_mw.there, true, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&g_mw.go, __ATOMIC_ACQUIRE)) sched();
    if (g_mw.leg.ask) {
        static u32 root;
        struct test_async_op *op = &pool_ops()[0];
        op->loom            = NULL;
        op->rpc.on_complete = test_async_record;
        op->rpc.no_wait     = false;
        op->rpc.awaited     = true;
        g_mw.rc = p9_client_submit_async(fx_client(), &op->rpc, test_build_getattr, &root);
        op->rpc.awaited     = false;
        return;
    }
    g_mw.rc = g_mw.leg.clunk ? p9_client_clunk_async(fx_client(), g_mw.fid)
                             : p9_client_walk_one(fx_client(), 0, &g_mw.fid, (const u8 *)"w", 1, NULL);
}
// Whoever waits as the reader looks for a reply each time before it sleeps.
static bool (*g_mw_recv_ready)(void *ctx, struct poll_waiter *pw);
static u32 g_mw_looks;
static bool mw_recv_ready(void *ctx, struct poll_waiter *pw) {
    __atomic_fetch_add(&g_mw_looks, 1u, __ATOMIC_ACQ_REL);
    return g_mw_recv_ready(ctx, pw);
}
struct mw_seen { bool ran, waited, killed, dead, stopped; u32 held, full_sent, sent, chunks, looks; int rc;
                 u32 short_sent; u64 short_used, used, left; };
static struct mw_seen mw_wait(struct mw_leg leg) {
    // The last page of a directory and a chunk is what is missing first.
    const u64 whole = leg.fids ? 2u : 3u;
    struct mw_seen r = { .rc = -1 };
    const u8 type = leg.ask ? P9_TGETATTR : leg.clunk ? P9_TCLUNK : P9_TWALK;
    u16 tags[TP_POOL];
    u32 owed = P9_NOFID;
    struct MemoryAccount *mine = leg.limited ? account_child(account_root()) : NULL;
    if (leg.limited && !(mine && mw_limit(mine, whole - 1u))) { account_unref(mine); return r; }
    if (dy_client_open() != 0) { account_unref(mine); return r; }
    g_mw.account = mine;
    p9_session_use_pool(&fx_client()->session, mine, NULL, 0);
    g_mw_recv_ready = fx_client()->transport.ops.recv_ready;
    fx_client()->transport.ops.recv_ready = mw_recv_ready;
    g_mw.leg = leg;
    g_mw.fid = P9_NOFID;
    if (leg.clunk && dy_bind(&g_mw.fid) != 1u) { dy_client_close(); return r; }
    if (leg.fids) {
        // The server keeps a Tclunk: its slot is reserved, and a reply is owed for it.
        g_rec_hold = P9_TCLUNK;
        if (dy_bind(&owed) != 1u || p9_client_clunk_async(fx_client(), owed) != 0) {
            dy_client_close();
            return r;
        }
    }
    const u32 before = rec_count(type);
    g_mw.rc  = 0x7fffffff;
    g_mw.there = g_mw.go = false;
    r.ran = test_dying_start(&g_dy, mw_run, NULL, /*dead_now=*/false);
    TEST_YIELD_UNTIL_SOFT(!r.ran || __atomic_load_n(&g_mw.there, __ATOMIC_ACQUIRE));
    (void)image_cache_evict_idle_for_test();
    u32 park = leg.limited ? 0u : capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(park);
    if (leg.fids) {
        spin_lock(&fx_client()->lock);
        r.held = (u32)p9_session_fill_fids_for_test(&fx_client()->session, P9_FID_CHUNK);
        spin_unlock(&fx_client()->lock);
    } else {
        r.held = dy_fill_tags(TP_POOL, tags);
    }
    dy_hold_reader(leg.reader_held);
    __atomic_store_n(&g_mw.go, true, __ATOMIC_RELEASE);
    TEST_YIELD_UNTIL_SOFT(!r.ran || test_dying_parked(&g_dy) || test_dying_done(&g_dy));
    r.waited    = r.ran && test_dying_parked(&g_dy) && !test_dying_done(&g_dy);
    r.full_sent = rec_count(type) - before;
    if (leg.kill && r.ran) {
        u32 looks = __atomic_load_n(&g_mw_looks, __ATOMIC_ACQUIRE);
        test_dying_kill(&g_dy);
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_dy));
        r.looks  = __atomic_load_n(&g_mw_looks, __ATOMIC_ACQUIRE) - looks;
        r.chunks = fx_client()->session.n_chunks;
    }
    if (leg.stop && r.waited) {
        dy_stop(&g_dy, /*job=*/false);
        TEST_YIELD_UNTIL_SOFT(dy_stop_parked(&g_dy));
        r.stopped = dy_stop_parked(&g_dy) && fx_client()->reader_active == leg.reader_held;
    }
    capacity_pool_unpark_for_test(park);
    if (leg.limited) {
        // It has asked, and asks twice more: the one page less is refused each time.
        u64 told = __atomic_load_n(&mine->refused, __ATOMIC_ACQUIRE);
        TEST_YIELD_UNTIL_SOFT(!r.ran || test_dying_done(&g_dy) || leg.stop ||
                              __atomic_load_n(&mine->refused, __ATOMIC_ACQUIRE) >= told + 2u);
        r.short_sent = rec_count(type) - before;
        r.short_used = account_used(mine, CLASS_ALLOC);
        (void)mw_limit(mine, whole);
    }
    if (leg.stop && r.waited) dy_resume(&g_dy, /*job=*/false);
    if (!leg.kill) TEST_YIELD_UNTIL_SOFT(!r.ran || test_dying_done(&g_dy) || rec_count(type) - before == 1u);
    r.sent = rec_count(type) - before;
    if (leg.reader_held) {
        dy_hold_reader(false);
        p9_client_handoff_reader(fx_client());
    }
    if (r.ran) dy_finish(&r.killed);
    r.rc   = g_mw.rc;
    while ((leg.clunk || leg.ask) && p9_client_reader_pump_ready(fx_client()) == P9_PUMP_PROGRESS) { }
    r.dead = fx_client()->dead;
    if (!leg.kill) r.chunks = fx_client()->session.n_chunks;
    if (!leg.fids) dy_unfill_pool(r.held, tags);
    if (mine) r.used = account_used(mine, CLASS_ALLOC);
    dy_client_close();
    if (mine) r.left = account_used(mine, CLASS_ALLOC);
    g_mw.account = NULL;
    account_unref(mine);
    return r;
}

// The same where the limit of the account that pays is what is short: nobody goes past it by a
// session's tables, the TCB's requests among them, and whoever waits goes on once it is raised.
void test_9p_client_table_waits_under_a_limit(void) {
    static const struct mw_leg leg[5] = {
        { .principal = 0x1234u, .limited = true, .reader_held = true },
        { .principal = 0x1234u, .limited = true },
        { .principal = PRINCIPAL_SYSTEM, .limited = true, .reader_held = true },
        { .principal = 0x1234u, .limited = true, .reader_held = true, .clunk = true },
        { .principal = 0x1234u, .limited = true, .reader_held = true, .fids = true },
    };
    for (u32 i = 0; i < 5u; i++) {
        struct mw_seen r = mw_wait(leg[i]);
        TEST_ASSERT(r.ran && r.held == (leg[i].fids ? P9_FID_CHUNK : TP_POOL / 2u), "premise: a thread, and a table that is full");
        TEST_ASSERT(r.waited && r.full_sent == 0u && r.short_sent == 0u, "it waits, and still does for one page");
        TEST_EXPECT_EQ(r.short_used, (u64)(leg[i].fids ? 1u : 2u), "with the directory had");
        TEST_ASSERT(r.sent == 1u && !r.killed && r.rc == 0, "with room under the limit it goes on");
        TEST_EXPECT_EQ(r.used, (u64)(leg[i].fids ? 2u : 3u), "on the account's pages, as many as its limit");
        TEST_ASSERT(r.left == 0u && !r.dead, "which the session gives back");
    }
}

// Nothing is owed: a walk past the slots there are is told that there is no memory. Then the
// async ops. One whose submitter may let go of the client's lock asks the limit itself; one
// under a lock that others need has the preparation ask, and is refused without it.
void test_9p_client_async_growth_under_a_limit(void) {
    enum { QUARTER = P9_TAG_CHUNK / 4 };
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL && mw_limit(a, 1u), "an account, with a limit of a page");
    int up = dy_client_open();
    struct p9_session *s = &fx_client()->session;
    p9_session_use_pool(s, a, NULL, 0);
    u32 f[2] = { P9_NOFID, P9_NOFID };
    spin_lock(&fx_client()->lock);
    size_t slots = p9_session_fill_fids_for_test(s, P9_FID_CHUNK);
    spin_unlock(&fx_client()->lock);
    int none  = p9_client_walk_one(fx_client(), 0, &f[0], (const u8 *)"w", 1, NULL);
    u64 dir   = account_used(a, CLASS_ALLOC);
    bool room = mw_limit(a, 2u);
    int walk  = p9_client_walk_one(fx_client(), 0, &f[1], (const u8 *)"w", 1, NULL);
    u64 fids  = account_used(a, CLASS_ALLOC);

    g_rec_hold = P9_TGETATTR;                  // the server defers every Tgetattr
    static u32 root;
    u32 sent = 0, n = 0;
    int rc[5] = { 1, 1, 1, 1, 1 };
    u64 used[5] = { 0 }, told = 0, asked = 1;
    // Step 0 has room for the directory, step 1 for the chunk too, step 2 is prepared, step 3
    // fills what the async ops have of two chunks, and step 4 asks for a third.
    for (u32 step = 0; step < 5u; step++) {
        room = room && mw_limit(a, step == 0u ? 4u : step == 4u ? 6u : 5u);
        if (step == 1u) told = a->refused;
        if (step == 2u) { asked = a->refused - told; p9_client_async_prepare(fx_client()); }
        u32 last = step == 0u ? QUARTER : step == 3u ? n + QUARTER - 2u : n;
        for (;; n++) {
            struct test_async_op *op = &pool_ops()[n];
            op->loom            = NULL;
            op->last_result     = 0x7fffffff;
            op->completed       = false;
            op->rpc.on_complete = test_async_record;
            op->rpc.no_wait     = step == 1u || step == 2u;
            rc[step] = p9_client_submit_async(fx_client(), &op->rpc, test_build_getattr, &root);
            op->rpc.no_wait     = false;
            sent += rc[step] == 0 ? 1u : 0u;
            if (n == last) break;
        }
        if (rc[step] == 0) n++;
        used[step] = account_used(a, CLASS_ALLOC);
    }
    for (u32 i = 0; i < n; i++) p9_client_abandon_async(fx_client(), &pool_ops()[i].rpc);
    bool dead = fx_client()->dead;
    dy_client_close();
    u64 left = account_used(a, CLASS_ALLOC);
    account_unref(a);
    TEST_ASSERT(up == 0 && room && slots == P9_FID_CHUNK, "premise: a client, its slots taken");
    TEST_EXPECT_EQ((u64)(s64)none, (u64)(s64)-P9_E_NOMEM, "a walk with room for a directory alone has no memory");
    TEST_EXPECT_EQ(dir, 1ull, "and the directory is there");
    TEST_ASSERT(walk == 0 && fids == 2u, "with a page more it has its slot");
    TEST_ASSERT(rc[0] == -P9_E_AGAIN && used[0] == 4u, "an async op past the share, with room for a directory, is refused");
    TEST_ASSERT(rc[1] == -P9_E_AGAIN && used[1] == 4u, "with room for the chunk too, one under a lock is");
    TEST_EXPECT_EQ(asked, 0ull, "which asks for nothing");
    TEST_ASSERT(rc[2] == 0 && used[2] == 5u, "but goes out once it has been prepared");
    TEST_ASSERT(rc[3] == 0 && used[3] == 5u, "the share of two chunks is full");
    TEST_ASSERT(rc[4] == 0 && used[4] == 6u, "and one that may ask has a third");
    TEST_EXPECT_EQ(sent, 2u * QUARTER + 1u, "each of them once");
    TEST_ASSERT(!dead && left == 0u, "the session lives, and gives all back at its end");
}
void test_9p_client_tag_wait_asks_for_memory(void) {
    struct mw_seen user  = mw_wait((struct mw_leg){ .principal = 0x1234u, .reader_held = true }),
                   alone = mw_wait((struct mw_leg){ .principal = 0x1234u }),
                   tcb   = mw_wait((struct mw_leg){ .principal = PRINCIPAL_SYSTEM, .reader_held = true }),
                   clunk = mw_wait((struct mw_leg){ .principal = PRINCIPAL_SYSTEM, .reader_held = true,
                                                    .clunk = true });
    TEST_ASSERT(user.ran && alone.ran && tcb.ran && clunk.ran, "each walk has its thread");
    TEST_EXPECT_EQ(user.held, TP_POOL / 2u, "with no memory ops hold half of the tags");
    TEST_ASSERT(user.waited && user.full_sent == 0u, "a user's walk waits behind the reader");
    TEST_ASSERT(alone.waited && alone.full_sent == 0u, "and as the reader");
    TEST_ASSERT(user.sent == 1u && !user.killed && user.rc == 0, "memory comes, and it goes on");
    TEST_ASSERT(alone.sent == 1u && !alone.killed && alone.rc == 0, "and so does the reader");
    TEST_ASSERT(!user.dead && !alone.dead, "the session stays live");
    TEST_EXPECT_EQ(user.chunks, 2u, "on a chunk the table grew");
    TEST_EXPECT_EQ(tcb.held, TP_POOL / 2u, "control: the same half");
    TEST_ASSERT(tcb.full_sent == 1u && tcb.rc == 0, "the TCB's walk takes the reserve and goes out");
    TEST_ASSERT(clunk.waited && clunk.full_sent == 0u, "its clunk waits as anybody's does");
    TEST_ASSERT(clunk.sent == 1u && !clunk.killed && clunk.rc == 0, "and goes out with memory");
}

// A poll's snapshot is refused where a walk of its thread waits, and has the reserve where
// such a walk has it.
void test_9p_client_snapshot_has_its_threads_memory(void) {
    struct mw_seen user = mw_wait((struct mw_leg){ .principal = 0x1234u, .reader_held = true, .ask = true }),
                   tcb  = mw_wait((struct mw_leg){ .principal = PRINCIPAL_SYSTEM, .reader_held = true,
                                                   .ask = true });
    TEST_ASSERT(user.ran && tcb.ran, "each has its thread");
    TEST_ASSERT(user.held == TP_POOL / 2u && tcb.held == TP_POOL / 2u, "premise: ops hold their half");
    TEST_ASSERT(user.rc == -P9_E_AGAIN && user.sent == 0u, "a user's is refused");
    TEST_ASSERT(tcb.rc == 0 && tcb.full_sent == 1u, "the TCB's goes out on the reserve");
    TEST_ASSERT(!user.dead && !tcb.dead, "the session stays live");
}

// A stop ends the wait for memory with nothing held, the reader's role among it, and the
// walk goes on when it is resumed.
void test_9p_client_tag_wait_for_memory_stops(void) {
    for (u32 limited = 0; limited < 2u; limited++) {
        struct mw_seen parked = mw_wait((struct mw_leg){ .principal = 0x1234u, .limited = limited, .reader_held = true, .stop = true }),
                       reader = mw_wait((struct mw_leg){ .principal = 0x1234u, .limited = limited, .stop = true });
        TEST_ASSERT(parked.waited && reader.waited, "premise: a walk waits behind the reader, one as it");
        TEST_ASSERT(parked.stopped, "the first parks for the stop");
        TEST_ASSERT(reader.stopped, "and so does the reader, its role given up");
        TEST_ASSERT(parked.sent == 1u && !parked.killed && parked.rc == 0, "resumed, the first goes on");
        TEST_ASSERT(reader.sent == 1u && !reader.killed && reader.rc == 0, "and the second");
        TEST_ASSERT(!parked.dead && !reader.dead, "the session stays live");
        TEST_ASSERT(parked.left == 0u && reader.left == 0u, "and gives back what it had");
    }
}

// The wait for memory ends at a death as every other wait for a tag does.
void test_9p_client_tag_wait_for_memory_ends_at_a_death(void) {
    for (u32 limited = 0; limited < 2u; limited++) {
        struct mw_seen parked = mw_wait((struct mw_leg){ .principal = 0x1234u, .limited = limited, .reader_held = true, .kill = true }),
                       reader = mw_wait((struct mw_leg){ .principal = 0x1234u, .limited = limited, .kill = true });
        TEST_ASSERT(parked.waited && reader.waited, "premise: a walk waits behind the reader, one as it");
        TEST_ASSERT(!parked.killed && !reader.killed, "a kill ends either");
        TEST_ASSERT(parked.rc == -P9_E_IO && reader.rc == -P9_E_IO, "with the walk refused");
        TEST_ASSERT(parked.sent == 0u && reader.sent == 0u, "nothing sent");
        TEST_ASSERT(parked.chunks == 1u && reader.chunks == 1u, "and nothing grown");
        TEST_ASSERT(reader.looks <= 1u, "the reader leaves at once, not at the next time to ask");
        TEST_ASSERT(!parked.dead && !reader.dead, "the session stays live");
        TEST_ASSERT(parked.left == 0u && reader.left == 0u, "and gives back what it had");
    }
}

// A walk that no slot is free for waits for the reply that frees one, and where only
// memory keeps the fid table from growing it asks for memory too.
void test_9p_client_fid_wait_asks_for_memory(void) {
    struct mw_seen user  = mw_wait((struct mw_leg){ .principal = 0x1234u, .reader_held = true, .fids = true }),
                   alone = mw_wait((struct mw_leg){ .principal = 0x1234u, .fids = true }),
                   tcb   = mw_wait((struct mw_leg){ .principal = PRINCIPAL_SYSTEM, .reader_held = true,
                                                    .fids = true });
    TEST_ASSERT(user.ran && alone.ran && tcb.ran, "each walk has its thread");
    TEST_EXPECT_EQ(user.held, P9_FID_CHUNK, "premise: every slot is taken, one by the clunk");
    TEST_ASSERT(user.waited && user.full_sent == 0u, "a user's walk waits behind the reader");
    TEST_ASSERT(alone.waited && alone.full_sent == 0u, "and as the reader");
    TEST_ASSERT(user.sent == 1u && !user.killed && user.rc == 0, "memory comes, and it goes on");
    TEST_ASSERT(alone.sent == 1u && !alone.killed && alone.rc == 0, "and so does the reader");
    TEST_ASSERT(!user.dead && !alone.dead, "with the clunk's reply still owed");
    TEST_ASSERT(tcb.full_sent == 1u && tcb.rc == 0, "the TCB's walk takes the reserve and goes out");
}

// Two walks wait for a slot behind the reader, a clunk's reply owed and no memory. A pass of
// the reclaim that gives nothing back is over for both when it ends: neither the other's
// signal nor the time to ask for memory again earns one more.
static struct { u32 fid; int rc; } g_cw[2];
static u32 g_cw_there, g_cw_passes;
static bool g_cw_go;
static int crowd_reclaim(void *arg, bool exempt) {
    (void)arg; (void)exempt;
    __atomic_fetch_add(&g_cw_passes, 1u, __ATOMIC_ACQ_REL);
    return 0;
}
static void crowd_walk(void *arg) {
    u32 i = (u32)(u64)arg;
    current_thread()->proc->principal_id = 0x1234u;
    __atomic_fetch_add(&g_cw_there, 1u, __ATOMIC_ACQ_REL);
    while (!__atomic_load_n(&g_cw_go, __ATOMIC_ACQUIRE)) sched();
    g_cw[i].rc = p9_client_walk_one(fx_client(), 0, &g_cw[i].fid, (const u8 *)"w", 1, NULL);
}
void test_9p_client_slot_waiters_pass_once(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    struct p9_client *c = fx_client();
    p9_session_use_pool(&c->session, NULL, NULL, 0);
    p9_client_set_reclaim(c, crowd_reclaim, NULL);
    u32 owed = P9_NOFID;
    g_rec_hold = P9_TCLUNK;                    // the server keeps the Tclunk
    bool up = dy_bind(&owed) == 1u && p9_client_clunk_async(c, owed) == 0;
    g_cw_there = g_cw_passes = 0;
    g_cw_go    = false;
    g_cw[0].rc = g_cw[1].rc = 0x7fffffff;
    bool ran0 = up && test_dying_start(&g_dy, crowd_walk, (void *)0ul, /*dead_now=*/false);
    bool ran1 = ran0 && test_dying_start(&g_dyx, crowd_walk, (void *)1ul, /*dead_now=*/false);
    TEST_YIELD_UNTIL_SOFT(!ran1 || __atomic_load_n(&g_cw_there, __ATOMIC_ACQUIRE) == 2u);
    (void)image_cache_evict_idle_for_test();
    u32 park = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(park);
    spin_lock(&c->lock);
    u32 held = (u32)p9_session_fill_fids_for_test(&c->session, P9_FID_CHUNK);
    spin_unlock(&c->lock);
    dy_hold_reader(true);
    const u32 before = rec_count(P9_TWALK);
    __atomic_store_n(&g_cw_go, true, __ATOMIC_RELEASE);
    TEST_YIELD_UNTIL_SOFT(!ran1 || (test_dying_parked(&g_dy) && test_dying_parked(&g_dyx)));
    for (struct test_limit t = test_limit(250ull * 1000ull * 1000ull); test_limit_left(&t);) sched();
    u32  passes = __atomic_load_n(&g_cw_passes, __ATOMIC_ACQUIRE);
    bool wait   = ran1 && !test_dying_done(&g_dy) && !test_dying_done(&g_dyx) &&
                  rec_count(P9_TWALK) == before;
    capacity_pool_unpark_for_test(park);
    TEST_YIELD_UNTIL_SOFT(!ran1 || rec_count(P9_TWALK) == before + 2u);
    dy_hold_reader(false);
    p9_client_handoff_reader(c);
    bool killed0 = true, killed1 = true;
    if (ran0) dy_finish_of(&g_dy, &killed0);
    if (ran1) dy_finish_of(&g_dyx, &killed1);
    bool dead = c->dead;
    dy_client_close();
    TEST_ASSERT(up && ran1, "a clunk is owed its reply, and each walk has its thread");
    TEST_EXPECT_EQ(held, P9_FID_CHUNK, "premise: every slot is taken");
    TEST_ASSERT(wait, "both wait, over two turns of asking for memory");
    TEST_ASSERT(passes >= 1u && passes <= 2u, "with no more than a pass each");
    TEST_ASSERT(!killed0 && !killed1 && g_cw[0].rc == 0 && g_cw[1].rc == 0, "memory comes, and both go on");
    TEST_ASSERT(!dead, "the session stays live");
}

// A submit that finds no tag reads the replies that have come: perhaps nobody else will, for
// who sends a clunk does not wait for its reply. One that holds a lock others need does not.
void test_9p_client_refused_submit_reads_first(void) {
    enum { HALF = P9_TAG_CHUNK / 2 };
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    p9_session_use_pool(&fx_client()->session, NULL, NULL, 0);
    (void)image_cache_evict_idle_for_test();
    u32 park = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(park);
    u32 root = 0, sent = 0, answered = 0;
    int rc[2] = { 1, 1 };
    bool read[2] = { false, false };
    for (u32 i = 0; i < HALF + 2u; i++) {
        struct test_async_op *op = &pool_ops()[i];
        op->loom            = NULL;
        op->last_result     = 0x7fffffff;
        op->completed       = false;
        op->rpc.on_complete = test_async_record;
        op->rpc.awaited     = i < HALF;
        op->rpc.no_wait     = i == HALF;
        int e = p9_client_submit_async(fx_client(), &op->rpc, test_build_getattr, &root);
        op->rpc.awaited     = op->rpc.no_wait = false;
        if (i < HALF) { sent += e == 0 ? 1u : 0u; continue; }
        rc[i - HALF]   = e;
        read[i - HALF] = pool_ops()[0].completed;
    }
    capacity_pool_unpark_for_test(park);
    u32 chunks = fx_client()->session.n_chunks;
    while (p9_client_reader_pump_ready(fx_client()) == P9_PUMP_PROGRESS) { }
    for (u32 i = 0; i < HALF + 2u; i++)
        if (i != HALF && pool_ops()[i].completed && pool_ops()[i].last_result == 0) answered++;
    bool dead = fx_client()->dead;
    dy_client_close();
    TEST_EXPECT_EQ(sent, (u32)HALF, "premise: ops hold half of the tags, each with its answer unread");
    TEST_ASSERT(rc[0] == -P9_E_AGAIN && !read[0], "one more under a lock is refused, with nothing read");
    TEST_ASSERT(rc[1] == 0 && read[1], "one that may read does, and goes out");
    TEST_EXPECT_EQ(chunks, 1u, "in the same table");
    TEST_EXPECT_EQ(answered, (u32)HALF + 1u, "and each has its answer");
    TEST_ASSERT(!dead, "the session stays live");
}

// A client on the pool has room for as many requests parked on the server as its whole table
// once had, whatever memory there is; and an op that a thread waits for (a poll's snapshot)
// goes out beside them.
void test_9p_client_parked_ops_in_a_full_pool(void) {
    enum { PARKED = P9_CLIENT_TAG_CHUNKS * P9_TAG_CHUNK / 4 + P9_TAG_CHUNK / 4 };
    _Static_assert(PARKED == TP_POOL, "a quarter of the chunks a client has");
    static struct test_async_op more[2];
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    p9_client_use_pool(fx_client(), NULL);
    (void)image_cache_evict_idle_for_test();
    u32 park = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(park);
    g_rec_hold = P9_TGETATTR;                  // the server defers every Tgetattr
    u32 root = 0, sent = 0, fid = P9_NOFID;
    int rc[2];
    for (u32 i = 0; i < PARKED + 2u; i++) {
        struct test_async_op *op = i < PARKED ? &pool_ops()[i] : &more[i - PARKED];
        op->loom            = NULL;
        op->last_result     = 0x7fffffff;
        op->completed       = false;
        op->rpc.on_complete = test_async_record;
        op->rpc.no_wait     = false;
        op->rpc.awaited     = i == PARKED + 1u;
        int e = p9_client_submit_async(fx_client(), &op->rpc, test_build_getattr, &root);
        if (i < PARKED) sent += e == 0 ? 1u : 0u;
        else            rc[i - PARKED] = e;
    }
    u32 parked = fx_client()->session.n_async;
    int walk   = p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"w", 1, NULL);
    bool grown = fx_client()->session.tag_dir != NULL;
    capacity_pool_unpark_for_test(park);
    p9_client_abandon_async(fx_client(), &more[1].rpc);
    bool freed = p9_client_reader_pump_ready(fx_client()) == 1;      // its Rflush
    u32 after = fx_client()->session.n_async;
    for (u32 i = 0; i < PARKED; i++) p9_client_abandon_async(fx_client(), &pool_ops()[i].rpc);
    p9_client_abandon_async(fx_client(), &more[0].rpc);
    bool dead = fx_client()->dead;
    dy_client_close();
    TEST_EXPECT_EQ(sent, (u32)PARKED, "each of them goes out");
    TEST_EXPECT_EQ((u64)(s64)rc[0], (u64)(s64)-P9_E_AGAIN, "one more is refused");
    TEST_EXPECT_EQ((u64)(s64)rc[1], 0ull, "but not one that a thread waits for");
    TEST_ASSERT(freed && parked == PARKED && after == PARKED, "which is never counted with them");
    TEST_EXPECT_EQ((u64)(s64)walk, 0ull, "and a walk is answered");
    TEST_ASSERT(!grown && !dead, "all in a table that asked for no memory");
}

// A submit under a lock that others need (a poll's arm) grows the table out of free memory
// alone; what the pool has to reclaim for it is reclaimed before, by p9_client_async_prepare.
void test_9p_client_async_growth_under_a_lock(void) {
    static struct larder cache;
    u8 *bytes = test_scratch(LARDER_PAGE_SIZE);
    if (!bytes) return;
    enum { QUARTER = P9_TAG_CHUNK / 4 };
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    p9_session_use_pool(&fx_client()->session, NULL, NULL, 0);
    larder_init(&cache);
    larder_use_pool(&cache);
    for (u64 i = 0; i < 16; i++)
        larder_page_install(&cache, larder_gen_snapshot(&cache), 7, i, 1, bytes, LARDER_PAGE_SIZE);
    (void)image_cache_evict_idle_for_test();
    u32 cached = cache.page_bufs, park = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(park);
    g_rec_hold = P9_TGETATTR;                  // the server defers every Tgetattr
    u32 fid = 0, sent = 0;
    int refused = 0, after = -1;
    u32 kept = 0, given = 0;
    for (u32 i = 0; i <= QUARTER + 1u; i++) {
        if (i == QUARTER + 1u) {
            kept = cache.page_bufs;
            p9_client_async_prepare(fx_client());
            given = kept - cache.page_bufs;
        }
        struct test_async_op *op = &pool_ops()[i];
        op->loom            = NULL;
        op->last_result     = 0x7fffffff;
        op->completed       = false;
        op->rpc.on_complete = test_async_record;
        op->rpc.no_wait     = true;
        int rc = p9_client_submit_async(fx_client(), &op->rpc, test_build_getattr, &fid);
        if (i < QUARTER)       sent += rc == 0 ? 1u : 0u;
        else if (i == QUARTER) refused = rc;
        else                   after = rc;
        op->rpc.no_wait     = false;
    }
    capacity_pool_unpark_for_test(park);
    for (u32 i = 0; i <= QUARTER + 1u; i++) p9_client_abandon_async(fx_client(), &pool_ops()[i].rpc);
    dy_client_close();
    larder_destroy(&cache);
    TEST_EXPECT_EQ(cached, 16u, "control: somebody caches pages, and the pool has no other");
    TEST_EXPECT_EQ(sent, (u32)QUARTER, "async ops take their quarter of the table");
    TEST_EXPECT_EQ((u64)(s64)refused, (u64)(s64)-P9_E_AGAIN, "one more is refused");
    TEST_EXPECT_EQ(kept, cached, "with nothing reclaimed for it");
    TEST_ASSERT(given > 0u, "the reclaim is the preparation's");
    TEST_EXPECT_EQ((u64)(s64)after, 0ull, "and then there is room");
}

// While a piece is made with the client's lock let go a peer grows the table, by a directory or
// by a chunk. The piece is late and goes back, and the walk it was for goes out on what the peer
// brought and what is lacking still. The peer comes as the pool's reclaim, which a full pool
// runs in the middle of the making.
static struct { u32 park, calls; enum p9_lack lack; bool gave; } g_lp;
static bool late_piece_give(enum p9_lack lack) {
    struct p9_client *c = fx_client();
    void *piece = p9_session_piece_alloc(&c->session, lack, P9_GROW_RECLAIM);
    spin_lock(&c->lock);
    bool gave = p9_session_give(&c->session, lack, piece);
    spin_unlock(&c->lock);
    if (!gave) p9_session_piece_free(lack, piece);
    return gave;
}
static u32 late_piece_peer(u32 npages) {
    (void)npages;
    if (g_lp.calls++ != 0u) return 0u;
    capacity_pool_unpark_for_test(g_lp.park);
    g_lp.gave = late_piece_give(g_lp.lack);
    return 1u;
}
void test_9p_client_a_late_piece_under_a_limit(void) {
    static const enum p9_lack brought[2] = { P9_LACK_TAG_DIR, P9_LACK_TAGS };
    for (u32 leg = 0; leg < 2u; leg++) {
        struct MemoryAccount *a = account_child(account_root());
        TEST_ASSERT(a != NULL && mw_limit(a, 8u), "an account, with a limit that has room for all");
        int up = dy_client_open();
        p9_session_use_pool(&fx_client()->session, a, NULL, 0);
        u16 tags[TP_POOL];
        u32 held = dy_fill_tags(TP_POOL, tags), fid = P9_NOFID;
        bool had = leg == 0u || late_piece_give(P9_LACK_TAG_DIR);
        (void)image_cache_evict_idle_for_test();
        g_lp.calls = 0u;
        g_lp.gave  = false;
        g_lp.lack  = brought[leg];
        g_lp.park  = capacity_pool_pages() - capacity_pool_charged();
        capacity_reclaim_only_for_test(late_piece_peer);
        capacity_pool_park_for_test(g_lp.park);
        int walk = p9_client_walk_one(fx_client(), 0, &fid, (const u8 *)"w", 1, NULL);
        if (g_lp.calls == 0u) capacity_pool_unpark_for_test(g_lp.park);
        capacity_reclaim_restore_for_test();
        u64 used   = account_used(a, CLASS_ALLOC);
        u32 chunks = fx_client()->session.n_chunks;
        dy_unfill_pool(held, tags);
        dy_client_close();
        u64 left = account_used(a, CLASS_ALLOC);
        account_unref(a);
        TEST_ASSERT(up == 0 && had && held == TP_POOL / 2u, "premise: a client, ops at half of its tags");
        TEST_ASSERT(g_lp.calls == 1u && g_lp.gave, "premise: a peer brings a piece meanwhile");
        TEST_ASSERT(walk == 0 && chunks == 2u, "the walk goes out, and no chunk is had that nobody wants");
        TEST_EXPECT_EQ(used, 3ull, "the account has one directory and one chunk");
        TEST_EXPECT_EQ(left, 0ull, "until the session ends");
    }
}

// ARCH 21.11 part 2: async ops the server defers hold at most the async share.
// With it held by Tgetattrs the server never answers, another async submit
// completes -P9_E_AGAIN with nothing sent, and a sync walk still gets a tag and
// completes -- the op share keeps room for the ops a thread waits on. Lowered
// shares: 8 ops, 4 of them async.
void test_9p_client_async_share_leaves_sync_tags(void) {
    TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
    fx_client()->session.ops_max   = 8;
    fx_client()->session.async_max = 4;
    g_rec_hold = P9_TGETATTR;                  // the server defers every Tgetattr
    u32 fid = 0;
    u32 sent = 0;
    for (u32 i = 0; i < 4; i++) {
        pool_ops()[i].loom            = NULL;
        pool_ops()[i].last_result     = 0x7fffffff;
        pool_ops()[i].completed       = false;
        pool_ops()[i].rpc.on_complete = test_async_record;
        if (p9_client_submit_async(fx_client(), &pool_ops()[i].rpc,
                                   test_build_getattr, &fid) == 0) sent++;
    }
    bool share_full = !p9_session_async_room(&fx_client()->session, P9_GROW_RECLAIM);
    u64 sends = fx_mq()->sends;
    g_async_op.loom            = NULL;
    g_async_op.last_result     = 0x7fffffff;
    g_async_op.completed       = false;
    g_async_op.rpc.on_complete = test_async_record;
    int arc = p9_client_submit_async(fx_client(), &g_async_op.rpc, test_build_getattr, &fid);
    bool nothing_sent = fx_mq()->sends == sends;
    s32  acqe         = g_async_op.last_result;
    u32  wfid         = P9_NOFID;
    u32  walked       = dy_bind(&wfid);
    u64  during       = p9_session_inflight(&fx_client()->session);
    for (u32 i = 0; i < sent; i++) p9_client_abandon_async(fx_client(), &pool_ops()[i].rpc);
    u32 rflushes = 0;
    while (p9_client_reader_pump_ready(fx_client()) == 1) rflushes++;
    u64 end   = p9_session_inflight(&fx_client()->session);
    u32 async = fx_client()->session.n_async;
    bool dead = fx_client()->dead;
    dy_client_close();

    TEST_EXPECT_EQ((u64)sent, 4ull, "four async ops hold the async share");
    TEST_ASSERT(share_full, "the async share is full");
    TEST_EXPECT_EQ((u64)(s64)arc, (u64)(s64)-P9_E_AGAIN, "a fifth async submit is -P9_E_AGAIN");
    TEST_EXPECT_EQ((u64)(s64)acqe, (u64)(s64)-P9_E_AGAIN, "and completes with it");
    TEST_ASSERT(nothing_sent, "nothing was sent for it");
    TEST_EXPECT_EQ((u64)walked, 1ull, "a sync walk completes beside the deferred ops");
    TEST_EXPECT_EQ(during, 4ull, "the deferred ops still hold their tags");
    TEST_EXPECT_EQ((u64)rflushes, 4ull, "their abandons' Rflushes");
    TEST_EXPECT_EQ(end, 0ull, "free every tag");
    TEST_EXPECT_EQ((u64)async, 0ull, "and the async share");
    TEST_ASSERT(!dead, "the session stays live");
}

// A 9P renameat or link names two fids of ONE session, so Loom's RENAMEAT and
// LINK with their second handle on another session, or on another Dev, are two
// devices: EXDEV, as the sync rename answers (vote M15), inline, with nothing on
// the wire -- and so are the same ops with the FIRST handle on another Dev
// (F8). The controls are the same ops with both handles on one session, and the
// other Dev's directory paired with itself (one device, not dev9p: EOPNOTSUPP).
// SYS_LOOM_REGISTER takes no other Dev's file: those legs hold the backstop at submit.
void test_9p_client_loom_two_sessions_exdev(void) {
    loom_ga_reset();
    loom_ga_dir(0755u, 0x1234u, 0x5678u);
    struct Spoor *root = loom_mut_open();
    TEST_ASSERT(root != NULL, "capture client + root");
    u32 sub_fid = P9_NOFID;
    struct Spoor *sub = loom_walk_sub(root, &sub_fid);
    TEST_ASSERT(sub != NULL, "a second directory of the same session");
    TEST_ASSERT(cl2_open() == 0, "a second session");
    struct Spoor *other = dev9p_attach_client(fx_client2(), 0);
    TEST_ASSERT(other != NULL, "the second session's root");
    struct Spoor *rd = devramfs.attach("");
    TEST_ASSERT(rd != NULL, "a directory of another Dev (the ramfs root)");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    loom_install_test_handle(l, 0, root,  RIGHT_READ | RIGHT_WRITE);
    loom_install_test_handle(l, 1, sub,   RIGHT_READ | RIGHT_WRITE);
    loom_install_test_handle(l, 2, other, RIGHT_READ | RIGHT_WRITE);
    loom_install_test_handle(l, 3, rd,    RIGHT_READ | RIGHT_WRITE);
    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    const char *nm = "abcdef";
    for (u32 i = 0; i < 6; i++) bkva[i] = (u8)nm[i];
    struct Proc *who = loom_test_ident(l, 0x1234u, 0x5678u, 0);
    if (!who) {                      // the runner releases the clients, not the ring
        burrow_unref(b);
        loom_unref(l);
    }
    TEST_ASSERT(who != NULL, "bind the owner");

    DM_RENAMEAT(l, 0, "RENAMEAT, both directories in one session -> reaches the wire");
    DM_LINK(l,     0, "LINK, both handles in one session -> reaches the wire");
    loom_dm_leg(l, LOOM_OP_RENAMEAT, 6, 0, 3, 0, /*second handle=*/2, -(s32)T_E_XDEV,
                "RENAMEAT into another session's directory -> -EXDEV, nothing on the wire");
    loom_dm_leg(l, LOOM_OP_LINK, 3, 0, 0, 0, /*second handle=*/2, -(s32)T_E_XDEV,
                "LINK naming another session's file -> -EXDEV, nothing on the wire");
    loom_dm_leg(l, LOOM_OP_RENAMEAT, 6, 0, 3, 0, /*second handle=*/3, -(s32)T_E_XDEV,
                "RENAMEAT into a directory of another Dev -> -EXDEV, nothing on the wire");

    struct Loom *l2 = loom_create(8, 16, false);
    TEST_ASSERT(l2 != NULL, "a ring whose first handle is the other Dev's");
    loom_install_test_handle(l2, 0, rd,   RIGHT_READ | RIGHT_WRITE);
    loom_install_test_handle(l2, 1, root, RIGHT_READ | RIGHT_WRITE);
    loom_install_test_handle(l2, 2, rd,   RIGHT_READ | RIGHT_WRITE);
    struct Burrow *b2; u8 *bkva2;
    loom_install_test_buf(l2, 0, PAGE_SIZE, &b2, &bkva2);
    for (u32 i = 0; i < 6; i++) bkva2[i] = (u8)nm[i];
    loom_dm_leg(l2, LOOM_OP_RENAMEAT, 6, 0, 3, 0, /*second handle=*/1, -(s32)T_E_XDEV,
                "RENAMEAT from another Dev's directory into this session's -> -EXDEV");
    loom_dm_leg(l2, LOOM_OP_LINK, 3, 0, 0, 0, /*second handle=*/1, -(s32)T_E_XDEV,
                "LINK in another Dev's directory naming this session's file -> -EXDEV");
    loom_dm_leg(l2, LOOM_OP_RENAMEAT, 6, 0, 3, 0, /*second handle=*/2, -(s32)T_E_OPNOTSUPP,
                "RENAMEAT within the other Dev's directory -> -EOPNOTSUPP (Loom drives dev9p)");
    TEST_EXPECT_EQ((u64)l2->async_inflight, (u64)0, "nothing in flight on that ring");
    burrow_unref(b2);
    loom_unref(l2);

    TEST_EXPECT_EQ((u64)l->async_inflight, (u64)0, "every op reaped");
    burrow_unref(b);
    loom_unref(l);
    spoor_clunk(rd);
    spoor_clunk(other);
    spoor_clunk(sub);
    spoor_clunk(root);
    loom_test_ident_drop(who);
    loom_ga_reset();
    cl2_close();
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// What is mounted on the directory belongs to a server that went: an op says so, as on that server's
// own handles (votes M107, M112), whichever of the mounts it is. The directory's own server lives.
void test_9p_client_loom_dirmut_mounted_server_gone(void) {
    static const u8 ops[6] = { LOOM_OP_MKDIR, LOOM_OP_MKNOD, LOOM_OP_SYMLINK,
                               LOOM_OP_UNLINKAT, LOOM_OP_RENAMEAT, LOOM_OP_LINK };
    loom_ga_reset();
    loom_ga_dir(0755u, 0x1234u, 0x5678u);
    struct Spoor *root = loom_mut_open();
    TEST_ASSERT(root != NULL, "capture client + root");
    struct Spoor *t[4] = { NULL };
    for (u32 i = 1; i < 4; i++) {
        t[i] = loom_tree(root, i);
        TEST_ASSERT(t[i] != NULL, "three directories of the session");
    }
    TEST_ASSERT(cl2_open() == 0, "a second session");
    struct Spoor *other = dev9p_attach_client(fx_client2(), 0);
    TEST_ASSERT(other != NULL, "the second session's root");
    struct Loom *l = loom_create(8, 16, false);
    TEST_ASSERT(l != NULL, "loom_create");
    loom_install_test_handle(l, 0, t[1], RIGHT_READ | RIGHT_WRITE);
    loom_install_test_handle(l, 1, t[2], RIGHT_READ | RIGHT_WRITE);
    struct Burrow *b; u8 *bkva;
    loom_install_test_buf(l, 0, PAGE_SIZE, &b, &bkva);
    for (u32 i = 0; i < 6; i++) bkva[i] = (u8)("abcdef"[i]);
    struct Proc *who = loom_test_ident(l, 0x1234u, 0x5678u, 0);
    struct Territory *g = who ? territory_alloc() : NULL;
    if (who) who->territory = g;
    TEST_ASSERT(g != NULL, "the creator with a namespace");

    p9_client_mark_devgone(fx_client2());
    loom_tree_leg(l, LOOM_OP_MKDIR, 1, 0, 1, 0, "control: with nothing mounted the op is done");
    for (u32 pass = 0; pass < 2; pass++) {
        // Without the mark the session is only broken, and each leg is EIO.
        const s32 want = pass ? -(s32)T_E_IO : -(s32)T_E_NODEV;
        fx_client2()->devgone = pass == 0;
        TEST_EXPECT_EQ(mount(g, other, t[1], MREPL), 0, "the lost server's tree on the directory");
        for (u32 i = 0; i < 6; i++)
            loom_tree_leg(l, ops[i], 1, want, 0, 0, "a mounted server that went");
        TEST_EXPECT_EQ(mount(g, t[3], t[1], MREPL), 0, "a tree of the live one instead");
        TEST_EXPECT_EQ(mount(g, other, t[2], MREPL), 0, "and the lost one on the second handle's");
        loom_tree_leg(l, LOOM_OP_RENAMEAT, 1, want, 0, 0, "a rename asks for both its directories");
        loom_tree_leg(l, LOOM_OP_MKDIR, 1, 0, 3, 0, "control: an op beside it is done");
        TEST_EXPECT_EQ(unmount(g, t[2]), 0, "the second handle's is free again");
        TEST_EXPECT_EQ(mount(g, other, t[1], MAFTER | MCREATE), 0, "the lost one takes a union's creates");
        loom_tree_leg(l, LOOM_OP_MKDIR, 1, want, 0, 0, "a union's member that went");
        loom_tree_leg(l, LOOM_OP_UNLINKAT, 1, 0, 3, 0, "a name that the live member has is taken there");
        g_loom_bare = 1u << 3;
        loom_tree_leg(l, LOOM_OP_UNLINKAT, 1, want, 0, 0, "one that it has not: the lost member may have it");
        g_loom_bare = 0;
        TEST_EXPECT_EQ(mount(g, t[3], t[1], MREPL), 0, "the live tree alone");
        TEST_EXPECT_EQ(mount(g, other, t[3], MREPL), 0, "and the lost one on that");
        loom_tree_leg(l, LOOM_OP_MKDIR, 1, want, 0, 0, "a mount on the mount");
        TEST_EXPECT_EQ(unmount(g, t[3]), 0, "it goes");
        TEST_EXPECT_EQ(unmount(g, t[1]), 0, "and the live one");
    }

    TEST_EXPECT_EQ((u64)l->async_inflight, 0ull, "every op reaped");
    burrow_unref(b);
    loom_unref(l);
    loom_test_ident_drop(who);
    spoor_clunk(other);
    for (u32 i = 1; i < 4; i++) spoor_clunk(t[i]);
    spoor_clunk(root);
    loom_ga_reset();
    cl2_close();
    p9_client_destroy(fx_client());
    p9_loopback_destroy(&g_loopback);
}

// =============================================================================
// ARCH 21.12 part 7: the kernel's fids are given back before a refusal.
// =============================================================================

// A test reclaim: the fids it was told were parked, each Tclunk in the walk's class.
#define RC_PARKED 4u
static u32 g_rc_calls;
static u32 g_rc_parked[RC_PARKED];
// Marks a fid parked and leaves it to the test's own reclaim: the directory table
// does not name it.
static int park_mark(struct p9_client *c, u32 fid) {
    spin_lock(&c->lock);
    int r = p9_session_fid_handover(&c->session, fid, P9_HANDOVER_PARK, false);
    spin_unlock(&c->lock);
    return r;
}

static int test_reclaim_parked(void *arg, bool exempt) {
    struct p9_client *c = (struct p9_client *)arg;
    g_rc_calls++;
    int n = 0;
    for (u32 i = 0; i < RC_PARKED; i++) {
        if (g_rc_parked[i] == P9_NOFID) continue;
        if (p9_client_clunk_async_for(c, g_rc_parked[i], exempt) == 0) n++;
        g_rc_parked[i] = P9_NOFID;
    }
    return n;
}

// With K of the filled fids parked and nothing owed, a user's walk at the reserve
// boundary runs one reclaim, reads the Rclunks of the Tclunks it sent in its own
// class, and gets a slot. The control, one variable away: with no reclaim
// installed the same table refuses it at once.
void test_9p_client_full_fid_reclaim_rescues_walk(void) {
    int up = full_fid_up();
    u32 walked = up == 0 ? full_fid_fill(FULL_FID_USER) : 0;
    struct p9_session *s = &fx_client()->session;
    u32 parked = 0;
    for (u32 i = 0; i < RC_PARKED; i++) {
        g_rc_parked[i] = P9_NOFID;
        if (walked == FULL_FID_USER - 1 && park_mark(fx_client(), g_ff_fid[i]) == 0) {
            g_rc_parked[i] = g_ff_fid[i];
            parked++;
        }
    }
    enum p9_slot_room room = parked == RC_PARKED ? p9_session_slot_room(s, false) : P9_SLOT_FREE;
    bool started0 = false, quiet0 = true;
    bool returned0 = room == P9_SLOT_FULL && fw_bounded(full_fid_walker, &started0, &quiet0);
    int rc0 = returned0 ? g_fw_rc : 0x7fffffff;
    g_rc_calls = 0;
    if (quiet0 && up == 0) p9_client_set_reclaim(fx_client(), test_reclaim_parked, fx_client());
    bool started = false, quiet = true;
    bool returned = rc0 == -P9_E_NFILE && fw_bounded(full_fid_walker, &started, &quiet);
    int wrc = returned ? g_fw_rc : 0x7fffffff;
    bool bound = wrc == 0 && g_fw_fid != P9_NOFID && p9_session_fid_bound(s, g_fw_fid);
    u64 left = (u64)p9_session_n_parked_fids(s);
    u64 passes = up == 0 ? fx_client()->reclaim_gave : 0;
    bool live = up == 0 && !fx_client()->dead;
    if (quiet0 && quiet) full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_EXPECT_EQ((u64)walked, (u64)(FULL_FID_USER - 1), "the table filled to the reserve boundary");
    TEST_EXPECT_EQ((u64)parked, (u64)RC_PARKED, "K fids parked");
    TEST_EXPECT_EQ((u64)room, (u64)P9_SLOT_FULL, "control: parked fids are bound, nothing owed");
    TEST_ASSERT(started0 && returned0, "the control walk returns");
    TEST_EXPECT_EQ((u64)(s64)rc0, (u64)(s64)-P9_E_NFILE,
        "control: with no reclaim the walk is refused at once");
    TEST_ASSERT(started, "premise: the walker thread started");
    TEST_ASSERT(returned, "the walk returns");
    TEST_EXPECT_EQ((u64)(s64)wrc, 0ull,
        "the walk gives the parked fids back, reads their Rclunks and gets a slot");
    TEST_ASSERT(bound, "the slot it took is bound");
    TEST_EXPECT_EQ((u64)g_rc_calls, 1ull, "one reclaim pass at the boundary");
    TEST_EXPECT_EQ(passes, 1ull, "the pass is counted for other walks");
    TEST_EXPECT_EQ(left, 0ull, "nothing left parked");
    TEST_ASSERT(live, "the session lives");
}

// dev9p's reclaim takes every parked directory fid out of the table and sends its
// Tclunk in the walk's class; a fid that was never parked stays bound.
void test_9p_client_dev9p_reclaim_clunks_parked(void) {
    int up = full_fid_up();
    struct p9_client *c = fx_client();
    struct p9_session *s = &c->session;
    const u8 nm[] = {'d'};
    struct p9_qid q;
    u32 f[3] = { P9_NOFID, P9_NOFID, P9_NOFID };
    u32 got = 0;
    for (u32 i = 0; up == 0 && i < 3; i++)
        if (p9_client_walk_one(c, 0, &f[i], nm, sizeof(nm), &q) == 0) got++;
    u32 marked = 0;
    for (u32 i = 0; got == 3 && i < 2; i++)
        if (p9_client_dirfid_put(c, 0xD100u + i, f[i], /*epoch=*/0) == -1) marked++;
    if (up == 0) c->spoor_devno = ~0ull;   // a devno no Spoor carries: no image is this session's
    u64 bound0 = (u64)p9_session_n_bound_fids(s);
    u64 parked0 = (u64)p9_session_n_parked_fids(s);
    u64 users0 = (u64)p9_session_n_reserved_nonexempt(s);
    int n = marked == 2 ? dev9p_reclaim(c, NULL, /*exempt=*/false) : -1;
    u64 bound1 = (u64)p9_session_n_bound_fids(s);
    u64 parked1 = (u64)p9_session_n_parked_fids(s);
    u64 users1 = (u64)p9_session_n_reserved_nonexempt(s);
    u32 valid = 0;
    for (u32 i = 0; i < P9_DIRFID_ENTRIES; i++) if (c->dirfid.e[i].valid) valid++;
    u64 reclaims = c->dirfid.reclaims;
    bool kept = got == 3 && p9_session_fid_bound(s, f[2]);
    bool live = up == 0 && !c->dead;
    full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_EXPECT_EQ((u64)got, 3ull, "three fids walked");
    TEST_EXPECT_EQ((u64)marked, 2ull, "two parked");
    TEST_EXPECT_EQ(parked0, 2ull, "control: two marked parked");
    TEST_EXPECT_EQ((u64)(s64)n, 2ull, "the reclaim gives back both");
    TEST_EXPECT_EQ(parked1, 0ull, "none parked after it");
    TEST_EXPECT_EQ(bound0 - bound1, 2ull, "both Tclunks built");
    TEST_EXPECT_EQ(users1 - users0, 2ull, "each in the class of the walk that reclaims");
    TEST_EXPECT_EQ((u64)valid, 0ull, "the table is empty");
    TEST_EXPECT_EQ(reclaims, 2ull, "counted as reclaims");
    TEST_ASSERT(kept, "the fid never parked stays bound");
    TEST_ASSERT(live, "the session lives");
}

// The table and the marks are one fact (part 7): a fid is parked exactly while an
// entry names it, and one that leaves for its Tclunk is queued in the same step.
// Between the two a walk at its limit would find it neither to give back nor to
// wait for. The two ways out that need a full table or a full share are
// 9p_client.dirfid_pushed_out_or_refused_is_queued's.
void test_9p_client_dirfid_marks_follow_the_table(void) {
    int up = full_fid_up();
    struct p9_client *c = fx_client();
    struct p9_session *s = &c->session;
    const u8 nm[] = {'m'};
    struct p9_qid q;
    u32 f[5];
    u32 got = 0;
    for (u32 i = 0; up == 0 && i < 5; i++)
        if (p9_client_walk_one(c, 0, &f[i], nm, sizeof(nm), &q) == 0) got++;
    const u32 legs = 7;
    s64 ans[7]; u64 parked[7], queued[7], want_f[7] = { 0 };
    u32 drained[P9_DIRFID_ENTRIES];
    s64 gone1 = -2, gone2 = -2;
    for (u32 i = 0; i < legs; i++) {
        ans[i] = -3; parked[i] = queued[i] = 99;
        if (got != 5) continue;
        switch (i) {
        case 0: ans[i] = p9_client_dirfid_put(c, 0xD200, f[0], 5); break;
        case 1: ans[i] = p9_client_dirfid_put(c, 0xD200, f[1], 5); want_f[i] = f[1]; break;
        case 2: ans[i] = p9_client_dirfid_put(c, 0xD200, f[2], 6); want_f[i] = f[0]; break;
        case 3: ans[i] = p9_client_dirfid_take(c, 0xD200, 5, &gone1); want_f[i] = f[2]; break;
        case 4: (void)p9_client_dirfid_put(c, 0xD201, f[3], 6);
                ans[i] = p9_client_dirfid_take(c, 0xD201, 6, &gone2); want_f[i] = f[3]; break;
        case 5: (void)p9_client_dirfid_put(c, 0xD201, f[3], 6);
                ans[i] = p9_client_dirfid_drop(c, 0xD201); want_f[i] = f[3]; break;
        default: (void)p9_client_dirfid_put(c, 0xD202, f[4], 6);
                 ans[i] = (s64)p9_client_dirfid_drain(c, drained, false); break;
        }
        parked[i] = (u64)p9_session_n_parked_fids(s);
        queued[i] = (u64)p9_session_n_queued_fids(s, false);
    }
    u64 parks = (u64)p9_session_park_events(s);
    for (u32 i = 0; got == 5 && i < 5; i++) p9_client_fid_unqueue(c, f[i]);
    u64 left = (u64)p9_session_n_queued_fids(s, false);
    full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_EXPECT_EQ((u64)got, 5ull, "five fids walked");
    TEST_EXPECT_EQ((u64)ans[0], (u64)-1ll, "a put with nothing to clunk");
    TEST_ASSERT(parked[0] == 1 && queued[0] == 0, "parked, none queued");
    TEST_EXPECT_EQ((u64)ans[1], want_f[1], "the directory has one parked: the incoming fid is to clunk");
    TEST_ASSERT(parked[1] == 1 && queued[1] == 1, "and queued already");
    TEST_EXPECT_EQ((u64)ans[2], want_f[2], "one from another epoch gives way to the incoming");
    TEST_ASSERT(parked[2] == 1 && queued[2] == 2, "and is queued already");
    TEST_EXPECT_EQ((u64)ans[3], (u64)-1ll, "a take at another epoch finds nothing");
    TEST_EXPECT_EQ((u64)gone1, want_f[3], "and says which fid is to clunk");
    TEST_ASSERT(parked[3] == 0 && queued[3] == 3, "queued already");
    TEST_EXPECT_EQ((u64)ans[4], want_f[4], "control: a take at its epoch");
    TEST_EXPECT_EQ((u64)gone2, (u64)-1ll, "control: with nothing to clunk");
    TEST_ASSERT(parked[4] == 0 && queued[4] == 3, "control: is neither parked nor queued: it is in use");
    TEST_EXPECT_EQ((u64)ans[5], want_f[5], "a drop");
    TEST_ASSERT(parked[5] == 0 && queued[5] == 4, "is queued already");
    TEST_ASSERT(ans[6] == 1 && drained[0] == f[4], "a drain");
    TEST_ASSERT(parked[6] == 0 && queued[6] == 5, "leaves every fid queued, none unaccounted for");
    TEST_EXPECT_EQ(parks, 5ull, "each park counted once");
    TEST_EXPECT_EQ(left, 0ull, "none left queued");
}

// One leg of a take by a Proc whose fid share is used.
static struct { bool ran; s64 ans, gone; u64 queued; } g_dfs;
static void dirfid_take_at_share(void *arg) {
    (void)arg;
    struct FidPayer *fp = proc_fid_payer(current_thread()->proc);
    if (!fp) return;
    u32 n = 0;
    while (__atomic_load_n(&fp->count, __ATOMIC_RELAXED) < PROC_FID_SHARE &&
           fid_payer_charge(fp, true) == 0) n++;
    g_dfs.ran = __atomic_load_n(&fp->count, __ATOMIC_RELAXED) == PROC_FID_SHARE;
    g_dfs.ans = p9_client_dirfid_take(fx_client(), 0xE000, 7, &g_dfs.gone);
    g_dfs.queued = (u64)p9_session_n_queued_fids(&fx_client()->session, true);
    for (u32 i = 0; i < n; i++) fid_payer_uncharge(fp, true);
}

// The other two ways out of the table: pushed out by one directory more than it
// holds, and taken by a Proc whose share has no room for it. Each leaves queued.
void test_9p_client_dirfid_pushed_out_or_refused_is_queued(void) {
    int up = full_fid_up();
    struct p9_client *c = fx_client();
    struct p9_session *s = &c->session;
    const u8 nm[] = {'o'};
    struct p9_qid q;
    static u32 f[P9_DIRFID_ENTRIES + 1u];
    u32 got = 0, clean = 0;
    for (u32 i = 0; up == 0 && i <= P9_DIRFID_ENTRIES; i++)
        if (p9_client_walk_one(c, 0, &f[i], nm, sizeof(nm), &q) == 0) got++;
    const bool all = got == P9_DIRFID_ENTRIES + 1u;
    for (u32 i = 0; all && i < P9_DIRFID_ENTRIES; i++)
        if (p9_client_dirfid_put(c, 0xE000 + i, f[i], 7) == -1) clean++;
    u64 queued0 = (u64)p9_session_n_queued_fids(s, false);
    u64 parked0 = (u64)p9_session_n_parked_fids(s);
    s64 out = all ? p9_client_dirfid_put(c, 0xF000, f[P9_DIRFID_ENTRIES], 7) : -2;
    u64 queued1 = (u64)p9_session_n_queued_fids(s, false);
    u64 parked1 = (u64)p9_session_n_parked_fids(s);
    // The entry pushed out is the first; put its directory back, so the leg below
    // asks for one that is there.
    s64 out2 = out >= 0 ? p9_client_dirfid_drop(c, 0xF000) : -2;
    if (out >= 0) p9_client_fid_unqueue(c, (u32)out);
    s64 back = out >= 0 ? p9_client_dirfid_put(c, 0xE000, (u32)out, 7) : -2;
    if (out2 >= 0) p9_client_fid_unqueue(c, (u32)out2);

    g_dfs.ran = false; g_dfs.ans = g_dfs.gone = -2; g_dfs.queued = 99;
    bool quiet = true, started = false;
    bool ended = back == -1 && fw_bounded(dirfid_take_at_share, &started, &quiet);
    u64 parked2 = (u64)p9_session_n_parked_fids(s);
    if (quiet) full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_ASSERT(all, "premise: one fid more than the table holds");
    TEST_EXPECT_EQ((u64)clean, (u64)P9_DIRFID_ENTRIES, "premise: the table filled, nothing to clunk");
    TEST_ASSERT(parked0 == P9_DIRFID_ENTRIES && queued0 == 0, "premise: every entry parked, none queued");
    TEST_EXPECT_EQ((u64)out, (u64)f[0], "one more pushes the oldest out");
    TEST_ASSERT(parked1 == P9_DIRFID_ENTRIES && queued1 == 1, "which is queued already");
    TEST_ASSERT(out2 == (s64)f[P9_DIRFID_ENTRIES] && back == -1, "the first directory is parked again");
    TEST_ASSERT(started && ended && g_dfs.ran, "a taker at its fid share ran");
    TEST_EXPECT_EQ((u64)g_dfs.ans, (u64)-1ll, "it gets nothing");
    TEST_EXPECT_EQ((u64)g_dfs.gone, (u64)f[0], "and is told which fid to clunk");
    TEST_EXPECT_EQ(g_dfs.queued, 1ull, "queued already, in the taker's class");
    TEST_EXPECT_EQ(parked2, (u64)P9_DIRFID_ENTRIES - 1ull, "and parked no more");
}

// A parked fid is the kernel's: its walk's charge is dropped at the put and taken
// again, by the Proc the Dev re-issues it to, at the take (parts 5, 7).
void test_9p_client_dirfid_take_recharges(void) {
    int up = full_fid_up();
    struct p9_client *c = fx_client();
    struct p9_session *s = &c->session;
    struct Thread *t = current_thread();
    struct FidPayer *own = t && t->proc ? proc_fid_payer(t->proc) : NULL;
    const u8 nm[] = {'p'};
    struct p9_qid q;
    u32 f = P9_NOFID;
    int wrc = up == 0 ? p9_client_walk_one(c, 0, &f, nm, sizeof(nm), &q) : -1;
    bool share = false;
    void *p0 = wrc == 0 ? p9_session_fid_payer_for_test(s, f, &share) : NULL;
    s64 pk  = wrc == 0 ? p9_client_dirfid_put(c, 0xD300, f, 0) : 0x7fff;
    void *p1 = wrc == 0 ? p9_session_fid_payer_for_test(s, f, &share) : (void *)1;
    s64 gone = -2, gone2 = -2;
    s64 tk  = wrc == 0 ? p9_client_dirfid_take(c, 0xD300, 0, &gone) : -2;
    void *p2 = wrc == 0 ? p9_session_fid_payer_for_test(s, f, &share) : NULL;
    u64 parked = (u64)p9_session_n_parked_fids(s);
    s64 tk2 = wrc == 0 ? p9_client_dirfid_take(c, 0xD300, 0, &gone2) : -2;
    full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_ASSERT(own != NULL, "premise: the test's Proc has a payer");
    TEST_EXPECT_EQ((u64)(s64)wrc, 0ull, "a walk");
    TEST_ASSERT(p0 == own, "control: the walk's slot is charged to the walker");
    TEST_EXPECT_EQ((u64)pk, (u64)-1ll, "parked, nothing to clunk");
    TEST_ASSERT(p1 == NULL, "the park drops the charge");
    TEST_ASSERT(tk == (s64)f && gone == -1, "taken");
    TEST_ASSERT(p2 == own, "the take charges the Proc it is re-issued to");
    TEST_EXPECT_EQ(parked, 0ull, "no longer parked");
    TEST_ASSERT(tk2 == -1 && gone2 == -1, "a second take finds nothing");
}

// A slot held for a later walk is charged and counted like that walk's, and is
// given back whole; the walk that uses it is refused for no want of room.
void test_9p_client_walk_hold(void) {
    int up = full_fid_up();
    struct p9_client *c = fx_client();
    struct p9_session *s = &c->session;
    struct Thread *t = current_thread();
    struct FidPayer *own = t && t->proc ? proc_fid_payer(t->proc) : NULL;
    u32 n0 = own ? __atomic_load_n(&own->refs, __ATOMIC_RELAXED) : 0;
    struct p9_walk_hold h = { .fid = P9_NOFID };
    int hrc = up == 0 ? p9_client_walk_hold(c, &h) : -1;
    u32 held = h.fid;
    u64 res1 = (u64)p9_session_n_held_slots(s);
    u32 n1 = own ? __atomic_load_n(&own->refs, __ATOMIC_RELAXED) : 0;
    if (up == 0) p9_client_walk_unhold(c, &h);
    u32 after = h.fid;
    u64 res2 = (u64)p9_session_n_held_slots(s);
    u32 n2 = own ? __atomic_load_n(&own->refs, __ATOMIC_RELAXED) : 0;

    int hrc2 = up == 0 ? p9_client_walk_hold(c, &h) : -1;
    const u8 nm[] = {'h'};
    const u8 *names[1] = { nm };
    size_t lens[1] = { sizeof(nm) };
    struct p9_qid q;
    u16 nw = 0;
    u32 held2 = h.fid, f = P9_NOFID;
    // Its source is bound to nothing, so this walk is never built.
    int brc = hrc2 == 0 ? p9_client_walk_held(c, &h, P9_SESSION_FIDS_MAX - 1u, &f, 1, names, lens, &nw, &q) : 0;
    u32 unsent = h.fid;
    u64 res4 = (u64)p9_session_n_held_slots(s);
    u32 n4 = own ? __atomic_load_n(&own->refs, __ATOMIC_RELAXED) : 0;
    int hrc3 = hrc2 == 0 ? p9_client_walk_hold(c, &h) : -1;
    u32 held3 = h.fid;
    int wrc = hrc3 == 0 ? p9_client_walk_held(c, &h, 0, &f, 1, names, lens, &nw, &q) : -1;
    u32 spent = h.fid;
    if (up == 0) p9_client_walk_unhold(c, &h);       // of a hold the walk used up
    bool bound = wrc == 0 && p9_session_fid_bound(s, f);
    bool share = false;
    void *payer = wrc == 0 ? p9_session_fid_payer_for_test(s, f, &share) : NULL;
    u64 res3 = (u64)p9_session_n_reserved_slots(s) + (u64)p9_session_n_held_slots(s);
    full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_ASSERT(own != NULL, "premise: the test's Proc has a payer");
    TEST_ASSERT(hrc == 0 && held != P9_NOFID, "held");
    TEST_EXPECT_EQ(res1, 1ull, "one slot");
    TEST_EXPECT_EQ((u64)n1, (u64)n0 + 1ull, "and charged to the caller");
    TEST_ASSERT(after == P9_NOFID && res2 == 0, "given back: nothing held");
    TEST_EXPECT_EQ((u64)n2, (u64)n0, "and nothing charged");
    TEST_ASSERT(hrc2 == 0 && held2 != P9_NOFID && brc != 0, "premise: a walk into a second hold is never built");
    TEST_ASSERT(unsent == P9_NOFID && res4 == 0, "it ends the hold all the same");
    TEST_EXPECT_EQ((u64)n4, (u64)n0, "and its charge");
    TEST_ASSERT(hrc3 == 0 && wrc == 0 && nw == 1, "a walk into a third hold");
    TEST_ASSERT(f == held3 && bound, "binds the number held");
    TEST_ASSERT(payer == own, "still charged to the caller");
    TEST_ASSERT(spent == P9_NOFID && res3 == 0, "and the hold is used up");
}

// fw_bounded, with a step while the walker waits: once it parks for progress,
// another walk's reclaim pass is counted if `other_pass`, then the slot in `held`
// is given back, or with none `fid` is taken back from the closer. That step's
// signal is all that wakes the walker. *waited: it parked.
static bool fw_bounded_step(u32 fid, struct p9_walk_hold *held, bool other_pass,
                            bool *started, bool *quiet, bool *waited) {
    struct p9_client *c = fx_client();
    g_fw_rc = 0x7fffffff;
    g_fw_fid = P9_NOFID;
    *started = false;
    *quiet = false;
    *waited = false;
    if (g_fw.proc) return false;
    const u64 parks0 = c->send_parks;
    *started = test_dying_start(&g_fw, full_fid_walker, NULL, /*dead_now=*/false);
    *quiet = !*started;
    if (!*started) return false;
    TEST_YIELD_UNTIL_SOFT(c->send_parks != parks0 || test_dying_done(&g_fw));
    *waited = c->send_parks != parks0;
    if (*waited) {
        if (other_pass) {
            spin_lock(&c->lock);
            c->reclaim_gave = ++c->reclaims;
            spin_unlock(&c->lock);
        }
        if (held) p9_client_walk_unhold(c, held);
        else      p9_client_fid_unqueue(c, fid);
    }
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
    bool returned = test_dying_done(&g_fw);
    if (!returned) test_dying_kill(&g_fw);
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
    *quiet = test_dying_done(&g_fw);
    if (*quiet) test_dying_reap(&g_fw);
    return returned;
}

// A walk at its limit is refused while a peer holds the last slot for a walk to
// come: that peer may be stopped with its Tmkdir unanswered, and would hold every
// walk with it. One that waits for something else, here a fid queued to the closer,
// is woken when the hold is given back unused, and takes the slot.
void test_9p_client_walk_unhold_wakes_a_waiter(void) {
    int up = full_fid_up();
    u32 walked = up == 0 ? full_fid_fill(FULL_FID_USER - 1u) : 0;
    struct p9_client *c = fx_client();
    struct p9_session *s = &c->session;
    struct p9_walk_hold h = { .fid = P9_NOFID, .exempt = false };
    if (walked == FULL_FID_USER - 2u) {
        spin_lock(&c->lock);
        h.fid = p9_session_hold_slot(s, h.exempt);
        spin_unlock(&c->lock);
    }
    const u32 held = h.fid;
    bool started0 = false, quiet0 = true, waited0 = true;
    bool returned0 = held != P9_NOFID &&
                     fw_bounded_step(P9_NOFID, &h, false, &started0, &quiet0, &waited0);
    int rc0 = returned0 ? g_fw_rc : 0x7fffffff;

    int qrc = rc0 == -P9_E_NFILE ? p9_client_fid_queue(c, g_ff_fid[0], /*exempt=*/false) : -1;
    enum p9_slot_room room = qrc == 0 ? p9_session_fid_room(s, false) : P9_SLOT_FREE;
    bool started = false, quiet = true, waited = false;
    bool returned = room == P9_SLOT_STAGED && quiet0 &&
                    fw_bounded_step(P9_NOFID, &h, false, &started, &quiet, &waited);
    int rc = returned ? g_fw_rc : 0x7fffffff;
    u32 got = g_fw_fid;
    if (qrc == 0) p9_client_fid_unqueue(c, g_ff_fid[0]);
    if (quiet0 && quiet) full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_ASSERT(held != P9_NOFID, "premise: the last slot below the boundary is held");
    TEST_ASSERT(started0 && returned0 && !waited0, "a walk beside the hold does not wait");
    TEST_EXPECT_EQ((u64)(s64)rc0, (u64)(s64)-P9_E_NFILE, "it is refused");
    TEST_EXPECT_EQ((u64)room, (u64)P9_SLOT_STAGED, "premise: with a fid queued to the closer a walk is to wait");
    TEST_ASSERT(started && waited, "the walk waits");
    TEST_ASSERT(returned, "and returns once the hold is given back");
    TEST_EXPECT_EQ((u64)(s64)rc, 0ull, "with a fid");
    TEST_EXPECT_EQ((u64)got, (u64)held, "in the slot that was held");
}

// Two walkers at the boundary, the second asking while the first one's reclaim pass
// runs. The pass sends one Tclunk early if it is asked to, gives `give` fids back
// once the test lets it end, and says `g_jn_lost` more, whose slots went to others.
// Any later pass gives back nothing.
static u32 g_jn_calls, g_jn_give, g_jn_lost;
static bool g_jn_early, g_jn_go;
static int g_jn_rc;
static int joined_reclaim(void *arg, bool exempt) {
    struct p9_client *c = (struct p9_client *)arg;
    if (__atomic_add_fetch(&g_jn_calls, 1u, __ATOMIC_ACQ_REL) != 1) return 0;
    int n = 0;
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_jn_early, __ATOMIC_ACQUIRE) ||
                          __atomic_load_n(&g_jn_go, __ATOMIC_ACQUIRE));
    if (__atomic_load_n(&g_jn_early, __ATOMIC_ACQUIRE) &&
        p9_client_clunk_async_for(c, g_ff_fid[2], exempt) == 0) n++;
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_jn_go, __ATOMIC_ACQUIRE));
    for (u32 i = 0; i < g_jn_give; i++)
        if (p9_client_clunk_async_for(c, g_ff_fid[i], exempt) == 0) n++;
    return n + (int)g_jn_lost;
}
static void joined_walker(void *arg) {
    (void)arg;
    const u8 nm[] = {'j'};
    struct p9_qid q;
    u32 f = P9_NOFID;
    __atomic_store_n(&g_jn_rc, p9_client_walk_one(fx_client(), 0, &f, nm, sizeof(nm), &q), __ATOMIC_RELEASE);
}

// What happens while the second walk waits: nothing, a Tclunk of the pass, the
// walk's death, or the pass it found ending and another walk's beginning. JN_LOST:
// nothing, and the pass gave back a fid whose slot another walk has taken.
enum jn_step { JN_NOTHING, JN_CLUNK, JN_KILL, JN_NEXT, JN_LOST };
struct jn_leg {
    int  up, rc1, rc2;
    u32  walked, calls_mid, calls;
    bool mid, waited, early, done1, done2;
};
static void joined_leg(struct jn_leg *l, u32 give, enum jn_step step) {
    l->up = -1; l->rc1 = l->rc2 = 0x7fffffff;
    l->walked = 0; l->calls_mid = l->calls = 99;
    l->mid = l->waited = l->early = l->done1 = l->done2 = false;
    if (g_jn.proc || g_fw.proc) return;              // an earlier leg's, still up
    l->up = full_fid_up();
    l->walked = l->up == 0 ? full_fid_fill(FULL_FID_USER) : 0;
    struct p9_client *c = fx_client();
    if (l->up == 0) p9_client_set_reclaim(c, joined_reclaim, c);
    g_jn_calls = 0; g_jn_give = give; g_jn_lost = step == JN_LOST; g_jn_early = g_jn_go = false; g_jn_rc = 0x7fffffff;
    g_fw_rc = 0x7fffffff; g_fw_fid = P9_NOFID;
    bool s1 = l->walked == FULL_FID_USER - 1 &&
              test_dying_start(&g_jn, joined_walker, NULL, /*dead_now=*/false);
    if (s1) TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_jn_calls, __ATOMIC_ACQUIRE) != 0);
    l->mid = s1 && __atomic_load_n(&g_jn_calls, __ATOMIC_ACQUIRE) == 1 && !test_dying_done(&g_jn);
    const u64 parks0 = c->send_parks;
    bool s2 = l->mid && test_dying_start(&g_fw, full_fid_walker, NULL, /*dead_now=*/false);
    if (s2) TEST_YIELD_UNTIL_SOFT(c->send_parks != parks0 || test_dying_done(&g_fw));
    l->waited = s2 && c->send_parks != parks0 && !test_dying_done(&g_fw);
    l->calls_mid = __atomic_load_n(&g_jn_calls, __ATOMIC_ACQUIRE);
    if (l->waited && step == JN_NEXT) {
        spin_lock(&c->lock);
        c->reclaims++;
        spin_unlock(&c->lock);
    }
    if (l->waited && step == JN_CLUNK) __atomic_store_n(&g_jn_early, true, __ATOMIC_RELEASE);
    if (l->waited && step == JN_KILL)  test_dying_kill(&g_fw);
    if (l->waited && (step == JN_CLUNK || step == JN_KILL)) {
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
        l->early = test_dying_done(&g_fw) && !test_dying_done(&g_jn);
    }
    __atomic_store_n(&g_jn_go, true, __ATOMIC_RELEASE);
    if (s1) TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_jn));
    if (s2) TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
    l->done1 = s1 && test_dying_done(&g_jn);
    l->done2 = s2 && test_dying_done(&g_fw);
    if (s1 && !l->done1) test_dying_kill(&g_jn);
    if (s2 && !l->done2) test_dying_kill(&g_fw);
    if (s1) TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_jn));
    if (s2) TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
    if (s1 && test_dying_done(&g_jn)) test_dying_reap(&g_jn);
    if (s2 && test_dying_done(&g_fw)) test_dying_reap(&g_fw);
    if (l->done1) l->rc1 = g_jn_rc;
    if (l->done2) l->rc2 = g_fw_rc;
    l->calls = g_jn_calls;
    if (!g_jn.proc && !g_fw.proc) full_fid_down(l->up);
}

// A walk that finds nothing to wait for while another walk's reclaim pass runs is
// not refused before a pass begun since it asked has ended (part 7). What a pass
// has let go is in no count until its Tclunks are built, so a refusal beside a
// running pass could stand next to fids that are on their way out; and the pass it
// found running may have looked before the walk asked, so that one ending earns
// the walk one of its own, while another walk's begun in the meantime serves.
// Meanwhile it waits as any walk on a full table does: a Rclunk of the pass's
// first Tclunk gives it a slot with the pass still running, and its death ends it.
void test_9p_client_reclaim_under_way_is_waited_for(void) {
    static struct jn_leg l[6];
    joined_leg(&l[0], 2, JN_NOTHING);
    joined_leg(&l[1], 0, JN_NOTHING);
    joined_leg(&l[2], 0, JN_CLUNK);
    joined_leg(&l[3], 0, JN_KILL);
    joined_leg(&l[4], 0, JN_NEXT);
    joined_leg(&l[5], 0, JN_LOST);
    for (u32 i = 0; i < 6; i++) {
        TEST_EXPECT_EQ((u64)(s64)l[i].up, 0ull, "mq client up + handshake");
        TEST_EXPECT_EQ((u64)l[i].walked, (u64)(FULL_FID_USER - 1), "the table filled to the reserve boundary");
        TEST_ASSERT(l[i].mid, "premise: the first walk's pass is under way");
        TEST_ASSERT(l[i].waited, "the second walk waits");
        TEST_EXPECT_EQ((u64)l[i].calls_mid, 1ull, "and runs no pass beside the first one's");
        TEST_ASSERT(l[i].done1, "the first walk returns");
        TEST_ASSERT(l[i].done2, "and the second");
    }
    TEST_ASSERT(l[0].rc1 == 0 && l[0].rc2 == 0, "a pass that gave two fids back finds both walks a slot");
    TEST_ASSERT(l[1].rc1 == -P9_E_NFILE && l[1].rc2 == -P9_E_NFILE, "one that gave nothing back refuses both");
    TEST_EXPECT_EQ((u64)l[1].calls, 2ull, "the second after a pass of its own: the first began before it asked");
    TEST_ASSERT(l[2].early, "the pass's first Tclunk ends the second walk's wait, the pass still running");
    TEST_ASSERT(l[2].rc2 == 0 && l[2].rc1 == -P9_E_NFILE, "with the one slot it freed");
    TEST_EXPECT_EQ((u64)l[2].calls, 1ull, "and no pass more");
    TEST_ASSERT(l[3].early, "a kill ends the wait, the pass still running");
    TEST_EXPECT_EQ((u64)(s64)l[3].rc2, (u64)(s64)-P9_E_IO, "the dead walk answers -EIO");
    TEST_ASSERT(l[4].rc1 == -P9_E_NFILE && l[4].rc2 == -P9_E_NFILE, "a pass begun since it asked refuses the second walk");
    TEST_EXPECT_EQ((u64)l[4].calls, 1ull, "with none of its own");
    TEST_ASSERT(l[5].rc1 == -P9_E_NFILE && l[5].rc2 == -P9_E_NFILE, "a pass whose slot went to another refuses both");
    TEST_EXPECT_EQ((u64)l[5].calls, 2ull, "the second after one of its own: what an earlier pass gave back does not count for it");
}

static int g_dr_n;
static void dying_reclaim(void *arg) {
    (void)arg;
    g_dr_n = dev9p_reclaim(fx_client(), NULL, /*exempt=*/false);
}

// A fid that leaves the table for its Tclunk is waited for by a walk at its limit.
// One whose Tclunk was never sent, with no closer to take it, is waited for no
// more: a dying caller's, on this bare client.
void test_9p_client_unsent_clunk_is_not_waited_for(void) {
    int up = full_fid_up();
    struct p9_client *c = fx_client();
    struct p9_session *s = &c->session;
    const u8 nm[] = {'u'};
    struct p9_qid q;
    u32 f = P9_NOFID;
    int wrc = up == 0 ? p9_client_walk_one(c, 0, &f, nm, sizeof(nm), &q) : -1;
    s64 pk = wrc == 0 ? p9_client_dirfid_put(c, 0xD400, f, /*epoch=*/0) : 0x7fff;
    if (up == 0) c->spoor_devno = ~0ull;   // a devno no Spoor carries: no image is this session's
    struct p9_closer_stats st0, st1;
    p9_closer_stats(&st0);
    g_dr_n = -1;
    p9_clunk_refused_quiet_for_test(true);
    bool started = pk == -1 && !g_fw.proc &&
                   test_dying_start(&g_fw, dying_reclaim, NULL, /*dead_now=*/true);
    bool done = !started;
    if (started) {
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_fw));
        done = test_dying_done(&g_fw);
        if (done) test_dying_reap(&g_fw);
    }
    p9_clunk_refused_quiet_for_test(false);
    p9_closer_stats(&st1);
    u64 parked = (u64)p9_session_n_parked_fids(s);
    u64 queued = (u64)p9_session_n_queued_fids(s, false);
    bool bound = wrc == 0 && p9_session_fid_bound(s, f);
    if (done) full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_EXPECT_EQ((u64)pk, (u64)-1ll, "premise: a fid parked");
    TEST_ASSERT(started && done, "a dying thread's reclaim runs and ends");
    TEST_EXPECT_EQ((u64)(s64)g_dr_n, 1ull, "it takes the fid out of the table");
    TEST_EXPECT_EQ(parked, 0ull, "parked no more");
    TEST_EXPECT_EQ(st1.live_refusals - st0.live_refusals, 1ull, "its Tclunk could not be sent");
    TEST_ASSERT(bound, "so the fid is still bound");
    TEST_EXPECT_EQ(queued, 0ull, "and no walk waits for it");
}

// A reclaim whose first pass hands a parked fid to the closer, as a close of a
// user's Proc does, and reports g_rq_report fids given back; later passes give
// back nothing. The hand-over leaves the walk a wait: the closer's push.
static u32 g_rq_calls;
static u32 g_rq_fid = P9_NOFID;
static int g_rq_report;
static int g_rq_qrc;
static int test_reclaim_to_closer(void *arg, bool exempt) {
    (void)exempt;
    if (g_rq_calls++ != 0) return 0;
    g_rq_qrc = p9_client_fid_queue((struct p9_client *)arg, g_rq_fid, /*exempt=*/false);
    return g_rq_qrc == 0 ? g_rq_report : 0;
}

// At the reserve boundary a walk takes one reclaim pass while it waits, its own
// or another walk's: a pass gives back the same fids, and a walk insisting on its
// own could lose that race forever (part 6). Each leg: the boundary full, fid x
// parked, the walk's first pass hands x to the closer, the walk waits for the
// push, the closer gives x up and the walk wakes to a table with nothing owed.
// The control, one variable away: a pass that gave nothing back is no pass, and
// after the wait the walk passes again.
void test_9p_client_full_fid_reclaim_one_pass_at_boundary(void) {
    int up = full_fid_up();
    u32 walked = up == 0 ? full_fid_fill(FULL_FID_USER) : 0;
    struct p9_client *c = fx_client();
    const u32 x = g_ff_fid[0];
    if (up == 0) p9_client_set_reclaim(c, test_reclaim_to_closer, c);
    const int  report[3] = { 0, 1, 0 };
    const bool other[3]  = { false, false, true };
    int  pk[3], rc[3], qrc[3];
    bool started[3], waited[3], returned[3];
    u32  calls[3];
    u64  passes[3];
    bool quiet = true;
    for (u32 i = 0; i < 3; i++) {
        pk[i] = 0x7fff; rc[i] = 0x7fffffff; qrc[i] = 0x7fff;
        started[i] = waited[i] = returned[i] = false;
        calls[i] = 0; passes[i] = 0;
        if (!quiet || walked != FULL_FID_USER - 1) continue;
        pk[i] = park_mark(c, x);
        g_rq_calls = 0; g_rq_fid = x; g_rq_report = report[i]; g_rq_qrc = 0x7fff;
        const u64 p0 = c->reclaims;
        bool q = true;
        returned[i] = pk[i] == 0 && fw_bounded_step(x, NULL, other[i], &started[i], &q, &waited[i]);
        quiet = q;
        rc[i] = returned[i] ? g_fw_rc : 0x7fffffff;
        calls[i] = g_rq_calls;
        qrc[i] = g_rq_qrc;
        passes[i] = c->reclaim_gave > p0;
    }
    u64 queued = (u64)p9_session_n_queued_fids(&c->session, false);
    bool live = up == 0 && !c->dead;
    if (quiet) full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_EXPECT_EQ((u64)walked, (u64)(FULL_FID_USER - 1), "the table filled to the reserve boundary");
    TEST_EXPECT_EQ((u64)(s64)pk[0], 0ull, "leg 1: x parked");
    TEST_EXPECT_EQ((u64)(s64)qrc[0], 0ull, "leg 1: the first pass hands x to the closer");
    TEST_ASSERT(started[0] && waited[0], "leg 1: the walk waits for the closer's push");
    TEST_ASSERT(returned[0], "leg 1: the walk returns once the closer gives x up");
    TEST_EXPECT_EQ((u64)(s64)rc[0], (u64)(s64)-P9_E_NFILE, "leg 1: refused, nothing owed");
    TEST_EXPECT_EQ((u64)calls[0], 2ull,
        "control: a pass that gave nothing back is no pass: after the wait the walk passes again");
    TEST_EXPECT_EQ(passes[0], 0ull, "leg 1: no pass counted");
    TEST_EXPECT_EQ((u64)(s64)pk[1], 0ull, "leg 2: x parked again");
    TEST_EXPECT_EQ((u64)(s64)qrc[1], 0ull, "leg 2: the first pass hands x to the closer");
    TEST_ASSERT(started[1] && waited[1], "leg 2: the walk waits for the closer's push");
    TEST_ASSERT(returned[1], "leg 2: the walk returns");
    TEST_EXPECT_EQ((u64)(s64)rc[1], (u64)(s64)-P9_E_NFILE, "leg 2: refused, nothing owed");
    TEST_EXPECT_EQ((u64)calls[1], 1ull,
        "a pass that gave a fid back is the boundary's one: after the wait, no second");
    TEST_EXPECT_EQ(passes[1], 1ull, "leg 2: its pass counted");
    TEST_EXPECT_EQ((u64)(s64)pk[2], 0ull, "leg 3: x parked again");
    TEST_ASSERT(started[2] && waited[2], "leg 3: the walk waits for the closer's push");
    TEST_ASSERT(returned[2], "leg 3: the walk returns");
    TEST_EXPECT_EQ((u64)(s64)rc[2], (u64)(s64)-P9_E_NFILE, "leg 3: refused, nothing owed");
    TEST_EXPECT_EQ((u64)calls[2], 1ull,
        "another walk's pass while it waited is the boundary's one too: no second");
    TEST_EXPECT_EQ(passes[2], 1ull, "leg 3: only the other walk's pass counted");
    TEST_EXPECT_EQ(queued, 0ull, "x is the closer's no more");
    TEST_ASSERT(live, "the session lives");
}

// A reclaim that gives back nothing, unless a fid was parked while its first pass
// ran: its second pass gives that one back. g_rn_give is a backstop for a walk
// that repeats a pass without waiting: from the third pass it gives that fid
// back, so such a loop ends in a bound slot instead of the budget's kill.
static u32 g_rn_calls;
static u32 g_rn_park = P9_NOFID;
static u32 g_rn_give = P9_NOFID;
static int g_rn_pk;
static int test_reclaim_nothing_new(void *arg, bool exempt) {
    struct p9_client *c = (struct p9_client *)arg;
    u32 call = ++g_rn_calls;
    if (call == 1) {
        if (g_rn_park != P9_NOFID) {
            g_rn_pk = park_mark(c, g_rn_park);
        }
        return 0;
    }
    u32 f = P9_NOFID;
    if (call == 2) f = g_rn_park;
    else { f = g_rn_give; g_rn_give = P9_NOFID; }
    if (f == P9_NOFID) return 0;
    return p9_client_clunk_async_for(c, f, exempt) == 0 ? 1 : 0;
}

// A pass that gave nothing back is not repeated until the walk has waited or a
// fid was parked since: at the boundary with nothing owed and nothing parked
// the walk passes once and is refused. The control, one variable away: a fid
// parked while that pass ran earns a second, which gives it back, and the walk
// reads its Rclunk and gets a slot.
void test_9p_client_full_fid_reclaim_no_repeat(void) {
    int up = full_fid_up();
    u32 walked = up == 0 ? full_fid_fill(FULL_FID_USER) : 0;
    struct p9_client *c = fx_client();
    struct p9_session *s = &c->session;
    bool full = walked == FULL_FID_USER - 1;
    if (up == 0) p9_client_set_reclaim(c, test_reclaim_nothing_new, c);
    enum p9_slot_room room0 = full ? p9_session_slot_room(s, false) : P9_SLOT_FREE;

    g_rn_calls = 0; g_rn_park = P9_NOFID; g_rn_give = g_ff_fid[2];
    bool started = false, quiet = true;
    bool returned = room0 == P9_SLOT_FULL && fw_bounded(full_fid_walker, &started, &quiet);
    int rc = returned ? g_fw_rc : 0x7fffffff;
    u32 calls = g_rn_calls;

    g_rn_calls = 0; g_rn_park = g_ff_fid[1]; g_rn_give = P9_NOFID; g_rn_pk = 0x7fff;
    enum p9_slot_room room1 = quiet && full ? p9_session_slot_room(s, false) : P9_SLOT_FREE;
    bool started1 = false, quiet1 = true;
    bool returned1 = room1 == P9_SLOT_FULL && fw_bounded(full_fid_walker, &started1, &quiet1);
    int rc1 = returned1 ? g_fw_rc : 0x7fffffff;
    bool bound1 = rc1 == 0 && g_fw_fid != P9_NOFID && p9_session_fid_bound(s, g_fw_fid);
    u32 calls1 = g_rn_calls;
    u64 left = (u64)p9_session_n_parked_fids(s);
    bool live = up == 0 && !c->dead;
    if (quiet && quiet1) full_fid_down(up);

    TEST_EXPECT_EQ((u64)(s64)up, 0ull, "mq client up + handshake");
    TEST_ASSERT(full, "the table filled to the reserve boundary");
    TEST_EXPECT_EQ((u64)room0, (u64)P9_SLOT_FULL, "premise: nothing owed, nothing parked");
    TEST_ASSERT(started && returned, "the walk returns");
    TEST_EXPECT_EQ((u64)(s64)rc, (u64)(s64)-P9_E_NFILE,
        "a pass that gave nothing back, no park since: refused, not passed again");
    TEST_EXPECT_EQ((u64)calls, 1ull, "one pass");
    TEST_EXPECT_EQ((u64)room1, (u64)P9_SLOT_FULL, "control premise: the boundary full again");
    TEST_ASSERT(started1 && returned1, "control: the walk returns");
    TEST_EXPECT_EQ((u64)(s64)g_rn_pk, 0ull, "control: a fid parked while the first pass ran");
    TEST_EXPECT_EQ((u64)(s64)rc1, 0ull,
        "control: the park earns a second pass, which gives it back, and the walk gets a slot");
    TEST_EXPECT_EQ((u64)calls1, 2ull, "control: two passes");
    TEST_ASSERT(bound1, "control: the slot it took is bound");
    TEST_EXPECT_EQ(left, 0ull, "nothing left parked");
    TEST_ASSERT(live, "the session lives");
}

// =============================================================================
// Who leaves the reader's role, or is named for it and leaves, tells who waits. Nobody
// else would: with no reader there is no frame, and a frame is what ends the others' waits.
// =============================================================================

// The departing reader names an op whose thread a death, a stop or a note has just taken out
// of its wait: that thread is awake, holds no lock and has not looked at the role yet.
static struct { u32 times; int named; bool die; } g_late;
static void late_name(struct p9_client *c) {
    if (__atomic_fetch_add(&g_late.times, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    p9_client_handoff_reader(c);
    g_late.named = dy_designated_tag();
    if (g_late.die) test_dying_kill(&g_dy);
}

enum late_way { LATE_DIES, LATE_STOPS, LATE_NOTED, LATE_WAYS };
struct late_seen {
    bool both, stopped, x_killed, d_killed, dead;
    int  d_tag, named, x_rc, d_rc;
    u32  times;
    u64  left;
};
static struct late_seen late_leg(enum late_way way) {
    struct late_seen r = { .d_tag = -1, .named = -1 };
    u32 fid[2] = { P9_NOFID, P9_NOFID };
    if (dy_client_open() != 0) return r;
    if (dy_bind(&fid[0]) + dy_bind(&fid[1]) != 2u) { dy_client_close(); return r; }
    g_late.times = 0;
    g_late.named = -1;
    g_late.die   = way == LATE_NOTED;     // so that it does not read for its Rflush itself
    dy_hold_reader(true);
    const bool d = dy_launch(DY_READ, fid[0], /*dying=*/false, /*noted=*/way == LATE_NOTED);
    TEST_YIELD_UNTIL_SOFT(!d || (test_dying_parked(&g_dy) && rec_count(P9_TREAD) == 1u));
    r.d_tag = dy_registered_tag_above(-1);
    const bool x = d && dyx_start(fid[1]);
    TEST_YIELD_UNTIL_SOFT(!x || (test_dying_parked(&g_dyx) && rec_count(P9_TREAD) == 2u));
    r.both = x && test_dying_parked(&g_dy) && test_dying_parked(&g_dyx) &&
             !test_dying_done(&g_dy) && !test_dying_done(&g_dyx);
    fx_client()->left_wait_for_test = late_name;
    dy_hold_reader(false);
    if (r.both) {
        if (way == LATE_DIES)       test_dying_kill(&g_dy);
        else if (way == LATE_STOPS) dy_stop(&g_dy, /*job=*/false);
        else                        dy_post_child_exit(g_dy.proc);
    }
    if (x) dy_finish_of(&g_dyx, &r.x_killed);
    r.x_rc = g_dyxop.rc;
    if (way == LATE_STOPS && r.both) {
        TEST_YIELD_UNTIL_SOFT(dy_stop_parked(&g_dy) || test_dying_done(&g_dy));
        r.stopped = dy_stop_parked(&g_dy);
        dy_resume(&g_dy, /*job=*/false);
    }
    if (d) dy_finish(&r.d_killed);
    r.d_rc  = g_dyop.rc;
    r.named = g_late.named;
    r.times = g_late.times;
    while (p9_client_reader_pump_ready(fx_client()) == P9_PUMP_PROGRESS) { }
    r.dead = fx_client()->dead;
    r.left = p9_session_inflight(&fx_client()->session);
    dy_client_close();
    return r;
}

void test_9p_client_a_named_reader_that_leaves_names_another(void) {
    static const char *const why[LATE_WAYS] = {
        "the one that dies names the next, which reads its own reply",
        "the one that is stopped names the next, which reads its own reply meanwhile",
        "the one that takes a note names the next, which reads its own reply",
    };
    for (u32 i = 0; i < LATE_WAYS; i++) {
        struct late_seen r = late_leg((enum late_way)i);
        TEST_ASSERT(r.both, "premise: both ops wait behind the held reader");
        TEST_ASSERT(r.times != 0u, "premise: one of them left its wait");
        TEST_ASSERT(r.d_tag >= 0 && r.named == r.d_tag, "premise: and was named for the role as it left");
        TEST_ASSERT(!r.x_killed && r.x_rc == 5, why[i]);
        TEST_EXPECT_EQ((u64)r.times, 1ull, "and only one of them left");
        TEST_ASSERT(r.stopped == (i == LATE_STOPS), "premise: only the stopped one is parked for a stop");
        TEST_ASSERT(!r.d_killed, "the one that left has ended by itself");
        TEST_EXPECT_EQ((u64)(s64)r.d_rc, i == LATE_STOPS ? 5ull : (u64)(s64)-P9_E_IO,
                       "with its reply when it goes on, and with none when it dies");
        TEST_ASSERT(!r.dead, "the session stays live");
        TEST_EXPECT_EQ(r.left, 0ull, "every tag freed");
    }
}

// The mq's recv answers an empty queue with an EOF. This one waits, as a connection's does:
// a thread can have the role with nothing to read yet.
static u32 g_mq_recv_waits;
static int mq_reply_is_there(void *arg) { return ((struct poll_waiter *)arg)->ready; }
static int mq_recv_waits(void *ctx, u8 *dst, size_t cap) {
    const struct p9_transport_ops *ops = &fx_client()->transport.ops;
    for (;;) {
        int n = ops->recv_now(ctx, dst, cap);
        if (n != P9_TRANSPORT_EAGAIN) return n;
        struct Rendez      r;
        struct poll_waiter pw;
        rendez_init(&r);
        poll_waiter_init(&pw, &r);
        int ts = TSLEEP_AWOKEN;
        if (!ops->recv_ready(ctx, &pw)) {
            __atomic_fetch_add(&g_mq_recv_waits, 1u, __ATOMIC_ACQ_REL);
            ts = tsleep(&r, mq_reply_is_there, &pw, 0);
        }
        poll_waiter_list_unregister(&pw);
        if (ts != TSLEEP_AWOKEN) return -1;
    }
}

// The server answers a Tread it has kept, with five bytes.
static void dy_inject_rread(int tag) {
    const u8 f[16] = { 16, 0, 0, 0, (u8)P9_RREAD, (u8)tag, (u8)((u32)tag >> 8), 5, 0, 0, 0,
                       'l', 'a', 't', 'e', '!' };
    dy_inject(f, sizeof f);
}

// The holder has the role and no frame: an op in its recv, or, with `pump`, a sender that
// wants a tag and reads for it. Beside it waits an op whose reply the server keeps, or, with
// `sender`, one that wants a tag too. The holder is killed.
struct leaves_leg { bool pump, sender; };
struct leaves_seen { bool ready, left, took, h_killed, x_killed, dead; int h_rc, x_rc; };
static struct leaves_seen leaves_run(struct leaves_leg leg) {
    struct leaves_seen r = { .h_rc = 0 };
    u32 fid[2] = { P9_NOFID, P9_NOFID };
    u16 tags[TP_POOL];
    u32 filled = 0;
    if (dy_client_open() != 0) return r;
    if (dy_bind(&fid[0]) + dy_bind(&fid[1]) != 2u) { dy_client_close(); return r; }
    struct p9_client *c = fx_client();
    g_mq_recv_waits = 0;
    c->transport.ops.recv = mq_recv_waits;
    g_rec_hold = P9_TREAD;
    bool x = false;
    if (!leg.sender) {
        dy_hold_reader(true);
        x = dyx_start(fid[1]);
        TEST_YIELD_UNTIL_SOFT(!x || (test_dying_parked(&g_dyx) && rec_count(P9_TREAD) == 1u));
        dy_hold_reader(false);
    }
    if (leg.pump) filled = dy_fill_pool(leg.sender ? TP_POOL : TP_POOL - 1u, tags);
    const bool h = dy_start(DY_READ, fid[0], /*dying=*/false);
    TEST_YIELD_UNTIL_SOFT(!h || test_dying_done(&g_dy) ||
                          (test_dying_parked(&g_dy) && c->reader_active &&
                           (leg.pump || __atomic_load_n(&g_mq_recv_waits, __ATOMIC_ACQUIRE) == 1u)));
    if (leg.sender) {
        if (!leg.pump) filled = dy_fill_pool(TP_POOL - 1u, tags);
        const u32 before = c->send_waiters;
        x = h && dyx_start(fid[1]);
        TEST_YIELD_UNTIL_SOFT(!x || test_dying_done(&g_dyx) ||
                              (test_dying_parked(&g_dyx) && c->send_waiters == before + 1u));
    }
    const u32 asked = (leg.pump ? 0u : 1u) + (leg.sender ? 0u : 1u);
    r.ready = h && x && test_dying_parked(&g_dy) && test_dying_parked(&g_dyx) && c->reader_active &&
              rec_count(P9_TREAD) == asked && c->send_waiters == (leg.pump ? 1u : 0u) + (leg.sender ? 1u : 0u);
    if (h) test_dying_kill(&g_dy);
    TEST_YIELD_UNTIL_SOFT(!h || test_dying_done(&g_dy));
    r.left = h && test_dying_done(&g_dy);
    // The role is free, and nothing has come: whoever has it now was told.
    TEST_YIELD_UNTIL_SOFT(!r.ready || (c->reader_active && test_dying_parked(&g_dyx)));
    r.took = r.ready && r.left && c->reader_active && !test_dying_done(&g_dyx);
    if (r.took && leg.sender) {
        dy_unfill_pool(filled, tags);
        filled = 0;
        struct p9_walk_hold hold;                       // held and given back, it signals
        if (p9_client_walk_hold(c, &hold) == 0) p9_client_walk_unhold(c, &hold);
        TEST_YIELD_UNTIL_SOFT(rec_count(P9_TREAD) == asked + 1u || test_dying_done(&g_dyx));
    }
    if (r.took) dy_inject_rread(leg.sender ? (int)g_rec_last_tag : dy_registered_tag_above(-1));
    if (x) dy_finish_of(&g_dyx, &r.x_killed);
    if (h) dy_finish(&r.h_killed);
    r.h_rc = g_dyop.rc;
    r.x_rc = g_dyxop.rc;
    r.dead = c->dead;
    dy_unfill_pool(filled, tags);
    dy_client_close();
    return r;
}

void test_9p_client_a_reader_that_leaves_tells_who_waits(void) {
    static const struct { struct leaves_leg leg; const char *why; } legs[4] = {
        { { .pump = false, .sender = false }, "an op's thread that dies in its recv names the next op" },
        { { .pump = false, .sender = true },  "and wakes a sender, which reads for itself" },
        { { .pump = true,  .sender = false }, "a sender that dies as it reads for a tag names the next op" },
        { { .pump = true,  .sender = true },  "and wakes another sender" },
    };
    for (u32 i = 0; i < 4u; i++) {
        struct leaves_seen r = leaves_run(legs[i].leg);
        TEST_ASSERT(r.ready, "premise: one holds the role with nothing to read, and one waits");
        TEST_ASSERT(r.left, "premise: the holder is killed and leaves");
        TEST_ASSERT(r.took, legs[i].why);
        TEST_ASSERT(!r.x_killed && r.x_rc == 5, "and reads its own reply when it comes");
        TEST_ASSERT(!r.h_killed && r.h_rc == -P9_E_IO, "the one that died answers -EIO");
        TEST_ASSERT(!r.dead, "the session stays live");
    }
}

// A waiter's pump (a ring's, a poll's) reads one frame and leaves: the async op's reply. An op
// that waited behind it is named, and a sender that wanted a tag takes the one the reply gave back.
void test_9p_client_a_pump_that_leaves_tells_who_waits(void) {
    for (u32 sender = 0; sender < 2u; sender++) {
        TEST_EXPECT_EQ(dy_client_open(), 0, "client over mq");
        struct p9_client *c = fx_client();
        u32 fid[2] = { P9_NOFID, P9_NOFID };
        TEST_EXPECT_EQ(dy_bind(&fid[0]) + dy_bind(&fid[1]), 2u, "walks bind two fids");
        g_pump_rpc.on_complete = pump_async_on_complete;
        g_pump_async_completed = false;
        const int sub = p9_client_submit_async(c, &g_pump_rpc, test_build_getattr, &fid[0]);
        u16 tags[TP_POOL];
        const u32 filled = sender ? dy_fill_pool(TP_POOL - 1u, tags) : 0u;
        dy_hold_reader(true);
        const bool x = dyx_start(fid[1]);
        TEST_YIELD_UNTIL_SOFT(!x || test_dying_done(&g_dyx) ||
                              (test_dying_parked(&g_dyx) &&
                               (sender ? c->send_waiters == 1u : rec_count(P9_TREAD) == 1u)));
        const bool waits = x && test_dying_parked(&g_dyx) && !test_dying_done(&g_dyx) &&
                           rec_count(P9_TREAD) == (sender ? 0u : 1u);
        dy_hold_reader(false);
        const int  pumped   = p9_client_reader_pump_ready(c);
        const bool answered = g_pump_async_completed;
        bool killed = false;
        if (x) dy_finish_of(&g_dyx, &killed);
        const int  rc   = g_dyxop.rc;
        const bool dead = c->dead;
        dy_unfill_pool(filled, tags);
        const u64 left = p9_session_inflight(&c->session);
        dy_client_close();
        TEST_EXPECT_EQ(sub, 0, "premise: an async op goes out");
        TEST_ASSERT(waits, "premise: a read waits, for its reply or for a tag");
        TEST_ASSERT(pumped == P9_PUMP_PROGRESS && answered, "premise: the pump reads the async op's reply");
        TEST_ASSERT(!killed && rc == 5, sender ? "the pump that left woke the sender, which had its tag"
                                               : "the pump that left named the op, which read its reply");
        TEST_ASSERT(!dead, "the session stays live");
        TEST_EXPECT_EQ(left, 0ull, "every tag freed");
    }
}

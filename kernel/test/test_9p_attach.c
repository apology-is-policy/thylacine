// p9_attach lifecycle tests (P5-attach-create).
//
// The kernel-internal machinery that the future attach_9p syscall
// handler will call. Verifies the create → root-Spoor → destroy
// lifecycle against a loopback transport.

#include "test.h"

#include <thylacine/9p_attach.h>
#include <thylacine/9p_client.h>
#include <thylacine/9p_transport.h>
#include <thylacine/9p_transport_loopback.h>
#include <thylacine/9p_wire.h>
#include <thylacine/caps.h>
#include <thylacine/dev.h>
#include <thylacine/dev9p.h>
#include <thylacine/errno.h>
#include <thylacine/proc.h>
#include <thylacine/spoor.h>
#include <thylacine/types.h>
#include <thylacine/devctl.h>

// File-scope storage for the loopback's response buffer. The attached
// struct heap-allocates everything else (client + recv_buf).
static struct p9_loopback g_loopback;
#define ATTACH_FRAME 4096u
static u8 *fx_loopback_resp(void) {
    static void *slot;
    return test_fixture(&slot, ATTACH_FRAME);
}

// Canonical responder — synthesizes valid Rmsgs for every op the
// attach + test sequence issues. Mirrors test_dev9p.c's responder.
static int attach_responder(void *ctx, const u8 *req, size_t req_len,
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
        resp[5] = 0xff; resp[6] = 0xff;
        resp[7] = 0; resp[8] = 0x20; resp[9] = 0; resp[10] = 0;     // msize=8192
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
        resp[12] = 1; for (int i = 1; i < 8; i++) resp[12 + i] = 0;
        return (int)total;
    }
    if (type == P9_TWALK) {
        if (req_len < P9_HDR_LEN + 4 + 4 + 2) return -1;
        u16 nwname = (u16)req[15] | ((u16)req[16] << 8);
        size_t body_len = 2 + (size_t)nwname * P9_QID_LEN;
        size_t total = P9_HDR_LEN + body_len;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = (u8)((total >> 8) & 0xff);
        resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RWALK;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = (u8)(nwname & 0xff); resp[8] = (u8)((nwname >> 8) & 0xff);
        for (u16 i = 0; i < nwname; i++) {
            size_t off = P9_HDR_LEN + 2 + (size_t)i * P9_QID_LEN;
            resp[off] = P9_QTFILE;
            for (int j = 0; j < 4; j++) resp[off + 1 + j] = 0;
            resp[off + 5] = (u8)(0x20 + i);
            for (int j = 1; j < 8; j++) resp[off + 5 + j] = 0;
        }
        return (int)total;
    }
    if (type == P9_TCLUNK) {
        if (resp_cap < P9_HDR_LEN) return -1;
        resp[0] = 7; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RCLUNK;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        return (int)P9_HDR_LEN;
    }
    if (type == P9_TLOPEN) {
        size_t total = P9_HDR_LEN + P9_QID_LEN + 4;
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RLOPEN;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = P9_QTFILE;
        for (int i = 0; i < 4; i++) resp[8 + i] = 0;
        resp[12] = 0x55; for (int i = 1; i < 8; i++) resp[12 + i] = 0;
        resp[20] = 0; resp[21] = 0x10; resp[22] = 0; resp[23] = 0;
        return (int)total;
    }
    if (type == P9_TREAD) {
        const u8 payload[] = {'a','t','t','a','c','h'};
        size_t total = P9_HDR_LEN + 4 + sizeof(payload);
        if (resp_cap < total) return -1;
        resp[0] = (u8)(total & 0xff); resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RREAD;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = (u8)sizeof(payload); resp[8] = 0; resp[9] = 0; resp[10] = 0;
        for (size_t i = 0; i < sizeof(payload); i++) resp[11 + i] = payload[i];
        return (int)total;
    }
    return -1;
}

// Responder that surfaces Rlerror for Tattach (Tversion succeeds first).
// Used to test handshake-failure cleanup. The ecode is *(u32 *)ctx, or 13
// (EACCES) when ctx is NULL.
static int handshake_fail_responder(void *ctx, const u8 *req, size_t req_len,
                                       u8 *resp, size_t resp_cap) {
    const u32 ecode = ctx ? *(const u32 *)ctx : 13u;
    if (req_len < P9_HDR_LEN) return -1;
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(req, req_len, &size, &type, &tag) < 0) return -1;
    if (type == P9_TVERSION) {
        // Use the canonical responder for Tversion.
        return attach_responder(ctx, req, req_len, resp, resp_cap);
    }
    if (type == P9_TATTACH) {
        size_t total = P9_HDR_LEN + 4;
        if (resp_cap < total) return -1;
        resp[0] = 11; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RLERROR;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7]  = (u8)(ecode & 0xff);
        resp[8]  = (u8)((ecode >> 8) & 0xff);
        resp[9]  = (u8)((ecode >> 16) & 0xff);
        resp[10] = (u8)((ecode >> 24) & 0xff);
        return (int)total;
    }
    return -1;
}

// Responder that surfaces Rlerror(ecode=0x80000000) for Tattach -- the
// server-controlled value for which `-(int)ecode` is signed-overflow UB
// (A-3c audit F1). map_error MUST bound the wire ecode before negating
// (-> -EIO), so it neither traps under -fsanitize=undefined nor wraps.
static int handshake_fail_overflow_responder(void *ctx, const u8 *req, size_t req_len,
                                               u8 *resp, size_t resp_cap) {
    (void)ctx;
    if (req_len < P9_HDR_LEN) return -1;
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(req, req_len, &size, &type, &tag) < 0) return -1;
    if (type == P9_TVERSION) {
        return attach_responder(ctx, req, req_len, resp, resp_cap);
    }
    if (type == P9_TATTACH) {
        size_t total = P9_HDR_LEN + 4;
        if (resp_cap < total) return -1;
        resp[0] = 11; resp[1] = 0; resp[2] = 0; resp[3] = 0;
        resp[4] = P9_RLERROR;
        resp[5] = (u8)(tag & 0xff); resp[6] = (u8)((tag >> 8) & 0xff);
        resp[7] = 0x00; resp[8] = 0x00; resp[9] = 0x00; resp[10] = 0x80;  // 0x80000000 LE
        return (int)total;
    }
    return -1;
}

// =============================================================================
// Tests.
// =============================================================================

void test_p9_attached_create_destroy(void) {
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(),
                                ATTACH_FRAME,
                                attach_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init");

    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    struct p9_attached *a = p9_attached_create(
        p9_loopback_ops_for(&g_loopback),
        /*recv_cap=*/4096,
        /*root_fid=*/0, /*msize=*/8192,
        uname, sizeof(uname), aname, sizeof(aname), 0, NULL);
    TEST_ASSERT(a != NULL,                       "attached created");
    TEST_ASSERT(p9_attached_is_open(a),          "session is OPEN");
    TEST_EXPECT_EQ((u64)a->root_fid, (u64)0,     "root_fid = 0");

    p9_attached_destroy(a);
    p9_loopback_destroy(&g_loopback);
}

void test_p9_attached_handshake_failure_returns_null(void) {
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(),
                                ATTACH_FRAME,
                                handshake_fail_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init (handshake_fail)");

    const u8 uname[] = {'r'};
    const u8 aname[] = {'/'};
    int aerr = 0;
    struct p9_attached *a = p9_attached_create(
        p9_loopback_ops_for(&g_loopback),
        4096, 0, 8192,
        uname, sizeof(uname), aname, sizeof(aname), 0, &aerr);
    TEST_ASSERT(a == NULL, "attached creation fails on Rattach Rlerror");
    // A-3c / M6: the responder's Tattach Rlerror(ecode=13, EACCES) must be
    // SURFACED, not collapsed -- this is exactly the per-user-stratumd
    // dataset-scope refusal the SYS_ATTACH_9P* handlers map to a userspace
    // EACCES via attach_err_to_ret. Pre-M6 the ecode was lost (bare NULL).
    TEST_EXPECT_EQ((s64)aerr, (s64)(-T_E_ACCES),
                   "handshake Rlerror ecode surfaces as -T_E_ACCES");
    // No leak — p9_attached_create cleaned up the half-built client +
    // buffers on the handshake failure. Verifiable indirectly:
    // subsequent attempts to allocate succeed.
    p9_loopback_destroy(&g_loopback);
}

// Only the kernel's handle gate answers EBADF (docs/ERRORS.md): a server's
// Tattach EBADF reaches SYS_ATTACH_9P, beside the caller's live srv fd, as
// -EIO. The control, one variable away, is handshake_failure_returns_null:
// the same responder's EACCES crosses as itself.
void test_p9_attached_handshake_rlerror_ebadf_reads_eio(void) {
    static u32 ecode = T_E_BADF;
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(),
                                ATTACH_FRAME,
                                handshake_fail_responder, &ecode);
    TEST_EXPECT_EQ(rc, 0, "loopback init (EBADF attach)");

    const u8 uname[] = {'r'};
    const u8 aname[] = {'/'};
    int aerr = 0;
    struct p9_attached *a = p9_attached_create(
        p9_loopback_ops_for(&g_loopback),
        4096, 0, 8192,
        uname, sizeof(uname), aname, sizeof(aname), 0, &aerr);
    TEST_ASSERT(a == NULL, "attach fails on the Tattach Rlerror");
    TEST_EXPECT_EQ((s64)aerr, (s64)(-P9_E_IO),
                   "a server's Tattach EBADF reads -EIO");
    p9_loopback_destroy(&g_loopback);
}

void test_p9_attached_handshake_rlerror_ecode_overflow_clamped(void) {
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(),
                                ATTACH_FRAME,
                                handshake_fail_overflow_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init (overflow ecode)");

    const u8 uname[] = {'r'};
    const u8 aname[] = {'/'};
    int aerr = 0;
    struct p9_attached *a = p9_attached_create(
        p9_loopback_ops_for(&g_loopback),
        4096, 0, 8192,
        uname, sizeof(uname), aname, sizeof(aname), 0, &aerr);
    TEST_ASSERT(a == NULL, "attach fails on Rlerror");
    // A-3c audit F1: a server-controlled ecode of 0x80000000 makes
    // `-(int)ecode` signed-overflow UB -- it TRAPS under -fsanitize=undefined
    // (a kernel halt reachable by any Rlerror on any op) and wraps to INT_MIN
    // on the plain build. map_error MUST bound the wire ecode before negating,
    // collapsing out-of-range values to -EIO. Pre-fix this assertion fails
    // (INT_MIN) on the default build and traps under UBSan.
    TEST_EXPECT_EQ((s64)aerr, (s64)(-P9_E_IO),
                   "out-of-range Rlerror ecode clamps to -EIO (no overflow UB)");
    p9_loopback_destroy(&g_loopback);
}

void test_p9_attached_root_spoor_walk_read(void) {
    p9_loopback_init(&g_loopback, fx_loopback_resp(), ATTACH_FRAME,
                       attach_responder, NULL);
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    struct p9_attached *a = p9_attached_create(
        p9_loopback_ops_for(&g_loopback), 4096, 0, 8192,
        uname, sizeof(uname), aname, sizeof(aname), 0, NULL);
    TEST_ASSERT(a != NULL, "attached created");

    // Get the root Spoor + walk + open + read end-to-end.
    struct Spoor *root = p9_attached_root_spoor(a);
    TEST_ASSERT(root != NULL,                    "root Spoor produced");
    TEST_EXPECT_EQ((u64)root->dc, (u64)DEV9P_DC, "root is dev9p-backed");

    struct Spoor *nc = spoor_clone(root);
    const char *name = "file";
    struct Walkqid *w = dev9p.walk(root, nc, &name, 1);
    TEST_ASSERT(w != NULL,                       "walk through attached succeeded");
    walkqid_free(w);

    struct Spoor *opened = dev9p.open(nc, 0);
    TEST_ASSERT(opened == nc,                    "open succeeded");

    u8 buf[64];
    long got = dev9p.read(nc, buf, 64, 0);
    TEST_EXPECT_EQ((u64)got, (u64)6,             "read returned 6 bytes (attach)");
    TEST_ASSERT(buf[0] == 'a' && buf[5] == 'h',  "payload bytes match");

    spoor_clunk(nc);
    spoor_clunk(root);
    p9_attached_destroy(a);
    p9_loopback_destroy(&g_loopback);
}

void test_p9_attached_query_helpers(void) {
    p9_loopback_init(&g_loopback, fx_loopback_resp(), ATTACH_FRAME,
                       attach_responder, NULL);
    const u8 uname[] = {'r'};
    const u8 aname[] = {'/'};
    struct p9_attached *a = p9_attached_create(
        p9_loopback_ops_for(&g_loopback), 4096, 0, 8192,
        uname, sizeof(uname), aname, sizeof(aname), 0, NULL);
    TEST_ASSERT(a != NULL, "attached");

    TEST_ASSERT(p9_attached_is_open(a),          "is_open after create");
    TEST_ASSERT(!p9_attached_is_open(NULL),      "is_open(NULL) = false");

    p9_attached_destroy(a);
    // After destroy, `a` is freed — we can't call is_open on it
    // safely. Sanity-check that NULL still returns false.
    TEST_ASSERT(!p9_attached_is_open(NULL),      "is_open(NULL) still false post-destroy");
    p9_loopback_destroy(&g_loopback);
}

// F1 regression (P5-stratumd-stub-bringup audit close): the syscall
// handler's name-scratch + NUL-termination invariant. Pre-fix, the
// scratch was exactly SYS_WALK_OPEN_NAME_MAX bytes and the NUL
// terminator was written conditionally — `if (name_len_raw <
// SYS_WALK_OPEN_NAME_MAX)`. When name_len_raw == SYS_WALK_OPEN_NAME_MAX
// (64), the scratch was non-NUL-terminated; dev9p_walk's
// `while (s[l] != '\0') l++;` walked past it into adjacent kernel stack
// memory until it found a 0 byte. The discovered length was then
// shipped over the wire as part of the Twalk's wname[0], leaking
// kernel-stack contents to the user-controlled transport.
//
// Post-fix the scratch is SYS_WALK_OPEN_NAME_MAX + 1 bytes and the
// terminator is unconditional. This test exercises the boundary case
// by handing dev9p.walk a name buffer of EXACTLY SYS_WALK_OPEN_NAME_MAX
// bytes (with the NUL at position MAX), and verifies the wire encoding
// reports the name length as exactly SYS_WALK_OPEN_NAME_MAX. A
// regressed handler that fails to NUL-terminate would cause dev9p_walk
// to over-scan; the responder catches the over-scan via the Twalk
// frame's wname[0]_len field.
//
// The test exercises dev9p_walk's strlen behavior on a known-good
// (post-fix) buffer; the syscall handler's NUL-write is verified by
// code review (the unconditional `name_scratch[name_len_raw] = '\0';`
// is now structurally always-on). Together they pin the F1 invariant.

// File-scope captures for the F1 responder.
static u32 g_f1_captured_name_len;
static int g_f1_walk_seen;
static u8 *fx_f1_loopback_resp(void) {
    static void *slot;
    return test_fixture(&slot, ATTACH_FRAME);
}
static struct p9_loopback g_f1_loopback;

static int f1_64char_responder(void *ctx, const u8 *req, size_t req_len,
                                  u8 *resp, size_t resp_cap) {
    (void)ctx;
    if (req_len < P9_HDR_LEN) return -1;
    u32 size; u8 type; u16 tag;
    if (p9_peek_header(req, req_len, &size, &type, &tag) < 0) return -1;
    if (type == P9_TVERSION || type == P9_TATTACH || type == P9_TCLUNK) {
        return attach_responder(ctx, req, req_len, resp, resp_cap);
    }
    if (type == P9_TWALK) {
        // Twalk layout: hdr(7) + fid(4) + newfid(4) + nwname(2) +
        // (nwname times: namelen(2) + name[namelen]).
        // Offsets:
        //   [7..10]  fid
        //   [11..14] newfid
        //   [15..16] nwname (component count)
        //   [17..18] wname[0]_len
        //   [19..]   wname[0] bytes
        // We capture wname[0]_len at byte 17-18.
        if (req_len < P9_HDR_LEN + 4 + 4 + 2 + 2) return -1;
        u16 namelen = (u16)req[17] | ((u16)req[18] << 8);
        g_f1_captured_name_len = (u32)namelen;
        g_f1_walk_seen = 1;
        // Synthesize a 1-qid Rwalk so the test progresses.
        return attach_responder(ctx, req, req_len, resp, resp_cap);
    }
    return attach_responder(ctx, req, req_len, resp, resp_cap);
}

void test_sys_walk_open_max_length_name_nul_terminated(void) {
    g_f1_captured_name_len = 0;
    g_f1_walk_seen = 0;
    p9_loopback_init(&g_f1_loopback, fx_f1_loopback_resp(),
                       ATTACH_FRAME,
                       f1_64char_responder, NULL);
    const u8 uname[] = {'r'};
    const u8 aname[] = {'/'};
    struct p9_attached *a = p9_attached_create(
        p9_loopback_ops_for(&g_f1_loopback), 4096, 0, 8192,
        uname, sizeof(uname), aname, sizeof(aname), 0, NULL);
    TEST_ASSERT(a != NULL, "attached created");

    struct Spoor *root = p9_attached_root_spoor(a);
    TEST_ASSERT(root != NULL, "root produced");

    // Construct a 64-byte name buffer with NUL at position 64 (mirroring
    // the post-fix handler's scratch layout).
    char name64[65];
    for (int i = 0; i < 64; i++) name64[i] = 'A';
    name64[64] = '\0';
    const char *names[1] = { name64 };

    struct Spoor *walked = spoor_clone(root);
    TEST_ASSERT(walked != NULL, "spoor_clone");
    struct Walkqid *w = dev9p.walk(root, walked, names, 1);
    TEST_ASSERT(w != NULL, "walk succeeded with 64-char name");
    TEST_ASSERT(g_f1_walk_seen,
                "responder observed the Twalk");
    TEST_EXPECT_EQ((u64)g_f1_captured_name_len, (u64)64,
        "wname[0]_len on the wire MUST be exactly 64 — any over-scan from a "
        "non-NUL-terminated scratch would report a larger length here");
    walkqid_free(w);

    spoor_clunk(walked);
    spoor_clunk(root);
    p9_attached_destroy(a);
    p9_loopback_destroy(&g_f1_loopback);
}

// F2 regression (P5-stratumd-stub-bringup audit close; closes R15 F236).
//
// Pre-fix: closing the SYS_ATTACH_9P root Spoor ran p9_attached_destroy
// immediately, freeing the p9_client. Walked Spoors derived from the
// root retained a dangling client pointer; their subsequent close did
// p9_client_clunk(stale_client, fid) — UAF on c->magic at best, on
// c->transport/c->session in the SLUB-slot-recycled case.
//
// The exit-time reproduction is via `proc_free` calling handle_table_free
// which iterates handles in ASCENDING index order. attach_fd is allocated
// FIRST → has the smaller index → closes BEFORE walked fds. Walked fds
// then close against a freed client.
//
// Post-fix: p9_attached is refcounted; root + every walked dev9p_priv hold
// one ref. The LAST unref runs the destroy. Walked closes after root
// close still observe a live client + transport.
//
// This test simulates the syscall-path attached_owner stamp (which is what
// sys_attach_9p_handler does in production) and exercises the buggy close
// order. Pre-fix would UAF; post-fix the walked close cleanly clunks via
// the still-alive client.
void test_p9_attached_walked_outlives_root_no_uaf(void) {
    p9_loopback_init(&g_loopback, fx_loopback_resp(), ATTACH_FRAME,
                       attach_responder, NULL);
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    struct p9_attached *a = p9_attached_create(
        p9_loopback_ops_for(&g_loopback), 4096, 0, 8192,
        uname, sizeof(uname), aname, sizeof(aname), 0, NULL);
    TEST_ASSERT(a != NULL, "attached created");

    struct Spoor *root = p9_attached_root_spoor(a);
    TEST_ASSERT(root != NULL, "root Spoor produced");

    // Simulate sys_attach_9p_handler's attached_owner stamp on the root.
    // The handler stamps + bumps the ref so the root contributes one
    // p9_attached_ref. (In production this happens in syscall.c right
    // after p9_attached_root_spoor returns; here we do it directly so
    // the test exercises the F2 close-order discipline without needing
    // the full syscall plumb.)
    struct dev9p_priv *root_priv = (struct dev9p_priv *)root->aux;
    TEST_ASSERT(root_priv != NULL && root_priv->magic == DEV9P_PRIV_MAGIC,
                "root priv has expected magic");
    root_priv->attached_owner = a;
    p9_attached_ref(a);   // root's hold; matches handler's bump

    // Walk to a derived Spoor. dev9p_walk's priv_alloc inherits the
    // root's attached_owner and bumps the ref to 3 (1 construction +
    // root's hold + walked's hold).
    struct Spoor *walked = spoor_clone(root);
    TEST_ASSERT(walked != NULL, "spoor_clone(root) succeeded");
    const char *name = "file";
    struct Walkqid *w = dev9p.walk(root, walked, &name, 1);
    TEST_ASSERT(w != NULL, "walk succeeded");
    TEST_ASSERT(w->spoor == walked, "walk reuses nc per Dev contract");
    walkqid_free(w);
    struct dev9p_priv *walked_priv = (struct dev9p_priv *)walked->aux;
    TEST_ASSERT(walked_priv != NULL &&
                walked_priv->attached_owner == a,
                "walked priv inherits attached_owner");

    // Drop the construction ref — root + walked hold the only refs now.
    p9_attached_unref(a);

    // Close the root FIRST (the F236 trigger ordering — what
    // handle_table_free does on Proc exit, since attach_fd has the
    // smaller index). Pre-fix this ran p9_attached_destroy immediately,
    // freeing the client; post-fix this just drops the root's ref.
    spoor_clunk(root);

    // Now close the walked. Pre-fix this UAF'd via p9_client_clunk on
    // a freed client. Post-fix the client is still alive (walked still
    // held one ref) and the clunk reaches the loopback responder
    // cleanly. The final p9_attached_unref runs in dev9p_close →
    // attached_owner unref → ref drops to 0 → attached_destroy_inner.
    spoor_clunk(walked);
    // If we got here without an extinct / UAF crash, F2 is closed.
    // The attached is destroyed by walked's last unref; we don't call
    // p9_attached_destroy(a) ourselves.

    p9_loopback_destroy(&g_loopback);
}

// ---------------------------------------------------------------------------
// #210: the /ctl/9p-sessions registry — link at create, label from aname,
// relabel via set_ctl_ident, unlink at the last unref. Also witnesses the
// demux counters live: the Rattach rides the normal tagged path, so a
// freshly-attached session must show frames_rx / demux_owned >= 1.
// ---------------------------------------------------------------------------

struct att_ctl_probe {
    const char *want;      // label to find (NUL-terminated)
    bool        found;
    int         id;
    u32         msize;
    u64         frames_rx;
    u64         demux_owned;
    u64         demux_orphan;
};

static bool att_ctl_cb(const char *label, int id, u32 msize, u32 owner, u32 server,
                       const struct p9_client_ctl *snap, void *arg) {
    (void)owner; (void)server;
    struct att_ctl_probe *p = (struct att_ctl_probe *)arg;
    int i = 0;
    while (p->want[i] && label[i] == p->want[i]) i++;
    if (p->want[i] != 0 || label[i] != 0) return true;   // no match; keep walking
    p->found        = true;
    p->id           = id;
    p->msize        = msize;
    p->frames_rx    = snap->frames_rx;
    p->demux_owned  = snap->demux_owned;
    p->demux_orphan = snap->demux_orphan;
    return false;
}

static bool att_contains(const char *h, size_t hl, const char *needle) {
    size_t nl = 0;
    while (needle[nl]) nl++;
    for (size_t i = 0; i + nl <= hl; i++) {
        size_t j = 0;
        while (j < nl && h[i + j] == needle[j]) j++;
        if (j == nl) return true;
    }
    return false;
}

// What the runner does after each test: a session nobody closed has no row any more, and a
// late close of it still works.
void test_p9_attached_a_left_session_is_unlisted(void) {
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(), ATTACH_FRAME,
                              attach_responder, NULL);
    const u8 uname[] = {'r'};
    const u8 aname[] = {'l','e','f','t'};
    struct p9_attached *a = rc != 0 ? NULL : p9_attached_create(
        p9_loopback_ops_for(&g_loopback), 4096, 0, 16384,
        uname, sizeof(uname), aname, sizeof(aname), 0, NULL);
    struct att_ctl_probe before = { "left", false, 0, 0, 0, 0, 0 };
    p9_attached_ctl_iterate(att_ctl_cb, &before);
    u32 took = p9_attached_test_unlist();
    struct att_ctl_probe after = { "left", false, 0, 0, 0, 0, 0 };
    p9_attached_ctl_iterate(att_ctl_cb, &after);
    u32 again = p9_attached_test_unlist();
    if (a) p9_attached_destroy(a);
    if (rc == 0) p9_loopback_destroy(&g_loopback);

    TEST_EXPECT_EQ(rc, 0, "loopback init");
    TEST_ASSERT(a != NULL, "attached created");
    TEST_ASSERT(before.found, "it has a row");
    TEST_EXPECT_EQ(took, 1u, "the one session is taken off");
    TEST_ASSERT(!after.found, "its row is gone");
    TEST_EXPECT_EQ(again, 0u, "nothing is left then");
}

void test_p9_attached_ctl_registry(void) {
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(),
                                ATTACH_FRAME,
                                attach_responder, NULL);
    TEST_EXPECT_EQ(rc, 0, "loopback init");

    const u8 uname[] = {'r'};
    const u8 aname[] = {'c','t','l','p','r','o','b','e'};
    struct p9_attached *a = p9_attached_create(
        p9_loopback_ops_for(&g_loopback),
        4096, 0, 16384,                 // the server answers 8192
        uname, sizeof(uname), aname, sizeof(aname), 0, NULL);
    TEST_ASSERT(a != NULL, "attached created");

    struct att_ctl_probe p = { "ctlprobe", false, 0, 0, 0, 0, 0 };
    p9_attached_ctl_iterate(att_ctl_cb, &p);
    TEST_ASSERT(p.found,                       "session registered under its aname label");
    TEST_EXPECT_EQ((s64)p.id, (s64)-1,         "default ctl id is -1");
    TEST_EXPECT_EQ((u64)p.msize, (u64)8192,    "the row has the msize in force, not the one proposed");
    TEST_ASSERT(p.frames_rx >= 1,              "the Rattach was demuxed (frames_rx)");
    TEST_ASSERT(p.demux_owned >= 1,            "the Rattach had a live owner (demux_owned)");
    TEST_EXPECT_EQ(p.demux_orphan, (u64)0,     "no ownerless frames on a clean handshake");

    // #210 audit F3: the sess FORMATTER end-to-end through the Dev vtable
    // with a LIVE session (the devctl-side test only ever exercises the
    // conn rows). Walk /ctl -> 9p-sessions, read, assert this session's
    // row renders through its tail (idle => no in-flight tag suffix; the
    // :kind:fid grammar itself is witnessed live by the wedge probe).
    {
        struct Spoor *root = devctl.attach("");
        TEST_ASSERT(root != NULL, "devctl attach");
        const char *names[1] = { "9p-sessions" };
        struct Walkqid *wq = devctl.walk(root, NULL, names, 1);
        TEST_ASSERT(wq != NULL && wq->nqid == 1, "walk to 9p-sessions");
        struct Spoor *leaf = wq->spoor;
        walkqid_free(wq);
        spoor_unref(root);
        char buf[2048];
        long got = devctl.read(leaf, buf, sizeof buf, 0);
        TEST_ASSERT(got > 0, "9p-sessions read positive with a live session");
        int seen = 0;
        const char *want = "sess ctlprobe id=- msize=8192";
        int wl = 0; while (want[wl]) wl++;
        for (long i = 0; i + wl <= got && !seen; i++) {
            int j = 0;
            while (j < wl && buf[i + j] == want[j]) j++;
            if (j == wl) seen = 1;
        }
        TEST_ASSERT(seen, "the live session's sess row renders via the Dev vtable");
        spoor_unref(leaf);
    }

    // IMPERIUM-DESIGN 11.3 item 10: the demux counters, the reader flag, the
    // send waiters and the in-flight tags move once per message (a pty carries
    // one per key), so they are the session's ends' (stamped below; unstamped,
    // an end is PRINCIPAL_INVALID, which matches no reader), the system
    // principal's and a hostowner's. Anyone else sees "-" (the Rattach made rx
    // at least 1).
    {
        char buf[2048];
        struct Proc r;
        for (size_t i = 0; i < sizeof(r); i++) ((u8 *)&r)[i] = 0;
        r.principal_id = 0xC0FFEEu;
        size_t n = devctl_format_9p_sessions_for_test(&r, buf, sizeof buf);
        TEST_ASSERT(att_contains(buf, n, "sess ctlprobe id=- msize=8192 rx=- own=- orph=- orphc=- orphf=- "
                                         "orphl=- wake=- ops=- err=- - live sw=- infl=-\n"),
                    "an ordinary reader sees the session's counters as '-'");
        r.caps = CAP_HOSTOWNER;
        n = devctl_format_9p_sessions_for_test(&r, buf, sizeof buf);
        TEST_ASSERT(att_contains(buf, n, "sess ctlprobe id=- msize=8192 rx=") &&
                    !att_contains(buf, n, "sess ctlprobe id=- msize=8192 rx=-"),
                    "a hostowner sees the session's counters");
        r.caps = 0;
        r.principal_id = PRINCIPAL_SYSTEM;
        n = devctl_format_9p_sessions_for_test(&r, buf, sizeof buf);
        TEST_ASSERT(!att_contains(buf, n, "sess ctlprobe id=- msize=8192 rx=-") &&
                    att_contains(buf, n, "sess ctlprobe id=- msize=8192 rx="),
                    "the system principal sees the session's counters");
        r.principal_id = PRINCIPAL_INVALID;
        n = devctl_format_9p_sessions_for_test(&r, buf, sizeof buf);
        TEST_ASSERT(att_contains(buf, n, "sess ctlprobe id=- msize=8192 rx=-"),
                    "an unknown end matches no reader, not even an unset principal");
        p9_attached_set_ctl_owners(a, 0xC0FFEEu, PRINCIPAL_INVALID);
        r.principal_id = 0xC0FFEEu;
        n = devctl_format_9p_sessions_for_test(&r, buf, sizeof buf);
        TEST_ASSERT(!att_contains(buf, n, "sess ctlprobe id=- msize=8192 rx=-") &&
                    att_contains(buf, n, "sess ctlprobe id=- msize=8192 rx="),
                    "the attacher sees its session's counters");
        r.principal_id = 0xD00Du;
        n = devctl_format_9p_sessions_for_test(&r, buf, sizeof buf);
        TEST_ASSERT(att_contains(buf, n, "sess ctlprobe id=- msize=8192 rx=-"),
                    "a principal at neither end sees '-'");
        p9_attached_set_ctl_owners(a, 0x1u, 0xD00Du);
        n = devctl_format_9p_sessions_for_test(&r, buf, sizeof buf);
        TEST_ASSERT(!att_contains(buf, n, "sess ctlprobe id=- msize=8192 rx=-") &&
                    att_contains(buf, n, "sess ctlprobe id=- msize=8192 rx="),
                    "the server end sees the session's counters");
        // none is nobody: a none reader is no end, not even of a none end's
        // session, and it reads no other Proc's rows at all (Plan 9's nonone).
        // The control one variable away is the other end, which still reads.
        p9_attached_set_ctl_owners(a, PRINCIPAL_NONE, 0xD00Du);
        r.principal_id = PRINCIPAL_NONE;
        n = devctl_format_9p_sessions_for_test(&r, buf, sizeof buf);
        TEST_ASSERT(!att_contains(buf, n, "sess ctlprobe"),
                    "a none reader sees no session row, a none end's included");
        r.principal_id = 0xD00Du;
        n = devctl_format_9p_sessions_for_test(&r, buf, sizeof buf);
        TEST_ASSERT(!att_contains(buf, n, "sess ctlprobe id=- msize=8192 rx=-") &&
                    att_contains(buf, n, "sess ctlprobe id=- msize=8192 rx="),
                    "control: the session's other end still reads its counters");
    }

    p9_attached_set_ctl_ident(a, "relabeled", 42);
    struct att_ctl_probe p2 = { "relabeled", false, 0, 0, 0, 0, 0 };
    p9_attached_ctl_iterate(att_ctl_cb, &p2);
    TEST_ASSERT(p2.found,                      "relabel visible in the registry");
    TEST_EXPECT_EQ((s64)p2.id, (s64)42,        "relabel carries the new id");

    p9_attached_destroy(a);
    struct att_ctl_probe p3 = { "relabeled", false, 0, 0, 0, 0, 0 };
    p9_attached_ctl_iterate(att_ctl_cb, &p3);
    TEST_ASSERT(!p3.found,                     "destroyed session unlinked from the registry");

    p9_loopback_destroy(&g_loopback);
}

// A label is one column of its /ctl/9p-sessions row, and the default label is
// the attacher's own aname: it keeps ASCII graphics and nothing else, so it can
// add neither a column nor a line. The session is gone before any assert runs.
void test_p9_attached_ctl_label_alphabet(void) {
    int rc = p9_loopback_init(&g_loopback, fx_loopback_resp(),
                                ATTACH_FRAME,
                                attach_responder, NULL);
    const u8 uname[] = {'r'};
    // Eleven bytes, the label's whole width: the edges of the graphic range
    // ('!' and '~') stay, and the bytes on either side of it do not.
    const u8 aname[] = {'a',' ','=','\t','b','\n','c',0x7f,'!',0x80,'~'};
    struct p9_attached *a = NULL;
    if (rc == 0) {
        a = p9_attached_create(
            p9_loopback_ops_for(&g_loopback),
            4096, 0, 8192,
            uname, sizeof(uname), aname, sizeof(aname), 0, NULL);
    }
    struct att_ctl_probe p = { "a?=?b?c?!?~", false, 0, 0, 0, 0, 0 };
    static char buf[2048];
    size_t n = 0;
    if (a) {
        p9_attached_ctl_iterate(att_ctl_cb, &p);
        struct Proc r;
        for (size_t i = 0; i < sizeof(r); i++) ((u8 *)&r)[i] = 0;
        r.principal_id = 0xC0FFEEu;
        n = devctl_format_9p_sessions_for_test(&r, buf, sizeof buf);
        p9_attached_destroy(a);
    }
    if (rc == 0) p9_loopback_destroy(&g_loopback);

    TEST_EXPECT_EQ(rc, 0, "loopback init");
    TEST_ASSERT(a != NULL, "attached created");
    TEST_ASSERT(p.found,
                "a session label keeps ASCII graphics only: a space, a tab, a newline, DEL and a high byte each read ?");
    TEST_ASSERT(att_contains(buf, n, "sess a?=?b?c?!?~ id=- msize=8192 "),
                "the label is one column of its sess row");
}

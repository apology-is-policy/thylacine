// 9P session state-machine unit tests (P5-session).
//
// Each test maps to a spec-level property from `specs/9p_client.tla`.
// The spec's 4 buggy cfg variants directly correspond to the
// rejection-path tests below: any impl that introduces a tag-collision,
// fid-after-clunk, OOO-mismatch, or unbounded-outstanding bug breaks
// at least one of these.
//
// State-machine coverage:
//   - INIT → VERSIONED → OPEN → CLOSED transitions.
//   - send_X gated on the matching state.
//   - dispatch_rmsg validates type matches outstanding's kind.

#include "test.h"

#include <thylacine/9p_session.h>
#include <thylacine/9p_wire.h>
#include <thylacine/image.h>   // image_cache_evict_idle_for_test
#include <thylacine/larder.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/types.h>

#include "../../mm/phys.h"

// 4 KiB scratch buffer.
static u8 g_buf[4096];

// Build an Rmsg of `type` with the given tag + body bytes. Returns the
// total length (header + body). Used to synthesize server replies for
// dispatch tests.
static int synth_rmsg(u8 *out, size_t cap, u8 type, u16 tag,
                      const u8 *body, size_t body_len) {
    size_t total = P9_HDR_LEN + body_len;
    if (total > cap) return -1;
    out[0] = (u8)(total       & 0xff);
    out[1] = (u8)((total >> 8) & 0xff);
    out[2] = (u8)((total >> 16) & 0xff);
    out[3] = (u8)((total >> 24) & 0xff);
    out[4] = type;
    out[5] = (u8)(tag       & 0xff);
    out[6] = (u8)((tag >> 8) & 0xff);
    for (size_t i = 0; i < body_len; i++) out[P9_HDR_LEN + i] = body[i];
    return (int)total;
}

// Synthesize an Rversion with the same tag (NOTAG), msize, and version
// the client sent. Returns rmsg length.
static int synth_rversion(u8 *out, size_t cap, u32 msize) {
    // Body: msize (u32 LE) + version string ("9P2000.L", len=8).
    u8 body[4 + 2 + 8];
    body[0] = (u8)(msize       & 0xff);
    body[1] = (u8)((msize >> 8) & 0xff);
    body[2] = (u8)((msize >> 16) & 0xff);
    body[3] = (u8)((msize >> 24) & 0xff);
    body[4] = 8; body[5] = 0;
    const char *v = "9P2000.L";
    for (int i = 0; i < 8; i++) body[6 + i] = (u8)v[i];
    return synth_rmsg(out, cap, P9_RVERSION, P9_NOTAG, body, sizeof(body));
}

// Synthesize an Rattach with the given qid + tag.
static int synth_rattach(u8 *out, size_t cap, u16 tag,
                          u8 qtype, u32 qver, u64 qpath) {
    u8 body[P9_QID_LEN];
    body[0] = qtype;
    for (int i = 0; i < 4; i++) body[1 + i] = (u8)((qver >> (i * 8)) & 0xff);
    for (int i = 0; i < 8; i++) body[5 + i] = (u8)((qpath >> (i * 8)) & 0xff);
    return synth_rmsg(out, cap, P9_RATTACH, tag, body, sizeof(body));
}

// The walk these tests send: one name, which the reply below answers.
static const u8 g_wname[1] = { 'a' };
static const u8 *const g_wnames[1] = { g_wname };
static const size_t g_wlens[1] = { 1 };

// Synthesize an Rwalk with a single qid (sufficient for tests).
static int synth_rwalk_single(u8 *out, size_t cap, u16 tag,
                               u8 qtype, u32 qver, u64 qpath) {
    u8 body[2 + P9_QID_LEN];
    body[0] = 1; body[1] = 0;        // nwqid = 1
    body[2] = qtype;
    for (int i = 0; i < 4; i++) body[3 + i] = (u8)((qver >> (i * 8)) & 0xff);
    for (int i = 0; i < 8; i++) body[7 + i] = (u8)((qpath >> (i * 8)) & 0xff);
    return synth_rmsg(out, cap, P9_RWALK, tag, body, sizeof(body));
}

// Synthesize an Rclunk (empty body).
static int synth_rclunk(u8 *out, size_t cap, u16 tag) {
    return synth_rmsg(out, cap, P9_RCLUNK, tag, NULL, 0);
}

// Synthesize an Rlerror with the given ecode.
static int synth_rlerror(u8 *out, size_t cap, u16 tag, u32 ecode) {
    u8 body[4];
    for (int i = 0; i < 4; i++) body[i] = (u8)((ecode >> (i * 8)) & 0xff);
    return synth_rmsg(out, cap, P9_RLERROR, tag, body, sizeof(body));
}

// Drive a session through INIT → VERSIONED → OPEN. Sets `s` open with
// root_fid bound. Returns 0 on success. Used by tests that need a
// fully-open session.
static int drive_session_open(struct p9_session *s, u32 root_fid) {
    int rc = p9_session_init(s, root_fid, 8192);
    if (rc < 0) return -1;
    // Tversion → Rversion.
    int len = p9_session_send_version(s, g_buf, sizeof(g_buf), NULL, 0);
    if (len < 0) return -1;
    len = synth_rversion(g_buf, sizeof(g_buf), 8192);
    if (len < 0) return -1;
    struct p9_dispatch_result r;
    rc = p9_session_dispatch_rmsg(s, g_buf, (size_t)len, &r);
    if (rc < 0) return -1;
    // Tattach → Rattach.
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    len = p9_session_send_attach(s, g_buf, sizeof(g_buf),
                                 uname, sizeof(uname),
                                 aname, sizeof(aname), 0);
    if (len < 0) return -1;
    // Read back the tag the impl allocated.
    u32 sz; u8 ty; u16 tag;
    rc = p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    if (rc < 0) return -1;
    len = synth_rattach(g_buf, sizeof(g_buf), tag, P9_QTDIR, 1, 100);
    if (len < 0) return -1;
    rc = p9_session_dispatch_rmsg(s, g_buf, (size_t)len, &r);
    if (rc < 0) return -1;
    return 0;
}

// =============================================================================
// Lifecycle.
// =============================================================================

void test_9p_session_init_destroy(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(p9_session_init(&s, 0, 8192), 0, "init ok");
    TEST_ASSERT(p9_session_fid_bound(&s, 0) == false, "no fids bound at init");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "no inflight at init");

    p9_session_destroy(&s);
    TEST_EXPECT_EQ((u32)s.magic, (u32)0, "destroy clobbers magic");
    // Subsequent calls are no-ops on a destroyed session.
    TEST_ASSERT(p9_session_fid_bound(&s, 0) == false, "fid_bound on destroyed = false");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "inflight on destroyed = 0");

    // init refuses invalid args.
    TEST_EXPECT_EQ(p9_session_init(NULL, 0, 8192), -1, "init NULL refused");
    TEST_EXPECT_EQ(p9_session_init(&s, P9_NOFID, 8192), -1, "init NOFID refused");
    TEST_EXPECT_EQ(p9_session_init(&s, 0, 0), -1, "init msize=0 refused");
}

// =============================================================================
// Handshake.
// =============================================================================

void test_9p_session_version_handshake(void) {
    struct p9_session s;
    p9_session_init(&s, /*root_fid=*/0, 16384);

    // Pre-version: send_attach refused.
    int rc = p9_session_send_attach(&s, g_buf, sizeof(g_buf),
                                    (const u8 *)"r", 1, (const u8 *)"/", 1, 0);
    TEST_EXPECT_EQ(rc, -1, "send_attach before Rversion refused");

    // Send Tversion.
    int len = p9_session_send_version(&s, g_buf, sizeof(g_buf), NULL, 0);
    TEST_ASSERT(len > 0, "send_version ok");

    // Synthesize Rversion with msize=8192 (smaller than client's 16384).
    len = synth_rversion(g_buf, sizeof(g_buf), 8192);
    TEST_ASSERT(len > 0, "synth Rversion");
    struct p9_dispatch_result r;
    rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0, "dispatch Rversion ok");
    TEST_EXPECT_EQ((u64)s.state, (u64)P9_SESS_VERSIONED, "post-Rversion state");
    TEST_EXPECT_EQ((u64)s.negotiated_msize, (u64)8192, "negotiated msize = server's smaller value");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TVERSION, "result kind = TVERSION");
    TEST_EXPECT_EQ((u64)r.version_len, (u64)8, "version string len");

    // AS-R1: syntax alone is not protocol agreement. Rejection precedes
    // VERSIONED publication and applies to legacy and private clients alike.
    p9_session_init(&s, 0, 16384);
    len = synth_rversion(g_buf, sizeof(g_buf), 8192);
    g_buf[len - 1] = 'M';  // 9P2000.M is not implemented
    rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, -1, "unsupported dialect refused");
    TEST_EXPECT_EQ((u64)s.state, (u64)P9_SESS_INIT, "bad dialect leaves INIT");
    len = synth_rversion(g_buf, sizeof(g_buf), 0);
    rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, -1, "zero msize refused");
    TEST_EXPECT_EQ((u64)s.state, (u64)P9_SESS_INIT, "bad msize leaves INIT");
}

void test_9p_session_attach_handshake(void) {
    static struct p9_session s;      // under the 8192-byte frame bound
    p9_session_init(&s, /*root_fid=*/0, 8192);

    // Drive Tversion + Rversion.
    int len = p9_session_send_version(&s, g_buf, sizeof(g_buf), NULL, 0);
    TEST_ASSERT(len > 0, "Tversion built");
    len = synth_rversion(g_buf, sizeof(g_buf), 8192);
    struct p9_dispatch_result r;
    p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);

    // Tattach.
    len = p9_session_send_attach(&s, g_buf, sizeof(g_buf),
                                 (const u8 *)"alice", 5,
                                 (const u8 *)"/", 1, 1000);
    TEST_ASSERT(len > 0, "send_attach ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TATTACH, "Tattach type");
    // Tag should be 0 (first allocation).
    TEST_EXPECT_EQ((u64)tag, (u64)0, "first allocated tag = 0");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)1, "one inflight after Tattach");

    // Synthesize Rattach.
    len = synth_rattach(g_buf, sizeof(g_buf), tag, P9_QTDIR, 1, 42);
    struct p9_dispatch_result r2;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r2);
    TEST_EXPECT_EQ(rc, 0, "dispatch Rattach ok");
    TEST_EXPECT_EQ((u64)s.state, (u64)P9_SESS_OPEN, "post-Rattach state = OPEN");
    TEST_ASSERT(p9_session_fid_bound(&s, 0), "root_fid bound after Rattach");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "no inflight after dispatch");
    TEST_EXPECT_EQ((u64)r2.kind, (u64)P9_TATTACH, "result kind = TATTACH");
    TEST_EXPECT_EQ(r2.attach_qid.path, (u64)42, "Rattach qid path round-trip");
}

// =============================================================================
// Walk + clunk.
// =============================================================================

// An Rwalk of n qids and an Rwalkgetattr of n elements, all zero but the count.
static int synth_rwalk_n(u8 *out, size_t cap, u16 tag, u16 n) {
    static u8 body[2 + P9_MAX_WALK * P9_QID_LEN];
    for (size_t i = 0; i < sizeof(body); i++) body[i] = 0;
    body[0] = (u8)n;
    return synth_rmsg(out, cap, P9_RWALK, tag, body, 2 + (size_t)n * P9_QID_LEN);
}
static int synth_rwga_n(u8 *out, size_t cap, u16 tag, u16 n) {
    static u8 body[2 + 4 * P9_WGA_BODY_LEN];
    for (size_t i = 0; i < sizeof(body); i++) body[i] = 0;
    body[0] = (u8)n;
    return synth_rmsg(out, cap, P9_RWALKGETATTR, tag, body, 2 + (size_t)n * P9_WGA_BODY_LEN);
}

// Which ops a client must forget for when their owner goes: what a server changes
// by running them, a Tlopen only when it truncates.
void test_9p_session_mutates_mark(void) {
    static const struct { bool trunc; const char *what; } o[] = {
        { false, "a plain Tlopen changes nothing" },
        { true,  "a truncating Tlopen does" },
    };
    u32 sz; u8 ty; u16 t;
    for (u32 i = 0; i < 2; i++) {
        struct p9_session s;
        TEST_EXPECT_EQ(drive_session_open(&s, 0), 0, "drive_session_open");
        u32 nf;
        int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 0, NULL, NULL);
        TEST_ASSERT(len > 0, "a clone");
        p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
        int rlen = synth_rwalk_n(g_buf, sizeof(g_buf), t, 0);
        struct p9_dispatch_result r;
        TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0, "its Rwalk");
        len = p9_session_send_lopen(&s, g_buf, sizeof(g_buf), nf, o[i].trunc ? 01002u : 2u);
        TEST_ASSERT(len > 0, "a Tlopen");
        p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
        TEST_EXPECT_EQ((u64)p9_session_entry(&s, t)->mutates, (u64)o[i].trunc, o[i].what);
    }
}

static int synth_rwrite(u8 *out, size_t cap, u16 tag, u32 count);

// Which kinds change what a client caches, over every kind there is. A missing row
// would leave a dead owner's op invisible to the Larder, and only Twrite reaches a
// Larder assert anywhere else. A tag a mutator used and a read reuses does not
// inherit the mark.
void test_9p_session_mutates_kinds(void) {
    static const u8 yes[] = {
        P9_TLCREATE, P9_TWRITE, P9_TSETATTR, P9_TSYMLINK, P9_TMKNOD,
        P9_TRENAME, P9_TLINK, P9_TMKDIR, P9_TRENAMEAT, P9_TUNLINKAT,
    };
    for (u32 k = 0; k < 256u; k++) {
        bool want = false;
        for (u32 i = 0; i < sizeof(yes); i++) if (yes[i] == k) want = true;
        TEST_EXPECT_EQ((u64)p9_session_kind_mutates((u8)k), (u64)want, "the kind table");
    }

    struct p9_session s;
    TEST_EXPECT_EQ(drive_session_open(&s, 0), 0, "drive_session_open");
    u32 sz; u8 ty; u16 t1, t2;
    u32 nf;
    int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 0, NULL, NULL);
    TEST_ASSERT(len > 0, "a clone");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t1);
    int rlen = synth_rwalk_n(g_buf, sizeof(g_buf), t1, 0);
    struct p9_dispatch_result r;
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0, "its Rwalk");
    const u8 payload[] = { 'x' };
    len = p9_session_send_write(&s, g_buf, sizeof(g_buf), nf, 0, 1, payload);
    TEST_ASSERT(len > 0, "a Twrite");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t1);
    TEST_ASSERT(p9_session_entry(&s, t1)->mutates, "is marked");
    rlen = synth_rwrite(g_buf, sizeof(g_buf), t1, 1);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0, "its Rwrite");
    len = p9_session_send_read(&s, g_buf, sizeof(g_buf), nf, 0, 16);
    TEST_ASSERT(len > 0, "a Tread");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t2);
    TEST_EXPECT_EQ((u64)t2, (u64)t1, "on the lowest free tag: the write's");
    TEST_ASSERT(!p9_session_entry(&s, t2)->mutates, "is not marked");
}

// A reply may name no more components than the walk asked: its caller's arrays
// are sized by that count. Each count once as asked and once past it.
void test_9p_session_walk_reply_overcount(void) {
    struct p9_dispatch_result r;
    u32 sz; u8 ty; u16 t;
    static const struct { u16 nwname; u16 nwqid; int rc; bool binds; const char *what; } w[] = {
        { 0, 0, 0,  true,  "a clone that names nothing" },
        { 0, 1, -1, false, "a clone that names a qid" },
        { 1, 1, 0,  true,  "one name, one qid" },
        { 1, 2, -1, false, "one name, two qids" },
        { 1, 16, -1, false, "one name, P9_MAX_WALK qids" },
        { 1, 0, 0,  false, "one name, none: partial" },
    };
    for (u32 i = 0; i < sizeof(w) / sizeof(w[0]); i++) {
        struct p9_session s;
        TEST_EXPECT_EQ(drive_session_open(&s, 0), 0, "drive_session_open");
        u32 nf;
        int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, w[i].nwname,
                                       w[i].nwname ? g_wnames : NULL, w[i].nwname ? g_wlens : NULL);
        TEST_ASSERT(len > 0, "send_walk");
        p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
        int rlen = synth_rwalk_n(g_buf, sizeof(g_buf), t, w[i].nwqid);
        TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), w[i].rc, w[i].what);
        TEST_EXPECT_EQ((u64)p9_session_fid_bound(&s, nf), (u64)w[i].binds, w[i].what);
    }
    static const struct { bool query; u16 nwqid; int rc; bool binds; const char *what; } g[] = {
        { false, 1, 0, true, "one name, one element" },
        { false, 0, 0, false, "one name, none: partial" },
        { false, 2, -1, false, "one name, two elements" },
        { true, 2, -1, false, "a query, two elements" },
    };
    for (u32 i = 0; i < sizeof(g) / sizeof(g[0]); i++) {
        struct p9_session s;
        TEST_EXPECT_EQ(drive_session_open(&s, 0), 0, "drive_session_open");
        u32 nf = P9_NOFID;
        int len = p9_session_send_walkgetattr(&s, g_buf, sizeof(g_buf), 0, true,
                                              g[i].query ? NULL : &nf,
                                              P9_GETATTR_BASIC, 1, g_wnames, g_wlens);
        TEST_ASSERT(len > 0, "send_walkgetattr");
        p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
        int rlen = synth_rwga_n(g_buf, sizeof(g_buf), t, g[i].nwqid);
        TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), g[i].rc, g[i].what);
        TEST_EXPECT_EQ((u64)p9_session_fid_bound(&s, nf), (u64)g[i].binds, g[i].what);
        // A query takes no number, so fid_bound on it proves nothing: count.
        TEST_EXPECT_EQ((u64)p9_session_n_bound_fids(&s), (u64)(1 + g[i].binds), g[i].what);
    }
    // A late reply under a flush, to either walk, for an owner that left and for
    // one that still waits. An over-count is absorbed ownerless and refused with an
    // owner, a short walk is an answer to both, and neither binds; a full one binds.
    static const struct { u16 nwqid; int owner_rc; bool binds; } late[] = {
        { 2, -1, false }, { 0, 0, false }, { 1, 0, true },
    };
    for (int attrs = 0; attrs < 2; attrs++) {
        for (u32 l = 0; l < sizeof(late) / sizeof(late[0]); l++) {
            for (int owner = 0; owner < 2; owner++) {
                struct p9_session s;
                TEST_EXPECT_EQ(drive_session_open(&s, 0), 0, "drive_session_open");
                u32 nf;
                int len = attrs
                    ? p9_session_send_walkgetattr(&s, g_buf, sizeof(g_buf), 0, true, &nf,
                                                  P9_GETATTR_BASIC, 1, g_wnames, g_wlens)
                    : p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf,
                                           1, g_wnames, g_wlens);
                TEST_ASSERT(len > 0, "send a walk");
                p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
                len = p9_session_send_flush(&s, g_buf, sizeof(g_buf), t);
                TEST_ASSERT(len > 0, "send_flush");
                int rlen = attrs ? synth_rwga_n(g_buf, sizeof(g_buf), t, late[l].nwqid)
                                 : synth_rwalk_n(g_buf, sizeof(g_buf), t, late[l].nwqid);
                r.bound_new_fid = P9_NOFID;
                if (owner) {
                    TEST_EXPECT_EQ(p9_session_dispatch_flushed_rmsg(&s, g_buf, (size_t)rlen, &r),
                                   late[l].owner_rc, "a waiting owner's answer");
                } else {
                    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0,
                                   "ownerless, it is absorbed");
                    TEST_EXPECT_EQ((u64)r.bound_new_fid,
                                   late[l].binds ? (u64)nf : (u64)P9_NOFID, "and reports its bind");
                }
                TEST_EXPECT_EQ((u64)p9_session_fid_bound(&s, nf), (u64)late[l].binds,
                               "only a full walk binds");
            }
        }
    }
}

void test_9p_session_walk_round_trip(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(drive_session_open(&s, /*root_fid=*/0), 0, "drive_session_open");
    TEST_ASSERT(p9_session_is_open(&s), "session OPEN");

    // Walk root -> a new fid: the lowest free slot, 1 beside root 0.
    u32 nf = P9_NOFID;
    int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf),
                                    /*src=*/0, true, &nf,
                                    1, g_wnames, g_wlens);
    TEST_ASSERT(len > 0, "send_walk(0->new, one name) ok");
    TEST_EXPECT_EQ((u64)nf, (u64)1, "the walk takes the lowest free slot");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TWALK, "Twalk type");

    // Before dispatch: new_fid NOT yet bound.
    TEST_ASSERT(!p9_session_fid_bound(&s, nf), "new_fid not bound pre-dispatch");

    // Synthesize Rwalk with single qid.
    len = synth_rwalk_single(g_buf, sizeof(g_buf), tag, P9_QTDIR, 1, 200);
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0, "dispatch Rwalk ok");
    TEST_ASSERT(p9_session_fid_bound(&s, nf), "new_fid bound after Rwalk");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TWALK, "result kind = TWALK");
    TEST_EXPECT_EQ((u64)r.nwqid, (u64)1, "Rwalk nwqid round-trip");
    TEST_EXPECT_EQ(r.body.qids[0].path, (u64)200, "Rwalk qid[0].path round-trip");
}

// RW-4 round-2 R-B-F1: a LOCAL fid-table-full condition must NOT latch the shared
// session dead -- R3-F1's mark_dead-on-drc<0 would otherwise take the whole root
// FS down on the table's last fid. Two legs: send_walk fails CLOSED when the
// table is full, and a walk that got in holds a reserved slot, so no peer can
// fill the table under it and its Rwalk always binds (FID-LIFECYCLE section 9).
// Before the reservation a peer binding the last slot while the walk waited
// failed the walk with EIO although the server had bound its fid.
void test_9p_session_walk_fid_full_no_latch(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(drive_session_open(&s, /*root_fid=*/0), 0, "drive_session_open");

    // (a) SEND-time capacity pre-check: a full fid table fails the walk CLOSED
    // here (clean -1, no server round-trip), not at dispatch. The fill is
    // checked, since a table that stopped short also refuses a walk that did
    // not grow it first.
    TEST_EXPECT_EQ((u64)p9_session_fill_fids_for_test(&s, P9_SESSION_FIDS_MAX),
                   (u64)P9_SESSION_FIDS_MAX, "the table is filled to its cap");
    u32 nf = P9_NOFID;
    int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf,
                                   1, g_wnames, g_wlens);
    TEST_ASSERT(len < 0, "send_walk fails closed when the fid table is full");

    // (b) A walk takes the table's last slot, a peer's walk arrives while it
    // waits for its Rwalk, and the Rwalk then binds.
    const u32 last = P9_SESSION_FIDS_MAX - 1;
    TEST_EXPECT_EQ(p9_session_free_fid_for_test(&s, last), 0, "the last slot is freed");
    TEST_EXPECT_EQ((u64)p9_session_fid_room(&s, true), (u64)P9_SLOT_FREE,
                   "one slot is free for the walk");
    len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 1, g_wnames, g_wlens);
    TEST_ASSERT(len > 0, "send_walk takes the last slot");
    TEST_EXPECT_EQ((u64)nf, (u64)last, "the only free number");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&s), (u64)1,
                   "the walk holds a reserved slot");
    u32 pf = P9_NOFID;
    int peer = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &pf,
                                    1, g_wnames, g_wlens);
    TEST_ASSERT(peer < 0, "a peer's walk cannot take the reserved slot");
    len = synth_rwalk_single(g_buf, sizeof(g_buf), tag, P9_QTDIR, 1, 200);
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0, "dispatch Rwalk ok");
    TEST_ASSERT(!r.is_error, "the Rwalk binds into the reserved slot: no EIO");
    TEST_EXPECT_EQ((u64)r.bound_new_fid, (u64)nf, "the bind is reported");
    TEST_ASSERT(p9_session_fid_bound(&s, nf), "the walked fid bound");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&s), (u64)0,
                   "the reservation became the bind");
    TEST_EXPECT_EQ((u64)p9_session_n_bound_fids(&s), (u64)P9_SESSION_FIDS_MAX,
                   "the table is exactly full, never over");
    p9_session_destroy(&s);
}

// A Tclunk keeps its fid's slot until its reply, so taking back a Tclunk that
// never reached the wire re-binds the fid even after peers filled every other
// slot while the sender was parked (FID-LIFECYCLE section 9). Without the
// reservation the re-bind can fail, and the server's fid is then lost.
void test_9p_session_clunk_retract_after_peer_fill(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(drive_session_open(&s, /*root_fid=*/0), 0, "drive_session_open");
    u32 nf = P9_NOFID;
    int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 1, g_wnames, g_wlens);
    TEST_ASSERT(len > 0, "send_walk(0->new)");
    u32 sz; u8 ty; u16 wt;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &wt);
    len = synth_rwalk_single(g_buf, sizeof(g_buf), wt, P9_QTFILE, 1, 201);
    struct p9_dispatch_result r;
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r), 0, "Rwalk binds it");

    // The sender builds its Tclunk, then parks on back-pressure.
    len = p9_session_send_clunk(&s, g_buf, sizeof(g_buf), nf, true);
    TEST_ASSERT(len > 0, "send_clunk(walked fid)");
    u16 ct;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &ct);
    TEST_ASSERT(!p9_session_fid_bound(&s, nf), "the build unbound the fid");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&s), (u64)1,
                   "the Tclunk keeps its fid's slot");

    // Peers bind every slot they can get meanwhile: every slot but the one
    // the Tclunk keeps, which the fill counts and never takes.
    TEST_EXPECT_EQ((u64)p9_session_fill_fids_for_test(&s, P9_SESSION_FIDS_MAX),
                   (u64)P9_SESSION_FIDS_MAX, "peers fill the table to its cap");
    u32 pf = P9_NOFID;
    int plen = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &pf,
                                    1, g_wnames, g_wlens);
    if (plen > 0) {
        u16 pt;
        p9_peek_header(g_buf, (size_t)plen, &sz, &ty, &pt);
        len = synth_rwalk_single(g_buf, sizeof(g_buf), pt, P9_QTFILE, 1, 202);
        (void)p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    }

    // The sender dies while parked: its Tclunk never reached the wire.
    TEST_EXPECT_EQ(p9_session_retract_unsent(&s, ct), 0,
                   "the take-back re-binds the fid");
    TEST_ASSERT(p9_session_fid_bound(&s, nf), "the fid bound again, for the closer");
    TEST_ASSERT(plen < 0, "no peer took the slot the Tclunk kept");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&s), (u64)0, "no reservation left");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "the tag is free");
    p9_session_destroy(&s);
}

// flush(5): a reply that arrives before the Rflush is honoured as though the
// request had not been flushed. A late Rwalk binds the walk's new fid into the
// slot the walk reserved and reports it, so the client can hand the fid to the
// closer; a duplicate binds nothing; a late Rlerror binds nothing, and the
// Rflush then releases the reservation. The tag stays reserved until the
// Rflush throughout (I-10).
void test_9p_session_flushed_walk_late_reply_binds(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(drive_session_open(&s, /*root_fid=*/0), 0, "drive_session_open");
    u32 sz; u8 ty;
    struct p9_dispatch_result r;

    u32 nf = P9_NOFID;
    int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 1, g_wnames, g_wlens);
    TEST_ASSERT(len > 0, "send_walk(0->new)");
    u16 t;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
    len = p9_session_send_flush(&s, g_buf, sizeof(g_buf), t);
    TEST_ASSERT(len > 0, "send_flush(walk)");
    u16 ft;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &ft);

    int rlen = synth_rwalk_single(g_buf, sizeof(g_buf), t, P9_QTFILE, 1, 203);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0,
                   "late Rwalk absorbed");
    TEST_EXPECT_EQ((u64)r.bound_new_fid, (u64)nf, "the late bind is reported");
    TEST_ASSERT(p9_session_fid_bound(&s, nf), "the late Rwalk bound the walk's fid");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&s), (u64)0,
                   "into the walk's reserved slot");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)2,
                   "the walk's tag stays reserved until the Rflush");
    size_t bound = p9_session_n_bound_fids(&s);

    rlen = synth_rwalk_single(g_buf, sizeof(g_buf), t, P9_QTFILE, 1, 203);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0,
                   "duplicate late Rwalk absorbed");
    TEST_EXPECT_EQ((u64)r.bound_new_fid, (u64)P9_NOFID, "a duplicate binds nothing");
    TEST_EXPECT_EQ((u64)p9_session_n_bound_fids(&s), (u64)bound, "bound set unchanged");

    rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFLUSH, ft, NULL, 0);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0, "Rflush");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "the Rflush frees both tags");
    TEST_ASSERT(p9_session_fid_bound(&s, nf), "the fid stays bound for its clunk");

    // A late Rlerror binds nothing; the Rflush releases the reservation.
    u32 nf2 = P9_NOFID;
    len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf2, 1, g_wnames, g_wlens);
    TEST_ASSERT(len > 0, "send_walk(0->second)");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
    len = p9_session_send_flush(&s, g_buf, sizeof(g_buf), t);
    TEST_ASSERT(len > 0, "send_flush(second walk)");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &ft);
    rlen = synth_rlerror(g_buf, sizeof(g_buf), t, 2);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0,
                   "late Rlerror absorbed");
    TEST_EXPECT_EQ((u64)r.bound_new_fid, (u64)P9_NOFID, "an Rlerror binds nothing");
    TEST_ASSERT(!p9_session_fid_bound(&s, nf2), "the second walk's fid not bound");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&s), (u64)1,
                   "the walk keeps its reservation until the Rflush");
    rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFLUSH, ft, NULL, 0);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0, "Rflush 2");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&s), (u64)0,
                   "the Rflush released the reservation");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "all tags free");
    p9_session_destroy(&s);
}

// flush(5) for an owner that still waits: a reply that beats the Rflush is
// applied in full -- *out filled, a walk's fid bound -- yet its tag stays
// reserved until the Rflush. A duplicate then binds nothing, and a reply that
// fits no op is refused with the tag still reserved.
void test_9p_session_flushed_reply_honoured_for_waiting_owner(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(drive_session_open(&s, /*root_fid=*/0), 0, "drive_session_open");
    u32 sz; u8 ty;
    struct p9_dispatch_result r;

    u32 nf = P9_NOFID;
    int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 1, g_wnames, g_wlens);
    TEST_ASSERT(len > 0, "send_walk(0->new)");
    u16 t;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
    int rlen = synth_rwalk_single(g_buf, sizeof(g_buf), t, P9_QTFILE, 1, 204);
    TEST_EXPECT_EQ(p9_session_dispatch_flushed_rmsg(&s, g_buf, (size_t)rlen, &r), -1,
                   "refused on a tag with no flush");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)1, "the walk is untouched");

    len = p9_session_send_flush(&s, g_buf, sizeof(g_buf), t);
    TEST_ASSERT(len > 0, "send_flush(walk)");
    u16 ft;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &ft);
    rlen = synth_rwalk_single(g_buf, sizeof(g_buf), t, P9_QTFILE, 1, 204);
    TEST_EXPECT_EQ(p9_session_dispatch_flushed_rmsg(&s, g_buf, (size_t)rlen, &r), 0,
                   "the Rwalk that beat the Rflush is honoured");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TWALK, "as the walk it answers");
    TEST_EXPECT_EQ((u64)r.nwqid, (u64)1, "its qids are reported");
    TEST_EXPECT_EQ((u64)r.bound_new_fid, (u64)nf, "and its bind");
    TEST_ASSERT(p9_session_fid_bound(&s, nf), "the walked fid bound");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&s), (u64)0, "into its reserved slot");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)2,
                   "the walk's tag stays reserved until the Rflush");

    size_t bound = p9_session_n_bound_fids(&s);
    rlen = synth_rwalk_single(g_buf, sizeof(g_buf), t, P9_QTFILE, 1, 204);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0,
                   "a duplicate is absorbed ownerless");
    TEST_EXPECT_EQ((u64)r.bound_new_fid, (u64)P9_NOFID, "and binds nothing");
    TEST_EXPECT_EQ((u64)p9_session_n_bound_fids(&s), (u64)bound, "bound set unchanged");

    rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFLUSH, ft, NULL, 0);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0, "Rflush");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "the Rflush frees both tags");
    TEST_ASSERT(p9_session_fid_bound(&s, nf), "the walked fid stays bound");

    // An error reply is honoured too: the call fails with the server's errno.
    len = p9_session_send_read(&s, g_buf, sizeof(g_buf), nf, 0, 16);
    TEST_ASSERT(len > 0, "send_read(walked fid)");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
    len = p9_session_send_flush(&s, g_buf, sizeof(g_buf), t);
    TEST_ASSERT(len > 0, "send_flush(read)");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &ft);
    rlen = synth_rclunk(g_buf, sizeof(g_buf), t);
    TEST_EXPECT_EQ(p9_session_dispatch_flushed_rmsg(&s, g_buf, (size_t)rlen, &r), -1,
                   "a reply of the wrong type is refused");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)2, "with the tag still reserved");
    rlen = synth_rlerror(g_buf, sizeof(g_buf), t, 11);
    TEST_EXPECT_EQ(p9_session_dispatch_flushed_rmsg(&s, g_buf, (size_t)rlen, &r), 0,
                   "an Rlerror that beat the Rflush is honoured");
    TEST_ASSERT(r.is_error && r.ecode == 11, "with the server's errno");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)2, "the tag stays reserved");
    rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFLUSH, ft, NULL, 0);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0, "Rflush");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "all reclaimed");

    p9_session_destroy(&s);
}

// A flush that never reached the wire, for an owner that still waits: the
// retract frees the flush's tag and leaves the op LIVE -- unlike rollback's
// abandon, it still guards its fid -- and its reply completes it.
void test_9p_session_flush_retract_restores_live_op(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(drive_session_open(&s, /*root_fid=*/0), 0, "drive_session_open");
    u32 sz; u8 ty;
    u16 t;
    struct p9_dispatch_result r;

    u32 nf = P9_NOFID;
    int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 1, g_wnames, g_wlens);
    TEST_ASSERT(len > 0, "send_walk(0->new)");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
    int rlen = synth_rwalk_single(g_buf, sizeof(g_buf), t, P9_QTFILE, 1, 205);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0, "the walked fid bound");

    len = p9_session_send_fsync(&s, g_buf, sizeof(g_buf), nf, 0);
    TEST_ASSERT(len > 0, "send_fsync(walked fid)");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
    p9_session_flush_retract(&s, t);
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)1, "no-op before any flush");
    len = p9_session_send_flush(&s, g_buf, sizeof(g_buf), t);
    TEST_ASSERT(len > 0, "send_flush(fsync)");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)2, "op + flush staged");

    p9_session_flush_retract(&s, t);
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)1, "the flush's tag is freed");
    TEST_ASSERT(p9_session_send_clunk(&s, g_buf, sizeof(g_buf), nf, true) < 0,
                "the op is live again: a clunk of its fid is refused");

    rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFSYNC, t, NULL, 0);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0,
                   "its reply completes it");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TFSYNC, "as the fsync");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "and frees its tag");
    TEST_ASSERT(p9_session_send_clunk(&s, g_buf, sizeof(g_buf), nf, true) > 0,
                "then the clunk builds");

    p9_session_destroy(&s);
}

// A flushed op whose owner still waits may yet act on its fid, so it guards the
// fid like a live op: a clunk of it is refused until the reply that beat the
// Rflush has been applied, and then builds with the tag still reserved. An owner
// that dies in the wait hands the fid over at once, as #294's cancel-then-close
// needs.
void test_9p_session_flush_owner_waits_keeps_fid_live(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(drive_session_open(&s, /*root_fid=*/0), 0, "drive_session_open");
    u32 sz; u8 ty;
    u16 t, ft, ct;
    struct p9_dispatch_result r;

    u32 fids[2];
    for (u32 i = 0; i < 2; i++) {
        int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &fids[i],
                                       1, g_wnames, g_wlens);
        TEST_ASSERT(len > 0, "send_walk");
        p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
        int rlen = synth_rwalk_single(g_buf, sizeof(g_buf), t, P9_QTFILE, 1, 220 + i);
        TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0, "fid bound");
    }

    // The owner waits, and its reply beats the Rflush.
    int len = p9_session_send_fsync(&s, g_buf, sizeof(g_buf), fids[0], 0);
    TEST_ASSERT(len > 0, "send_fsync(first)");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
    len = p9_session_send_flush(&s, g_buf, sizeof(g_buf), t);
    TEST_ASSERT(len > 0, "send_flush(fsync first)");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &ft);
    p9_session_flush_owner_waits(&s, t, true);
    TEST_ASSERT(p9_session_send_clunk(&s, g_buf, sizeof(g_buf), fids[0], true) < 0,
                "while its owner waits, a clunk of its fid is refused");
    int rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFSYNC, t, NULL, 0);
    TEST_EXPECT_EQ(p9_session_dispatch_flushed_rmsg(&s, g_buf, (size_t)rlen, &r), 0,
                   "the Rfsync that beat the Rflush is honoured");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)2, "its tag stays reserved");
    len = p9_session_send_clunk(&s, g_buf, sizeof(g_buf), fids[0], true);
    TEST_ASSERT(len > 0, "the op has acted: the clunk builds");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &ct);
    rlen = synth_rclunk(g_buf, sizeof(g_buf), ct);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0, "Rclunk first");
    rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFLUSH, ft, NULL, 0);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0, "Rflush first");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "all tags free");

    // The owner dies in the wait.
    len = p9_session_send_fsync(&s, g_buf, sizeof(g_buf), fids[1], 0);
    TEST_ASSERT(len > 0, "send_fsync(second)");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
    len = p9_session_send_flush(&s, g_buf, sizeof(g_buf), t);
    TEST_ASSERT(len > 0, "send_flush(fsync second)");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &ft);
    p9_session_flush_owner_waits(&s, t, true);
    TEST_ASSERT(p9_session_send_clunk(&s, g_buf, sizeof(g_buf), fids[1], true) < 0,
                "refused while its owner waits");
    p9_session_flush_owner_waits(&s, t, false);
    len = p9_session_send_clunk(&s, g_buf, sizeof(g_buf), fids[1], true);
    TEST_ASSERT(len > 0, "its owner gone, the clunk builds before the Rflush");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &ct);
    rlen = synth_rclunk(g_buf, sizeof(g_buf), ct);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0, "Rclunk second");
    rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFLUSH, ft, NULL, 0);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0, "Rflush second");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "all reclaimed");

    p9_session_destroy(&s);
}

void test_9p_session_clunk_round_trip(void) {
    static struct p9_session s;      // under the 8192-byte frame bound
    drive_session_open(&s, /*root_fid=*/0);
    // Walk + bind a fid.
    u32 nf = P9_NOFID;
    int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 1, g_wnames, g_wlens);
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    len = synth_rwalk_single(g_buf, sizeof(g_buf), tag, P9_QTFILE, 1, 300);
    struct p9_dispatch_result r;
    p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_ASSERT(p9_session_fid_bound(&s, nf), "the fid bound after walk");

    // Clunk it.
    len = p9_session_send_clunk(&s, g_buf, sizeof(g_buf), nf, true);
    TEST_ASSERT(len > 0, "send_clunk ok");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TCLUNK, "Tclunk type");

    // Synthesize Rclunk.
    len = synth_rclunk(g_buf, sizeof(g_buf), tag);
    struct p9_dispatch_result r2;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r2);
    TEST_EXPECT_EQ(rc, 0, "dispatch Rclunk ok");
    TEST_EXPECT_EQ((u64)r2.kind, (u64)P9_TCLUNK, "result kind = TCLUNK");
    TEST_ASSERT(!p9_session_fid_bound(&s, nf), "the fid unbound after Rclunk");
    // The Rclunk frees the number: it is the lowest free again.
    u32 again = P9_NOFID;
    len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &again, 1, g_wnames, g_wlens);
    TEST_ASSERT(len > 0, "a walk after the Rclunk");
    TEST_EXPECT_EQ((u64)again, (u64)nf, "takes the clunked number again");
}

// Verifies Send-time unbind discipline: as soon as Tclunk is sent, fid
// is unbound — subsequent send_walk targeting it as src fails.
void test_9p_session_clunk_send_time_unbinds(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 nf = P9_NOFID;
    int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 1, g_wnames, g_wlens);
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    len = synth_rwalk_single(g_buf, sizeof(g_buf), tag, P9_QTFILE, 1, 0);
    struct p9_dispatch_result r;
    p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);

    // Send_clunk on the fid -- Send-time unbinds.
    len = p9_session_send_clunk(&s, g_buf, sizeof(g_buf), nf, true);
    TEST_ASSERT(len > 0, "send_clunk accepted");
    TEST_ASSERT(!p9_session_fid_bound(&s, nf), "fid unbound at Send-time of Tclunk");

    // Now attempt send_walk from it (no longer bound). Should fail.
    u32 nf2 = P9_NOFID;
    int len2 = p9_session_send_walk(&s, g_buf + len, sizeof(g_buf) - len,
                                     nf, true, &nf2, 1, g_wnames, g_wlens);
    TEST_EXPECT_EQ(len2, -1, "send_walk from unbound (post Tclunk) refused");
    // Unbound is not free: the server may hold the fid until its Rclunk, so
    // a walk from the root meanwhile is handed another number.
    len2 = p9_session_send_walk(&s, g_buf + len, sizeof(g_buf) - len,
                                0, true, &nf2, 1, g_wnames, g_wlens);
    TEST_ASSERT(len2 > 0, "a walk from the root while the Tclunk is out");
    TEST_ASSERT(nf2 != nf, "is not handed the clunked number");
}

// =============================================================================
// Rlerror surfaces ecode; does not mutate fid state (except clunk's
// Send-time unbind which already happened).
// =============================================================================

void test_9p_session_dispatch_rlerror(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    // Walk for a new fid.
    u32 nf = P9_NOFID;
    int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 1, g_wnames, g_wlens);
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);

    // Server replies Rlerror (ENOENT=2).
    len = synth_rlerror(g_buf, sizeof(g_buf), tag, 2);
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0, "dispatch Rlerror ok");
    TEST_ASSERT(r.is_error, "result.is_error = true");
    TEST_EXPECT_EQ((u64)r.ecode, (u64)2, "Rlerror ecode = ENOENT");
    // The new fid should NOT be bound (walk failed).
    TEST_ASSERT(!p9_session_fid_bound(&s, nf), "fid not bound on Rlerror for Twalk");
    // Outstanding cleared.
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "inflight cleared after Rlerror");
}

// =============================================================================
// Send-time precondition rejection paths (spec's buggy-cfg shapes).
// =============================================================================

// The session picks a walk's number, so "a walk naming the root" cannot be
// asked for any more: the rule is that the root's number is never handed out.
// A root above slot 0 puts a free slot on each side of it.
void test_9p_session_walk_to_root_refused(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(drive_session_open(&s, /*root_fid=*/1), 0, "drive_session_open(root 1)");
    u32 a = P9_NOFID, b = P9_NOFID;
    int rc = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 1, true, &a, 1, g_wnames, g_wlens);
    TEST_ASSERT(rc > 0, "first walk");
    TEST_EXPECT_EQ((u64)a, (u64)0, "takes the free slot below the root");
    rc = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 1, true, &b, 1, g_wnames, g_wlens);
    TEST_ASSERT(rc > 0, "second walk");
    TEST_EXPECT_EQ((u64)b, (u64)2, "skips the root's number");
}

// The session picks a walk's number, so a walk can no longer name a bound
// fid: the rule is that a bound fid's number is never handed out again.
void test_9p_session_walk_to_bound_fid_refused(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    // Walk + bind a fid.
    u32 nf = P9_NOFID;
    int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 1, g_wnames, g_wlens);
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    len = synth_rwalk_single(g_buf, sizeof(g_buf), tag, P9_QTFILE, 1, 0);
    struct p9_dispatch_result r;
    p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_ASSERT(p9_session_fid_bound(&s, nf), "the fid bound");
    // The next walk is handed the next free number, not the bound one.
    u32 nf2 = P9_NOFID;
    int rc = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf2, 1, g_wnames, g_wlens);
    TEST_ASSERT(rc > 0, "a second walk");
    TEST_ASSERT(nf2 != nf, "is not handed the bound fid's number");
    TEST_EXPECT_EQ((u64)nf2, (u64)(nf + 1), "but the lowest free one");
}

void test_9p_session_walk_from_unbound_fid_refused(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 nf = P9_NOFID;
    int rc = p9_session_send_walk(&s, g_buf, sizeof(g_buf),
                                   /*src=*/99 /*not bound*/, true, &nf, 1, g_wnames, g_wlens);
    TEST_EXPECT_EQ(rc, -1, "walk from unbound src refused");
}

void test_9p_session_clunk_root_refused(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    int rc = p9_session_send_clunk(&s, g_buf, sizeof(g_buf), 0 /*root*/, true);
    TEST_EXPECT_EQ(rc, -1, "clunk on root refused");
}

void test_9p_session_clunk_with_inflight_on_fid_refused(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    // Walk -> bind a fid.
    u32 nf = P9_NOFID;
    int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 1, g_wnames, g_wlens);
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    len = synth_rwalk_single(g_buf, sizeof(g_buf), tag, P9_QTFILE, 1, 0);
    struct p9_dispatch_result r;
    p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    // Issue another walk that uses it as src -- leaves an in-flight op on it.
    u32 nf2 = P9_NOFID;
    len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), nf, true, &nf2, 1, g_wnames, g_wlens);
    TEST_ASSERT(len > 0, "second walk from the fid ok");
    // Now attempt clunk on it -- refused because of the in-flight op on it.
    int rc = p9_session_send_clunk(&s, g_buf, sizeof(g_buf), nf, true);
    TEST_EXPECT_EQ(rc, -1, "clunk with in-flight op on same fid refused");
}

// Equivalent of spec's BuggyFidAfterClunkSend: after a successful Tclunk,
// subsequent ops on that fid are refused.
void test_9p_session_fid_after_clunk_refused(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    // Walk + bind a fid.
    u32 nf = P9_NOFID;
    int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 1, g_wnames, g_wlens);
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    len = synth_rwalk_single(g_buf, sizeof(g_buf), tag, P9_QTFILE, 1, 0);
    struct p9_dispatch_result r;
    p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    // Clunk + dispatch Rclunk -> fid fully released.
    len = p9_session_send_clunk(&s, g_buf, sizeof(g_buf), nf, true);
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    len = synth_rclunk(g_buf, sizeof(g_buf), tag);
    p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_ASSERT(!p9_session_fid_bound(&s, nf), "the fid fully clunked");
    // Subsequent walk from it -> refused.
    u32 nf2 = P9_NOFID;
    int rc = p9_session_send_walk(&s, g_buf, sizeof(g_buf), nf, true, &nf2, 1, g_wnames, g_wlens);
    TEST_EXPECT_EQ(rc, -1, "send_walk from post-clunk fid refused (I-11 fid-after-clunk)");
}

// =============================================================================
// Dispatch rejection paths.
// =============================================================================

void test_9p_session_dispatch_wrong_tag_rejected(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    // No outstanding ops; synthesize an Rwalk with arbitrary tag.
    int len = synth_rwalk_single(g_buf, sizeof(g_buf), 3, P9_QTFILE, 1, 0);
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, -1, "dispatch with unmatched tag rejected");
}

void test_9p_session_dispatch_wrong_type_rejected(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    // Send Twalk; dispatch a synthesized Rclunk under the SAME tag.
    u32 nf = P9_NOFID;
    int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 1, g_wnames, g_wlens);
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    len = synth_rclunk(g_buf, sizeof(g_buf), tag);
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, -1, "dispatch Rclunk against outstanding Twalk rejected");
}

// =============================================================================
// State-machine gating.
// =============================================================================

void test_9p_session_close_with_inflight_refused(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    // Issue a walk to get an inflight op.
    u32 nf = P9_NOFID;
    int len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 1, g_wnames, g_wlens);
    TEST_ASSERT(len > 0, "walk ok");
    int rc = p9_session_close(&s);
    TEST_EXPECT_EQ(rc, -1, "close with inflight refused");
}

void test_9p_session_state_gate_send_walk_before_open(void) {
    struct p9_session s;
    p9_session_init(&s, 0, 8192);
    // In INIT state: send_walk refused.
    u32 nf = P9_NOFID;
    int rc = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 1, g_wnames, g_wlens);
    TEST_EXPECT_EQ(rc, -1, "send_walk in INIT state refused");
    // Drive to VERSIONED.
    int len = p9_session_send_version(&s, g_buf, sizeof(g_buf), NULL, 0);
    (void)len;
    len = synth_rversion(g_buf, sizeof(g_buf), 8192);
    struct p9_dispatch_result r;
    p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    // Still refused in VERSIONED.
    rc = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &nf, 1, g_wnames, g_wlens);
    TEST_EXPECT_EQ(rc, -1, "send_walk in VERSIONED state refused");
}

// =============================================================================
// IO family (P5-wire-io): end-to-end tests for Tlopen, Tlcreate, Tread,
// Twrite + their R-messages. Each drives a session to OPEN, walks a fid,
// then exercises the IO op + dispatch.
// =============================================================================

// Synthesize Rlopen / Rlcreate (identical body shape: qid + iounit).
static int synth_ropen_create(u8 *out, size_t cap, u8 type, u16 tag,
                                u8 qtype, u32 qver, u64 qpath, u32 iounit) {
    u8 body[P9_QID_LEN + 4];
    body[0] = qtype;
    for (int i = 0; i < 4; i++) body[1 + i] = (u8)((qver >> (i * 8)) & 0xff);
    for (int i = 0; i < 8; i++) body[5 + i] = (u8)((qpath >> (i * 8)) & 0xff);
    for (int i = 0; i < 4; i++) body[P9_QID_LEN + i] = (u8)((iounit >> (i * 8)) & 0xff);
    return synth_rmsg(out, cap, type, tag, body, sizeof(body));
}

// Synthesize Rread with the given payload bytes. count is encoded as the
// payload length.
static int synth_rread(u8 *out, size_t cap, u16 tag,
                        const u8 *payload, u32 payload_len) {
    u8 body[1024];
    if ((size_t)payload_len + 4 > sizeof(body)) return -1;
    for (int i = 0; i < 4; i++) body[i] = (u8)((payload_len >> (i * 8)) & 0xff);
    for (u32 i = 0; i < payload_len; i++) body[4 + i] = payload[i];
    return synth_rmsg(out, cap, P9_RREAD, tag, body, (size_t)(4 + payload_len));
}

// Synthesize Rwrite with the given accepted-count.
static int synth_rwrite(u8 *out, size_t cap, u16 tag, u32 count) {
    u8 body[4];
    for (int i = 0; i < 4; i++) body[i] = (u8)((count >> (i * 8)) & 0xff);
    return synth_rmsg(out, cap, P9_RWRITE, tag, body, sizeof(body));
}

// Walk root -> a new fid + dispatch Rwalk, leaving the fid the session
// picked bound + ready for IO, its number in *new_fid. Returns 0 on success,
// -1 on failure.
static int walk_to(struct p9_session *s, u32 *new_fid) {
    int len = p9_session_send_walk(s, g_buf, sizeof(g_buf),
                                    /*src=*/s->root_fid, true, new_fid,
                                    1, g_wnames, g_wlens);
    if (len < 0) return -1;
    u32 sz; u8 ty; u16 tag;
    if (p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag) < 0) return -1;
    len = synth_rwalk_single(g_buf, sizeof(g_buf), tag, P9_QTFILE, 0, 0);
    if (len < 0) return -1;
    struct p9_dispatch_result r;
    return p9_session_dispatch_rmsg(s, g_buf, (size_t)len, &r);
}

void test_9p_session_lopen_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, /*root_fid=*/0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    int len = p9_session_send_lopen(&s, g_buf, sizeof(g_buf), fid, /*flags=*/0);
    TEST_ASSERT(len > 0, "send_lopen ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TLOPEN, "Tlopen type");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)1, "lopen inflight = 1");

    // Synthesize Rlopen.
    len = synth_ropen_create(g_buf, sizeof(g_buf), P9_RLOPEN, tag,
                              P9_QTFILE, 5, 555ull, 4096u);
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                            "dispatch Rlopen ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TLOPEN,      "result kind = TLOPEN");
    TEST_EXPECT_EQ(r.open_qid.path, (u64)555,        "Rlopen qid.path");
    TEST_EXPECT_EQ((u64)r.open_iounit, (u64)4096,    "Rlopen iounit");
    // Fid stays bound.
    TEST_ASSERT(p9_session_fid_bound(&s, fid),        "the fid still bound after Rlopen");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "no inflight post-dispatch");
}

void test_9p_session_lcreate_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid (parent dir)");

    const u8 name[] = {'n','e','w'};
    int len = p9_session_send_lcreate(&s, g_buf, sizeof(g_buf),
                                       fid, name, sizeof(name),
                                       /*flags=*/0x42u, /*mode=*/0644u, /*gid=*/0);
    TEST_ASSERT(len > 0, "send_lcreate ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TLCREATE, "Tlcreate type");

    len = synth_ropen_create(g_buf, sizeof(g_buf), P9_RLCREATE, tag,
                              P9_QTFILE, 1, 777ull, 0);
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                            "dispatch Rlcreate ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TLCREATE,    "result kind = TLCREATE");
    TEST_EXPECT_EQ(r.open_qid.path, (u64)777,        "Rlcreate qid.path");
    TEST_ASSERT(p9_session_fid_bound(&s, fid),        "the fid still bound (now to new file)");
}

void test_9p_session_read_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    int len = p9_session_send_read(&s, g_buf, sizeof(g_buf),
                                    fid, /*offset=*/0, /*count=*/256);
    TEST_ASSERT(len > 0, "send_read ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TREAD, "Tread type");

    const u8 payload[] = {'h','i','!'};
    len = synth_rread(g_buf, sizeof(g_buf), tag, payload, (u32)sizeof(payload));
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                                "dispatch Rread ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TREAD,           "result kind = TREAD");
    TEST_EXPECT_EQ((u64)r.read_count, (u64)sizeof(payload), "Rread count");
    TEST_ASSERT(r.read_data != NULL,                     "Rread data non-null");
    for (size_t i = 0; i < sizeof(payload); i++) {
        TEST_ASSERT(r.read_data[i] == payload[i],        "Rread data byte mismatch");
    }
}

void test_9p_session_write_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    const u8 payload[] = {'b','y','t','e','s'};
    int len = p9_session_send_write(&s, g_buf, sizeof(g_buf),
                                     fid, /*offset=*/0,
                                     (u32)sizeof(payload), payload);
    TEST_ASSERT(len > 0, "send_write ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TWRITE, "Twrite type");

    len = synth_rwrite(g_buf, sizeof(g_buf), tag, (u32)sizeof(payload));
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                                "dispatch Rwrite ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TWRITE,          "result kind = TWRITE");
    TEST_EXPECT_EQ((u64)r.write_count, (u64)sizeof(payload), "Rwrite count");
}

// Tlopen on a fid with another op in flight on it: refused.
void test_9p_session_lopen_with_inflight_on_fid_refused(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    // First lopen: accepted.
    int len = p9_session_send_lopen(&s, g_buf, sizeof(g_buf), fid, 0);
    TEST_ASSERT(len > 0, "first lopen accepted");

    // Second lopen on same fid while first is in flight: refused.
    int rc = p9_session_send_lopen(&s, g_buf, sizeof(g_buf), fid, 0);
    TEST_EXPECT_EQ(rc, -1, "concurrent lopen on same fid refused");
}

// Tread permits concurrent ops on the same fid (offset is explicit).
void test_9p_session_read_permits_concurrent(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    int len1 = p9_session_send_read(&s, g_buf, sizeof(g_buf),
                                     fid, /*offset=*/0, /*count=*/256);
    TEST_ASSERT(len1 > 0, "first read accepted");

    // Need separate buffer for the second message (g_buf is shared).
    static u8 buf2[1024];
    int len2 = p9_session_send_read(&s, buf2, sizeof(buf2),
                                     fid, /*offset=*/256, /*count=*/256);
    TEST_ASSERT(len2 > 0, "concurrent read on same fid accepted");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)2, "two reads inflight");
}

void test_9p_session_io_from_unbound_fid_refused(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    // Fid 99 is never bound.
    int rc = p9_session_send_lopen(&s, g_buf, sizeof(g_buf), 99, 0);
    TEST_EXPECT_EQ(rc, -1, "lopen on unbound fid refused");
    rc = p9_session_send_read(&s, g_buf, sizeof(g_buf), 99, 0, 1);
    TEST_EXPECT_EQ(rc, -1, "read on unbound fid refused");
    rc = p9_session_send_write(&s, g_buf, sizeof(g_buf), 99, 0, 1, (const u8 *)"x");
    TEST_EXPECT_EQ(rc, -1, "write on unbound fid refused");
    const u8 name[] = {'x'};
    rc = p9_session_send_lcreate(&s, g_buf, sizeof(g_buf), 99,
                                  name, sizeof(name), 0, 0, 0);
    TEST_EXPECT_EQ(rc, -1, "lcreate on unbound fid refused");
}

void test_9p_session_io_before_open_refused(void) {
    struct p9_session s;
    p9_session_init(&s, /*root_fid=*/0, 8192);
    // In INIT state: every IO send refused.
    int rc = p9_session_send_lopen(&s, g_buf, sizeof(g_buf), 0, 0);
    TEST_EXPECT_EQ(rc, -1, "lopen in INIT state refused");
    rc = p9_session_send_read(&s, g_buf, sizeof(g_buf), 0, 0, 1);
    TEST_EXPECT_EQ(rc, -1, "read in INIT state refused");
    rc = p9_session_send_write(&s, g_buf, sizeof(g_buf), 0, 0, 1, (const u8 *)"x");
    TEST_EXPECT_EQ(rc, -1, "write in INIT state refused");
    const u8 name[] = {'x'};
    rc = p9_session_send_lcreate(&s, g_buf, sizeof(g_buf), 0,
                                  name, sizeof(name), 0, 0, 0);
    TEST_EXPECT_EQ(rc, -1, "lcreate in INIT state refused");
}

// =============================================================================
// Metadata family (P5-wire-meta): end-to-end tests for Tgetattr / Tsetattr
// / Treaddir / Tstatfs / Tfsync.
// =============================================================================

// Synthesize Rgetattr with a small but distinguishable attribute record.
// Body shape: 8 (valid) + 13 (qid) + 12 (3 u32) + 15*8 (15 u64) = 153 bytes.
static int synth_rgetattr(u8 *out, size_t cap, u16 tag) {
    u8 body[8 + P9_QID_LEN + 4 * 3 + 8 * 15];
    size_t off = 0;
    int rc;
    rc = p9_pack_u64(body + off, sizeof(body) - off, P9_GETATTR_BASIC); off += (size_t)rc;
    struct p9_qid q = { .type = P9_QTFILE, .version = 3, .path = 808 };
    rc = p9_pack_qid(body + off, sizeof(body) - off, &q);  off += (size_t)rc;
    rc = p9_pack_u32(body + off, sizeof(body) - off, 0644u); off += (size_t)rc;  // mode
    rc = p9_pack_u32(body + off, sizeof(body) - off, 0u);    off += (size_t)rc;  // uid
    rc = p9_pack_u32(body + off, sizeof(body) - off, 0u);    off += (size_t)rc;  // gid
    rc = p9_pack_u64(body + off, sizeof(body) - off, 1ull);  off += (size_t)rc;  // nlink
    rc = p9_pack_u64(body + off, sizeof(body) - off, 0ull);  off += (size_t)rc;  // rdev
    rc = p9_pack_u64(body + off, sizeof(body) - off, 999ull);off += (size_t)rc;  // size
    rc = p9_pack_u64(body + off, sizeof(body) - off, 4096ull);off += (size_t)rc; // blksize
    rc = p9_pack_u64(body + off, sizeof(body) - off, 2ull);  off += (size_t)rc;  // blocks
    for (int i = 0; i < 8; i++) {
        rc = p9_pack_u64(body + off, sizeof(body) - off, (u64)(0x200 + i));
        off += (size_t)rc;
    }
    rc = p9_pack_u64(body + off, sizeof(body) - off, 0ull);  off += (size_t)rc;  // gen
    rc = p9_pack_u64(body + off, sizeof(body) - off, 0ull);  off += (size_t)rc;  // data_version
    return synth_rmsg(out, cap, P9_RGETATTR, tag, body, off);
}

static int synth_rsetattr(u8 *out, size_t cap, u16 tag) {
    return synth_rmsg(out, cap, P9_RSETATTR, tag, NULL, 0);
}

static int synth_rreaddir(u8 *out, size_t cap, u16 tag,
                           const u8 *payload, u32 payload_len) {
    u8 body[256];
    if ((size_t)payload_len + 4 > sizeof(body)) return -1;
    for (int i = 0; i < 4; i++) body[i] = (u8)((payload_len >> (i * 8)) & 0xff);
    for (u32 i = 0; i < payload_len; i++) body[4 + i] = payload[i];
    return synth_rmsg(out, cap, P9_RREADDIR, tag, body, (size_t)(4 + payload_len));
}

static int synth_rstatfs(u8 *out, size_t cap, u16 tag) {
    u8 body[60];
    size_t off = 0;
    int rc;
    rc = p9_pack_u32(body + off, sizeof(body) - off, 0x53544D31u); off += (size_t)rc;
    rc = p9_pack_u32(body + off, sizeof(body) - off, 4096u);       off += (size_t)rc;
    rc = p9_pack_u64(body + off, sizeof(body) - off, 1000ull);     off += (size_t)rc;
    rc = p9_pack_u64(body + off, sizeof(body) - off, 500ull);      off += (size_t)rc;
    rc = p9_pack_u64(body + off, sizeof(body) - off, 250ull);      off += (size_t)rc;
    rc = p9_pack_u64(body + off, sizeof(body) - off, 64ull);       off += (size_t)rc;
    rc = p9_pack_u64(body + off, sizeof(body) - off, 16ull);       off += (size_t)rc;
    rc = p9_pack_u64(body + off, sizeof(body) - off, 0xCAFEull);   off += (size_t)rc;
    rc = p9_pack_u32(body + off, sizeof(body) - off, 255u);        off += (size_t)rc;
    return synth_rmsg(out, cap, P9_RSTATFS, tag, body, off);
}

static int synth_rfsync(u8 *out, size_t cap, u16 tag) {
    return synth_rmsg(out, cap, P9_RFSYNC, tag, NULL, 0);
}

// A result is a reader's local: before a reply is parsed into it, whatever that kernel
// stack held is there. `at` is a record's padding, which no field's write reaches, and a
// ring hands the record to user memory whole (LOOM_OP_GETATTR, LOOM_OP_STATFS).
static void soil_result(struct p9_dispatch_result *r) {
    for (size_t i = 0; i < sizeof(*r); i++) ((u8 *)r)[i] = 0xA5u;
}

static bool gap_is_clear(const void *record, size_t at, size_t end) {
    if (at >= end) return false;             // the record has no padding there any more
    for (; at < end; at++)
        if (((const u8 *)record)[at] != 0) return false;
    return true;
}

void test_9p_session_getattr_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, /*root_fid=*/0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    int len = p9_session_send_getattr(&s, g_buf, sizeof(g_buf),
                                       fid, P9_GETATTR_BASIC);
    TEST_ASSERT(len > 0, "send_getattr ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TGETATTR, "Tgetattr type");

    len = synth_rgetattr(g_buf, sizeof(g_buf), tag);
    struct p9_dispatch_result r;
    soil_result(&r);
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                                "dispatch Rgetattr ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TGETATTR,        "result kind = TGETATTR");
    TEST_EXPECT_EQ(r.body.attr.valid, (u64)P9_GETATTR_BASIC,  "Rgetattr valid round-trip");
    TEST_EXPECT_EQ(r.body.attr.qid.path, (u64)808,            "Rgetattr qid.path");
    TEST_EXPECT_EQ((u64)r.body.attr.mode, (u64)0644,          "Rgetattr mode");
    TEST_EXPECT_EQ(r.body.attr.size, (u64)999,                "Rgetattr size");
    size_t qid = __builtin_offsetof(struct p9_attr, qid);
    TEST_ASSERT(gap_is_clear(&r.body.attr, qid + __builtin_offsetof(struct p9_qid, type) + 1u,
                             qid + __builtin_offsetof(struct p9_qid, version)),
        "nothing of the stack is left behind the qid's type");
    TEST_ASSERT(gap_is_clear(&r.body.attr, __builtin_offsetof(struct p9_attr, gid) + sizeof(u32),
                             __builtin_offsetof(struct p9_attr, nlink)),
        "nothing of the stack is left behind the gid");
}

void test_9p_session_setattr_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    struct p9_setattr sa = {
        .valid = P9_SETATTR_MODE,
        .mode  = 0755u,
    };
    int len = p9_session_send_setattr(&s, g_buf, sizeof(g_buf), fid, &sa);
    TEST_ASSERT(len > 0, "send_setattr ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TSETATTR, "Tsetattr type");

    len = synth_rsetattr(g_buf, sizeof(g_buf), tag);
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                          "dispatch Rsetattr ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TSETATTR,  "result kind = TSETATTR");
    TEST_ASSERT(p9_session_fid_bound(&s, fid),      "the fid still bound after Rsetattr");
}

void test_9p_session_readdir_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    int len = p9_session_send_readdir(&s, g_buf, sizeof(g_buf),
                                       fid, /*offset*/ 0, /*count*/ 4096);
    TEST_ASSERT(len > 0, "send_readdir ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TREADDIR, "Treaddir type");

    // Dirent stream: one entry "x"
    u8 ent[64];
    size_t epos = 0;
    int rc;
    struct p9_qid q = { .type = P9_QTFILE, .version = 0, .path = 7 };
    rc = p9_pack_qid(ent + epos, sizeof(ent) - epos, &q);   epos += (size_t)rc;
    rc = p9_pack_u64(ent + epos, sizeof(ent) - epos, 1ull); epos += (size_t)rc;
    rc = p9_pack_u8 (ent + epos, sizeof(ent) - epos, 8u);   epos += (size_t)rc;  // DT_REG
    rc = p9_pack_str(ent + epos, sizeof(ent) - epos, (const u8 *)"x", 1);
    epos += (size_t)rc;

    len = synth_rreaddir(g_buf, sizeof(g_buf), tag, ent, (u32)epos);
    struct p9_dispatch_result r;
    rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                                  "dispatch Rreaddir ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TREADDIR,          "result kind = TREADDIR");
    TEST_EXPECT_EQ((u64)r.readdir_count, (u64)epos,        "readdir count");
    TEST_ASSERT(r.readdir_data != NULL,                    "readdir data non-null");
    // Parse the first dirent.
    struct p9_qid dq = { 0 };
    u64 dent_off = 0;
    u8 dent_type = 0;
    const u8 *name_ptr = NULL;
    u16 name_len = 0;
    int dn = p9_unpack_dirent(r.readdir_data, (size_t)r.readdir_count,
                                &dq, &dent_off, &dent_type, &name_ptr, &name_len);
    TEST_EXPECT_EQ((u64)dn, (u64)epos,             "dirent total len");
    TEST_EXPECT_EQ(dq.path, (u64)7,                "dirent qid.path");
    TEST_EXPECT_EQ((u64)name_len, (u64)1,          "dirent name len");
    TEST_ASSERT(name_ptr != NULL && name_ptr[0] == 'x', "dirent name byte");
}

void test_9p_session_statfs_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    int len = p9_session_send_statfs(&s, g_buf, sizeof(g_buf), fid);
    TEST_ASSERT(len > 0, "send_statfs ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TSTATFS, "Tstatfs type");

    len = synth_rstatfs(g_buf, sizeof(g_buf), tag);
    struct p9_dispatch_result r;
    soil_result(&r);
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                                "dispatch Rstatfs ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TSTATFS,         "result kind = TSTATFS");
    TEST_EXPECT_EQ((u64)r.body.statfs.type, (u64)0x53544D31u, "statfs.type round-trip");
    TEST_EXPECT_EQ((u64)r.body.statfs.bsize, (u64)4096,       "statfs.bsize");
    TEST_EXPECT_EQ(r.body.statfs.blocks, (u64)1000,           "statfs.blocks");
    TEST_EXPECT_EQ(r.body.statfs.fsid, (u64)0xCAFE,           "statfs.fsid");
    TEST_ASSERT(gap_is_clear(&r.body.statfs, __builtin_offsetof(struct p9_statfs, namelen) + sizeof(u32),
                             sizeof(struct p9_statfs)),
        "nothing of the stack is left behind the last field");
}

// Weft-6a-1: send_weft (read-shaped) -> dispatch Rweft -> the share_id +
// ring geometry surface in dispatch_result.weft_geom (by value, no rmsg alias).
void test_9p_session_weft_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    int len = p9_session_send_weft(&s, g_buf, sizeof(g_buf), fid);
    TEST_ASSERT(len > 0, "send_weft ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TWEFT, "Tweft type");

    struct p9_weft_geom geom = {
        .share_id     = 0xDEADBEEFCAFEF00DULL,
        .ring_size    = 0x00008000,   // 32 KiB
        .ring_entries = 128,
    };
    len = p9_build_rweft(g_buf, sizeof(g_buf), tag, &geom);
    TEST_ASSERT(len > 0, "build_rweft ok");
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                                            "dispatch Rweft ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TWEFT,                       "result kind = TWEFT");
    TEST_EXPECT_EQ(r.weft_geom.share_id, (u64)0xDEADBEEFCAFEF00DULL, "weft_geom.share_id round-trip");
    TEST_EXPECT_EQ((u64)r.weft_geom.ring_size, (u64)0x00008000,      "weft_geom.ring_size");
    TEST_EXPECT_EQ((u64)r.weft_geom.ring_entries, (u64)128,          "weft_geom.ring_entries");
}

// Weft-6b-2a: send_weftio (the data drive) -> dispatch Rweftio -> the moved-byte
// count surfaces in dispatch_result.weftio_count (by value, no rmsg alias).
void test_9p_session_weftio_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    int len = p9_session_send_weftio(&s, g_buf, sizeof(g_buf), fid,
                                     /*off=*/0x200u, /*len=*/0x1000u, WEFT_DIR_WRITE);
    TEST_ASSERT(len > 0, "send_weftio ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TWEFTIO, "Tweftio type");

    len = p9_build_rweftio(g_buf, sizeof(g_buf), tag, /*count=*/0x0FA0u);  // 4000
    TEST_ASSERT(len > 0, "build_rweftio ok");
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                           "dispatch Rweftio ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TWEFTIO,    "result kind = TWEFTIO");
    TEST_EXPECT_EQ((u64)r.weftio_count, (u64)0x0FA0u, "weftio_count round-trip");
}

void test_9p_session_fsync_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    int len = p9_session_send_fsync(&s, g_buf, sizeof(g_buf),
                                     fid, /*datasync*/ 1);
    TEST_ASSERT(len > 0, "send_fsync ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TFSYNC, "Tfsync type");

    len = synth_rfsync(g_buf, sizeof(g_buf), tag);
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                       "dispatch Rfsync ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TFSYNC, "result kind = TFSYNC");
}

void test_9p_session_setattr_with_inflight_on_fid_refused(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    // First setattr in flight.
    struct p9_setattr sa = { .valid = P9_SETATTR_MODE, .mode = 0644u };
    int len = p9_session_send_setattr(&s, g_buf, sizeof(g_buf), fid, &sa);
    TEST_ASSERT(len > 0, "first setattr accepted");

    // Second setattr on same fid: refused.
    int rc = p9_session_send_setattr(&s, g_buf, sizeof(g_buf), fid, &sa);
    TEST_EXPECT_EQ(rc, -1, "concurrent setattr on same fid refused");
}

// A Tflush acts on no fid, so while one is in flight an op on the root fid --
// a setattr of a raw attach root fd -- still builds. A live op on the root fid
// does hold it (the control).
void test_9p_session_flush_names_no_fid(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(drive_session_open(&s, /*root_fid=*/0), 0, "drive_session_open");
    u32 sz; u8 ty;
    u16 t, ft, st;
    struct p9_dispatch_result r;
    struct p9_setattr sa = { .valid = P9_SETATTR_MODE, .mode = 0755u };

    int len = p9_session_send_fsync(&s, g_buf, sizeof(g_buf), 0, 0);
    TEST_ASSERT(len > 0, "send_fsync(root)");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
    TEST_ASSERT(p9_session_send_setattr(&s, g_buf, sizeof(g_buf), 0, &sa) < 0,
                "a live op on the root fid refuses a setattr of it");
    int rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFSYNC, t, NULL, 0);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0, "Rfsync root");

    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");
    len = p9_session_send_fsync(&s, g_buf, sizeof(g_buf), fid, 0);
    TEST_ASSERT(len > 0, "send_fsync(fid)");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
    len = p9_session_send_flush(&s, g_buf, sizeof(g_buf), t);
    TEST_ASSERT(len > 0, "send_flush(fsync)");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &ft);
    len = p9_session_send_setattr(&s, g_buf, sizeof(g_buf), 0, &sa);
    TEST_ASSERT(len > 0, "a Tflush in flight does not hold the root fid");
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &st);
    rlen = synth_rsetattr(g_buf, sizeof(g_buf), st);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0, "Rsetattr root");
    rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFLUSH, ft, NULL, 0);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0, "Rflush");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "all tags free");

    p9_session_destroy(&s);
}

void test_9p_session_getattr_permits_concurrent(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    int len1 = p9_session_send_getattr(&s, g_buf, sizeof(g_buf),
                                        fid, P9_GETATTR_BASIC);
    TEST_ASSERT(len1 > 0, "first getattr accepted");

    static u8 buf2[1024];
    int len2 = p9_session_send_getattr(&s, buf2, sizeof(buf2),
                                        fid, P9_GETATTR_ALL);
    TEST_ASSERT(len2 > 0, "concurrent getattr on same fid accepted");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)2, "two getattrs inflight");
}

void test_9p_session_meta_from_unbound_fid_refused(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    // Fid 88 never bound.
    int rc = p9_session_send_getattr(&s, g_buf, sizeof(g_buf), 88, 0);
    TEST_EXPECT_EQ(rc, -1, "getattr on unbound fid refused");
    struct p9_setattr sa = { .valid = 0 };
    rc = p9_session_send_setattr(&s, g_buf, sizeof(g_buf), 88, &sa);
    TEST_EXPECT_EQ(rc, -1, "setattr on unbound fid refused");
    rc = p9_session_send_readdir(&s, g_buf, sizeof(g_buf), 88, 0, 4096);
    TEST_EXPECT_EQ(rc, -1, "readdir on unbound fid refused");
    rc = p9_session_send_statfs(&s, g_buf, sizeof(g_buf), 88);
    TEST_EXPECT_EQ(rc, -1, "statfs on unbound fid refused");
    rc = p9_session_send_fsync(&s, g_buf, sizeof(g_buf), 88, 0);
    TEST_EXPECT_EQ(rc, -1, "fsync on unbound fid refused");
}

// =============================================================================
// Mutation family (P5-wire-mutation): end-to-end tests.
// =============================================================================

static int synth_empty_r2(u8 *out, size_t cap, u8 type, u16 tag) {
    return synth_rmsg(out, cap, type, tag, NULL, 0);
}

static int synth_qid_r2(u8 *out, size_t cap, u8 type, u16 tag,
                          u8 qtype, u32 qver, u64 qpath) {
    u8 body[P9_QID_LEN];
    body[0] = qtype;
    for (int i = 0; i < 4; i++) body[1 + i] = (u8)((qver >> (i * 8)) & 0xff);
    for (int i = 0; i < 8; i++) body[5 + i] = (u8)((qpath >> (i * 8)) & 0xff);
    return synth_rmsg(out, cap, type, tag, body, sizeof(body));
}

static int synth_readlink(u8 *out, size_t cap, u16 tag,
                            const u8 *target, u16 target_len) {
    u8 body[256];
    if ((size_t)target_len + 2 > sizeof(body)) return -1;
    body[0] = (u8)(target_len & 0xff);
    body[1] = (u8)((target_len >> 8) & 0xff);
    for (u16 i = 0; i < target_len; i++) body[2 + i] = target[i];
    return synth_rmsg(out, cap, P9_RREADLINK, tag, body, (size_t)(2 + target_len));
}

void test_9p_session_symlink_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    const u8 name[]   = {'a'};
    const u8 symtgt[] = {'t', 'g', 't'};
    int len = p9_session_send_symlink(&s, g_buf, sizeof(g_buf),
                                       fid, name, sizeof(name),
                                       symtgt, sizeof(symtgt), /*gid*/ 0);
    TEST_ASSERT(len > 0, "send_symlink ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TSYMLINK, "Tsymlink type");

    len = synth_qid_r2(g_buf, sizeof(g_buf), P9_RSYMLINK, tag,
                        P9_QTSYMLINK, 0, 100);
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                                "dispatch Rsymlink ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TSYMLINK,        "result kind = TSYMLINK");
    TEST_EXPECT_EQ((u64)r.created_qid.type, (u64)P9_QTSYMLINK,
                                                         "Rsymlink created_qid.type");
    TEST_EXPECT_EQ(r.created_qid.path, (u64)100,         "Rsymlink created_qid.path");
}

void test_9p_session_mknod_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    const u8 name[] = {'n'};
    int len = p9_session_send_mknod(&s, g_buf, sizeof(g_buf),
                                     fid, name, sizeof(name),
                                     /*mode*/ 020666u, 1, 3, /*gid*/ 0);
    TEST_ASSERT(len > 0, "send_mknod ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TMKNOD, "Tmknod type");

    len = synth_qid_r2(g_buf, sizeof(g_buf), P9_RMKNOD, tag,
                        P9_QTFILE, 0, 200);
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                          "dispatch Rmknod ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TMKNOD,    "result kind = TMKNOD");
    TEST_EXPECT_EQ(r.created_qid.path, (u64)200,   "Rmknod created_qid.path");
}

void test_9p_session_rename_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID, dfid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");
    TEST_EXPECT_EQ(walk_to(&s, &dfid), 0, "walk to a new fid (target dir)");

    const u8 name[] = {'n', 'e', 'w'};
    int len = p9_session_send_rename(&s, g_buf, sizeof(g_buf),
                                      /*fid*/ fid, /*dfid*/ dfid,
                                      name, sizeof(name));
    TEST_ASSERT(len > 0, "send_rename ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TRENAME, "Trename type");

    len = synth_empty_r2(g_buf, sizeof(g_buf), P9_RRENAME, tag);
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                          "dispatch Rrename ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TRENAME,   "result kind = TRENAME");
    TEST_ASSERT(p9_session_fid_bound(&s, fid),      "the fid still bound after Rrename");
}

void test_9p_session_readlink_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    int len = p9_session_send_readlink(&s, g_buf, sizeof(g_buf), fid);
    TEST_ASSERT(len > 0, "send_readlink ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TREADLINK, "Treadlink type");

    const u8 tgt[] = {'/', 't', 'g', 't'};
    len = synth_readlink(g_buf, sizeof(g_buf), tag, tgt, (u16)sizeof(tgt));
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                                          "dispatch Rreadlink ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TREADLINK,                 "result kind = TREADLINK");
    TEST_EXPECT_EQ((u64)r.readlink_target_len, (u64)sizeof(tgt),   "Rreadlink target len");
    TEST_ASSERT(r.readlink_target != NULL,                         "Rreadlink target non-null");
    for (size_t i = 0; i < sizeof(tgt); i++) {
        TEST_ASSERT(r.readlink_target[i] == tgt[i], "Rreadlink target byte mismatch");
    }
}

void test_9p_session_link_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 dfid = P9_NOFID, fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &dfid), 0, "walk to a new fid");
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    const u8 name[] = {'a'};
    int len = p9_session_send_link(&s, g_buf, sizeof(g_buf),
                                    /*dfid*/ dfid, /*fid*/ fid,
                                    name, sizeof(name));
    TEST_ASSERT(len > 0, "send_link ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TLINK, "Tlink type");

    len = synth_empty_r2(g_buf, sizeof(g_buf), P9_RLINK, tag);
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                       "dispatch Rlink ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TLINK,  "result kind = TLINK");
}

void test_9p_session_mkdir_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    const u8 name[] = {'d'};
    int len = p9_session_send_mkdir(&s, g_buf, sizeof(g_buf),
                                     fid, name, sizeof(name),
                                     /*mode*/ 0755, /*gid*/ 0);
    TEST_ASSERT(len > 0, "send_mkdir ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TMKDIR, "Tmkdir type");

    len = synth_qid_r2(g_buf, sizeof(g_buf), P9_RMKDIR, tag,
                        P9_QTDIR, 0, 300);
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                                "dispatch Rmkdir ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TMKDIR,          "result kind = TMKDIR");
    TEST_EXPECT_EQ((u64)r.created_qid.type, (u64)P9_QTDIR, "Rmkdir created_qid.type");
    TEST_EXPECT_EQ(r.created_qid.path, (u64)300,         "Rmkdir created_qid.path");
}

void test_9p_session_renameat_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 olddir = P9_NOFID, newdir = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &olddir), 0, "walk to a new fid");
    TEST_EXPECT_EQ(walk_to(&s, &newdir), 0, "walk to a new fid");

    const u8 oldn[] = {'o'};
    const u8 newn[] = {'n'};
    int len = p9_session_send_renameat(&s, g_buf, sizeof(g_buf),
                                        olddir, oldn, sizeof(oldn),
                                        newdir, newn, sizeof(newn));
    TEST_ASSERT(len > 0, "send_renameat ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TRENAMEAT, "Trenameat type");

    len = synth_empty_r2(g_buf, sizeof(g_buf), P9_RRENAMEAT, tag);
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                              "dispatch Rrenameat ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TRENAMEAT,     "result kind = TRENAMEAT");
}

void test_9p_session_unlinkat_round_trip(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    const u8 name[] = {'x'};
    int len = p9_session_send_unlinkat(&s, g_buf, sizeof(g_buf),
                                        fid, name, sizeof(name), /*flags*/ 0);
    TEST_ASSERT(len > 0, "send_unlinkat ok");
    u32 sz; u8 ty; u16 tag;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &tag);
    TEST_EXPECT_EQ((u64)ty, (u64)P9_TUNLINKAT, "Tunlinkat type");

    len = synth_empty_r2(g_buf, sizeof(g_buf), P9_RUNLINKAT, tag);
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)len, &r);
    TEST_EXPECT_EQ(rc, 0,                              "dispatch Runlinkat ok");
    TEST_EXPECT_EQ((u64)r.kind, (u64)P9_TUNLINKAT,     "result kind = TUNLINKAT");
}

void test_9p_session_rename_with_inflight_on_fid_refused(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID, dfid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");
    TEST_EXPECT_EQ(walk_to(&s, &dfid), 0, "walk to a new fid");

    const u8 name[] = {'a'};
    int len = p9_session_send_rename(&s, g_buf, sizeof(g_buf),
                                      fid, dfid, name, sizeof(name));
    TEST_ASSERT(len > 0, "first rename accepted");
    int rc = p9_session_send_rename(&s, g_buf, sizeof(g_buf),
                                     fid, dfid, name, sizeof(name));
    TEST_EXPECT_EQ(rc, -1, "concurrent rename on same fid refused");
}

void test_9p_session_unlinkat_permits_concurrent(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    u32 fid = P9_NOFID;
    TEST_EXPECT_EQ(walk_to(&s, &fid), 0, "walk to a new fid");

    const u8 n1[] = {'a'};
    const u8 n2[] = {'b'};
    int len1 = p9_session_send_unlinkat(&s, g_buf, sizeof(g_buf),
                                         fid, n1, sizeof(n1), 0);
    TEST_ASSERT(len1 > 0, "first unlinkat accepted");
    static u8 buf2[1024];
    int len2 = p9_session_send_unlinkat(&s, buf2, sizeof(buf2),
                                         fid, n2, sizeof(n2), 0);
    TEST_ASSERT(len2 > 0, "concurrent unlinkat on same dfid (different name) accepted");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)2, "two unlinkats inflight");
}

void test_9p_session_mutation_from_unbound_fid_refused(void) {
    struct p9_session s;
    drive_session_open(&s, 0);
    // Fid 88 never bound.
    const u8 name[] = {'x'};
    int rc;
    rc = p9_session_send_symlink(&s, g_buf, sizeof(g_buf), 88,
                                   name, sizeof(name), name, sizeof(name), 0);
    TEST_EXPECT_EQ(rc, -1, "symlink on unbound fid refused");
    rc = p9_session_send_mknod(&s, g_buf, sizeof(g_buf), 88,
                                name, sizeof(name), 0, 0, 0, 0);
    TEST_EXPECT_EQ(rc, -1, "mknod on unbound dfid refused");
    rc = p9_session_send_rename(&s, g_buf, sizeof(g_buf), 88, 0,
                                 name, sizeof(name));
    TEST_EXPECT_EQ(rc, -1, "rename on unbound fid refused");
    rc = p9_session_send_readlink(&s, g_buf, sizeof(g_buf), 88);
    TEST_EXPECT_EQ(rc, -1, "readlink on unbound fid refused");
    rc = p9_session_send_link(&s, g_buf, sizeof(g_buf), 88, 0,
                               name, sizeof(name));
    TEST_EXPECT_EQ(rc, -1, "link on unbound dfid refused");
    rc = p9_session_send_mkdir(&s, g_buf, sizeof(g_buf), 88,
                                name, sizeof(name), 0, 0);
    TEST_EXPECT_EQ(rc, -1, "mkdir on unbound dfid refused");
    rc = p9_session_send_renameat(&s, g_buf, sizeof(g_buf),
                                    88, name, sizeof(name),
                                    88, name, sizeof(name));
    TEST_EXPECT_EQ(rc, -1, "renameat on unbound olddirfid refused");
    rc = p9_session_send_unlinkat(&s, g_buf, sizeof(g_buf), 88,
                                    name, sizeof(name), 0);
    TEST_EXPECT_EQ(rc, -1, "unlinkat on unbound dfid refused");
}

// =============================================================================
// Tflush abandon -> reclaim (#845). The session-layer core of the fix: a
// Tflush reserves the abandoned tag, and the Rflush is the SOLE authority that
// frees it. These deterministically exercise every line of the session-side
// fix; the live client_run DIED -> Tflush integration under a real dying Proc
// (a survivor's reader draining the Rflush) is the SMP window the synchronous
// harness cannot produce -- OWED with the A-5b multi-in-flight workload, same
// as the #841 elected-reader coverage gap.
// =============================================================================

void test_9p_session_flush_reclaims_both(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(drive_session_open(&s, /*root_fid=*/0), 0, "drive_session_open");

    // One in-flight op on the bound root fid (read-shaped, concurrent-OK).
    int len = p9_session_send_getattr(&s, g_buf, sizeof(g_buf), 0, P9_GETATTR_BASIC);
    TEST_ASSERT(len > 0, "send_getattr ok");
    u32 sz; u8 ty; u16 t;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)1, "1 inflight (the op)");

    // Abandon T: send_flush allocates a distinct flush tag F and reserves T.
    len = p9_session_send_flush(&s, g_buf, sizeof(g_buf), t);
    TEST_ASSERT(len > 0, "send_flush ok");
    u32 sz2; u8 ty2; u16 fT;
    p9_peek_header(g_buf, (size_t)len, &sz2, &ty2, &fT);
    TEST_EXPECT_EQ((u64)ty2, (u64)P9_TFLUSH, "flush op is Tflush");
    TEST_ASSERT((u64)fT != (u64)t, "flush tag distinct from oldtag");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)2, "2 inflight (op + flush)");

    // Re-flushing the same oldtag is refused (already awaiting).
    int dup = p9_session_send_flush(&s, g_buf, sizeof(g_buf), t);
    TEST_EXPECT_EQ(dup, -1, "double-flush of the same oldtag refused");

    // Server Rflushes F -> frees BOTH the flush tag and the abandoned oldtag.
    int rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFLUSH, fT, NULL, 0);
    TEST_ASSERT(rlen > 0, "synth Rflush");
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r);
    TEST_EXPECT_EQ(rc, 0, "dispatch Rflush ok");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "both tags reclaimed by Rflush");

    // The reclaimed tag space is reusable AND a fresh op completes end-to-end
    // on it (F2): walk root -> a new fid on the reused tag, dispatch its Rwalk,
    // assert the op completes (inflight back to 0) and the fid binds. A Tflush
    // that failed to FULLY clear the reserved tag would leave it un-reusable or
    // mis-complete here -- the genuine reclaim-then-reuse proof.
    u32 nf = P9_NOFID;
    len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), /*src=*/0, true, &nf,
                                1, g_wnames, g_wlens);
    TEST_ASSERT(len > 0, "post-flush walk reuses the freed tag");
    u32 sz3; u8 ty3; u16 wt;
    p9_peek_header(g_buf, (size_t)len, &sz3, &ty3, &wt);
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)1, "1 inflight after reuse");
    int wlen = synth_rwalk_single(g_buf, sizeof(g_buf), wt, P9_QTDIR, 1, 7);
    TEST_ASSERT(wlen > 0, "synth Rwalk for reused tag");
    rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)wlen, &r);
    TEST_EXPECT_EQ(rc, 0, "reused-tag op completes end-to-end");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "reused op reclaimed cleanly");
    TEST_ASSERT(p9_session_fid_bound(&s, nf), "reused-tag walk bound its fid");

    p9_session_destroy(&s);
}

void test_9p_session_late_reply_does_not_free_awaiting_flush(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(drive_session_open(&s, /*root_fid=*/0), 0, "drive_session_open");

    int len = p9_session_send_getattr(&s, g_buf, sizeof(g_buf), 0, P9_GETATTR_BASIC);
    TEST_ASSERT(len > 0, "send_getattr ok");
    u32 sz; u8 ty; u16 t;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);

    // Abandon T (flush F reserves T).
    len = p9_session_send_flush(&s, g_buf, sizeof(g_buf), t);
    TEST_ASSERT(len > 0, "send_flush ok");
    u32 sz2; u8 ty2; u16 fT;
    p9_peek_header(g_buf, (size_t)len, &sz2, &ty2, &fT);
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)2, "op + flush in flight");

    // The server answered the original BEFORE seeing the flush: a late reply
    // for T arrives. It MUST be consumed but MUST NOT free T -- 9P forbids
    // reusing oldtag until the Rflush, so freeing here would let the tag be
    // reused while a stray duplicate is still possible (the I-10 reuse-race
    // the naive fix introduces). The early consume-without-clear returns before
    // the kind-specific parse, so a header-only frame suffices to prove the
    // reservation. (If a future change frees T on this path, this test fails.)
    int rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RGETATTR, t, NULL, 0);
    TEST_ASSERT(rlen > 0, "synth late Rgetattr (header-only)");
    struct p9_dispatch_result r;
    int rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r);
    TEST_EXPECT_EQ(rc, 0, "late original reply consumed");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)2,
                   "T still reserved after late reply -- the I-10 guard");

    // The Rflush is the sole authority that frees the reserved oldtag.
    rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFLUSH, fT, NULL, 0);
    rc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r);
    TEST_EXPECT_EQ(rc, 0, "dispatch Rflush ok");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "both reclaimed after Rflush");

    p9_session_destroy(&s);
}

// #52: a never-sent op's tag is reclaimed by abort_unsent and the freed slot
// completes a fresh op end-to-end. Also pins the fail-soft guards: an
// inactive tag and an awaiting_flush victim are both left untouched.
void test_9p_session_abort_unsent_reclaims_tag(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(drive_session_open(&s, /*root_fid=*/0), 0, "drive_session_open");

    // Mark an op (the frame is built but -- per the #52 scenario -- never
    // pushed to the wire: reply-buffer OOM / self-dying / spill-OOM).
    int len = p9_session_send_getattr(&s, g_buf, sizeof(g_buf), 0, P9_GETATTR_BASIC);
    TEST_ASSERT(len > 0, "send_getattr ok");
    u32 sz; u8 ty; u16 t;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)1, "1 inflight (marked)");

    // Never-sent abort reclaims the slot immediately (I-10-safe: the server
    // never saw the tag).
    p9_session_abort_unsent(&s, t);
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "abort_unsent reclaimed");

    // Idempotent / fail-soft on the now-inactive tag.
    p9_session_abort_unsent(&s, t);
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "no-op on inactive tag");

    // The reclaimed tag completes a fresh op end-to-end (reuse proof).
    u32 nf = P9_NOFID;
    len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), /*src=*/0, true, &nf,
                                1, g_wnames, g_wlens);
    TEST_ASSERT(len > 0, "post-abort walk ok");
    u32 sz2; u8 ty2; u16 wt;
    p9_peek_header(g_buf, (size_t)len, &sz2, &ty2, &wt);
    int wlen = synth_rwalk_single(g_buf, sizeof(g_buf), wt, P9_QTDIR, 1, 7);
    TEST_ASSERT(wlen > 0, "synth Rwalk");
    struct p9_dispatch_result r;
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)wlen, &r), 0,
                   "reused-tag op completes");
    TEST_ASSERT(p9_session_fid_bound(&s, nf), "reused-tag walk bound its fid");

    // Fail-soft: an AWAITING_FLUSH victim is owned by the flush protocol --
    // abort_unsent must leave it reserved.
    len = p9_session_send_getattr(&s, g_buf, sizeof(g_buf), 0, P9_GETATTR_BASIC);
    TEST_ASSERT(len > 0, "send_getattr 2 ok");
    u16 t2; p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t2);
    len = p9_session_send_flush(&s, g_buf, sizeof(g_buf), t2);
    TEST_ASSERT(len > 0, "send_flush ok");
    u64 before = (u64)p9_session_inflight(&s);
    p9_session_abort_unsent(&s, t2);
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), before,
                   "awaiting_flush victim untouched by abort_unsent");

    p9_session_destroy(&s);
}

// #53: send_flush staged (victim awaiting_flush + a flush tag marked) but the
// Tflush frame hit c2s back-pressure and never left -- flush_rollback must
// free the flush tag and restore the victim to the plain pre-#845 ACTIVE
// state, from which the LATE ORIGINAL REPLY reclaims it (the ownerless
// drain the pre-#845 path always relied on).
void test_9p_session_flush_rollback_restores_victim(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(drive_session_open(&s, /*root_fid=*/0), 0, "drive_session_open");

    // The victim op is fsync: Rfsync has an EMPTY body, so the late-reply
    // dispatch of a LIVE (rolled-back, non-awaiting) tag -- which takes the
    // full kind-specific parse, unlike the awaiting_flush consume-without-
    // parse -- accepts the synthesized header-only frame.
    int len = p9_session_send_fsync(&s, g_buf, sizeof(g_buf), 0, 0);
    TEST_ASSERT(len > 0, "send_fsync ok");
    u32 sz; u8 ty; u16 t;
    p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t);

    // Rollback before any flush: fail-soft no-op (victim not awaiting).
    p9_session_flush_rollback(&s, t);
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)1, "no-op pre-flush");

    len = p9_session_send_flush(&s, g_buf, sizeof(g_buf), t);
    TEST_ASSERT(len > 0, "send_flush ok");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)2, "op + flush staged");

    // The EAGAIN path: the flush frame never left -> roll it back.
    p9_session_flush_rollback(&s, t);
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)1,
                   "flush tag freed; victim still active");

    // The victim is re-flushable (awaiting_flush cleared) -- the retry shape.
    len = p9_session_send_flush(&s, g_buf, sizeof(g_buf), t);
    TEST_ASSERT(len > 0, "victim re-flushable after rollback");
    p9_session_flush_rollback(&s, t);
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)1, "rolled back again");

    // The pre-#845 reclaim: the late original reply now FREES the victim
    // (no awaiting_flush reservation blocks it).
    int rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFSYNC, t, NULL, 0);
    TEST_ASSERT(rlen > 0, "synth late Rfsync");
    struct p9_dispatch_result r;
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0,
                   "late reply consumed");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0,
                   "victim reclaimed by the late reply (pre-#845 shape)");

    // #53-audit F1: the rolled-back victim must NOT block the #294
    // cancel-then-close Tclunk on its own fid. Walk root -> a new fid, park an
    // fsync on it, flush + roll back (the EAGAIN shape), then send_clunk
    // on it -- pre-F1 the live-again victim made any_outstanding_on_fid
    // refuse it (the netd slot leak reopened); with the abandoned bit the
    // clunk builds. The victim's tag still frees on its late reply.
    u32 vf = P9_NOFID;
    len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), /*src=*/0, true, &vf,
                                1, g_wnames, g_wlens);
    TEST_ASSERT(len > 0, "walk root -> victim fid");
    u32 szw; u8 tyw; u16 wt2;
    p9_peek_header(g_buf, (size_t)len, &szw, &tyw, &wt2);
    int wl = synth_rwalk_single(g_buf, sizeof(g_buf), wt2, P9_QTDIR, 1, 9);
    TEST_ASSERT(wl > 0, "synth Rwalk victim fid");
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)wl, &r), 0,
                   "victim fid bound");
    len = p9_session_send_fsync(&s, g_buf, sizeof(g_buf), vf, 0);
    TEST_ASSERT(len > 0, "send_fsync on the victim fid");
    u16 vt2; p9_peek_header(g_buf, (size_t)len, &szw, &tyw, &vt2);
    len = p9_session_send_flush(&s, g_buf, sizeof(g_buf), vt2);
    TEST_ASSERT(len > 0, "send_flush on the victim");
    p9_session_flush_rollback(&s, vt2);
    // The F1 core: the clunk on the victim's fid BUILDS.
    len = p9_session_send_clunk(&s, g_buf, sizeof(g_buf), vf, true);
    TEST_ASSERT(len > 0,
                "clunk on the rolled-back victim's fid SUCCEEDS (#53-F1)");
    u16 ct2; p9_peek_header(g_buf, (size_t)len, &szw, &tyw, &ct2);
    // Drain: Rclunk for the clunk tag; late Rfsync frees the abandoned victim.
    rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RCLUNK, ct2, NULL, 0);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0,
                   "Rclunk consumed");
    rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFSYNC, vt2, NULL, 0);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0,
                   "abandoned victim's late reply consumed");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0,
                   "all tags reclaimed (abandoned bit does not block reclaim)");
    // abort_unsent must NOT touch an abandoned (sent) tag: park + roll back
    // another victim, then abort_unsent it -- the slot must survive.
    len = p9_session_send_fsync(&s, g_buf, sizeof(g_buf), 0, 0);
    TEST_ASSERT(len > 0, "send_fsync 3");
    u16 vt3; p9_peek_header(g_buf, (size_t)len, &szw, &tyw, &vt3);
    len = p9_session_send_flush(&s, g_buf, sizeof(g_buf), vt3);
    TEST_ASSERT(len > 0, "send_flush 3");
    p9_session_flush_rollback(&s, vt3);
    p9_session_abort_unsent(&s, vt3);
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)1,
                   "abort_unsent refuses an abandoned (sent) tag");
    rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFSYNC, vt3, NULL, 0);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0,
                   "victim 3 drained");

    // R2-F1: the flush-LESS abandon (pool-full at the abandon instant) --
    // mark_abandoned directly must unblock the clunk exactly like the
    // rollback path, and the late reply still frees the tag.
    u32 af = P9_NOFID;
    len = p9_session_send_walk(&s, g_buf, sizeof(g_buf), 0, true, &af, 1, g_wnames, g_wlens);
    TEST_ASSERT(len > 0, "walk root -> second victim fid");
    p9_peek_header(g_buf, (size_t)len, &szw, &tyw, &wt2);
    wl = synth_rwalk_single(g_buf, sizeof(g_buf), wt2, P9_QTDIR, 1, 11);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)wl, &r), 0,
                   "second victim fid bound");
    len = p9_session_send_fsync(&s, g_buf, sizeof(g_buf), af, 0);
    TEST_ASSERT(len > 0, "send_fsync on the second victim fid");
    u16 vt4; p9_peek_header(g_buf, (size_t)len, &szw, &tyw, &vt4);
    p9_session_mark_abandoned(&s, vt4);
    len = p9_session_send_clunk(&s, g_buf, sizeof(g_buf), af, true);
    TEST_ASSERT(len > 0,
                "clunk on a flush-less abandoned victim's fid SUCCEEDS (R2-F1)");
    u16 ct3; p9_peek_header(g_buf, (size_t)len, &szw, &tyw, &ct3);
    rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RCLUNK, ct3, NULL, 0);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0,
                   "second Rclunk consumed");
    rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFSYNC, vt4, NULL, 0);
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r), 0,
                   "flush-less abandoned victim's late reply frees it");
    TEST_EXPECT_EQ((u64)p9_session_inflight(&s), (u64)0, "all reclaimed");

    p9_session_destroy(&s);
}

// Fill `s`'s op share with Tgetattrs on the root fid; the first tag in *first.
static u32 fill_op_share(struct p9_session *s, u32 n, u16 *first) {
    u32 held = 0;
    for (u32 i = 0; i < n; i++) {
        int len = p9_session_send_getattr(s, g_buf, sizeof(g_buf), 0, P9_GETATTR_BASIC);
        if (len <= 0) break;
        u32 sz; u8 ty; u16 t;
        if (p9_peek_header(g_buf, (size_t)len, &sz, &ty, &t) < 0) break;
        if (held == 0) *first = t;
        held++;
    }
    return held;
}

// ARCH 21.11 parts 1 and 2: with the op share full an op finds no tag, but a
// Tflush still does -- the table grew before ops held half of it -- and its
// Rflush frees both tags. One variable away, a table capped at the share
// (tag_limit, as a reservation caps it) leaves the Tflush none, the flush-less
// abandon the headroom exists to prevent.
void test_9p_session_flush_headroom_grows_table(void) {
    const u32 share = P9_TAG_CHUNK;
    static struct p9_session s;      // two would nearly fill a thread stack
    TEST_EXPECT_EQ(drive_session_open(&s, 0), 0, "open");
    s.ops_max = share;
    u16 first = P9_NOTAG;
    u32 held = fill_op_share(&s, share, &first);
    bool op_refused = p9_session_send_getattr(&s, g_buf, sizeof(g_buf), 0,
                                              P9_GETATTR_BASIC) < 0;
    bool no_op_tag  = !p9_session_has_free_tag(&s);
    int  flen = p9_session_send_flush(&s, g_buf, sizeof(g_buf), first);
    u32 sz; u8 ty; u16 ft = P9_NOTAG;
    if (flen > 0) (void)p9_peek_header(g_buf, (size_t)flen, &sz, &ty, &ft);
    u32 chunks = s.n_chunks;
    int rlen = synth_rmsg(g_buf, sizeof(g_buf), P9_RFLUSH, ft, NULL, 0);
    struct p9_dispatch_result r;
    int drc = p9_session_dispatch_rmsg(&s, g_buf, (size_t)rlen, &r);
    u64 after = p9_session_inflight(&s);
    p9_session_destroy(&s);

    static struct p9_session c;
    TEST_EXPECT_EQ(drive_session_open(&c, 0), 0, "open (control)");
    c.ops_max   = share;
    c.tag_limit = share;
    u16 cfirst = P9_NOTAG;
    u32 cheld  = fill_op_share(&c, share, &cfirst);
    int cflen  = p9_session_send_flush(&c, g_buf, sizeof(g_buf), cfirst);
    p9_session_destroy(&c);

    TEST_EXPECT_EQ((u64)held, (u64)share, "the op share filled");
    TEST_ASSERT(op_refused && no_op_tag, "an op finds no tag");
    TEST_ASSERT(flen > 0, "a Tflush finds one");
    TEST_EXPECT_EQ((u64)ft, (u64)share, "on the first tag past the ops' own");
    TEST_EXPECT_EQ((u64)chunks, 2ull, "the table grew one chunk");
    TEST_EXPECT_EQ(drc, 0, "the Rflush dispatches");
    TEST_EXPECT_EQ(after, (u64)(share - 1), "and frees the flush and its victim");
    TEST_EXPECT_EQ((u64)cheld, (u64)share, "control: the share filled");
    TEST_ASSERT(cflen < 0, "control: capped at the share, the Tflush finds no tag");
}

// What the tables of a session with a user at one end grow by comes out of the user pool, and
// goes back with the session; the system's costs the pool nothing. Six fid chunks share a page.
void test_9p_session_tables_are_paid_for(void) {
    enum { TAGS = 3 * P9_TAG_CHUNK, FIDS = 9 * P9_FID_CHUNK };
    const u32 per_page = (u32)(PAGE_SIZE / sizeof(struct p9_fid_chunk));
    static struct p9_session s;
    u32 paid[2], left[2], filled[2];
    int grown[2];
    (void)image_cache_evict_idle_for_test();
    for (u32 k = 0; k < 2; k++) {
        TEST_EXPECT_EQ(drive_session_open(&s, 0), 0, "open");
        if (k == 0) p9_session_use_pool(&s, NULL, NULL, 0);
        u32 was   = capacity_pool_charged();
        grown[k]  = p9_session_reserve_tags(&s, TAGS) | p9_session_reserve_fids(&s, FIDS);
        filled[k] = (u32)p9_session_fill_fids_for_test(&s, FIDS);
        paid[k]   = capacity_pool_charged() - was;
        p9_session_destroy(&s);
        left[k]   = capacity_pool_charged() - was;
    }
    TEST_ASSERT(per_page > 1u && per_page < 8u, "premise: nine chunks take two pages");
    TEST_ASSERT(grown[0] == 0 && grown[1] == 0, "both grow");
    TEST_ASSERT(filled[0] == FIDS && filled[1] == FIDS, "and every fid has a slot of its own");
    // The tags' directory is two pages and each chunk one; the fids' directory is one.
    TEST_EXPECT_EQ(paid[0], 2u + 2u + 1u + 2u, "a user's session: so many pages of the pool");
    TEST_EXPECT_EQ(left[0], 0u, "and all go back");
    TEST_EXPECT_EQ(paid[1], 0u, "control: the system's takes none of them");
}

// The shares hold in a table that memory does not let grow (ARCH 21.11 part 2). In a full
// pool, async ops take a quarter of the first chunk and sync ops fill up to half; then neither
// kind has room, and yet every op's Tflush still finds a tag. Control: with memory both do.
void test_9p_session_shares_follow_the_table(void) {
    enum { HALF = P9_TAG_CHUNK / 2, QUARTER = P9_TAG_CHUNK / 4 };
    static struct p9_session s;
    static u16 tag[HALF];
    TEST_EXPECT_EQ(drive_session_open(&s, 0), 0, "open");
    p9_session_use_pool(&s, NULL, NULL, 0);
    (void)image_cache_evict_idle_for_test();
    u32 park = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(park);
    u32 ops = 0, async = 0, flushes = 0;
    for (u32 i = 0; i < P9_TAG_CHUNK; i++) {
        bool a = p9_session_async_room(&s, P9_GROW_RECLAIM);
        u16 t = P9_NOTAG;
        if (fill_op_share(&s, 1, &t) == 0) break;
        if (a) { p9_session_mark_async(&s, t, true); async++; }
        if (ops < HALF) tag[ops] = t;
        ops++;
    }
    bool no_room = !p9_session_has_free_tag(&s) && !p9_session_async_room(&s, P9_GROW_RECLAIM);
    for (u32 i = 0; i < ops && i < HALF; i++)
        if (p9_session_send_flush(&s, g_buf, sizeof(g_buf), tag[i]) > 0) flushes++;
    u32 chunks = s.n_chunks;
    capacity_pool_unpark_for_test(park);
    bool sync_room  = p9_session_has_free_tag(&s);
    bool async_room = p9_session_async_room(&s, P9_GROW_RECLAIM);
    p9_session_destroy(&s);
    TEST_EXPECT_EQ(async, (u32)QUARTER, "async ops hold at most a quarter of the tags there are");
    TEST_EXPECT_EQ(ops, (u32)HALF, "and ops of both kinds half");
    TEST_ASSERT(no_room, "then there is room for neither");
    TEST_EXPECT_EQ(flushes, ops, "each op's Tflush finds a tag");
    TEST_EXPECT_EQ(chunks, 1u, "in a table that never grew");
    TEST_ASSERT(sync_room && async_room, "control: with memory it grows, for either");
}

// The chunks a session has of its own are part of its table whatever memory there is, clean
// of what they held before; past them it asks the pool, and gives back what it had from there.
void test_9p_session_own_chunks_need_no_memory(void) {
    enum { OWN = 3, TAGS = (OWN + 1) * P9_TAG_CHUNK };
    static struct p9_session s;
    static struct p9_tag_chunk own[OWN];
    for (size_t i = 0; i < sizeof(own); i++) ((u8 *)own)[i] = 0xff;
    TEST_EXPECT_EQ(drive_session_open(&s, 0), 0, "open");
    p9_session_use_pool(&s, NULL, own, OWN);
    (void)image_cache_evict_idle_for_test();
    u32 was  = capacity_pool_charged(), park = capacity_pool_pages() - was;
    capacity_pool_park_for_test(park);
    u32 async = 0, ops = 0, flushes = 0;
    u16 first = P9_NOTAG;
    for (; async < TAGS && p9_session_async_room(&s, P9_GROW_RECLAIM); async++, ops++) {
        u16 t = P9_NOTAG;
        if (fill_op_share(&s, 1, &t) != 1) break;
        if (ops == 0) first = t;
        p9_session_mark_async(&s, t, true);
    }
    ops += fill_op_share(&s, TAGS, &first);
    static u8 frame[64];
    for (u32 t = 0; t < TAGS && flushes < ops; t++)
        if (p9_session_send_flush(&s, frame, sizeof(frame), (u16)t) > 0) flushes++;
    u32 held = s.n_active, chunks = s.n_chunks;
    bool from_memory = s.tag_dir != NULL;
    capacity_pool_unpark_for_test(park);
    u32 free_pages = capacity_pool_charged() - was;
    bool grew = p9_session_has_free_tag(&s) && s.n_chunks == OWN + 2u;
    u32 paid = capacity_pool_charged() - was;
    p9_session_destroy(&s);
    u32 left = capacity_pool_charged() - was;
    TEST_EXPECT_EQ(async, (u32)TAGS / 4u, "async ops have a quarter of the chunks it has");
    TEST_EXPECT_EQ(ops, (u32)TAGS / 2u, "and ops half");
    TEST_EXPECT_EQ(flushes, ops, "each op's Tflush finds a tag");
    TEST_EXPECT_EQ(held, (u32)TAGS, "which fills the table");
    TEST_ASSERT(chunks == OWN + 1u && !from_memory && free_pages == 0u, "with no page of the pool");
    TEST_ASSERT(grew && paid == 3u, "past them it takes a directory and a chunk");
    TEST_EXPECT_EQ(left, 0u, "and gives back those alone");
}

// A full pool: a session's tables stay as they are, and the caller waits for a tag or hears
// that there is no memory for a fid. But what others have cached makes room first.
void test_9p_session_tables_in_a_full_pool(void) {
    static struct p9_session s, t;
    static struct larder cache;
    static u8 bytes[LARDER_PAGE_SIZE];
    TEST_EXPECT_EQ(drive_session_open(&s, 0), 0, "open");
    p9_session_use_pool(&s, NULL, NULL, 0);
    larder_init(&cache);
    larder_use_pool(&cache);
    s.ops_max = 2u * P9_TAG_CHUNK;
    u16 first = P9_NOTAG;
    u32 ops   = fill_op_share(&s, P9_TAG_CHUNK, &first);
    size_t fids = p9_session_fill_fids_for_test(&s, P9_FID_CHUNK);
    TEST_EXPECT_EQ(drive_session_open(&t, 0), 0, "open another, for the TCB");
    p9_session_use_pool(&t, NULL, NULL, 0);
    u32 tops = fill_op_share(&t, P9_TAG_CHUNK / 2u, &first);
    fids += p9_session_fill_fids_for_test(&t, P9_FID_CHUNK);
    (void)image_cache_evict_idle_for_test();
    u32 park = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(park);
    bool no_tag = !p9_session_has_free_tag(&s);
    enum p9_slot_room full = p9_session_fid_room(&s, false);
    bool tcb = !p9_session_has_free_tag(&t) && p9_session_fid_room(&t, false) == P9_SLOT_NOMEM &&
               p9_session_tag_room(&t, P9_GROW_EXEMPT) && p9_session_fid_room(&t, true) == P9_SLOT_FREE;
    capacity_pool_unpark_for_test(park);
    p9_session_destroy(&t);
    for (u64 i = 0; i < 16; i++)
        larder_page_install(&cache, larder_gen_snapshot(&cache), 7, i, 1, bytes, sizeof(bytes));
    u32 cached = cache.page_bufs;
    park = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(park);
    enum p9_slot_room room = p9_session_fid_room(&s, false);
    bool tag  = p9_session_has_free_tag(&s);
    u32  kept = cache.page_bufs;
    capacity_pool_unpark_for_test(park);
    larder_destroy(&cache);
    p9_session_destroy(&s);
    TEST_ASSERT(ops == P9_TAG_CHUNK && tops == P9_TAG_CHUNK / 2u && fids == 2u * P9_FID_CHUNK,
                "ops hold their half, and the fids are taken");
    TEST_ASSERT(no_tag, "with nothing in the pool there is no tag more");
    TEST_EXPECT_EQ((u64)full, (u64)P9_SLOT_NOMEM, "and no memory for a fid");
    TEST_ASSERT(tcb, "but the TCB, where a user is refused, has either from the reserve");
    TEST_EXPECT_EQ(cached, 16u, "control: somebody caches pages");
    TEST_EXPECT_EQ((u64)room, (u64)P9_SLOT_FREE, "they make room for a fid");
    TEST_ASSERT(tag && kept < cached, "and for a tag");
}

static bool limit_alloc(struct MemoryAccount *a, u64 pages) {
    u64 lim[ACCOUNT_CLASSES];
    for (unsigned c = 0; c < ACCOUNT_CLASSES; c++) lim[c] = ACCOUNT_LIMIT_NONE;
    lim[CLASS_ALLOC] = pages * PAGE_SIZE;
    return account_set_limits(a, lim) == 0;
}

// Where the payer has a limit a table does not grow in the calls made under the client's lock.
// It says what it lacks, a directory and then a chunk, and takes the pieces its caller has had
// made: one that comes after a peer's stays the caller's.
void test_9p_session_a_limited_payer_is_asked_apart(void) {
    static struct p9_session s;
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    int opened = drive_session_open(&s, 0);
    p9_session_use_pool(&s, a, NULL, 0);
    u16 first = P9_NOTAG;
    enum p9_lack idle = p9_session_tag_lack(&s, true);
    u32 ops = fill_op_share(&s, P9_TAG_CHUNK / 2u, &first);
    size_t fids = p9_session_fill_fids_for_test(&s, P9_FID_CHUNK);
    enum p9_lack free_tag = p9_session_tag_lack(&s, false), free_fid = p9_session_fid_lack(&s, false);
    bool set = limit_alloc(a, 8u);
    bool shut = !p9_session_has_free_tag(&s) && p9_session_fid_room(&s, false) == P9_SLOT_NOMEM &&
                account_used(a, CLASS_ALLOC) == 0u;
    enum p9_lack want[4] = { P9_LACK_TAG_DIR, P9_LACK_TAGS, P9_LACK_FID_DIR, P9_LACK_FIDS };
    u32 said = 0, taken = 0, late = 0, room = 0;
    for (u32 i = 0; i < 4u; i++) {
        enum p9_lack lack = i < 2u ? p9_session_tag_lack(&s, false) : p9_session_fid_lack(&s, false);
        if (lack != want[i]) break;
        said++;
        void *one = p9_session_piece_alloc(&s, lack, P9_GROW_RECLAIM);
        void *two = p9_session_piece_alloc(&s, lack, P9_GROW_RECLAIM);
        if (p9_session_give(&s, lack, one)) taken++; else p9_session_piece_free(lack, one);
        // A second one is late, a chunk of tags too: with the first there is room.
        if (!p9_session_give(&s, lack, two)) { late++; p9_session_piece_free(lack, two); }
        if (i == 1u && p9_session_tag_lack(&s, false) == P9_LACK_NONE && p9_session_has_free_tag(&s)) room++;
        if (i == 3u && p9_session_fid_lack(&s, false) == P9_LACK_NONE && p9_session_fid_room(&s, false) == P9_SLOT_FREE) room++;
    }
    u64 used = account_used(a, CLASS_ALLOC);
    // The page has more chunks in it, which take no memory.
    size_t more = p9_session_fill_fids_for_test(&s, 3u * P9_FID_CHUNK);
    u64 same = account_used(a, CLASS_ALLOC);
    void *spare = p9_session_piece_alloc(&s, P9_LACK_TAGS, P9_GROW_RECLAIM);
    p9_session_destroy(&s);
    bool ended = spare && !p9_session_give(&s, P9_LACK_TAGS, spare);
    p9_session_piece_free(P9_LACK_TAGS, spare);
    u64 left = account_used(a, CLASS_ALLOC);
    account_unref(a);
    TEST_EXPECT_EQ(opened, 0, "open");
    TEST_ASSERT(ops == P9_TAG_CHUNK / 2u && fids == P9_FID_CHUNK, "ops hold their half, and the fids are taken");
    TEST_ASSERT(idle == P9_LACK_NONE && free_tag == P9_LACK_NONE && free_fid == P9_LACK_NONE,
                "without a limit the table lacks nothing that it does not take itself");
    TEST_ASSERT(set && shut, "with one it takes nothing");
    TEST_EXPECT_EQ(said, 4u, "a directory and a chunk are lacking, of either table");
    TEST_EXPECT_EQ(taken, 4u, "and taken");
    TEST_EXPECT_EQ(late, 4u, "a second one is not");
    TEST_EXPECT_EQ(room, 2u, "with them there is room");
    TEST_EXPECT_EQ(used, 5u, "for the account's five pages");
    TEST_ASSERT(more == 3u * P9_FID_CHUNK && same == used, "a chunk more in the same page costs nothing");
    TEST_ASSERT(ended, "a session that has ended takes no piece");
    TEST_EXPECT_EQ(left, 0ull, "and has given back what it had");
}

// A limited payer's session has the chunks of its own first, for nothing. The chunk that it is
// given comes behind them, and its tags are used like the others.
void test_9p_session_a_limited_payer_has_its_own_chunks_first(void) {
    enum { TAGS = 3 * P9_TAG_CHUNK };
    static struct p9_session s;
    static struct p9_tag_chunk own[1];
    static u8 frame[64];
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL && limit_alloc(a, 8u), "an account, with a limit");
    int opened = drive_session_open(&s, 0);
    p9_session_use_pool(&s, a, own, 1);
    u16 first = P9_NOTAG;
    u32 ops = fill_op_share(&s, TAGS, &first), chunks = s.n_chunks, taken = 0, flushes = 0;
    u64 nothing = account_used(a, CLASS_ALLOC);
    static const enum p9_lack want[2] = { P9_LACK_TAG_DIR, P9_LACK_TAGS };
    for (u32 i = 0; i < 2u; i++) {
        enum p9_lack lack = p9_session_tag_lack(&s, false);
        void *piece = lack == want[i] ? p9_session_piece_alloc(&s, lack, P9_GROW_RECLAIM) : NULL;
        if (piece && p9_session_give(&s, lack, piece)) taken++;
        else p9_session_piece_free(lack, piece);
    }
    u64 used = account_used(a, CLASS_ALLOC);
    u32 more = taken == 2u ? fill_op_share(&s, TAGS, &first) : 0u;
    for (u32 t = 0; t < TAGS && flushes < ops + more; t++)
        if (p9_session_send_flush(&s, frame, sizeof(frame), (u16)t) > 0) flushes++;
    u32 held = s.n_active;
    p9_session_destroy(&s);
    u64 left = account_used(a, CLASS_ALLOC);
    account_unref(a);
    TEST_EXPECT_EQ(opened, 0, "open");
    TEST_ASSERT(ops == P9_TAG_CHUNK && chunks == 2u && nothing == 0u, "ops hold half of the chunks that cost nothing");
    TEST_EXPECT_EQ(taken, 2u, "then a directory and a chunk are lacking, and taken");
    TEST_EXPECT_EQ(used, 3ull, "for three pages");
    TEST_ASSERT(more == P9_TAG_CHUNK / 2u && flushes == ops + more, "ops have half of the three, and each one's Tflush a tag");
    TEST_EXPECT_EQ(held, (u32)TAGS, "which fills all three");
    TEST_EXPECT_EQ(left, 0ull, "and the session gives the pages back");
}

// A session whose owner reserved its tags up front never grows again: past them, with
// the op share wide open, there is no tag and no new chunk. One variable away, the same
// fill on an unreserved table grows it, so the fill does reach the point that allocates.
void test_9p_session_reserved_tags_cap_the_table(void) {
    const u32 tags = P9_TAG_CHUNK + 1u;
    const u32 cap  = 2u * P9_TAG_CHUNK;
    static struct p9_session s;      // under the 8192-byte frame bound
    TEST_EXPECT_EQ(drive_session_open(&s, 0), 0, "open");
    int reserved = p9_session_reserve_tags(&s, tags);
    u32 chunks = s.n_chunks, limit = s.tag_limit;
    s.ops_max = cap + 1u;
    u16 first = P9_NOTAG;
    u32 held = fill_op_share(&s, cap, &first);
    bool none = !p9_session_has_free_tag(&s);
    u32 after = s.n_chunks;
    bool too_many = p9_session_reserve_tags(&s, P9_TAG_LIMIT + 1u) != 0;
    p9_session_destroy(&s);

    struct p9_session c;
    TEST_EXPECT_EQ(drive_session_open(&c, 0), 0, "open (control)");
    c.ops_max = cap + 1u;            // so the last of the fill needs four chunks
    u16 cfirst = P9_NOTAG;
    u32 cheld = fill_op_share(&c, cap, &cfirst);
    bool cfree = p9_session_has_free_tag(&c);
    u32 cafter = c.n_chunks;
    p9_session_destroy(&c);

    TEST_EXPECT_EQ(reserved, 0, "the reservation succeeds");
    TEST_EXPECT_EQ((u64)chunks, 2ull, "one tag past a chunk allocates one more");
    TEST_EXPECT_EQ((u64)limit, (u64)cap, "and caps the table at what it allocated");
    TEST_EXPECT_EQ((u64)held, (u64)cap, "every reserved tag is usable");
    TEST_ASSERT(none, "past them there is no tag");
    TEST_EXPECT_EQ((u64)after, 2ull, "and no new chunk");
    TEST_ASSERT(too_many, "a reservation past the tag space refuses");
    TEST_EXPECT_EQ((u64)cheld, (u64)cap, "control: the fill");
    TEST_ASSERT(cfree, "control: an unreserved table has another tag");
    TEST_EXPECT_EQ((u64)cafter, 5ull, "control: on a chunk it grew for it");
}

// A reservation of the whole tag space allocates the chunk holding 0xFFFF, NOTAG, which
// names no request; the table still stops below it, as an unreserved one does: filled,
// it holds a request on every tag below NOTAG, and past them neither an op nor a Tflush
// finds a tag. One variable away, a reservation a chunk short caps at its own chunk's end.
void test_9p_session_reserved_tags_never_admit_notag(void) {
    static struct p9_session s;      // under the 8192-byte frame bound
    TEST_EXPECT_EQ(drive_session_open(&s, 0), 0, "open");
    int reserved = p9_session_reserve_tags(&s, P9_TAG_LIMIT);
    u32 chunks = s.n_chunks, limit = s.tag_limit;
    s.ops_max = P9_TAG_LIMIT + 1u;   // the share never refuses first: only the table can
    u16 first = P9_NOTAG;
    u32 held = fill_op_share(&s, P9_TAG_LIMIT + 1u, &first);
    bool no_op = !p9_session_has_free_tag(&s);
    bool no_flush = !p9_session_has_flush_tag(&s);
    p9_session_destroy(&s);

    static struct p9_session c;
    TEST_EXPECT_EQ(drive_session_open(&c, 0), 0, "open (control)");
    int creserved = p9_session_reserve_tags(&c, P9_TAG_LIMIT - P9_TAG_CHUNK);
    u32 cchunks = c.n_chunks, climit = c.tag_limit;
    p9_session_destroy(&c);

    TEST_EXPECT_EQ(reserved, 0, "premise: the whole tag space reserves");
    TEST_EXPECT_EQ((u64)chunks, (u64)P9_TAG_CHUNKS, "premise: every chunk, the last holding 0xFFFF");
    TEST_EXPECT_EQ((u64)limit, (u64)P9_NOTAG, "the table stops below NOTAG");
    TEST_EXPECT_EQ((u64)held, (u64)P9_TAG_LIMIT, "every tag below NOTAG takes a request, NOTAG none");
    TEST_ASSERT(no_op && no_flush, "past them neither an op nor a Tflush finds a tag");
    TEST_EXPECT_EQ(creserved, 0, "control: a reservation a chunk short");
    TEST_EXPECT_EQ((u64)cchunks, (u64)(P9_TAG_CHUNKS - 1u), "control: one chunk fewer");
    TEST_EXPECT_EQ((u64)climit, (u64)((P9_TAG_CHUNKS - 1u) * P9_TAG_CHUNK),
                   "control: caps at its own chunk's end");
}

// The reader handoff walks only the entries a sync waiter owns, skipping every
// chunk whose count of them is zero. An undercount hides a waiter -- the role
// is never handed to it -- so the walk must find a sync owner in a grown chunk,
// pass over an async op's owner, and lose the owner when it is dropped or its
// tag is freed, every count back at zero.
void test_9p_session_sync_owner_index(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(drive_session_open(&s, 0), 0, "open");
    u16 first = P9_NOTAG;
    u32 held = fill_op_share(&s, 2u * P9_TAG_CHUNK + 1u, &first);
    int async_tok = 0, sync_tok = 0;
    u32 at = (u32)first + 5u;
    u32 st = (u32)first + 2u * P9_TAG_CHUNK;
    p9_session_mark_async(&s, (u16)at, true);
    bool areg = p9_session_set_owner(&s, at, &async_tok);
    bool sreg = p9_session_set_owner(&s, st, &sync_tok);
    bool idle = !p9_session_set_owner(&s, (u32)first + held, &sync_tok);

    u32 t = 0;
    struct p9_outstanding *e = p9_session_next_sync_owned(&s, &t);
    bool found = e != NULL && t == st && e->owner == &sync_tok;
    u32 t2 = t + 1u;
    bool only = found && p9_session_next_sync_owned(&s, &t2) == NULL;

    (void)p9_session_set_owner(&s, st, NULL);
    u32 t3 = 0;
    bool gone_dropped = p9_session_next_sync_owned(&s, &t3) == NULL;

    (void)p9_session_set_owner(&s, st, &sync_tok);
    u32 t4 = 0;
    bool back = p9_session_next_sync_owned(&s, &t4) != NULL && t4 == st;
    p9_session_abort_unsent(&s, (u16)st);
    u32 t5 = 0;
    bool gone_freed = p9_session_next_sync_owned(&s, &t5) == NULL;
    u32 chunks = s.n_chunks;
    u32 n_sync = s.tags0.n_sync;
    for (u32 k = 1; k < s.n_chunks; k++) n_sync += s.tag_dir[k]->n_sync;
    p9_session_destroy(&s);

    TEST_EXPECT_EQ((u64)held, (u64)(2u * P9_TAG_CHUNK + 1u), "three chunks of ops");
    TEST_EXPECT_EQ((u64)chunks, 5ull, "premise: grown for them, to where ops hold less than half");
    TEST_ASSERT(areg && sreg, "both owners register on active tags");
    TEST_ASSERT(idle, "an owner does not register on a tag with no op");
    TEST_ASSERT(found, "the walk finds the sync owner in the grown chunk");
    TEST_ASSERT(only, "and nothing else: the async op's owner is not a sync waiter");
    TEST_ASSERT(gone_dropped, "a dropped owner is gone from the walk");
    TEST_ASSERT(back, "a re-registered owner is found again");
    TEST_ASSERT(gone_freed, "freeing its tag drops it");
    TEST_EXPECT_EQ((u64)n_sync, 0ull, "every chunk's count is back at zero");
}

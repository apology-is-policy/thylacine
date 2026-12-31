// The session's fid table (ARCH 21.12 parts 3, 4 and 6): a fid's number is its
// slot, handed out lowest-first only while the server can hold no fid under it;
// the table grows a chunk at a reservation and a chunk not had is ENOMEM only
// with nothing owed; a walk for a Proc that is not exempt stops at the reserve
// boundary and waits there only for requests of such Procs.

#include "test.h"

#include <thylacine/9p_session.h>
#include <thylacine/9p_wire.h>
#include <thylacine/types.h>

#define FT_FRAME 4096u
static u8 *fx_ft_buf(void) {
    static void *slot;
    return test_fixture(&slot, FT_FRAME);
}

static const u8 g_ft_name[1] = { 'a' };
static const u8 *const g_ft_names[1] = { g_ft_name };
static const size_t g_ft_lens[1] = { 1 };

static int ft_rmsg(u8 type, u16 tag, const u8 *body, size_t body_len) {
    size_t total = P9_HDR_LEN + body_len;
    if (total > FT_FRAME) return -1;
    for (int i = 0; i < 4; i++) fx_ft_buf()[i] = (u8)(total >> (8 * i));
    fx_ft_buf()[4] = type;
    fx_ft_buf()[5] = (u8)tag;
    fx_ft_buf()[6] = (u8)(tag >> 8);
    for (size_t i = 0; i < body_len; i++) fx_ft_buf()[P9_HDR_LEN + i] = body[i];
    return (int)total;
}

static int ft_dispatch(struct p9_session *s, int len, struct p9_dispatch_result *r) {
    if (len < 0) return -1;
    return p9_session_dispatch_rmsg(s, fx_ft_buf(), (size_t)len, r);
}

static int ft_open(struct p9_session *s, u32 root_fid) {
    if (p9_session_init(s, root_fid, 8192) < 0) return -1;
    if (p9_session_send_version(s, fx_ft_buf(), FT_FRAME, NULL, 0) < 0) return -1;
    u8 vb[4 + 2 + 8] = { 0x00, 0x20, 0x00, 0x00, 8, 0, '9', 'P', '2', '0', '0', '0', '.', 'L' };
    struct p9_dispatch_result r;
    if (ft_dispatch(s, ft_rmsg(P9_RVERSION, P9_NOTAG, vb, sizeof(vb)), &r) < 0) return -1;
    const u8 uname[] = {'r','o','o','t'};
    const u8 aname[] = {'/'};
    int len = p9_session_send_attach(s, fx_ft_buf(), FT_FRAME,
                                     uname, sizeof(uname), aname, sizeof(aname), 0);
    if (len < 0) return -1;
    u32 sz; u8 ty; u16 tag;
    if (p9_peek_header(fx_ft_buf(), (size_t)len, &sz, &ty, &tag) < 0) return -1;
    u8 qb[P9_QID_LEN] = { P9_QTDIR, 1, 0, 0, 0, 100, 0, 0, 0, 0, 0, 0, 0 };
    return ft_dispatch(s, ft_rmsg(P9_RATTACH, tag, qb, sizeof(qb)), &r) < 0 ? -1 : 0;
}

// A one-name walk for a Proc of class `exempt`: its number in *fid, its tag in
// *tag. Grows the table first, as the client does.
static int ft_walk(struct p9_session *s, bool exempt, u32 *fid, u16 *tag) {
    if (p9_session_fid_room(s, exempt) != P9_SLOT_FREE) return -1;
    int len = p9_session_send_walk(s, fx_ft_buf(), FT_FRAME, 0, exempt, fid,
                                   1, g_ft_names, g_ft_lens);
    if (len < 0) return -1;
    u32 sz; u8 ty;
    if (p9_peek_header(fx_ft_buf(), (size_t)len, &sz, &ty, tag) < 0) return -1;
    (void)p9_session_mark_sent(s, *tag);
    return 0;
}

static int ft_rwalk(struct p9_session *s, u16 tag, struct p9_dispatch_result *r) {
    u8 b[2 + P9_QID_LEN] = { 1, 0, 0, 1, 0, 0, 0, 7, 0, 0, 0, 0, 0, 0, 0 };
    return ft_dispatch(s, ft_rmsg(P9_RWALK, tag, b, sizeof(b)), r);
}

static int ft_clunk(struct p9_session *s, u32 fid, bool exempt, u16 *tag) {
    int len = p9_session_send_clunk(s, fx_ft_buf(), FT_FRAME, fid, exempt);
    if (len < 0) return -1;
    u32 sz; u8 ty;
    if (p9_peek_header(fx_ft_buf(), (size_t)len, &sz, &ty, tag) < 0) return -1;
    (void)p9_session_mark_sent(s, *tag);
    return 0;
}

// A number is handed out again only once the server can hold no fid under it:
// not while its Tclunk is unanswered, and at once after the Rclunk, a refused
// walk, or a walk taken back before it was sent (part 4, I-11).
void test_9p_fid_table_reuse_after_release(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(ft_open(&s, 0), 0, "open, root 0");
    u32 a, b, c, d;
    u16 ta, tb, tc, td;
    struct p9_dispatch_result r;
    TEST_EXPECT_EQ(ft_walk(&s, true, &a, &ta), 0, "walk a");
    TEST_EXPECT_EQ((u64)a, (u64)1, "a takes the lowest free number");
    TEST_EXPECT_EQ(ft_rwalk(&s, ta, &r), 0, "Rwalk a");
    TEST_EXPECT_EQ(ft_walk(&s, true, &b, &tb), 0, "walk b");
    TEST_EXPECT_EQ((u64)b, (u64)2, "b the next");
    TEST_EXPECT_EQ(ft_rwalk(&s, tb, &r), 0, "Rwalk b");

    u16 tca;
    TEST_EXPECT_EQ(ft_clunk(&s, a, true, &tca), 0, "Tclunk a, on the wire");
    TEST_ASSERT(!p9_session_fid_bound(&s, a), "a unbound at the build");
    TEST_EXPECT_EQ(ft_walk(&s, true, &c, &tc), 0, "walk c while a's Rclunk is owed");
    TEST_EXPECT_EQ((u64)c, (u64)3, "a's number is not handed out before its Rclunk");
    TEST_EXPECT_EQ(ft_dispatch(&s, ft_rmsg(P9_RCLUNK, tca, NULL, 0), &r), 0, "Rclunk a");
    TEST_EXPECT_EQ(ft_walk(&s, true, &d, &td), 0, "walk d after the Rclunk");
    TEST_EXPECT_EQ((u64)d, (u64)a, "the freed number is the lowest again");

    // The server refuses c: its number is free at once.
    u8 eb[4] = { 2, 0, 0, 0 };
    TEST_EXPECT_EQ(ft_dispatch(&s, ft_rmsg(P9_RLERROR, tc, eb, sizeof(eb)), &r), 0,
                   "Rlerror to walk c");
    TEST_ASSERT(r.is_error && r.bound_new_fid == P9_NOFID, "c bound nothing");
    u32 e; u16 te;
    TEST_EXPECT_EQ(ft_walk(&s, true, &e, &te), 0, "walk e");
    TEST_EXPECT_EQ((u64)e, (u64)c, "a refused walk's number is reused");

    // A build taken back before the push: the server never saw the number.
    TEST_EXPECT_EQ(p9_session_fid_room(&s, true), P9_SLOT_FREE, "room");
    u32 f; u16 tf;
    int len = p9_session_send_walk(&s, fx_ft_buf(), FT_FRAME, 0, true, &f,
                                   1, g_ft_names, g_ft_lens);
    TEST_ASSERT(len > 0, "walk f built");
    u32 sz; u8 ty;
    p9_peek_header(fx_ft_buf(), (size_t)len, &sz, &ty, &tf);
    TEST_EXPECT_EQ(p9_session_retract_unsent(&s, tf), 0, "f taken back unsent");
    u32 g; u16 tg;
    TEST_EXPECT_EQ(ft_walk(&s, true, &g, &tg), 0, "walk g");
    TEST_EXPECT_EQ((u64)g, (u64)f, "a taken-back walk's number is reused");
    p9_session_destroy(&s);
}

// A walk abandoned with a Tflush keeps its slot until the Rflush, and an
// Rwalk that beats the Rflush binds into it: the number is never handed out
// while the server may still bind it (part 4).
void test_9p_fid_table_flushed_walk_holds_slot(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(ft_open(&s, 0), 0, "open");
    u32 a; u16 ta;
    struct p9_dispatch_result r;
    TEST_EXPECT_EQ(ft_walk(&s, true, &a, &ta), 0, "walk a");
    int len = p9_session_send_flush(&s, fx_ft_buf(), FT_FRAME, ta);
    TEST_ASSERT(len > 0, "Tflush a");
    u32 sz; u8 ty; u16 tfl;
    p9_peek_header(fx_ft_buf(), (size_t)len, &sz, &ty, &tfl);
    (void)p9_session_mark_sent(&s, tfl);
    u32 b; u16 tb;
    TEST_EXPECT_EQ(ft_walk(&s, true, &b, &tb), 0, "walk b while a's flush is unanswered");
    TEST_ASSERT(b != a, "a's number is held through the flush");
    TEST_EXPECT_EQ(ft_dispatch(&s, ft_rmsg(P9_RFLUSH, tfl, NULL, 0), &r), 0,
                   "Rflush with no Rwalk before it");
    TEST_ASSERT(!p9_session_fid_bound(&s, a), "a was never bound");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&s), (u64)1, "only b's slot is held");
    u32 c; u16 tc;
    TEST_EXPECT_EQ(ft_walk(&s, true, &c, &tc), 0, "walk c");
    TEST_EXPECT_EQ((u64)c, (u64)a, "the flushed walk's number is free after the Rflush");
    p9_session_destroy(&s);
}

// The table starts at one chunk and grows a chunk at a reservation, never past
// the cap; the root must lie in the first chunk.
void test_9p_fid_table_growth(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(p9_session_init(&s, P9_FID_CHUNK, 8192), -1,
                   "a root past the first chunk is refused");
    TEST_EXPECT_EQ(ft_open(&s, P9_FID_CHUNK - 1), 0, "a root in the first chunk");
    TEST_EXPECT_EQ((u64)p9_session_fid_slots(&s), (u64)P9_FID_CHUNK, "one chunk at open");
    TEST_EXPECT_EQ((u64)p9_session_fill_fids_for_test(&s, P9_FID_CHUNK),
                   (u64)P9_FID_CHUNK, "the first chunk full");
    TEST_EXPECT_EQ((u64)p9_session_fid_slots(&s), (u64)P9_FID_CHUNK, "no growth to fill it");
    TEST_EXPECT_EQ(p9_session_slot_room(&s, true), P9_SLOT_GROW, "room only by growing");
    u32 a; u16 ta;
    TEST_EXPECT_EQ(ft_walk(&s, true, &a, &ta), 0, "the walk grows the table");
    TEST_EXPECT_EQ((u64)p9_session_fid_slots(&s), (u64)(2 * P9_FID_CHUNK), "a second chunk");
    TEST_EXPECT_EQ((u64)a, (u64)P9_FID_CHUNK, "the walk takes its first slot");
    TEST_EXPECT_EQ((u64)p9_session_fill_fids_for_test(&s, P9_SESSION_FIDS_MAX),
                   (u64)P9_SESSION_FIDS_MAX, "filled to the cap");
    TEST_EXPECT_EQ((u64)p9_session_fid_slots(&s), (u64)P9_SESSION_FIDS_MAX, "never past it");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, true), P9_SLOT_OWED,
                   "at the cap a walk waits for the owed Rwalk");
    struct p9_dispatch_result r;
    TEST_EXPECT_EQ(ft_rwalk(&s, ta, &r), 0, "the Rwalk binds");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, true), P9_SLOT_FULL,
                   "every slot bound and nothing owed: ENFILE");
    p9_session_destroy(&s);
}

// A chunk that cannot be had is a wait while a reply is owed -- staged until
// the push, owed after -- and ENOMEM once none is, never ENFILE (part 3).
void test_9p_fid_table_nomem_waits_while_owed(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(ft_open(&s, 0), 0, "open");
    s.fid_alloc_limit = P9_FID_CHUNK;    // the next chunk cannot be had
    TEST_EXPECT_EQ((u64)p9_session_fill_fids_for_test(&s, P9_FID_CHUNK - 1),
                   (u64)(P9_FID_CHUNK - 1), "one slot left");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, true), P9_SLOT_FREE, "the last slot");
    u32 a;
    int len = p9_session_send_walk(&s, fx_ft_buf(), FT_FRAME, 0, true, &a,
                                   1, g_ft_names, g_ft_lens);
    TEST_ASSERT(len > 0, "a walk takes it, not yet pushed");
    u32 sz; u8 ty; u16 ta;
    p9_peek_header(fx_ft_buf(), (size_t)len, &sz, &ty, &ta);
    TEST_EXPECT_EQ(p9_session_fid_room(&s, true), P9_SLOT_STAGED,
                   "no chunk, the walk off the wire: wait for its push");
    TEST_ASSERT(p9_session_mark_sent(&s, ta), "the push makes its reply owed");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, true), P9_SLOT_OWED, "no chunk: wait for the reply");
    struct p9_dispatch_result r;
    TEST_EXPECT_EQ(ft_rwalk(&s, ta, &r), 0, "the Rwalk binds");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, true), P9_SLOT_NOMEM,
                   "no chunk and nothing owed: ENOMEM");
    TEST_EXPECT_EQ((u64)p9_session_fid_slots(&s), (u64)P9_FID_CHUNK, "nothing grew");
    p9_session_destroy(&s);
}

// The last P9_FID_RESERVE slots are the TCB's. A walk for a Proc that is not
// exempt stops below them and waits there only for requests of such Procs:
// with only the TCB's owed it is refused at once (vote M95; the cap's wait
// would let the TCB's overlapping walks hold it forever). An exempt walk takes
// the reserve (part 6).
void test_9p_fid_table_reserve_boundary(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(ft_open(&s, 0), 0, "open");
    const size_t boundary = P9_SESSION_FIDS_MAX - P9_FID_RESERVE;
    TEST_EXPECT_EQ((u64)p9_session_fill_fids_for_test(&s, boundary - 1),
                   (u64)(boundary - 1), "one slot below the boundary");
    u32 u; u16 tu;
    TEST_EXPECT_EQ(ft_walk(&s, false, &u, &tu), 0, "a user's walk takes the last one");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_nonexempt(&s), (u64)1, "counted as a user's");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, false), P9_SLOT_OWED,
                   "at the boundary a user's walk waits for a user's reply");
    struct p9_dispatch_result r;
    TEST_EXPECT_EQ(ft_rwalk(&s, tu, &r), 0, "the user's Rwalk binds");
    TEST_ASSERT(!r.bound_exempt, "its class reported with the bind");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_nonexempt(&s), (u64)0, "no user's slot held");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, false), P9_SLOT_FULL,
                   "nothing of a user's owed: ENFILE at once");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, true), P9_SLOT_FREE, "the TCB's walk has room");

    u32 x; u16 tx;
    TEST_EXPECT_EQ(ft_walk(&s, true, &x, &tx), 0, "the TCB walks into the reserve");
    TEST_ASSERT(x >= boundary, "the number is past the boundary");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_nonexempt(&s), (u64)0,
                   "the TCB's reservation is not a user's");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, false), P9_SLOT_FULL,
                   "only the TCB's reply owed: a user's walk is refused, not held");

    u16 tc;
    TEST_EXPECT_EQ(ft_clunk(&s, u, false, &tc), 0, "a user's Tclunk on the wire");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, false), P9_SLOT_OWED,
                   "a user's Rclunk owed: the user's walk waits for it");
    TEST_EXPECT_EQ(ft_dispatch(&s, ft_rmsg(P9_RCLUNK, tc, NULL, 0), &r), 0, "the Rclunk");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, false), P9_SLOT_FULL,
                   "the TCB's walk still holds the slot the Rclunk freed");
    TEST_EXPECT_EQ(ft_rwalk(&s, tx, &r), 0, "the TCB's Rwalk binds");
    TEST_ASSERT(r.bound_exempt, "the TCB's class reported with the bind");
    TEST_EXPECT_EQ(p9_session_free_fid_for_test(&s, x), 0, "the TCB lets its fid go");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, false), P9_SLOT_FREE,
                   "below the boundary again: the user's walk proceeds");
    u32 v; u16 tv;
    TEST_EXPECT_EQ(ft_walk(&s, false, &v, &tv), 0, "the user's walk");
    TEST_EXPECT_EQ((u64)v, (u64)u, "it takes the slot the user's Rclunk freed");
    p9_session_destroy(&s);
}

// The kernel's hand-overs are marks on bound slots (ARCH 21.12 part 7). A parked
// fid is bound like any other: the room does not count it, the reclaim does. A
// fid queued to the closer is waited for as a staged reservation, at the reserve
// boundary only when a user's close queued it. The closer's Tclunk build ends the
// queuing, and a take-back of that Tclunk restores it.
void test_9p_fid_table_handover(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(ft_open(&s, 0), 0, "open");
    const size_t boundary = P9_SESSION_FIDS_MAX - P9_FID_RESERVE;
    TEST_EXPECT_EQ((u64)p9_session_fill_fids_for_test(&s, boundary), (u64)boundary,
                   "every slot below the boundary bound");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, false), P9_SLOT_FULL,
                   "control: nothing owed, nothing queued");

    TEST_EXPECT_EQ(p9_session_fid_handover(&s, 1, P9_HANDOVER_PARK, false), 0, "park");
    TEST_EXPECT_EQ(p9_session_fid_handover(&s, 1, P9_HANDOVER_PARK, false), -1, "parked twice");
    TEST_EXPECT_EQ(p9_session_fid_handover(&s, 0, P9_HANDOVER_PARK, false), -1,
                   "the root is never handed over");
    TEST_EXPECT_EQ((u64)p9_session_n_parked_fids(&s), 1ull, "one parked");
    TEST_EXPECT_EQ(p9_session_park_events(&s), 1ull, "one park, for a walk that passed before it");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, false), P9_SLOT_FULL,
                   "a parked fid is bound: the reclaim gives it back, not the wait");

    TEST_EXPECT_EQ(p9_session_fid_handover(&s, 2, P9_HANDOVER_QUEUE, true), 0, "the TCB's close queues");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, false), P9_SLOT_FULL,
                   "only the TCB's fid queued: a user's walk at the boundary is refused");
    TEST_EXPECT_EQ(p9_session_fid_handover(&s, 2, P9_HANDOVER_QUEUE, false), -1, "queued twice");
    TEST_EXPECT_EQ(p9_session_fid_unqueue(&s, 2), 0, "the closer gives up");
    TEST_EXPECT_EQ(p9_session_fid_unqueue(&s, 2), -1, "not queued now");
    TEST_EXPECT_EQ((u64)p9_session_n_queued_fids(&s, false), 0ull, "none queued");

    TEST_EXPECT_EQ(p9_session_fid_handover(&s, 2, P9_HANDOVER_QUEUE, false), 0, "a user's close queues");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, false), P9_SLOT_STAGED,
                   "a user's fid queued: the walk waits for the closer's push");
    TEST_EXPECT_EQ(p9_session_fid_handover(&s, 1, P9_HANDOVER_QUEUE, false), 0,
                   "a parked fid whose Tclunk could not be sent goes to the closer");
    TEST_EXPECT_EQ((u64)p9_session_n_parked_fids(&s), 0ull, "no longer parked");
    TEST_EXPECT_EQ((u64)p9_session_n_queued_fids(&s, true), 2ull, "two users' fids queued");

    int len = p9_session_send_clunk(&s, fx_ft_buf(), FT_FRAME, 2, false);
    u32 sz; u8 ty; u16 tc = P9_NOTAG;
    TEST_ASSERT(len > 0 && p9_peek_header(fx_ft_buf(), (size_t)len, &sz, &ty, &tc) >= 0,
                "the closer builds fid 2's Tclunk");
    TEST_EXPECT_EQ((u64)p9_session_n_queued_fids(&s, true), 1ull, "the build ends its queuing");
    TEST_EXPECT_EQ(p9_session_retract_unsent(&s, tc), 0, "taken back before the push");
    TEST_ASSERT(p9_session_fid_bound(&s, 2), "bound again");
    TEST_EXPECT_EQ((u64)p9_session_n_queued_fids(&s, true), 2ull,
                   "and queued again, in the class that queued it");
    TEST_EXPECT_EQ(p9_session_fid_unqueue(&s, 1), 0, "unqueue 1");
    TEST_EXPECT_EQ(p9_session_fid_unqueue(&s, 2), 0, "unqueue 2");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, false), P9_SLOT_FULL, "nothing to wait for again");
    p9_session_destroy(&s);
}

// A slot held for a walk to come is nobody else's (mkdir's second fid; part 4): a
// peer at the boundary is refused beside it as beside a bound fid, since the hold is
// owed no reply and its holder may be stopped; the walk built into it binds that
// number, and given back it is free at once.
void test_9p_fid_table_hold_slot(void) {
    struct p9_session s;
    TEST_EXPECT_EQ(ft_open(&s, 0), 0, "open");
    const size_t last = P9_SESSION_FIDS_MAX - P9_FID_RESERVE - 1u;
    TEST_EXPECT_EQ((u64)p9_session_fill_fids_for_test(&s, last), (u64)last, "one slot left below the boundary");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, false), P9_SLOT_FREE, "control: a walk would find it");

    u32 h = p9_session_hold_slot(&s, false);
    TEST_ASSERT(h != P9_NOFID && !p9_session_fid_bound(&s, h), "held, and bound to nothing");
    TEST_EXPECT_EQ((u64)p9_session_n_held_slots(&s), 1ull, "one slot held");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&s), 0ull, "for no request");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, false), P9_SLOT_FULL, "it is in use, and no peer's walk waits for it");
    u32 x;
    TEST_EXPECT_EQ(p9_session_send_walk(&s, fx_ft_buf(), FT_FRAME, 0, false, &x,
                                        1, g_ft_names, g_ft_lens), -1, "and cannot take it");

    int len = p9_session_send_walk_held(&s, fx_ft_buf(), FT_FRAME, 0, false, h,
                                        1, g_ft_names, g_ft_lens);
    u32 sz; u8 ty; u16 t = P9_NOTAG;
    TEST_ASSERT(len > 0 && p9_peek_header(fx_ft_buf(), (size_t)len, &sz, &ty, &t) >= 0, "the walk is built into it");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&s), 1ull, "reserved: the walk's now");
    TEST_EXPECT_EQ((u64)p9_session_n_held_slots(&s), 0ull, "and counted once");
    TEST_EXPECT_EQ((u64)p9_session_n_unsent_slots(&s), 1ull, "and unsent until its push");
    TEST_EXPECT_EQ(p9_session_drop_held(&s, h), -1, "no hold is left to give back");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, false), P9_SLOT_STAGED, "a peer's walk waits for the walk's push");
    (void)p9_session_mark_sent(&s, t);
    TEST_EXPECT_EQ(p9_session_fid_room(&s, false), P9_SLOT_OWED, "sent: a reply is owed");
    const u8 rw[2 + P9_QID_LEN] = { 1, 0, P9_QTDIR };
    struct p9_dispatch_result r;
    TEST_EXPECT_EQ(ft_dispatch(&s, ft_rmsg(P9_RWALK, t, rw, sizeof(rw)), &r), 0, "Rwalk");
    TEST_ASSERT(r.bound_new_fid == h && p9_session_fid_bound(&s, h), "it binds the number held");
    TEST_EXPECT_EQ((u64)p9_session_n_reserved_slots(&s), 0ull, "nothing reserved");

    TEST_EXPECT_EQ(p9_session_fid_room(&s, true), P9_SLOT_FREE, "the TCB finds room past the boundary");
    u32 tcb = p9_session_hold_slot(&s, true);
    TEST_ASSERT(tcb != P9_NOFID, "and holds a slot there");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, false), P9_SLOT_FULL, "which no user's walk waits for");
    TEST_EXPECT_EQ((u64)p9_session_fill_fids_for_test(&s, P9_SESSION_FIDS_MAX), (u64)P9_SESSION_FIDS_MAX,
                   "every other slot bound: the hold is in use at the cap too");
    TEST_EXPECT_EQ(p9_session_fid_room(&s, true), P9_SLOT_FULL, "and the TCB's walk does not wait for it either");
    TEST_EXPECT_EQ(p9_session_drop_held(&s, tcb), 0, "given back");
    TEST_ASSERT(!p9_session_fid_bound(&s, tcb), "free");
    TEST_EXPECT_EQ((u64)p9_session_n_held_slots(&s), 0ull, "nothing held");
    TEST_EXPECT_EQ(p9_session_hold_slot(&s, true), tcb, "and the next is handed the same number");
    p9_session_destroy(&s);
}

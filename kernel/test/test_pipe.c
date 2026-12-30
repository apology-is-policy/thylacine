// Kernel pipe tests (P5-pipe).
//
// Coverage:
//
//   pipe.smoke
//     Create a pair; write some bytes to write end; read them back from
//     read end; verify FIFO order + counters.
//
//   pipe.read_on_empty_returns_zero
//     read end with empty buffer returns 0 (non-blocking semantic).
//
//   pipe.write_to_full_returns_zero
//     Fill the buffer (PIPE_BUF_SIZE bytes); next write returns 0.
//
//   pipe.write_short_when_partially_full
//     Buffer has K free bytes; a non-blocking write of more than PIPE_BUF
//     returns K.
//
//   pipe.a_long_write_is_whole
//     A blocking write of three rings returns once all of it is in; the
//     reader's close or a caught note leaves it with what went in. A
//     write(2) the reader's close cut has one `pipe` note.
//
//   pipe.wraparound
//     Write half, read half, write more (head wraps), read all → bytes
//     emerge in correct order across the wrap.
//
//   pipe.read_on_write_end_rejected
//     Write end's dev->read returns -1 (wrong end).
//
//   pipe.write_on_read_end_rejected
//     Read end's dev->write returns -1 (wrong end).
//
//   pipe.close_one_end_keeps_other_alive
//     Clunk read end. Write end's Spoor still valid (ref > 0). Ring's
//     refcount dropped by 1 (still 1, ring alive).
//
//   pipe.close_both_ends_frees_ring
//     Clunk both ends. pipe_total_freed increments. Subsequent reads /
//     writes are not attempted (Spoor is gone).
//
//   pipe.compose_with_spoor_transport
//     End-to-end: build a pair of pipe pairs (tx + rx); wire them into
//     a p9_spoor_transport adapter; run a Tversion + Tattach handshake
//     through real pipes. Replaces the test scaffold's byte-pipe Dev
//     with the production pipe primitive.
//
//   pipe.hangup_write_ends_the_stream
//     pipe_hangup_write: queued bytes drain, then EOF; a later write is
//     refused; POLLERR on the write end, POLLHUP on the read end; the
//     ring is freed once, at the second close.
//
//   pipe.cnbframe_refusal_posts_no_note
//     A mounted queue's refused write posts no `pipe` note; the same
//     refusal without CNBFRAME does.
//
//   pipe.client_death_hangs_up_the_tx_pipe
//     A 9P client's death over the spoor transport hangs up its tx pipe:
//     the server end reads EOF after the queued bytes, nothing closed.
//
//   pipe.backs_no_mapping
//     Both mapping cores refuse a pipe end (ENODEV), and the ring is freed
//     at the second close: no Image entry kept an end.

#include "test.h"
#include "test_ear.h"

#include <thylacine/9p_client.h>
#include <thylacine/9p_session.h>
#include <thylacine/errno.h>
#include <thylacine/exec.h>      // EXEC_USER_BURROW_BASE
#include <thylacine/handle.h>
#include <thylacine/image.h>     // image_cache_evict_idle_for_test
#include <thylacine/territory.h>
#include <thylacine/vivarium.h>  // VIV_PROT_READ
#include <thylacine/vma.h>
#include <thylacine/9p_spoor_transport.h>
#include <thylacine/9p_transport.h>
#include <thylacine/9p_wire.h>
#include <thylacine/dev.h>
#include <thylacine/notes.h>
#include <thylacine/pipe.h>
#include <thylacine/poll.h>
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>     // sched(): TEST_YIELD_UNTIL_SOFT
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>   // #96: struct t_stat + T_S_IFIFO
#include <thylacine/types.h>
#include "../../arch/arm64/uaccess.h"   // a caller's memory, by its own rights

// =============================================================================
// Helpers.
// =============================================================================

static long dev_write(struct Spoor *c, const void *buf, long n) {
    return c->dev->write(c, buf, n, 0);
}

static long dev_read(struct Spoor *c, void *buf, long n) {
    return c->dev->read(c, buf, n, 0);
}

// =============================================================================
// Tests.
// =============================================================================

void test_pipe_smoke(void) {
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0,
        "pipe_create returns 0");
    TEST_ASSERT(rd != NULL && wr != NULL,
        "both endpoints non-NULL");
    TEST_ASSERT(rd != wr, "distinct Spoors");

    const u8 payload[] = { 0x11, 0x22, 0x33, 0x44, 0x55 };
    TEST_EXPECT_EQ(dev_write(wr, payload, (long)sizeof(payload)),
                   (long)sizeof(payload),
        "write accepts full payload");

    u8 got[8] = { 0 };
    long n = dev_read(rd, got, (long)sizeof(got));
    TEST_EXPECT_EQ(n, (long)sizeof(payload),
        "read returns payload length");
    for (size_t i = 0; i < sizeof(payload); i++) {
        TEST_ASSERT(got[i] == payload[i],
            "FIFO order preserved");
    }

    spoor_clunk(rd);
    spoor_clunk(wr);
}

void test_pipe_read_on_empty_returns_zero(void) {
    // Renamed semantics under P5-pipe-blocking: read on empty WOULD
    // sleep; to test the non-sleeping path we close the write end first,
    // which sets write_eof so read returns 0 (EOF) immediately.
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "create");

    // Close write end first → write_eof = true.
    spoor_clunk(wr);

    u8 got[16];
    TEST_EXPECT_EQ(dev_read(rd, got, (long)sizeof(got)), 0L,
        "read on empty + write_eof returns 0 (EOF)");

    spoor_clunk(rd);
}

void test_pipe_write_to_full_returns_zero(void) {
    // Renamed semantics under P5-pipe-blocking: write to full WOULD
    // sleep; to test the non-sleeping path we close the read end first,
    // which sets read_eof so write fails immediately.
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "create");

    // Close read end first → read_eof = true.
    spoor_clunk(rd);

    // #100 (ER-3): -T_E_PIPE, regardless of buffer state. This assertion
    // used to read `-1L` under the message "returns -1 (EPIPE)" -- the name
    // stated the intent while the value pinned the defect, so the test
    // passed for years on a pipe that could not produce EPIPE at all.
    u8 extra = 0xAB;
    TEST_EXPECT_EQ(dev_write(wr, &extra, 1L), (long)(-T_E_PIPE),
        "write with read_eof returns -T_E_PIPE");

    spoor_clunk(wr);
}

void test_pipe_write_short_when_partially_full(void) {
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "create");

    // Fill all but 10 bytes.
    u8 *fill = test_scratch(PIPE_BUF_SIZE);
    if (!fill) return;
    for (size_t i = 0; i < PIPE_BUF_SIZE; i++) fill[i] = 0xCC;
    TEST_EXPECT_EQ(dev_write(wr, fill, (long)(PIPE_BUF_SIZE - 10)),
                   (long)(PIPE_BUF_SIZE - 10),
        "partial fill");

    // Only a non-blocking write is ever short, and only one of n > PIPE_BUF: a
    // smaller one is atomic. A blocking one waits for room for the rest.
    wr->flag |= CNONBLOCK;
    const size_t more_len = PIPE_BUF_SIZE + 50;
    u8 *more = test_scratch(more_len);
    if (!more) return;
    for (size_t i = 0; i < more_len; i++) more[i] = 0xDD;
    TEST_EXPECT_EQ(dev_write(wr, more, 11L), (long)(-T_E_AGAIN),
        "one that must be whole takes none of the room");
    TEST_EXPECT_EQ(dev_write(wr, more, (long)more_len), 10L,
        "a longer one takes what there is");
    TEST_EXPECT_EQ(dev_write(wr, more, (long)more_len), (long)(-T_E_AGAIN),
        "and is told when there is none");

    spoor_clunk(rd);
    spoor_clunk(wr);
}

// A blocking write of more than the ring holds goes on until all of it is in, as the
// reader makes room (write(2); Plan 9's pipe). What stops it before that, the reader's
// close or a note the writer catches, leaves it with the count of what went in. The
// `pipe` note comes with the refusal of the rest, which write(2) asks for (`g_wl_fd`):
// one, though the Dev was asked twice.
#define WL_LEN (3u * PIPE_BUF_SIZE + 100u)
// Kept for the life of the kernel, off its image: a writer that is stranded still reads it.
struct wl_buf { u8 out[WL_LEN], in[WL_LEN]; };
static struct wl_buf *wl_buf(void) {
    static void *slot;
    return test_fixture(&slot, sizeof(struct wl_buf));
}
static u32           g_wl_got, g_wl_notes;
static struct Spoor *g_wl_rd, *g_wl_wr;
static struct Proc  *g_wl_proc;
static hidx_t        g_wl_fd;
static u64           g_wl_va;

static long wl_write(void *arg) {
    (void)arg;
    if (g_wl_fd < 0) return dev_write(g_wl_wr, wl_buf()->out, (long)WL_LEN);
    if (uaccess_copy_out(g_wl_va, wl_buf()->out, WL_LEN) != 0) return -99;
    return sys_write_staged(g_wl_proc, g_wl_fd, g_wl_va, WL_LEN, false, 0);
}
static void wl_drain(void *arg) {
    (void)arg;
    struct test_limit end = test_limit(TEST_YIELD_BUDGET_NS);
    while (g_wl_got < WL_LEN && test_limit_left(&end)) {
        long n = pipe_read_now(g_wl_rd, wl_buf()->in + g_wl_got, (long)(WL_LEN - g_wl_got));
        if (n > 0) g_wl_got += (u32)n;
        else       sched();
    }
}
static void wl_hang_up(void *arg) {
    (void)arg;
    g_wl_notes = g_wl_proc->notes->count;
    spoor_clunk(g_wl_rd);
    g_wl_rd = NULL;
}

void test_pipe_a_long_write_is_whole(void) {
    enum { WHOLE, CLOSED, CAUGHT, CALL, LEGS };
    for (u32 i = 0; i < WL_LEN; i++) wl_buf()->out[i] = (u8)(i ^ (i >> 8));
    struct test_caught_leg leg[LEGS];
    bool up = true, same = true;
    u32  noted[LEGS] = { 0 };
    g_wl_got = 0;
    for (u32 k = 0; k < LEGS; k++) {
        leg[k] = (struct test_caught_leg){ .rc = -99 };
        g_wl_rd = g_wl_wr = NULL;
        if (pipe_create(&g_wl_rd, &g_wl_wr) != 0) { up = false; break; }
        g_wl_proc = test_caught_proc(/*linux_pheno=*/k == CAUGHT);
        if (!g_wl_proc) { up = false; break; }
        g_wl_fd = -1;
        if (k == CALL) {
            spoor_ref(g_wl_wr);
            g_wl_fd = handle_alloc(g_wl_proc, KOBJ_SPOOR, RIGHT_WRITE, g_wl_wr);
            g_wl_va = test_user_pages(g_wl_proc, WL_LEN);
            if (g_wl_fd < 0 || g_wl_va == 0) { up = false; break; }
        }
        const bool hang_up = k == CLOSED || k == CALL;
        leg[k] = test_caught_run(g_wl_proc, wl_write, NULL,
                                 hang_up ? wl_hang_up : wl_drain, NULL, false);
        if (hang_up) noted[k] = g_wl_proc->notes->count - g_wl_notes;
        test_caught_proc_free(g_wl_proc, &leg[k]);
        if (leg[k].stranded) { up = false; break; }        // it still uses the pipe
        if (g_wl_rd) spoor_clunk(g_wl_rd);
        spoor_clunk(g_wl_wr);
    }
    for (u32 i = 0; i < WL_LEN; i++) same &= wl_buf()->in[i] == wl_buf()->out[i];

    TEST_ASSERT(up, "four pipes, each with a writer that came back");
    for (u32 k = 0; k < LEGS; k++)
        TEST_ASSERT(leg[k].parked, "a write of three rings waits for a reader");
    TEST_ASSERT(leg[WHOLE].rode_out, "a native writer is not woken for a note");
    TEST_EXPECT_EQ(leg[WHOLE].rc, (long)WL_LEN, "and answers once all of it is in");
    TEST_EXPECT_EQ(g_wl_got, WL_LEN, "which the reader got");
    TEST_ASSERT(same, "in order");
    TEST_EXPECT_EQ(leg[CLOSED].rc, (long)PIPE_BUF_SIZE, "the reader's close: what went in");
    TEST_EXPECT_EQ(noted[CLOSED], 0u, "and no `pipe` note: nothing was refused yet");
    TEST_EXPECT_EQ(leg[CALL].rc, (long)PIPE_BUF_SIZE, "a write(2) of it: the same count");
    TEST_EXPECT_EQ(noted[CALL], 1u, "and one note, for the rest that was refused");
    TEST_ASSERT(leg[CAUGHT].on_post, "a caught note ends a guest's write");
    TEST_EXPECT_EQ(leg[CAUGHT].rc, (long)PIPE_BUF_SIZE, "with what went in, not EINTR");
}

void test_pipe_nonblock_returns_eagain(void) {
    // CNONBLOCK (per-Spoor POSIX O_NONBLOCK, the git-stash fill): a would-block
    // read/write returns -T_E_AGAIN instead of sleeping. The guard is a
    // pre-sleep early return placed AFTER the data / EOF / space checks, so this
    // test pins BOTH that the would-block case converts AND that a ready op,
    // EPIPE, and EOF are all untouched -- the placement is the load-bearing
    // half (a guard before the write_eof check would spin a reader forever at
    // EOF). The blocking path never registers on the rendez for an EAGAIN
    // caller, so I-9 (pipe.tla NoStuckReader/NoStuckWriter) is byte-unchanged.
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "create");
    rd->flag |= CNONBLOCK;
    wr->flag |= CNONBLOCK;

    // (1) empty + both ends open: a blocking read would sleep -> EAGAIN.
    u8 *got = test_scratch(PIPE_BUF_SIZE);
    if (!got) return;
    TEST_EXPECT_EQ(dev_read(rd, got, 64L), (long)(-T_E_AGAIN),
        "non-blocking read on empty (not EOF) returns -T_E_AGAIN");

    // (2) data present: the guard sits AFTER the drain, so a ready read serves.
    const u8 payload[] = { 0xA1, 0xB2, 0xC3, 0xD4 };
    TEST_EXPECT_EQ(dev_write(wr, payload, (long)sizeof(payload)),
                   (long)sizeof(payload), "write payload (space available)");
    TEST_EXPECT_EQ(dev_read(rd, got, 64L), (long)sizeof(payload),
        "non-blocking read still drains available data");
    for (size_t i = 0; i < sizeof(payload); i++)
        TEST_ASSERT(got[i] == payload[i], "FIFO order preserved");

    // (3) completely full: a blocking write would sleep -> EAGAIN.
    u8 *fill = test_scratch(PIPE_BUF_SIZE);
    if (!fill) return;
    for (size_t i = 0; i < PIPE_BUF_SIZE; i++) fill[i] = 0xEE;
    TEST_EXPECT_EQ(dev_write(wr, fill, (long)PIPE_BUF_SIZE),
                   (long)PIPE_BUF_SIZE, "fill the ring completely");
    u8 one = 0x5A;
    TEST_EXPECT_EQ(dev_write(wr, &one, 1L), (long)(-T_E_AGAIN),
        "non-blocking write on full returns -T_E_AGAIN");

    // (4) not stranded: draining frees space; the next write serves.
    u8 *drain = test_scratch(PIPE_BUF_SIZE);
    if (!drain) return;
    TEST_EXPECT_EQ(dev_read(rd, drain, 100L), 100L, "drain 100 bytes");
    TEST_EXPECT_EQ(dev_write(wr, &one, 1L), 1L,
        "non-blocking write serves once space frees");

    // (5) the guard sits AFTER the write_eof check: a non-blocking read at EOF
    // returns 0, NOT EAGAIN (else a reader would spin forever at EOF).
    (void)dev_read(rd, drain, (long)PIPE_BUF_SIZE);   // fully drain the ring
    spoor_clunk(wr);                                  // write_eof = true
    TEST_EXPECT_EQ(dev_read(rd, drain, (long)PIPE_BUF_SIZE), 0L,
        "non-blocking read at EOF returns 0 (not EAGAIN)");

    spoor_clunk(rd);
}

// CNBFRAME (the byte-pipe 9P transport's tx end): frame-atomic + non-blocking.
// The round-B F1 regression: a 9P frame is n <= msize <= PIPE_BUF, and since
// the 2026-09-02 PIPE_BUF-atomicity fix a NON-CNBFRAME blocking write of
// n <= PIPE_BUF that does not wholly fit BLOCKS (sleeps) until it does -- not a
// partial. Taken under the 9P client's held c->lock, that sleep is the #360
// lock-across-sleep extinction. (Even before the atomicity fix it was fatal:
// then the non-fitting frame partial-wrote and stranded a fragment, desyncing
// the shared stream, #349.) With CNBFRAME a write commits the WHOLE frame or
// returns -T_E_AGAIN having written NOTHING, and never sleeps -- so the client
// drops c->lock and retries.
void test_pipe_cnbframe_atomic_nonblocking(void) {
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "create");
    wr->flag |= CNBFRAME;

    static u8 frame[1000];
    for (size_t i = 0; i < sizeof(frame); i++) frame[i] = 0xA5;

    // (1) A frame FITS in an empty pipe -> the whole frame commits.
    TEST_EXPECT_EQ(dev_write(wr, frame, 1000L), 1000L,
        "CNBFRAME: a fitting frame commits whole");
    // (2) Three more -> 4000 buffered, 96 free (< 1000).
    for (int k = 0; k < 3; k++)
        TEST_EXPECT_EQ(dev_write(wr, frame, 1000L), 1000L,
            "CNBFRAME: fitting frames commit whole");

    // (3) The frame no longer fits (96 free < 1000) -> -T_E_AGAIN, ATOMIC.
    //     The non-CNBFRAME path would BLOCK on a frame this size (n <= PIPE_BUF
    //     waits for the whole fit since the 2026-09-02 atomicity fix; before it
    //     it partial-wrote the 96 free bytes); CNBFRAME writes NOTHING and
    //     never sleeps -- that is the whole point of the flag.
    TEST_EXPECT_EQ(dev_write(wr, frame, 1000L), (long)(-T_E_AGAIN),
        "CNBFRAME: a non-fitting frame -> -T_E_AGAIN, nothing written");

    // (4) Prove atomicity: exactly 4000 readable, not 4096 (no partial byte).
    u8 *drain = test_scratch(PIPE_BUF_SIZE);
    if (!drain) return;
    TEST_EXPECT_EQ(dev_read(rd, drain, (long)PIPE_BUF_SIZE), 4000L,
        "CNBFRAME: the rejected frame left the ring at 4000, no partial byte");

    // (5) Drained -> the frame fits again (progress is guaranteed since a
    //     frame <= PIPE_BUF_SIZE always fits an empty pipe).
    TEST_EXPECT_EQ(dev_write(wr, frame, 1000L), 1000L,
        "CNBFRAME: fits again once drained");

    // (6) A read-closed pipe still yields -T_E_PIPE under CNBFRAME (unchanged).
    spoor_clunk(rd);   // close the read end -> read_eof
    TEST_EXPECT_EQ(dev_write(wr, frame, 1000L), (long)(-T_E_PIPE),
        "CNBFRAME: a read-closed pipe -> -T_E_PIPE");

    spoor_clunk(wr);
}

// A frame written whole tells who polls the other end.
void test_pipe_a_frame_tells_the_reader(void) {
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "create");
    wr->flag |= CNBFRAME;
    static const u8 frame[7] = { 7, 0, 0, 0, 0, 0, 0 };
    struct test_ear ear;
    const short before = rd->dev->poll(rd, POLLIN, test_ear_new(&ear));
    const long  put    = dev_write(wr, frame, (long)sizeof frame);
    const bool  told   = test_ear_off(&ear);
    spoor_clunk(wr);
    spoor_clunk(rd);
    TEST_ASSERT((before & POLLIN) == 0 && put == (long)sizeof frame, "a frame into an empty pipe");
    TEST_ASSERT(told, "the poller hears of it");
}

// The hangup a dead 9P session gives its tx pipe (ARCH 21.10, "A death hangs
// up"): EOF without the close. What was queued still drains, then the reader
// meets EOF; a later write is refused as on a read-closed pipe; the write end
// polls POLLERR, not POLLOUT, and the read end POLLHUP. The ring keeps both
// refs, so it is freed once, at the second close. The control is the same pair
// before the hangup. Each read past the queued bytes is taken only once
// POLLHUP says it cannot block, so a broken hangup fails here, not hangs.
void test_pipe_hangup_write_ends_the_stream(void) {
    u64 freed_before = pipe_total_freed();
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "create");

    static const u8 msg[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };
    TEST_EXPECT_EQ(dev_write(wr, msg, 10L), 10L, "queue 10 bytes");
    TEST_EXPECT_EQ((long)wr->dev->poll(wr, POLLOUT, NULL), (long)POLLOUT,
        "control: an open write end polls POLLOUT alone");
    TEST_EXPECT_EQ((long)rd->dev->poll(rd, POLLIN, NULL), (long)POLLIN,
        "control: the read end polls POLLIN, no POLLHUP");

    TEST_ASSERT(pipe_hangup_write(wr), "the write end hangs up");
    TEST_EXPECT_EQ((long)wr->dev->poll(wr, POLLOUT, NULL), (long)POLLERR,
        "a hung-up write end polls POLLERR, never POLLOUT");
    TEST_EXPECT_EQ((long)rd->dev->poll(rd, POLLIN, NULL), (long)(POLLIN | POLLHUP),
        "the read end polls POLLIN | POLLHUP while bytes remain");
    TEST_EXPECT_EQ(dev_write(wr, msg, 10L), (long)(-T_E_PIPE),
        "a write after the hangup is refused: EOF is final");

    u8 got[16] = { 0 };
    TEST_EXPECT_EQ(dev_read(rd, got, 16L), 10L, "the queued bytes still drain");
    TEST_ASSERT(got[0] == 1 && got[9] == 10, "in order, and nothing after them");
    short drained = rd->dev->poll(rd, POLLIN, NULL);
    TEST_EXPECT_EQ((long)drained, (long)POLLHUP, "drained: POLLHUP alone");
    if (drained & POLLHUP)
        TEST_EXPECT_EQ(dev_read(rd, got, 16L), 0L, "then EOF");

    TEST_ASSERT(pipe_hangup_write(wr), "a second hangup is harmless");
    if (rd->dev->poll(rd, POLLIN, NULL) & POLLHUP)
        TEST_EXPECT_EQ(dev_read(rd, got, 16L), 0L, "still EOF");
    TEST_ASSERT(!pipe_hangup_write(rd), "a read end does not hang up");
    TEST_ASSERT(!pipe_hangup_write(NULL), "NULL does not hang up");
    struct Spoor *other = spoor_alloc(&devnull);
    TEST_ASSERT(other != NULL, "a non-pipe Spoor (devnull)");
    TEST_ASSERT(!pipe_hangup_write(other), "a non-pipe does not hang up");
    spoor_clunk(other);

    spoor_clunk(rd);
    TEST_EXPECT_EQ(pipe_total_freed() - freed_before, 0ULL,
        "the hangup dropped no ref: the ring outlives the read end's close");
    spoor_clunk(wr);
    TEST_EXPECT_EQ(pipe_total_freed() - freed_before, 1ULL,
        "freed once, at the second close");
}

// A mounted queue's refusal posts no `pipe` note (ARCH 10.3; Plan 9
// pipewrite's CMSG rule): the CNBFRAME writer is the kernel speaking for a
// session, on whichever thread sent the request, so a note would land on a
// Proc that wrote nothing. Each write runs on a thread of a Proc with a note
// queue -- kproc has none, so a post there would vanish either way. The
// control is the same refusal without CNBFRAME, which posts.
static struct Spoor *g_nn_wr;

static long nn_write(void *arg) {
    (void)arg;
    static const u8 frame[16] = { 0 };
    return dev_write(g_nn_wr, frame, 16L);
}

void test_pipe_cnbframe_refusal_posts_no_note(void) {
    struct Spoor *hr = NULL, *hw = NULL, *cr = NULL, *cw = NULL;
    struct Spoor *xr = NULL, *xw = NULL;
    TEST_EXPECT_EQ(pipe_create(&hr, &hw), 0, "a pipe to hang up");
    TEST_EXPECT_EQ(pipe_create(&cr, &cw), 0, "a pipe to close the read end of");
    TEST_EXPECT_EQ(pipe_create(&xr, &xw), 0, "the control's pipe");
    hw->flag |= CNBFRAME;
    cw->flag |= CNBFRAME;
    (void)pipe_hangup_write(hw);
    (void)pipe_hangup_write(xw);
    spoor_clunk(cr);
    struct Proc *p = test_caught_proc(false);
    TEST_ASSERT(p != NULL, "a Proc with a note queue");

    g_nn_wr = hw;
    struct test_caught_leg hung = test_caught_run(p, nn_write, NULL, NULL, NULL, false);
    u32 after_hung = p->notes->count;
    g_nn_wr = cw;
    struct test_caught_leg closed = test_caught_run(p, nn_write, NULL, NULL, NULL, false);
    u32 after_closed = p->notes->count;
    g_nn_wr = xw;
    struct test_caught_leg ctl = test_caught_run(p, nn_write, NULL, NULL, NULL, false);
    u32 after_ctl = p->notes->count;

    if (!hung.stranded && !closed.stranded && !ctl.stranded) {
        test_caught_proc_free(p, NULL);
        spoor_clunk(hr);
        spoor_clunk(hw);
        spoor_clunk(cw);
        spoor_clunk(xr);
        spoor_clunk(xw);
    }

    TEST_ASSERT(hung.joined && closed.joined && ctl.joined,
        "each write returned and its thread was reclaimed");
    TEST_EXPECT_EQ(hung.rc, (long)(-T_E_PIPE), "CNBFRAME on a hung-up pipe: refused");
    TEST_EXPECT_EQ(after_hung, 0u, "and no pipe note");
    TEST_EXPECT_EQ(closed.rc, (long)(-T_E_PIPE),
        "CNBFRAME on a pipe whose read end closed: refused");
    TEST_EXPECT_EQ(after_closed, 0u, "and no pipe note");
    TEST_EXPECT_EQ(ctl.rc, (long)(-T_E_PIPE), "control: the same refusal without CNBFRAME");
    TEST_EXPECT_EQ(after_ctl, 1u, "control: that one posts the pipe note");
}

// The follow-up round's F1: SYS_ATTACH_9P admits pipe pairs ONLY. The spoor
// transport is sound solely over a NON-BLOCKING tx -- CNBFRAME is honored by
// devpipe alone, and a /srv byte-conn (devsrv_write tsleeps) or a dev9p file tx
// driven under the 9P client's held c->lock is the #360 lock-across-sleep
// extinction. This exercises the handler's ACTUAL gate predicate
// (sys_attach_9p_ends_are_pipes): a pipe pair passes, any non-pipe / NULL end is
// refused. p9_spoor_transport_init itself stays Dev-generic (the transport tests
// drive it over a non-blocking mock), so the pipe-only constraint lives at the
// EL0 boundary, which is what this checks.
void test_pipe_attach_9p_admits_pipes_only(void) {
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "pipe");
    struct Spoor *nonpipe = spoor_alloc(&devnull);
    TEST_ASSERT(nonpipe != NULL, "non-pipe Spoor (devnull)");

    TEST_ASSERT(sys_attach_9p_ends_are_pipes(wr, rd),
        "a pipe tx + pipe rx is admitted");
    TEST_ASSERT(!sys_attach_9p_ends_are_pipes(nonpipe, rd),
        "a non-pipe tx is refused -- the extinction vector");
    TEST_ASSERT(!sys_attach_9p_ends_are_pipes(wr, nonpipe),
        "a non-pipe rx is refused too");
    TEST_ASSERT(!sys_attach_9p_ends_are_pipes(NULL, rd),
        "a NULL tx is refused");
    TEST_ASSERT(!sys_attach_9p_ends_are_pipes(wr, NULL),
        "a NULL rx is refused");

    spoor_clunk(nonpipe);
    spoor_clunk(rd);
    spoor_clunk(wr);
}

void test_pipe_wraparound(void) {
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "create");

    // Write 3000 bytes (well under PIPE_BUF_SIZE=4096).
    u8 *first = test_scratch(3000);
    if (!first) return;
    for (size_t i = 0; i < 3000; i++) first[i] = (u8)((i + 1) & 0xff);
    TEST_EXPECT_EQ(dev_write(wr, first, 3000L), 3000L,
        "first write 3000 bytes");

    // Drain 2500 bytes.
    u8 *drain = test_scratch(2500);
    if (!drain) return;
    TEST_EXPECT_EQ(dev_read(rd, drain, 2500L), 2500L,
        "drain 2500 bytes");
    for (size_t i = 0; i < 2500; i++) {
        TEST_ASSERT(drain[i] == first[i],
            "drained bytes match first[0..2500)");
    }

    // Write another 3000 bytes — head wraps past end-of-buf because
    // tail is at 2500 and head is at 3000; the next 3000 wraps into
    // the freed prefix.
    u8 *second = test_scratch(3000);
    if (!second) return;
    for (size_t i = 0; i < 3000; i++) second[i] = (u8)((i + 0x80) & 0xff);
    TEST_EXPECT_EQ(dev_write(wr, second, 3000L), 3000L,
        "second write 3000 bytes (wraps)");

    // Drain everything remaining: 500 bytes of first[2500..3000)
    // followed by 3000 bytes of second.
    u8 *rest = test_scratch(3500);
    if (!rest) return;
    TEST_EXPECT_EQ(dev_read(rd, rest, 3500L), 3500L,
        "final drain 3500 bytes");
    for (size_t i = 0; i < 500; i++) {
        TEST_ASSERT(rest[i] == first[2500 + i],
            "tail of first segment correct");
    }
    for (size_t i = 0; i < 3000; i++) {
        TEST_ASSERT(rest[500 + i] == second[i],
            "second segment correct (post-wrap)");
    }

    spoor_clunk(rd);
    spoor_clunk(wr);
}

void test_pipe_read_on_write_end_rejected(void) {
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "create");

    // Pre-fill so the buffer has data — proves the rejection isn't
    // because the buffer is empty.
    u8 payload[4] = { 1, 2, 3, 4 };
    dev_write(wr, payload, 4L);

    u8 got[8];
    TEST_EXPECT_EQ(dev_read(wr, got, 8L), (long)(-T_E_BADF),
        "read on write end returns -T_E_BADF");

    spoor_clunk(rd);
    spoor_clunk(wr);
}

void test_pipe_write_on_read_end_rejected(void) {
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "create");

    u8 payload[4] = { 0xAA, 0xBB, 0xCC, 0xDD };
    TEST_EXPECT_EQ(dev_write(rd, payload, 4L), (long)(-T_E_BADF),
        "write on read end returns -T_E_BADF");

    spoor_clunk(rd);
    spoor_clunk(wr);
}

void test_pipe_close_one_end_keeps_other_alive(void) {
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "create");
    u64 freed_before = pipe_total_freed();

    // Put data in so we can verify the ring is alive after one close.
    u8 payload[4] = { 9, 8, 7, 6 };
    dev_write(wr, payload, 4L);

    // Close read end. Write end's Spoor still valid; ring NOT freed
    // (still 1 ref).
    spoor_clunk(rd);
    TEST_EXPECT_EQ(pipe_total_freed() - freed_before, 0ULL,
        "ring NOT freed after one end close");
    TEST_ASSERT(wr->magic != 0,
        "write end Spoor still alive after read close");

    spoor_clunk(wr);
    TEST_EXPECT_EQ(pipe_total_freed() - freed_before, 1ULL,
        "ring freed after second end close");
}

void test_pipe_close_both_ends_frees_ring(void) {
    u64 alloc_before = pipe_total_allocated();
    u64 freed_before = pipe_total_freed();
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "create");

    TEST_EXPECT_EQ(pipe_total_allocated() - alloc_before, 1ULL,
        "pipe_total_allocated += 1");

    spoor_clunk(rd);
    spoor_clunk(wr);
    TEST_EXPECT_EQ(pipe_total_freed() - freed_before, 1ULL,
        "ring freed; pipe_total_freed += 1");
}

void test_pipe_compose_with_spoor_transport(void) {
    // Two pipe pairs:
    //   pair 1 (rd1, wr1): client→test direction.  Adapter's tx = wr1.
    //   pair 2 (rd2, wr2): test→client direction.  Adapter's rx = rd2.
    //
    // Test acts as the "server": reads request from rd1, synthesizes
    // canonical R-frame into wr2.
    struct Spoor *rd1 = NULL, *wr1 = NULL, *rd2 = NULL, *wr2 = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd1, &wr1), 0, "client→server pipe");
    TEST_EXPECT_EQ(pipe_create(&rd2, &wr2), 0, "server→client pipe");

    struct p9_spoor_transport st;
    TEST_EXPECT_EQ(p9_spoor_transport_init(&st, wr1, rd2, false), 0,
        "adapter init: tx=wr1, rx=rd2, owns=false");
    struct p9_transport_ops ops = p9_spoor_transport_ops(&st);

    static u8 recv_buf[2048];
    struct p9_transport t;
    TEST_EXPECT_EQ(p9_transport_init(&t, ops, recv_buf, sizeof(recv_buf)), 0,
        "transport init");

    static struct p9_session s;
    TEST_EXPECT_EQ(p9_session_init(&s, /*root_fid=*/1, /*msize=*/4096), 0,
        "session init");

    // Tversion through the pipe stack.
    u8 out_buf[256];
    int len = p9_session_send_version(&s, out_buf, sizeof(out_buf),
                                      (const u8 *)"9P2000.L", 8);
    TEST_ASSERT(len > 0, "send_version");
    TEST_EXPECT_EQ(p9_transport_send(&t, out_buf, (size_t)len), 0,
        "transport send Tversion");

    // Server side: drain Tversion from rd1.
    u8 drained[256];
    long got = dev_read(rd1, drained, len);
    TEST_EXPECT_EQ(got, (long)len,
        "server drains Tversion from rd1");
    TEST_EXPECT_EQ((u32)drained[4], 100u,
        "first frame is Tversion (type=100)");

    // Server synthesizes Rversion → wr2.
    u8 rversion[64];
    size_t roff = 0;
    const u8 *version = (const u8 *)"9P2000.L";
    size_t vlen = 8;
    u32 rsize = 4 + 1 + 2 + 4 + 2 + (u32)vlen;
    rversion[roff++] = (u8)(rsize & 0xff);
    rversion[roff++] = (u8)((rsize >> 8) & 0xff);
    rversion[roff++] = (u8)((rsize >> 16) & 0xff);
    rversion[roff++] = (u8)((rsize >> 24) & 0xff);
    rversion[roff++] = 101;                           // RVERSION
    rversion[roff++] = 0xff; rversion[roff++] = 0xff; // NOTAG
    rversion[roff++] = 0x00; rversion[roff++] = 0x10; // msize = 4096 (little-endian)
    rversion[roff++] = 0x00; rversion[roff++] = 0x00;
    rversion[roff++] = (u8)(vlen & 0xff);
    rversion[roff++] = (u8)((vlen >> 8) & 0xff);
    for (size_t i = 0; i < vlen; i++) rversion[roff++] = version[i];
    TEST_EXPECT_EQ(dev_write(wr2, rversion, (long)roff), (long)roff,
        "server writes Rversion to wr2");

    // Client recv + dispatch.
    TEST_EXPECT_EQ(p9_transport_recv(&t), (int)rsize,
        "client recv Rversion");
    struct p9_dispatch_result r;
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, recv_buf, rsize, &r), 0,
        "session dispatch Rversion");
    TEST_EXPECT_EQ((int)s.state, (int)P9_SESS_VERSIONED,
        "INIT → VERSIONED");

    // Tattach round trip.
    len = p9_session_send_attach(&s, out_buf, sizeof(out_buf),
                                 (const u8 *)"none", 4,
                                 (const u8 *)"", 0,
                                 /*n_uname=*/0);
    TEST_ASSERT(len > 0, "send_attach");
    TEST_EXPECT_EQ(p9_transport_send(&t, out_buf, (size_t)len), 0,
        "transport send Tattach");
    got = dev_read(rd1, drained, len);
    TEST_EXPECT_EQ(got, (long)len, "server drains Tattach");
    TEST_EXPECT_EQ((u32)drained[4], 104u,
        "second frame is Tattach (type=104)");
    u8 tag_lo = drained[5], tag_hi = drained[6];

    // Server synthesizes Rattach (header + 13-byte qid).
    u8 rattach[32];
    size_t aoff = 0;
    u32 asize = 4 + 1 + 2 + 13;
    rattach[aoff++] = (u8)(asize & 0xff);
    rattach[aoff++] = (u8)((asize >> 8) & 0xff);
    rattach[aoff++] = (u8)((asize >> 16) & 0xff);
    rattach[aoff++] = (u8)((asize >> 24) & 0xff);
    rattach[aoff++] = 105;                            // RATTACH
    rattach[aoff++] = tag_lo; rattach[aoff++] = tag_hi;
    rattach[aoff++] = 0x80;                           // QTDIR
    for (int i = 0; i < 12; i++) rattach[aoff++] = 0; // vers + path
    TEST_EXPECT_EQ(dev_write(wr2, rattach, (long)aoff), (long)aoff,
        "server writes Rattach");

    TEST_EXPECT_EQ(p9_transport_recv(&t), (int)asize,
        "client recv Rattach");
    TEST_EXPECT_EQ(p9_session_dispatch_rmsg(&s, recv_buf, asize, &r), 0,
        "session dispatch Rattach");
    TEST_EXPECT_EQ((int)s.state, (int)P9_SESS_OPEN,
        "VERSIONED → OPEN");
    TEST_ASSERT(p9_session_fid_bound(&s, 1),
        "root fid bound");

    p9_session_destroy(&s);
    p9_transport_destroy(&t);
    p9_spoor_transport_destroy(&st);
    spoor_clunk(rd1);
    spoor_clunk(wr1);
    spoor_clunk(rd2);
    spoor_clunk(wr2);
}

// The spoor transport's hangup is its tx pipe's write end hung up (ARCH 21.10):
// once the session dies, the server's read end polls POLLHUP and reads EOF
// after the queued bytes -- while the client still holds both ends, so nothing
// was closed and no ring freed. The control is the same end before the death.
static void *fx_pd_client_slot;
static struct p9_client *fx_pd_client(void) {
    return test_fixture(&fx_pd_client_slot, sizeof(struct p9_client));
}

#define PD_RECV_SIZE 8192u
static u8 *pd_recv(void) {
    static void *slot;
    return test_fixture(&slot, PD_RECV_SIZE);
}

// The 9P transport reads a pipe without sleeping when asked to (recv_now): a
// pump reading for replies not its own must not wait on a server, and EL0 can
// hold the same read end and take the bytes a readiness sample saw. The read
// end's own O_NONBLOCK is EL0's and stays as it was. The reader runs on a
// thread of its own, so a read that sleeps is seen, then freed by a write.
static struct test_dying g_rn_thr;
static struct p9_spoor_transport g_rn_st;
static volatile int g_rn_rc;

static void rn_read(void *arg) {
    (void)arg;
    struct p9_transport_ops ops = p9_spoor_transport_ops(&g_rn_st);
    u8 b[4];
    g_rn_rc = ops.recv_now(ops.ctx, b, sizeof(b));
}

void test_pipe_transport_reads_now_without_sleeping(void) {
    struct Spoor *crd = NULL, *cwr = NULL, *srd = NULL, *swr = NULL;
    bool up = pipe_create(&crd, &cwr) == 0 && pipe_create(&srd, &swr) == 0 &&
              p9_spoor_transport_init(&g_rn_st, cwr, srd, false) == 0;
    bool started = false, returned = false, killed = false;
    int  empty = -99, some = -99, eof = -99;
    u32  flag_before = 0, flag_after = 1;
    if (up) {
        flag_before = spoor_flag_get(srd) & CNONBLOCK;
        g_rn_rc = -99;
        started = test_dying_start(&g_rn_thr, rn_read, NULL, /*dead_now=*/false);
        TEST_YIELD_UNTIL_SOFT(!started || test_dying_done(&g_rn_thr));
        returned = started && test_dying_done(&g_rn_thr);
        empty = g_rn_rc;
        static const u8 three[3] = { 1, 2, 3 };
        (void)dev_write(swr, three, 3L);            // also frees a read that slept
        if (started) {
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_rn_thr));
            killed = !test_dying_done(&g_rn_thr);
            if (killed) {
                test_dying_kill(&g_rn_thr);
                TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_rn_thr));
            }
            if (test_dying_done(&g_rn_thr)) test_dying_reap(&g_rn_thr);
        }
        if (!g_rn_thr.proc) {                       // a reader still running keeps it all
            struct p9_transport_ops ops = p9_spoor_transport_ops(&g_rn_st);
            u8 b[4];
            some = returned ? ops.recv_now(ops.ctx, b, sizeof(b)) : -98;
            (void)pipe_hangup_write(swr);
            eof = ops.recv_now(ops.ctx, b, sizeof(b));
            flag_after = spoor_flag_get(srd) & CNONBLOCK;
            p9_spoor_transport_destroy(&g_rn_st);
        }
    }
    if (!g_rn_thr.proc) {
        if (crd) spoor_clunk(crd);
        if (cwr) spoor_clunk(cwr);
        if (srd) spoor_clunk(srd);
        if (swr) spoor_clunk(swr);
    }

    TEST_ASSERT(up, "a transport over two pipes");
    TEST_ASSERT(returned, "a read of the empty pipe came back without sleeping");
    TEST_ASSERT(!killed, "nothing had to kill it");
    TEST_EXPECT_EQ((u64)(s64)empty, (u64)(s64)P9_TRANSPORT_EAGAIN, "nothing yet");
    TEST_EXPECT_EQ((u64)(s64)some, 3ULL, "then the bytes written");
    TEST_EXPECT_EQ((u64)(s64)eof, 0ULL, "then EOF once the server hangs up");
    TEST_EXPECT_EQ((u64)flag_after, (u64)flag_before, "the read end's O_NONBLOCK untouched");
}

// A closed transport samples as ready -- a recv on it fails at once -- but one
// that does not own its ends leaves the pipe live, where recv_now finds
// nothing. A pumper (the dev9p poll kthread, a Loom waiter) that trusted the
// sample would pump IDLE, hook, find it ready again and loop without
// sleeping; to both, a closed transport is a dead one.
void test_pipe_pump_treats_a_closed_transport_as_dead(void) {
    struct Spoor *rd1 = NULL, *wr1 = NULL, *rd2 = NULL, *wr2 = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd1, &wr1), 0, "client->server pipe");
    TEST_EXPECT_EQ(pipe_create(&rd2, &wr2), 0, "server->client pipe");
    struct p9_spoor_transport st;
    TEST_EXPECT_EQ(p9_spoor_transport_init(&st, wr1, rd2, false), 0,
        "adapter init: tx=wr1, rx=rd2, owns=false");
    TEST_EXPECT_EQ(p9_client_init(fx_pd_client(), /*root_fid=*/1, /*msize=*/8192,
                                  p9_spoor_transport_ops(&st),
                                  pd_recv(), PD_RECV_SIZE), 0,
        "client init over the pipes");
    struct Rendez rr;
    rendez_init(&rr);
    struct p9_reader_hook h;
    poll_waiter_init(&h.pw, &rr);

    int open_pump = p9_client_reader_pump_ready(fx_pd_client());
    int open_hook = p9_client_reader_hook(fx_pd_client(), &h);
    p9_client_reader_unhook(fx_pd_client(), &h);
    (void)p9_client_close(fx_pd_client());
    int closed_pump = p9_client_reader_pump_ready(fx_pd_client());
    int closed_hook = p9_client_reader_hook(fx_pd_client(), &h);
    p9_client_reader_unhook(fx_pd_client(), &h);

    p9_client_destroy(fx_pd_client());
    p9_spoor_transport_destroy(&st);
    spoor_clunk(rd1);
    spoor_clunk(wr1);
    spoor_clunk(rd2);
    spoor_clunk(wr2);

    TEST_EXPECT_EQ((u64)(s64)open_pump, (u64)(s64)P9_PUMP_IDLE,
        "control: an open, empty session pumps IDLE");
    TEST_EXPECT_EQ((u64)(s64)open_hook, 1ULL, "control: and hooks its readiness");
    TEST_EXPECT_EQ((u64)(s64)closed_pump, (u64)(s64)P9_PUMP_DEAD,
        "a closed transport pumps DEAD, not IDLE");
    TEST_EXPECT_EQ((u64)(s64)closed_hook, (u64)(s64)(-P9_E_IO),
        "and refuses a hook rather than report a frame waiting");
}

// A 9P server over two pipes that goes away leaves the client's tx pipe with no
// reader, and the send says that rather than a plain failure.
void test_pipe_tx_with_no_reader_is_a_gone_peer(void) {
    struct Spoor *rd1 = NULL, *wr1 = NULL, *rd2 = NULL, *wr2 = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd1, &wr1), 0, "client->server pipe");
    TEST_EXPECT_EQ(pipe_create(&rd2, &wr2), 0, "server->client pipe");
    struct p9_spoor_transport st;
    int init = p9_spoor_transport_init(&st, wr1, rd2, false);
    static const u8 frame[P9_HDR_LEN] = { P9_HDR_LEN, 0, 0, 0, 0, 0, 0 };
    int live = -1, gone = 0;
    bool asked[2] = { true, false }, unanswered = false;
    struct Spoor *rd3 = NULL, *wr3 = NULL, *rd4 = NULL, *wr4 = NULL;
    struct p9_spoor_transport half;
    if (pipe_create(&rd3, &wr3) == 0 && pipe_create(&rd4, &wr4) == 0 &&
        p9_spoor_transport_init(&half, wr3, rd4, false) == 0) {
        struct p9_transport_ops ops = p9_spoor_transport_ops(&half);
        bool before = ops.gone(ops.ctx);
        spoor_clunk(wr4);
        wr4 = NULL;
        unanswered = !before && ops.gone(ops.ctx);
        p9_spoor_transport_destroy(&half);
    }
    if (rd3) spoor_clunk(rd3);
    if (wr3) spoor_clunk(wr3);
    if (rd4) spoor_clunk(rd4);
    if (wr4) spoor_clunk(wr4);
    if (init == 0) {
        struct p9_transport_ops ops = p9_spoor_transport_ops(&st);
        live = ops.send(ops.ctx, frame, sizeof(frame));
        asked[0] = ops.gone(ops.ctx);
        spoor_clunk(rd1);
        rd1  = NULL;
        asked[1] = ops.gone(ops.ctx);
        gone = ops.send(ops.ctx, frame, sizeof(frame));
        p9_spoor_transport_destroy(&st);
    }
    if (rd1) spoor_clunk(rd1);
    spoor_clunk(wr1);
    spoor_clunk(rd2);
    spoor_clunk(wr2);

    TEST_EXPECT_EQ(init, 0, "adapter init: tx=wr1, rx=rd2, owns=false");
    TEST_EXPECT_EQ((u64)(s64)live, (u64)sizeof(frame), "control: with a reader the frame goes in");
    TEST_EXPECT_EQ((u64)(s64)gone, (u64)(s64)P9_TRANSPORT_HUNGUP, "with none the peer is gone");
    TEST_ASSERT(!asked[0] && asked[1], "and the transport says so to one that only asks");
    TEST_ASSERT(unanswered, "one that reads and will not answer is gone too");
}

void test_pipe_client_death_hangs_up_the_tx_pipe(void) {
    struct Spoor *rd1 = NULL, *wr1 = NULL, *rd2 = NULL, *wr2 = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd1, &wr1), 0, "client->server pipe");
    TEST_EXPECT_EQ(pipe_create(&rd2, &wr2), 0, "server->client pipe");
    struct p9_spoor_transport st;
    TEST_EXPECT_EQ(p9_spoor_transport_init(&st, wr1, rd2, false), 0,
        "adapter init: tx=wr1, rx=rd2, owns=false");
    TEST_EXPECT_EQ(p9_client_init(fx_pd_client(), /*root_fid=*/1, /*msize=*/8192,
                                  p9_spoor_transport_ops(&st),
                                  pd_recv(), PD_RECV_SIZE), 0,
        "client init over the pipes");

    static const u8 frame[3] = { 7, 8, 9 };
    TEST_EXPECT_EQ(dev_write(wr1, frame, 3L), 3L, "bytes queued for the server");
    short live = rd1->dev->poll(rd1, POLLIN, NULL);
    u64 freed_before = pipe_total_freed();

    p9_client_mark_devgone(fx_pd_client());
    short dead = rd1->dev->poll(rd1, POLLIN, NULL);
    u8 got[8] = { 0 };
    long first = dev_read(rd1, got, 8L);
    short drained = rd1->dev->poll(rd1, POLLIN, NULL);
    long eof = (drained & POLLHUP) ? dev_read(rd1, got, 8L) : -999L;
    long refused = dev_write(wr1, frame, 3L);
    u64 freed_by_death = pipe_total_freed() - freed_before;

    p9_client_destroy(fx_pd_client());
    p9_spoor_transport_destroy(&st);
    spoor_clunk(rd1);
    spoor_clunk(wr1);
    spoor_clunk(rd2);
    spoor_clunk(wr2);

    TEST_EXPECT_EQ((long)live, (long)POLLIN,
        "control: while the session lives the server end polls POLLIN, no POLLHUP");
    TEST_EXPECT_EQ((long)dead, (long)(POLLIN | POLLHUP),
        "the death hangs up: POLLHUP, the queued bytes still readable");
    TEST_EXPECT_EQ(first, 3L, "the queued bytes drain");
    TEST_EXPECT_EQ(eof, 0L, "then the server reads EOF");
    TEST_EXPECT_EQ(refused, (long)(-T_E_PIPE), "the dead session's tx refuses a write");
    TEST_EXPECT_EQ(freed_by_death, 0ULL, "nothing was closed: no ring freed");
}

// #96 -- fstat(2) on a pipe must SUCCEED and report S_IFIFO.
//
// Found by the CL-5 build storm: GNU make hands every concurrent job but the
// first the read end of a broken pipe on fd 0, and clang's
// FixupStandardFileDescriptors treats a non-EBADF fstat failure on fd 0/1/2 as
// FATAL -- so `make -j4` had job 1 succeed and its siblings exit 1 with no
// diagnostic at all. devpipe simply had no .stat_native, and
// spoor_stat_native returns -1 when the slot is NULL.
//
// This drives spoor_stat_native -- what SYS_FSTAT comes to on a Dev without stat_landed -- not
// the vtable slot directly, so a future refactor that reintroduces the NULL
// slot fails here.
void test_pipe_fstat_reports_fifo(void) {
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "pipe_create returns 0");

    struct t_stat st;
    // Poison, so a stat_native that returns 0 without filling the struct
    // cannot pass by leaving stale zeroes that happen to look right.
    for (size_t i = 0; i < sizeof(st); i++) ((u8 *)&st)[i] = 0xA5;
    TEST_EXPECT_EQ(spoor_stat_native(rd, &st), 0,
        "fstat on the READ end succeeds (pre-#96 this returned -1)");
    TEST_EXPECT_EQ((long)(st.mode & T_S_IFMT), (long)T_S_IFIFO,
        "read end reports S_IFIFO");
    TEST_EXPECT_EQ((long)(st.mode & 07777u), 0600L,
        "read end reports 0600");
    TEST_EXPECT_EQ((long)st.size, 0L, "pipe reports size 0");
    TEST_EXPECT_EQ((long)st.nlink, 1L, "pipe reports nlink 1");

    struct t_stat st_w;
    for (size_t i = 0; i < sizeof(st_w); i++) ((u8 *)&st_w)[i] = 0xA5;
    TEST_EXPECT_EQ(spoor_stat_native(wr, &st_w), 0,
        "fstat on the WRITE end succeeds");
    TEST_EXPECT_EQ((long)(st_w.mode & T_S_IFMT), (long)T_S_IFIFO,
        "write end reports S_IFIFO");
    // One pipe, one inode: the two ends are the same object.
    TEST_ASSERT(st.qid_path == st_w.qid_path,
        "both ends of ONE pipe share a qid_path");
    TEST_ASSERT(st.qid_path != 0,
        "qid_path is stamped (0 was the historical unset value)");

    // ...but two DIFFERENT pipes must not look like the same file, or any
    // caller doing file-identity comparison silently conflates them.
    struct Spoor *rd2 = NULL, *wr2 = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd2, &wr2), 0, "second pipe_create returns 0");
    struct t_stat st2;
    TEST_EXPECT_EQ(spoor_stat_native(rd2, &st2), 0, "fstat on pipe 2 succeeds");
    TEST_ASSERT(st2.qid_path != st.qid_path,
        "two DISTINCT pipes report distinct qid_paths");

    spoor_clunk(rd2);
    spoor_clunk(wr2);
    spoor_clunk(rd);
    spoor_clunk(wr);
}

// A pipe backs no file mapping (Dev.may_back_mapping unset): a mapping is kept in the
// Image cache with a Spoor reference, which would keep the end, and so its ring,
// past both closes. Measure first, assert last.
void test_pipe_backs_no_mapping(void) {
    u64 freed_before = pipe_total_freed();
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "create");
    TEST_ASSERT(rd != NULL && wr != NULL, "both ends");

    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->territory = territory_alloc();
    spoor_ref(rd); hidx_t fd  = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, rd);
    spoor_ref(rd); hidx_t fdx = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, rd);
    s64 m = 0, mf = 0;
    if (p->territory && fd >= 0 && fdx >= 0) {
        m  = sys_mmap_file_for_proc(p, (u64)fd, PAGE_SIZE, false, 0);
        mf = sys_mmap_fixed_file_for_proc(p, EXEC_USER_BURROW_BASE + 0x200000ull,
                                          (u64)fdx, PAGE_SIZE, (u32)VIV_PROT_READ, 0);
    }
    vma_drain(p);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    spoor_clunk(rd);
    spoor_clunk(wr);
    u64 freed = pipe_total_freed() - freed_before;
    // A broken gate leaves an idle Image entry holding the end; measured above,
    // dropped here so the image suite's empty-cache premise is not its casualty.
    if (m > 0 || mf > 0) (void)image_cache_evict_idle_for_test();

    TEST_ASSERT(fd >= 0 && fdx >= 0, "handle_alloc");
    TEST_EXPECT_EQ(m, -(s64)T_E_NODEV, "a map of a pipe end: ENODEV");
    TEST_EXPECT_EQ(mf, -(s64)T_E_NODEV, "its MAP_FIXED twin: ENODEV");
    TEST_EXPECT_EQ(freed, 1ULL, "no mapping kept the ring past both closes");
}

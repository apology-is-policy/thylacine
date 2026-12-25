// Kernel pipe blocking-mode tests (P5-pipe-blocking).
//
// Exercises the wait/wake protocol per `specs/pipe.tla`. Each test
// composes a boot thread + one consumer thread. The consumer either:
//   - reads from an empty pipe (registers a read poll-hook and sleeps; boot writes
//     or closes the write end to wake it), or
//   - writes to a full pipe (registers a write poll-hook and sleeps; boot reads or
//     closes the read end to wake it).
//
// The consumer runs in a test_dying slot (a thread of a fresh Proc): the test
// starts it, yields until it sleeps in the pipe, does the wake-triggering
// action, waits for its result, and reaps it (pb_reap). A failed test's
// consumer is the runner's sweep's to kill and reap.
//
// Coverage:
//
//   pipe_blocking.write_wakes_sleeping_reader
//     Consumer reads on empty → sleeps. Boot writes 5 bytes → reader
//     wakes + drains.
//
//   pipe_blocking.read_wakes_sleeping_writer
//     Boot fills the buffer. Consumer writes 1 more byte → sleeps.
//     Boot drains some bytes → writer wakes + appends.
//
//   pipe_blocking.close_write_end_wakes_reader_with_eof
//     Consumer reads on empty → sleeps. Boot closes the write end →
//     reader wakes; read returns 0 (EOF).
//
//   pipe_blocking.close_read_end_wakes_writer_with_epipe
//     Boot fills the buffer. Consumer writes 1 more byte → sleeps.
//     Boot closes the read end → writer wakes; write returns -1
//     (EPIPE).
//
//   pipe_blocking.multi_readers_share_one_empty_pipe
//   pipe_blocking.multi_writers_share_one_full_pipe
//     THREE consumers block on the same direction of one pipe -- the shape
//     every EL0 program that forks or dups a pipe end produces (a jobserver,
//     `make -j 2>&1 | tee`, a prefork pool). Under the per-direction Rendez
//     the second sleeper EXTINCTED the kernel ("rendez already has a
//     waiter"); under the poll_list all sleep. Each test proves three things:
//     no second-sleeper extinction, RE-SAMPLE (one edge wakes all, one
//     consumes, the rest re-sample and sleep again), and WAKE-ALL (a close
//     edge with TWO still asleep releases both -- a wake-one bug strands one).

#include "test.h"

#include <thylacine/dev.h>
#include <thylacine/errno.h>
#include <thylacine/pipe.h>
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/spoor.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

// =============================================================================
// Per-test shared state. All tests run on the single boot CPU
// (single-CPU at v1.0); per-test re-init at entry prevents cross-test
// contamination.
// =============================================================================

static struct Spoor *g_rd;
static struct Spoor *g_wr;
static volatile long g_consumer_result;
// Where consumer k reads to: it may still run when its test has returned.
static u8 *consumer_buf(unsigned k) {
    static void *slot[3];
    return test_fixture(&slot[k], PIPE_BUF_SIZE);
}

// The consumers run in test_dying slots: each in a fresh Proc, so a kill ends one
// asleep in the pipe (the wait returns on death, #811), and the runner's sweep
// ends and reaps one a failed test left. This suite claims them, and its release
// closes the ends that test left open (test_pipe_blocking_release).
static struct test_dying g_pb_slot[3];

// Once done is seen the consumer's fn has returned and uses no end, so the
// caller may close them; false (and the slot left to the sweep) otherwise.
static bool pb_reap(u32 i) {
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_pb_slot[i]));
    if (!test_dying_done(&g_pb_slot[i])) {
        test_fail("a pipe consumer never returned: its ends stay open");
        return false;
    }
    test_dying_reap(&g_pb_slot[i]);
    return true;
}

static void pb_close(struct Spoor **end) {
    if (*end) spoor_clunk(*end);
    *end = NULL;
}

static long dev_write(struct Spoor *c, const void *buf, long n) {
    return c->dev->write(c, buf, n, 0);
}

static long dev_read(struct Spoor *c, void *buf, long n) {
    return c->dev->read(c, buf, n, 0);
}

// =============================================================================
// Consumer entries. Each: do one blocking op; publish the result (RELEASE, after
// the buffer it describes); return, and the slot's entry parks it terminally.
// The waiters acquire-load the result.
// =============================================================================

static void consumer_read_entry(void *arg) {
    (void)arg;
    long r = dev_read(g_rd, consumer_buf(0), (long)PIPE_BUF_SIZE);
    __atomic_store_n(&g_consumer_result, r, __ATOMIC_RELEASE);
}

static void consumer_write_one_byte_entry(void *arg) {
    (void)arg;
    static const u8 byte = 0x42;
    long r = dev_write(g_wr, &byte, 1L);
    __atomic_store_n(&g_consumer_result, r, __ATOMIC_RELEASE);
}

// The SECOND consumer of the two-waiter tests: its own result slot + buffer,
// so the test can tell which of the two waiters an edge released.
static volatile long g_consumer2_result;

static void consumer2_read_entry(void *arg) {
    (void)arg;
    long r = dev_read(g_rd, consumer_buf(1), (long)PIPE_BUF_SIZE);
    __atomic_store_n(&g_consumer2_result, r, __ATOMIC_RELEASE);
}

static void consumer2_write_one_byte_entry(void *arg) {
    (void)arg;
    static const u8 byte = 0x43;
    long r = dev_write(g_wr, &byte, 1L);
    __atomic_store_n(&g_consumer2_result, r, __ATOMIC_RELEASE);
}

// A third consumer, so a single edge can be shown to release MORE THAN ONE
// blocked waiter (the wake-ALL property specs/pipe.tla now pins) AND a woken
// waiter can be shown to re-sample and re-sleep when a peer took the bytes.
static volatile long g_consumer3_result;

static void consumer3_read_entry(void *arg) {
    (void)arg;
    long r = dev_read(g_rd, consumer_buf(2), (long)PIPE_BUF_SIZE);
    __atomic_store_n(&g_consumer3_result, r, __ATOMIC_RELEASE);
}

static void consumer3_write_one_byte_entry(void *arg) {
    (void)arg;
    static const u8 byte = 0x44;
    long r = dev_write(g_wr, &byte, 1L);
    __atomic_store_n(&g_consumer3_result, r, __ATOMIC_RELEASE);
}

// =============================================================================
// Tests.
// =============================================================================

void test_pipe_blocking_write_wakes_sleeping_reader(void) {
    g_rd = NULL;
    g_wr = NULL;
    g_consumer_result = -999;
    TEST_EXPECT_EQ(pipe_create(&g_rd, &g_wr), 0, "create");

    TEST_ASSERT(test_dying_start(&g_pb_slot[0], consumer_read_entry, NULL, /*dead_now=*/false),
                "start the consumer");
    // Yield to consumer. It enters dev_read; pipe is empty, !write_eof
    // → registers a read poll-hook and sleeps. Scheduler picks boot again; we resume.
    TEST_YIELD_UNTIL(test_dying_parked(&g_pb_slot[0]));
    TEST_ASSERT(test_dying_parked(&g_pb_slot[0]),
        "consumer should be SLEEPING after reaching dev_read on empty");

    // Boot side: write 5 bytes. devpipe_write appends + wakes
    // the poll_list. Consumer transitions to RUNNABLE.
    const u8 payload[] = { 0x11, 0x22, 0x33, 0x44, 0x55 };
    TEST_EXPECT_EQ(dev_write(g_wr, payload, (long)sizeof(payload)),
                   (long)sizeof(payload),
        "boot writes payload");
    TEST_ASSERT(!test_dying_parked(&g_pb_slot[0]),
        "consumer left the rendez after write");

    // Yield. Consumer resumes inside sleep's loop; the ring readable
    // (count > 0); sleep returns; loop re-takes lock; drains; wakes
    // (no waiting writer — no-op); returns. Consumer sets
    // g_consumer_result + sched()s back.
    TEST_YIELD_UNTIL(__atomic_load_n(&g_consumer_result, __ATOMIC_ACQUIRE) != -999);
    TEST_EXPECT_EQ(g_consumer_result, (long)sizeof(payload),
        "consumer drained payload-length bytes");
    for (size_t i = 0; i < sizeof(payload); i++) {
        TEST_ASSERT(consumer_buf(0)[i] == payload[i],
            "consumer's bytes match what boot wrote");
    }

    // Reap the consumer: once its fn returned, the ends may close.
    if (!pb_reap(0)) return;
    pb_close(&g_rd);
    pb_close(&g_wr);
}

void test_pipe_blocking_read_wakes_sleeping_writer(void) {
    g_rd = NULL;
    g_wr = NULL;
    g_consumer_result = -999;
    TEST_EXPECT_EQ(pipe_create(&g_rd, &g_wr), 0, "create");

    // Boot fills the buffer completely so consumer's write blocks.
    u8 *fill = test_scratch(PIPE_BUF_SIZE);
    if (!fill) return;
    for (size_t i = 0; i < PIPE_BUF_SIZE; i++) fill[i] = (u8)(i & 0xff);
    TEST_EXPECT_EQ(dev_write(g_wr, fill, (long)PIPE_BUF_SIZE),
                   (long)PIPE_BUF_SIZE,
        "boot fills the buffer");

    TEST_ASSERT(test_dying_start(&g_pb_slot[0], consumer_write_one_byte_entry, NULL, /*dead_now=*/false),
                "start the consumer");
    TEST_YIELD_UNTIL(test_dying_parked(&g_pb_slot[0]));
    TEST_ASSERT(test_dying_parked(&g_pb_slot[0]),
        "consumer should be SLEEPING after reaching dev_write on full");

    // Boot drains 10 bytes — makes space — walks the poll_list.
    u8 drain[10];
    TEST_EXPECT_EQ(dev_read(g_rd, drain, 10L), 10L, "boot drains 10 bytes");
    TEST_ASSERT(!test_dying_parked(&g_pb_slot[0]),
        "consumer left the rendez after read");

    TEST_YIELD_UNTIL(__atomic_load_n(&g_consumer_result, __ATOMIC_ACQUIRE) != -999);
    TEST_EXPECT_EQ(g_consumer_result, 1L,
        "consumer wrote 1 byte after wake");

    if (!pb_reap(0)) return;
    pb_close(&g_rd);
    pb_close(&g_wr);
}

void test_pipe_blocking_close_write_end_wakes_reader_with_eof(void) {
    g_rd = NULL;
    g_wr = NULL;
    g_consumer_result = -999;
    TEST_EXPECT_EQ(pipe_create(&g_rd, &g_wr), 0, "create");

    TEST_ASSERT(test_dying_start(&g_pb_slot[0], consumer_read_entry, NULL, /*dead_now=*/false),
                "start the consumer");
    TEST_YIELD_UNTIL(test_dying_parked(&g_pb_slot[0]));
    TEST_ASSERT(test_dying_parked(&g_pb_slot[0]),
        "consumer SLEEPING on empty read");

    // Boot closes the write end. devpipe_close sets write_eof + wakes
    // the poll_list. Consumer wakes; sees write_eof; returns 0 (EOF).
    pb_close(&g_wr);
    TEST_ASSERT(!test_dying_parked(&g_pb_slot[0]),
        "consumer left the rendez after close");

    TEST_YIELD_UNTIL(__atomic_load_n(&g_consumer_result, __ATOMIC_ACQUIRE) != -999);
    TEST_EXPECT_EQ(g_consumer_result, 0L,
        "consumer read returns 0 (EOF) after write end closed");

    if (!pb_reap(0)) return;
    pb_close(&g_rd);
}

void test_pipe_blocking_close_read_end_wakes_writer_with_epipe(void) {
    g_rd = NULL;
    g_wr = NULL;
    g_consumer_result = -999;
    TEST_EXPECT_EQ(pipe_create(&g_rd, &g_wr), 0, "create");

    // Boot fills the buffer so consumer's write blocks.
    u8 *fill = test_scratch(PIPE_BUF_SIZE);
    if (!fill) return;
    for (size_t i = 0; i < PIPE_BUF_SIZE; i++) fill[i] = (u8)(i & 0xff);
    TEST_EXPECT_EQ(dev_write(g_wr, fill, (long)PIPE_BUF_SIZE),
                   (long)PIPE_BUF_SIZE,
        "boot fills the buffer");

    TEST_ASSERT(test_dying_start(&g_pb_slot[0], consumer_write_one_byte_entry, NULL, /*dead_now=*/false),
                "start the consumer");
    TEST_YIELD_UNTIL(test_dying_parked(&g_pb_slot[0]));
    TEST_ASSERT(test_dying_parked(&g_pb_slot[0]),
        "consumer SLEEPING on full write");

    // Boot closes the read end. devpipe_close sets read_eof + wakes
    // the poll_list. Consumer wakes; sees read_eof; returns -T_E_PIPE.
    pb_close(&g_rd);
    TEST_ASSERT(!test_dying_parked(&g_pb_slot[0]),
        "consumer left the rendez after close");

    TEST_YIELD_UNTIL(__atomic_load_n(&g_consumer_result, __ATOMIC_ACQUIRE) != -999);
    // #100 (ER-3): the value matters -- this is the BLOCKED writer's arm, so
    // it proves the errno survives the wake path too, not just the immediate
    // read_eof reject the non-blocking sibling covers. The wait is BOUNDED
    // (#134) rather than a bare sched(): a lost wake must fail this test, not
    // hang the suite.
    TEST_EXPECT_EQ(g_consumer_result, (long)(-T_E_PIPE),
        "consumer write returns -T_E_PIPE after read end closed");

    if (!pb_reap(0)) return;
    pb_close(&g_wr);
}

// The hangup (ARCH 21.10) wakes what the close of the write end wakes: a reader
// blocked on the empty ring returns EOF, and a writer blocked on the full ring
// is refused, because a hung-up write end takes no more bytes. Each is observed
// before anything is closed; a sleeper the hangup failed to wake is then
// released by a close's own wake, on the end the sleeper is not using, so a
// RED run frees nothing under it.
void test_pipe_blocking_hangup_wakes_reader_with_eof(void) {
    g_rd = NULL;
    g_wr = NULL;
    g_consumer_result = -999;
    TEST_EXPECT_EQ(pipe_create(&g_rd, &g_wr), 0, "create");

    TEST_ASSERT(test_dying_start(&g_pb_slot[0], consumer_read_entry, NULL, /*dead_now=*/false),
                "start the consumer");
    TEST_YIELD_UNTIL(test_dying_parked(&g_pb_slot[0]));

    bool hung = pipe_hangup_write(g_wr);
    bool woke = !test_dying_parked(&g_pb_slot[0]);
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_consumer_result, __ATOMIC_ACQUIRE) != -999);
    long rc = __atomic_load_n(&g_consumer_result, __ATOMIC_ACQUIRE);
    pb_close(&g_wr);
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_consumer_result, __ATOMIC_ACQUIRE) != -999);
    if (!pb_reap(0)) return;
    pb_close(&g_rd);

    TEST_ASSERT(hung, "the write end hung up");
    TEST_ASSERT(woke, "the hangup woke the reader blocked on the empty ring");
    TEST_EXPECT_EQ(rc, 0L, "the woken reader reads EOF");
}

void test_pipe_blocking_hangup_wakes_writer_with_epipe(void) {
    g_rd = NULL;
    g_wr = NULL;
    g_consumer_result = -999;
    TEST_EXPECT_EQ(pipe_create(&g_rd, &g_wr), 0, "create");

    u8 *fill = test_scratch(PIPE_BUF_SIZE);
    if (!fill) return;
    TEST_EXPECT_EQ(dev_write(g_wr, fill, (long)PIPE_BUF_SIZE), (long)PIPE_BUF_SIZE,
        "fill the ring");
    TEST_ASSERT(test_dying_start(&g_pb_slot[0], consumer_write_one_byte_entry, NULL, /*dead_now=*/false),
                "start the consumer");
    TEST_YIELD_UNTIL(test_dying_parked(&g_pb_slot[0]));

    bool hung = pipe_hangup_write(g_wr);
    bool woke = !test_dying_parked(&g_pb_slot[0]);
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_consumer_result, __ATOMIC_ACQUIRE) != -999);
    long rc = __atomic_load_n(&g_consumer_result, __ATOMIC_ACQUIRE);
    pb_close(&g_rd);
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_consumer_result, __ATOMIC_ACQUIRE) != -999);
    if (!pb_reap(0)) return;
    pb_close(&g_wr);

    TEST_ASSERT(hung, "the write end hung up");
    TEST_ASSERT(woke, "the hangup woke the writer blocked on the full ring");
    TEST_EXPECT_EQ(rc, (long)(-T_E_PIPE),
        "the woken writer is refused: no byte follows EOF");
}

// THREE readers blocked on one empty pipe -- the fork/dup/thread-shared
// endpoint shape. Proves three properties in one run:
//   * NO SECOND-SLEEPER EXTINCTION: all three reach SLEEPING. On the retired
//     per-direction Rendez the second sleep() extincted the kernel.
//   * RE-SAMPLE: a 2-byte write wakes every hook; exactly ONE reader drains it,
//     the other two find the ring empty again and sleep again (the re-loop).
//   * WAKE-ALL: closing the write end is ONE edge with TWO readers still
//     asleep, and the EOF-return path takes no further wake, so nothing
//     cascades -- both must return 0. A wake-ONE bug (poll_waiter_list_wake
//     breaking after the head) releases one and strands the other at EOF
//     forever; specs/pipe.tla's pipe_buggy_wake_one_reader.cfg is the model
//     twin. (The write phase alone cannot witness wake-all: a woken reader's
//     drain re-walks the list, so under wake-one the drain re-wakes the next,
//     and the bug hides behind the cascade. Only the no-cascade EOF edge with
//     two waiters distinguishes it.)
void test_pipe_blocking_multi_readers_share_one_empty_pipe(void) {
    g_rd = NULL;
    g_wr = NULL;
    g_consumer_result  = -999;
    g_consumer2_result = -999;
    g_consumer3_result = -999;
    TEST_EXPECT_EQ(pipe_create(&g_rd, &g_wr), 0, "create");

    volatile long *rs[3] = { &g_consumer_result, &g_consumer2_result, &g_consumer3_result };
    void (*fn[3])(void *) = { consumer_read_entry, consumer2_read_entry, consumer3_read_entry };
    for (int i = 0; i < 3; i++) {
        TEST_ASSERT(test_dying_start(&g_pb_slot[i], fn[i], NULL, /*dead_now=*/false),
                    "start a consumer");
        TEST_YIELD_UNTIL(test_dying_parked(&g_pb_slot[i]));   // the 2nd/3rd sleeper
    }
    TEST_ASSERT(test_dying_parked(&g_pb_slot[0]) && test_dying_parked(&g_pb_slot[1])
                && test_dying_parked(&g_pb_slot[2]),
        "all three readers SLEEPING on one empty pipe (no second-sleeper extinction)");

    // ONE 2-byte edge: exactly one reader drains it, two re-sample + re-sleep.
    const u8 payload[] = { 0xa1, 0xb2 };
    TEST_EXPECT_EQ(dev_write(g_wr, payload, 2L), 2L, "boot writes 2 bytes");
    TEST_YIELD_UNTIL(__atomic_load_n(rs[0], __ATOMIC_ACQUIRE) != -999 || __atomic_load_n(rs[1], __ATOMIC_ACQUIRE) != -999 || __atomic_load_n(rs[2], __ATOMIC_ACQUIRE) != -999);
    // Let the two that did not win settle back to SLEEPING.
    for (int i = 0; i < 3; i++)
        if (__atomic_load_n(rs[i], __ATOMIC_ACQUIRE) == -999) TEST_YIELD_UNTIL(test_dying_parked(&g_pb_slot[i]));
    int drained_idx = -1, asleep = 0, got_count = 0;
    for (int i = 0; i < 3; i++) {
        if (__atomic_load_n(rs[i], __ATOMIC_ACQUIRE) != -999) { drained_idx = i; got_count++; }
        else if (test_dying_parked(&g_pb_slot[i])) asleep++;
    }
    long drained_val = (drained_idx >= 0) ? *rs[drained_idx] : -1;

    // The wake-all edge: close with TWO readers still asleep -> both get EOF.
    pb_close(&g_wr);
    for (int i = 0; i < 3; i++)
        if (i != drained_idx) TEST_YIELD_UNTIL(__atomic_load_n(rs[i], __ATOMIC_ACQUIRE) != -999);
    int eof_count = 0;
    for (int i = 0; i < 3; i++)
        if (i != drained_idx && *rs[i] == 0) eof_count++;

    bool joined = true;
    for (int i = 0; i < 3; i++)
        if (!pb_reap((u32)i)) joined = false;
    if (!joined) return;
    pb_close(&g_rd);

    TEST_EXPECT_EQ(got_count, 1, "exactly one reader drained the write");
    TEST_EXPECT_EQ(drained_val, 2L, "...and it got both bytes");
    TEST_EXPECT_EQ(asleep, 2, "RE-SAMPLE: the other two woke, found nothing, and re-slept");
    TEST_EXPECT_EQ(eof_count, 2,
        "WAKE-ALL: one close edge released BOTH remaining readers with EOF "
        "(a wake-one bug strands one at EOF forever)");
}

// THREE writers blocked on one full pipe -- the `make -j | tee` shape. The
// writer twin of the reader test: no second-sleeper extinction (all three
// SLEEPING on full), re-sample (a 1-byte drain wakes all; one appends, two
// re-sample full + re-sleep), and wake-all (closing the READ end is one edge
// with two writers still asleep -> both return -T_E_PIPE; a wake-one bug
// strands one on the full ring forever).
void test_pipe_blocking_multi_writers_share_one_full_pipe(void) {
    g_rd = NULL;
    g_wr = NULL;
    g_consumer_result  = -999;
    g_consumer2_result = -999;
    g_consumer3_result = -999;
    TEST_EXPECT_EQ(pipe_create(&g_rd, &g_wr), 0, "create");

    u8 *fill = test_scratch(PIPE_BUF_SIZE);
    if (!fill) return;
    for (size_t i = 0; i < PIPE_BUF_SIZE; i++) fill[i] = (u8)(i & 0xff);
    TEST_EXPECT_EQ(dev_write(g_wr, fill, (long)PIPE_BUF_SIZE),
                   (long)PIPE_BUF_SIZE, "boot fills the buffer");

    volatile long *rs[3] = { &g_consumer_result, &g_consumer2_result, &g_consumer3_result };
    void (*fn[3])(void *) = { consumer_write_one_byte_entry, consumer2_write_one_byte_entry, consumer3_write_one_byte_entry };
    for (int i = 0; i < 3; i++) {
        TEST_ASSERT(test_dying_start(&g_pb_slot[i], fn[i], NULL, /*dead_now=*/false),
                    "start a consumer");
        TEST_YIELD_UNTIL(test_dying_parked(&g_pb_slot[i]));
    }
    TEST_ASSERT(test_dying_parked(&g_pb_slot[0]) && test_dying_parked(&g_pb_slot[1])
                && test_dying_parked(&g_pb_slot[2]),
        "all three writers SLEEPING on one full pipe (no second-sleeper extinction)");

    // ONE 1-byte drain: exactly one writer appends, two re-sample full + re-sleep.
    u8 one_drain[1];
    TEST_EXPECT_EQ(dev_read(g_rd, one_drain, 1L), 1L, "boot drains 1 byte");
    TEST_YIELD_UNTIL(__atomic_load_n(rs[0], __ATOMIC_ACQUIRE) != -999 || __atomic_load_n(rs[1], __ATOMIC_ACQUIRE) != -999 || __atomic_load_n(rs[2], __ATOMIC_ACQUIRE) != -999);
    for (int i = 0; i < 3; i++)
        if (__atomic_load_n(rs[i], __ATOMIC_ACQUIRE) == -999) TEST_YIELD_UNTIL(test_dying_parked(&g_pb_slot[i]));
    int wrote_idx = -1, asleep = 0, wrote_count = 0;
    for (int i = 0; i < 3; i++) {
        if (__atomic_load_n(rs[i], __ATOMIC_ACQUIRE) != -999) { wrote_idx = i; wrote_count++; }
        else if (test_dying_parked(&g_pb_slot[i])) asleep++;
    }
    long wrote_val = (wrote_idx >= 0) ? *rs[wrote_idx] : -1;

    // The wake-all edge: close the READ end with TWO writers still asleep ->
    // both return -T_E_PIPE.
    pb_close(&g_rd);
    for (int i = 0; i < 3; i++)
        if (i != wrote_idx) TEST_YIELD_UNTIL(__atomic_load_n(rs[i], __ATOMIC_ACQUIRE) != -999);
    int epipe_count = 0;
    for (int i = 0; i < 3; i++)
        if (i != wrote_idx && *rs[i] == (long)(-T_E_PIPE)) epipe_count++;

    bool joined = true;
    for (int i = 0; i < 3; i++)
        if (!pb_reap((u32)i)) joined = false;
    if (!joined) return;
    pb_close(&g_wr);

    TEST_EXPECT_EQ(wrote_count, 1, "exactly one writer appended after the drain");
    TEST_EXPECT_EQ(wrote_val, 1L, "...and it wrote its byte");
    TEST_EXPECT_EQ(asleep, 2, "RE-SAMPLE: the other two woke, found the ring full, and re-slept");
    TEST_EXPECT_EQ(epipe_count, 2,
        "WAKE-ALL: one close edge released BOTH remaining writers with EPIPE "
        "(a wake-one bug strands one on the full ring forever)");
}

// The runner's: the sweep's claim on this suite's slots, its second ender, and
// the release after it. By the release every claimed slot is reaped, so nothing
// reads the ends it closes.
bool test_pipe_blocking_owns_thread(const struct test_dying *d) {
    for (u32 i = 0; i < sizeof(g_pb_slot) / sizeof(g_pb_slot[0]); i++)
        if (d == &g_pb_slot[i]) return true;
    return false;
}

// A consumer its kill did not end: the hangup wakes a reader with EOF and
// refuses a writer (pipe_blocking.hangup_wakes_*).
void test_pipe_blocking_end_waits(const struct test_dying *d) {
    (void)d;
    if (g_wr) (void)pipe_hangup_write(g_wr);
}

bool test_pipe_blocking_release(void) {
    bool left = g_rd || g_wr;
    pb_close(&g_rd);
    pb_close(&g_wr);
    return left;
}

// =============================================================================
// signal(7)'s list (ARCH 8.8.3). A pipe's read and write are waits a listed
// Linux call reaches: a caught interrupt ends a Linux caller's blocked read or
// write with -T_E_INTR, nothing moved. A native caller's wait rides it out and
// ends on the data (natives never caught-unwind). The 9P byte-pipe transport
// receives through the same wait, so an elected reader's receive opts in only
// where its client opted that receive in -- srvconn's rule (recv_caught_ok).
// =============================================================================

static long caught_pipe_read(void *arg) {
    (void)arg;
    return dev_read(g_rd, consumer_buf(0), (long)PIPE_BUF_SIZE);
}

static void caught_pipe_feed(void *arg) {
    (void)arg;
    static const u8 byte = 0x5a;
    (void)dev_write(g_wr, &byte, 1L);
}

void test_pipe_blocking_caught_note_ends_read(void) {
    g_rd = NULL;
    g_wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&g_rd, &g_wr), 0, "create");
    struct Proc *lin = test_caught_proc(true);
    struct test_caught_leg leg = test_caught_run(lin, caught_pipe_read, NULL,
                                                 caught_pipe_feed, NULL, false);
    struct Proc *nat = test_caught_proc(false);
    struct test_caught_leg ctl = test_caught_run(nat, caught_pipe_read, NULL,
                                                 caught_pipe_feed, NULL, false);
    test_caught_proc_free(lin, &leg);
    test_caught_proc_free(nat, &ctl);
    if (!leg.stranded && !ctl.stranded) {
        pb_close(&g_rd);
        pb_close(&g_wr);
    } else {
        g_rd = g_wr = NULL;     // leaked: a stranded leg may still use them
    }

    TEST_ASSERT(lin != NULL && nat != NULL, "the Linux and the native Proc");
    TEST_ASSERT(leg.parked && leg.posted && leg.joined,
        "the Linux reader blocked on the empty pipe, the note posted, the read returned");
    TEST_ASSERT(leg.on_post,
        "a caught note ends a Linux read blocked on an empty pipe (ARCH 8.8.3)");
    TEST_EXPECT_EQ(leg.rc, -(long)T_E_INTR, "EINTR, not the byte the release fed");
    TEST_ASSERT(ctl.parked && ctl.posted && ctl.joined,
        "control: the native reader blocked, the note posted, the read returned");
    TEST_ASSERT(ctl.rode_out, "control: woken with the note pending, the native reader slept again");
    TEST_EXPECT_EQ(ctl.rc, 1L, "control: the native read ends on the fed byte");
}

static long caught_pipe_write(void *arg) {
    (void)arg;
    static const u8 byte = 0x5b;
    return dev_write(g_wr, &byte, 1L);
}

static void caught_pipe_take_one(void *arg) {
    (void)arg;
    u8 b;
    (void)dev_read(g_rd, &b, 1L);
}

void test_pipe_blocking_caught_note_ends_write(void) {
    g_rd = NULL;
    g_wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&g_rd, &g_wr), 0, "create");
    for (u32 i = 0; i < PIPE_BUF_SIZE; i++) consumer_buf(0)[i] = 0x11;
    long filled = dev_write(g_wr, consumer_buf(0), (long)PIPE_BUF_SIZE);
    struct Proc *lin = test_caught_proc(true);
    struct test_caught_leg leg =
        test_caught_run(filled == (long)PIPE_BUF_SIZE ? lin : NULL, caught_pipe_write,
                        NULL, caught_pipe_take_one, NULL, false);
    // The ring after the call: a write the note ended moved nothing.
    long held = leg.stranded ? -1L
                             : dev_read(g_rd, consumer_buf(0), (long)PIPE_BUF_SIZE);
    u8 last = held > 0 ? consumer_buf(0)[held - 1] : 0;
    test_caught_proc_free(lin, &leg);
    if (!leg.stranded) {
        pb_close(&g_rd);
        pb_close(&g_wr);
    } else {
        g_rd = g_wr = NULL;     // leaked: a stranded leg may still use them
    }

    TEST_ASSERT(lin != NULL, "the Linux Proc");
    TEST_EXPECT_EQ(filled, (long)PIPE_BUF_SIZE, "the pipe filled");
    TEST_ASSERT(leg.parked && leg.posted && leg.joined,
        "the Linux writer blocked on the full pipe, the note posted, the write returned");
    TEST_ASSERT(leg.on_post,
        "a caught note ends a Linux write blocked on a full pipe (ARCH 8.8.3)");
    TEST_EXPECT_EQ(leg.rc, -(long)T_E_INTR, "EINTR: the write moved nothing");
    TEST_EXPECT_EQ(held, (long)PIPE_BUF_SIZE, "the ring still holds the fill");
    TEST_EXPECT_EQ((long)last, 0x11L, "and only the fill: the interrupted byte never landed");
}

// An elected 9P reader at a frame boundary, receiving from the byte-pipe
// transport's rx pipe: reader_recv_frame's flags, with recv_caught_ok as the
// client opted the receive in (client_wait's election: true; a send-path pump:
// false, where an unwind drains nothing and the send retry would spin).
struct caught_recv {
    bool caught_ok;
    bool note_unwound;
};

static long caught_pipe_recv(void *arg) {
    struct caught_recv *cr = (struct caught_recv *)arg;
    struct Thread *t = current_thread();
    t->stop_no_park   = true;
    t->stop_unwinds   = true;
    t->note_unwound   = false;
    t->recv_caught_ok = cr->caught_ok;
    long r = dev_read(g_rd, consumer_buf(0), 1L);
    cr->note_unwound  = t->note_unwound;
    t->stop_no_park   = false;
    t->stop_unwinds   = false;
    t->note_unwound   = false;
    t->recv_caught_ok = false;
    return r;
}

void test_pipe_blocking_caught_note_scoped_to_reader_recv(void) {
    g_rd = NULL;
    g_wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&g_rd, &g_wr), 0, "create");
    struct caught_recv pump = { false, false };
    struct caught_recv elect = { true, false };
    struct Proc *p1 = test_caught_proc(true);
    struct test_caught_leg a = test_caught_run(p1, caught_pipe_recv, NULL,
                                               caught_pipe_feed, &pump, false);
    struct Proc *p2 = test_caught_proc(true);
    struct test_caught_leg b = test_caught_run(p2, caught_pipe_recv, NULL,
                                               caught_pipe_feed, &elect, false);
    test_caught_proc_free(p1, &a);
    test_caught_proc_free(p2, &b);
    if (!a.stranded && !b.stranded) {
        pb_close(&g_rd);
        pb_close(&g_wr);
    } else {
        g_rd = g_wr = NULL;     // leaked: a stranded leg may still use them
    }

    TEST_ASSERT(p1 != NULL && p2 != NULL, "the two Linux Procs");
    TEST_ASSERT(a.parked && a.posted && a.joined,
        "pump: the receive blocked, the note posted, the receive returned");
    TEST_ASSERT(a.rode_out && !a.on_post,
        "a receive its client did not opt in rides the note out");
    TEST_EXPECT_EQ(a.rc, 1L, "...and ends on the frame's byte");
    TEST_ASSERT(!pump.note_unwound, "...with no note_unwound for the classifier");
    TEST_ASSERT(b.parked && b.posted && b.joined,
        "election: the receive blocked, the note posted, the receive returned");
    TEST_ASSERT(b.on_post, "a receive its client opted in unwinds for the note");
    TEST_EXPECT_EQ(b.rc, -(long)T_E_INTR, "EINTR from the transport's read");
    TEST_ASSERT(elect.note_unwound,
        "note_unwound is set, so client_wait hands the reader role off");
}

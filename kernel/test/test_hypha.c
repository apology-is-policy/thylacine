// The hypha (kernel/hypha.c; ARCH 18.6; docs/BROWSER-IPC-DESIGN.md section 4):
// message boundaries, the bounded queue and its refusals, both ends of its life,
// the wakes of specs/hypha.tla, and the system call. With them, the rule that the
// syscall layer never shortens or splits a message (dev.h whole_messages), driven
// through the real dispatch from a child with user memory of its own.
//
// A thread that blocks runs in a test_dying slot, as test_pipe_blocking.c's do:
// the runner's sweep ends one that a failed test left, and test_hypha_release
// then closes the ends.

#include "test.h"

#include <thylacine/dev.h>
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/hypha.h>
#include <thylacine/image.h>
#include <thylacine/notes.h>
#include <thylacine/pipe.h>
#include <thylacine/poll.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>
#include <thylacine/territory.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vivarium.h>

#include "../../arch/arm64/exception.h"
#include "../../arch/arm64/uaccess.h"
#include "../../arch/arm64/uart.h"
#include "../../mm/phys.h"

#define KIB 1024u

static struct Spoor *g_end[2];

// What a test sends and what it read. Kept for the life of the kernel, off its image.
struct hy_buf {
    u8 out[HYPHA_MSG_MAX + 1];
    u8 in[HYPHA_MSG_MAX + 1];
};
static struct hy_buf *hy_buf(void) {
    static void *slot;
    return test_fixture(&slot, sizeof(struct hy_buf));
}

// Calls on an end wait only where a test says so: a mistake is an answer then, not a hang.
static bool g_waits[2];

static long hy_send(int end, const void *buf, u32 n) {
    bool wait = __atomic_load_n(&g_waits[end], __ATOMIC_RELAXED);
    return (wait ? devhypha.write : devhypha.write_now)(g_end[end], buf, (long)n, 0);
}
static long hy_recv(int end, void *buf, u32 n) {
    bool wait = __atomic_load_n(&g_waits[end], __ATOMIC_RELAXED);
    return (wait ? devhypha.read : devhypha.read_now)(g_end[end], buf, (long)n, 0);
}
static void hy_waits(int end, bool on) {
    __atomic_store_n(&g_waits[end], on, __ATOMIC_RELAXED);
}
static void hy_close(int end) {
    if (g_end[end]) spoor_clunk(g_end[end]);
    g_end[end] = NULL;
}
static short hy_poll(int end) {
    return devhypha.poll(g_end[end], POLLIN | POLLOUT, NULL);
}
static u64 hy_first(int end) {
    struct t_stat st;
    return devhypha.stat_native(g_end[end], &st) == 0 ? st.size : ~0ull;
}

// Byte i of the message `seed`. Neighbouring messages differ at every offset.
static u8 hy_byte(u32 seed, u32 i) {
    return (u8)(seed * 37u + i * 11u + (i >> 8));
}
static void hy_fill(u8 *b, u32 seed, u32 n) {
    for (u32 i = 0; i < n; i++) b[i] = hy_byte(seed, i);
}
static bool hy_same(const u8 *b, u32 seed, u32 from, u32 n) {
    for (u32 i = 0; i < n; i++)
        if (b[i] != hy_byte(seed, from + i)) return false;
    return true;
}

static bool hy_make(u64 queue) {
    g_end[0] = g_end[1] = NULL;
    hy_waits(0, false);
    hy_waits(1, false);
    return hypha_create(queue, true, &g_end[0], &g_end[1]) == 0;
}

// =============================================================================
// Messages.
// =============================================================================

void test_hypha_keeps_message_boundaries(void) {
    TEST_ASSERT(hy_make(0), "create");
    static const u32 len[3] = { 5, 300, 1 };
    for (u32 way = 0; way < 2; way++) {
        int tx = (int)way, rx = 1 - (int)way;
        for (u32 m = 0; m < 3; m++) {
            hy_fill(hy_buf()->out, m + 1, len[m]);
            TEST_EXPECT_EQ(hy_send(tx, hy_buf()->out, len[m]), (long)len[m], "a write sends the whole message");
        }
        for (u32 m = 0; m < 3; m++) {
            long n = hy_recv(rx, hy_buf()->in, sizeof(hy_buf()->in));
            TEST_EXPECT_EQ(n, (long)len[m], "a read with room to spare returns one message, not two");
            TEST_ASSERT(hy_same(hy_buf()->in, m + 1, 0, len[m]), "with the bytes that were sent, in order");
        }
        TEST_EXPECT_EQ(hy_recv(rx, hy_buf()->in, 1), (long)-T_E_AGAIN, "and then the queue is empty");
    }
    hy_close(0);
    hy_close(1);
}

void test_hypha_short_read_leaves_the_rest(void) {
    TEST_ASSERT(hy_make(0), "create");
    hy_fill(hy_buf()->out, 1, 100);
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 100), 100L, "send 100");
    hy_fill(hy_buf()->out, 2, 7);
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 7), 7L, "send 7");

    TEST_EXPECT_EQ(hy_first(1), (u64)100, "fstat reports the first message's length");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 30), 30L, "a small buffer takes its fill");
    TEST_ASSERT(hy_same(hy_buf()->in, 1, 0, 30), "the first 30 bytes");
    TEST_EXPECT_EQ(hy_first(1), (u64)70, "fstat reports what is left of it");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 90), 70L, "the next read ends where the message ends");
    TEST_ASSERT(hy_same(hy_buf()->in, 1, 30, 70), "the rest, nothing cut off");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 90), 7L, "and only then the next message");
    TEST_ASSERT(hy_same(hy_buf()->in, 2, 0, 7), "whole");
    TEST_EXPECT_EQ(hy_first(1), (u64)0, "an empty queue has no first message");
    TEST_EXPECT_EQ(hy_first(0), (u64)0, "and the other direction never had one");
    hy_close(0);
    hy_close(1);
}

void test_hypha_empty_message_is_not_sent(void) {
    TEST_ASSERT(hy_make(0), "create");
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 0), 0L, "an empty write answers 0");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 8), (long)-T_E_AGAIN,
                   "and sends nothing: a read of 0 bytes means the end, and only that");
    TEST_EXPECT_EQ((int)(hy_poll(1) & POLLIN), 0, "nor is there anything to read");
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 1), 1L, "control: one byte");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 0), 0L, "a read that asks for nothing takes nothing");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 8), 1L, "control: is a message");
    hy_close(0);
    hy_close(1);
}

// A message of 505 bytes takes 509 of the ring with its length in front. That is
// odd and the ring is 4096, so of any 4096 messages in a row one starts at every
// offset, and each split of the length and of the bytes happens.
void test_hypha_ring_wraps_anywhere(void) {
    TEST_ASSERT(hy_make(HYPHA_QUEUE_MIN), "create the smallest");
    const u32 rounds = HYPHA_QUEUE_MIN + 3, n = 505;
    u32 bad = 0, sent = 0, taken = 0;
    for (u32 r = 0; r < rounds; r++) {
        hy_fill(hy_buf()->out, r, n);
        if (hy_send(0, hy_buf()->out, n) == (long)n) sent++;
        if (r < 3) continue;                    // three messages always wait
        if (hy_first(1) != n) bad++;
        if (hy_recv(1, hy_buf()->in, sizeof(hy_buf()->in)) != (long)n || !hy_same(hy_buf()->in, r - 3, 0, n)) bad++;
        else taken++;
    }
    hy_close(0);
    hy_close(1);
    TEST_EXPECT_EQ(sent, rounds, "every message was sent");
    TEST_EXPECT_EQ(taken, rounds - 3, "and every one but the last three was read back");
    TEST_EXPECT_EQ(bad, 0u, "whole, in order, with its length known beforehand");
}

// =============================================================================
// Sizes and limits.
// =============================================================================

void test_hypha_queue_sizes(void) {
    static const struct { u64 ask; u32 msg; } ok[] = {
        { 0,                   32 * KIB },      // the default, 64 KiB
        { HYPHA_QUEUE_MIN,      2 * KIB },
        { HYPHA_QUEUE_MIN + 1,  4 * KIB },      // rounded up to 8 KiB
        { 64 * KIB,            32 * KIB },
        { HYPHA_QUEUE_MAX,     32 * KIB },
    };
    static const u64 no[] = { 1, HYPHA_QUEUE_MIN - 1, HYPHA_QUEUE_MAX + 1, 1ull << 32, ~0ull };

    u64 made = hypha_total_allocated();
    for (u32 i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
        TEST_EXPECT_EQ(hypha_create(no[i], true, &g_end[0], &g_end[1]), -T_E_INVAL, "a size out of range");
        TEST_ASSERT(!g_end[0] && !g_end[1], "makes nothing");
    }
    TEST_EXPECT_EQ(hypha_total_allocated(), made, "no hypha was made");

    for (u32 i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        TEST_ASSERT(hy_make(ok[i].ask), "a size in range");
        struct t_stat st;
        TEST_EXPECT_EQ(devhypha.stat_native(g_end[0], &st), 0, "fstat");
        TEST_EXPECT_EQ(st.blksize, ok[i].msg, "the block size is the largest message");
        hy_fill(hy_buf()->out, i, sizeof(hy_buf()->out));
        TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, ok[i].msg + 1), (long)-T_E_MSGSIZE, "one byte more is refused");
        TEST_EXPECT_EQ(hy_first(1), (u64)0, "and nothing of it was sent");
        TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, ok[i].msg), (long)ok[i].msg, "the largest is sent");
        TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, sizeof(hy_buf()->in)), (long)ok[i].msg, "and read whole");
        TEST_ASSERT(hy_same(hy_buf()->in, i, 0, ok[i].msg), "every byte of it");
        hy_close(0);
        hy_close(1);
    }
}

void test_hypha_full_queue_refuses_whole_messages(void) {
    TEST_ASSERT(hy_make(HYPHA_QUEUE_MIN), "create the smallest: 4096 bytes, messages up to 2048");
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 2048), 2048L, "2052 bytes of the queue");
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 1900), 1900L, "3956");
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 137), (long)-T_E_AGAIN, "137 needs 141 of the 140 that are left");
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 100), 100L, "a smaller one fits");
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 32), 32L, "and one that fills it exactly");
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 1), (long)-T_E_AGAIN, "then nothing does");
    TEST_EXPECT_EQ(hy_send(1, hy_buf()->out, 2048), 2048L, "the other direction has its own queue");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, sizeof(hy_buf()->in)), 2048L, "read the first");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, sizeof(hy_buf()->in)), 1900L, "the second");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, sizeof(hy_buf()->in)), 100L, "the third");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, sizeof(hy_buf()->in)), 32L, "the last; the refused ones left no trace");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, sizeof(hy_buf()->in)), (long)-T_E_AGAIN, "nothing more");
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 2048), 2048L, "an emptied queue takes the largest message");
    hy_close(0);
    hy_close(1);
}

void test_hypha_poll_states(void) {
    TEST_ASSERT(hy_make(HYPHA_QUEUE_MIN), "create");
    TEST_EXPECT_EQ((int)hy_poll(0), POLLOUT, "new: writable, nothing to read");
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 2045), 2045L, "2049 bytes: 2047 are left");
    TEST_EXPECT_EQ((int)hy_poll(0), 0, "not writable: the largest message would not fit");
    TEST_EXPECT_EQ((int)hy_poll(1), POLLIN | POLLOUT, "the reader: a message, and its own way is free");
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 10), 10L, "though a small one still does");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 2000), 2000L, "a short read");
    TEST_EXPECT_EQ((int)hy_poll(0), POLLOUT, "frees room");
    TEST_EXPECT_EQ((int)devhypha.poll(g_end[1], POLLOUT, NULL), POLLOUT, "only what was asked for");
    hy_close(0);
    TEST_EXPECT_EQ((int)hy_poll(1), POLLIN | POLLOUT | POLLHUP, "closed with a message left: hung up, and both calls answer");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, sizeof(hy_buf()->in)), 45L, "the rest of the first");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, sizeof(hy_buf()->in)), 10L, "the second");
    TEST_EXPECT_EQ((int)devhypha.poll(g_end[1], POLLIN, NULL), POLLIN | POLLHUP, "and with none: a read answers the end");
    TEST_EXPECT_EQ((int)devhypha.poll(g_end[1], POLLOUT, NULL), POLLOUT | POLLHUP, "a send answers too, that nobody reads it");
    TEST_EXPECT_EQ((int)devhypha.poll(g_end[1], 0, NULL), POLLHUP, "the hang-up is told to who did not ask");
    hy_close(1);
}

// =============================================================================
// Both ends of its life.
// =============================================================================

void test_hypha_close_delivers_what_was_sent(void) {
    u64 made = hypha_total_allocated(), freed = hypha_total_freed();
    TEST_ASSERT(hy_make(0), "create");
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 9), 9L, "send 9");
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 4), 4L, "send 4");
    TEST_EXPECT_EQ(hy_send(1, hy_buf()->out, 6), 6L, "and 6 the other way, which nobody reads");
    hy_close(0);
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 5), 5L, "what was sent before the close is still read");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 99), 4L, "to the end of the message");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 99), 4L, "and the next message");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 99), 0L, "then 0");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 99), 0L, "for good");
    TEST_EXPECT_EQ(hy_send(1, hy_buf()->out, 3), (long)-T_E_PIPE, "a write finds nobody: EPIPE");
    TEST_EXPECT_EQ(hy_send(1, hy_buf()->out, 0), 0L, "an empty one was never going to be sent");
    TEST_EXPECT_EQ(hypha_total_freed(), freed, "one end keeps the hypha");
    hy_close(1);
    TEST_EXPECT_EQ(hypha_total_allocated(), made + 1, "one was made");
    TEST_EXPECT_EQ(hypha_total_freed(), freed + 1, "and freed with its second end");
}

// Each of hypha_create's allocations refused in turn: nothing is left behind.
void test_hypha_create_unwinds(void) {
    // Once through first, so that no cache takes its first page below.
    TEST_ASSERT(hy_make(HYPHA_QUEUE_MAX), "create");
    hy_close(0);
    hy_close(1);
    u64 made  = hypha_total_allocated();
    u64 spoor = spoor_total_allocated() - spoor_total_freed();
    u64 pages = test_free_pages_settled();
    bool clean = true;
    for (u32 nth = 1; nth <= HYPHA_ALLOCS; nth++) {
        (void)hypha_fail_alloc_for_test(nth);
        int rc = hypha_create(HYPHA_QUEUE_MAX, true, &g_end[0], &g_end[1]);
        u32 left = hypha_fail_alloc_for_test(0);
        if (rc != -T_E_NOMEM || g_end[0] || g_end[1] || left != 0) clean = false;
    }
    (void)hypha_fail_alloc_for_test(HYPHA_ALLOCS + 1);
    int  all  = hypha_create(HYPHA_QUEUE_MAX, true, &g_end[0], &g_end[1]);
    u32  left = hypha_fail_alloc_for_test(0);
    hy_close(0);
    hy_close(1);
    TEST_ASSERT(clean, "each refused allocation: ENOMEM, both ends NULL, the refusal used");
    TEST_EXPECT_EQ(all, 0, "control: one past the last refuses nothing");
    TEST_EXPECT_EQ(left, 1u, "control: HYPHA_ALLOCS is the number it makes");
    TEST_EXPECT_EQ(hypha_total_allocated(), made + 1, "one hypha was made");
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), spoor, "no Spoor is left");
    TEST_EXPECT_EQ(test_free_pages_settled(), pages, "no page is left");
}

// The queues are user memory: counted in the pool, and refused when it is full, to
// all but the system's own processes, whose reserve it protects.
void test_hypha_queues_come_out_of_the_pool(void) {
    (void)image_cache_evict_idle_for_test();
    u32  was  = capacity_pool_charged();
    bool mk   = hypha_create(HYPHA_QUEUE_MIN, false, &g_end[0], &g_end[1]) == 0;
    u32  two  = capacity_pool_charged() - was;
    (void)devhypha.fd_close(g_end[0], false);
    u32  one  = capacity_pool_charged() - was;
    hy_close(0);
    hy_close(1);
    u32  none = capacity_pool_charged() - was;

    u32  park = capacity_pool_pages() - was - 1u;
    capacity_pool_park_for_test(park);
    int  full = hypha_create(HYPHA_QUEUE_MIN, false, &g_end[0], &g_end[1]);
    bool kept = !g_end[0] && !g_end[1] && capacity_pool_charged() == was + park;
    int  tcb  = hypha_create(HYPHA_QUEUE_MIN, true, &g_end[0], &g_end[1]);
    hy_close(0);
    hy_close(1);
    capacity_pool_unpark_for_test(park);
    int  room = hypha_create(HYPHA_QUEUE_MIN, false, &g_end[0], &g_end[1]);
    hy_close(0);
    hy_close(1);

    TEST_ASSERT(mk && two == 2, "two queues of a page are two pages of the pool");
    TEST_ASSERT(one == 1 && none == 0, "each goes back when its end closes");
    TEST_EXPECT_EQ(full, -T_E_NOMEM, "with one page left in the pool: ENOMEM");
    TEST_ASSERT(kept, "and the page is still there");
    TEST_EXPECT_EQ(tcb, 0, "the system's own is never refused");
    TEST_EXPECT_EQ(room, 0, "control: with room, nobody is");
}

// The last descriptor's close ends an end at once, whatever still refers to its
// Spoor, and gives its queue back there and then.
void test_hypha_last_descriptor_ends_it(void) {
    TEST_ASSERT(hy_make(HYPHA_QUEUE_MAX), "create");
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 9), 9L, "sent before the close");
    TEST_EXPECT_EQ(hy_send(1, hy_buf()->out, 6), 6L, "and one that nobody will read");
    u64 pages = test_free_pages_settled();
    TEST_EXPECT_EQ(devhypha.fd_close(g_end[0], false), 0, "the last descriptor closes");
    u64 back = test_free_pages_settled() - pages;
    TEST_EXPECT_EQ(hy_recv(0, hy_buf()->in, 64), (long)-T_E_BADF, "a read through it: EBADF, not the end of the messages");
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 3), (long)-T_E_BADF, "a write: EBADF");
    TEST_EXPECT_EQ((int)hy_poll(0), POLLNVAL, "a poll: no such descriptor");
    TEST_EXPECT_EQ(hy_first(0), (u64)0, "and it has no first message");
    TEST_EXPECT_EQ(hy_send(1, hy_buf()->out, 3), (long)-T_E_PIPE, "the other end finds nobody");
    TEST_EXPECT_EQ((int)hy_poll(1), POLLIN | POLLOUT | POLLHUP, "and is told, with the message still there");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 64), 9L, "which it reads");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 64), 0L, "then 0");
    TEST_EXPECT_EQ(devhypha.fd_close(g_end[0], false), 0, "a second close does nothing");
    hy_close(0);
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 64), 0L, "nor does the Spoor's end");
    hy_close(1);
    TEST_EXPECT_EQ(back, (u64)(HYPHA_QUEUE_MAX / PAGE_SIZE), "its own queue went back, the other's did not");
}

void test_hypha_held_pages(void) {
    TEST_ASSERT(hy_make(5000), "create");
    struct retainee a = devhypha.held(g_end[0]), b = devhypha.held(g_end[1]);
    bool own = a.slot && b.slot && a.slot != b.slot;
    hy_close(0);
    hy_close(1);
    TEST_EXPECT_EQ(a.pages, 2ull, "an end costs the queue it reads from, as it was made");
    TEST_EXPECT_EQ(b.pages, 2ull, "each of them");
    TEST_ASSERT(own, "and each is claimed for itself");

    TEST_EXPECT_EQ(proc_held_limit_for(0x1234u, 10), 10u, "the limit is the page budget");
    TEST_EXPECT_EQ(proc_held_limit_for(0x1234u, PROC_HELD_MAX_PAGES + 1), PROC_HELD_MAX_PAGES, "or 128 MiB if that is less");
    TEST_EXPECT_EQ(proc_held_limit_for(PRINCIPAL_SYSTEM, 10), ~0u, "and none for the system's own");
}

// Only a Dev that says so keeps whole messages, and none that does is seekable:
// pread and pwrite shorten without asking (dev_register refuses the pair). And only
// one that says so keeps "do not wait" for each handle: a pipe's is the open file's.
void test_hypha_whole_messages_is_opt_in(void) {
    u32 opted = 0, stray = 0, seekable = 0, by_handle = 0;
    for (int i = 0; i < BESTIARY_MAX + 1 && bestiary[i]; i++) {
        if (bestiary[i]->read_now || bestiary[i]->write_now) by_handle++;
        if (!bestiary[i]->whole_messages) continue;
        opted++;
        if (bestiary[i] != &devhypha) stray++;
        if (bestiary[i]->seekable) seekable++;
    }
    TEST_EXPECT_EQ(opted, 1u, "the hypha is registered and opted in");
    TEST_EXPECT_EQ(stray, 0u, "nothing else is");
    TEST_EXPECT_EQ(seekable, 0u, "and it has no offset");
    TEST_ASSERT(by_handle == 1 && devhypha.read_now && devhypha.write_now,
                "nor does any other wait or not by the handle");
}

// =============================================================================
// Waits (specs/hypha.tla). Each slot does one call and reports it.
// =============================================================================

#define HY_PENDING (-999L)

static struct test_dying g_hy_slot[3];
struct hy_call {
    int           end;
    bool          write;
    u32           n;
    volatile long rc;
    u8            buf[2048];
};
static struct hy_call *fx_hy_call(void) {
    static void *slot;
    return test_fixture(&slot, 3 * sizeof(struct hy_call));
}

static void hy_call_entry(void *arg) {
    struct hy_call *k = arg;
    long r = k->write ? hy_send(k->end, k->buf, k->n) : hy_recv(k->end, k->buf, k->n);
    __atomic_store_n(&k->rc, r, __ATOMIC_RELEASE);
}

static long hy_rc(u32 i) {
    return __atomic_load_n(&fx_hy_call()[i].rc, __ATOMIC_ACQUIRE);
}

// Blocking ends; a slot starts the call and is asleep in it on return.
static bool hy_make_blocking(void) {
    if (!hy_make(HYPHA_QUEUE_MIN)) return false;
    hy_waits(0, true);
    hy_waits(1, true);
    return true;
}

static bool hy_block(u32 i, int end, bool write, u32 n) {
    fx_hy_call()[i].end   = end;
    fx_hy_call()[i].write = write;
    fx_hy_call()[i].n     = n;
    fx_hy_call()[i].rc    = HY_PENDING;
    hy_fill(fx_hy_call()[i].buf, 100 + i, write ? n : 0);
    if (!test_dying_start(&g_hy_slot[i], hy_call_entry, &fx_hy_call()[i], /*dead_now=*/false)) return false;
    TEST_YIELD_UNTIL_SOFT(test_dying_parked(&g_hy_slot[i]));
    return test_dying_parked(&g_hy_slot[i]);
}

static bool hy_returned(u32 i) {
    TEST_YIELD_UNTIL_SOFT(hy_rc(i) != HY_PENDING);
    return hy_rc(i) != HY_PENDING;
}

static bool hy_reap(u32 i) {
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_hy_slot[i]));
    if (!test_dying_done(&g_hy_slot[i])) {
        test_fail("a thread never returned from its hypha: the ends stay open");
        return false;
    }
    test_dying_reap(&g_hy_slot[i]);
    return true;
}

// Fill the queue end 1 reads: two messages, 2048 and 2040, and 0 bytes left.
static bool hy_fill_queue(void) {
    hy_fill(hy_buf()->out, 1, 2048);
    if (hy_send(0, hy_buf()->out, 2048) != 2048) return false;
    hy_fill(hy_buf()->out, 2, 2040);
    return hy_send(0, hy_buf()->out, 2040) == 2040;
}

void test_hypha_blocking_message_wakes_reader(void) {
    TEST_ASSERT(hy_make_blocking(), "create");
    TEST_ASSERT(hy_block(0, 1, false, 2048), "a reader sleeps on the empty queue");
    TEST_EXPECT_EQ(hypha_hooks_for_test(g_end[1]), 1u, "with one hook on its own end");
    TEST_EXPECT_EQ(hypha_hooks_for_test(g_end[0]), 0u, "and none on the other");
    hy_fill(hy_buf()->out, 3, 40);
    TEST_EXPECT_EQ(hy_send(0, hy_buf()->out, 40), 40L, "a message arrives");
    TEST_ASSERT(hy_returned(0), "the reader wakes");
    TEST_EXPECT_EQ(hy_rc(0), 40L, "with it");
    TEST_ASSERT(hy_same(fx_hy_call()[0].buf, 3, 0, 40), "whole");
    TEST_EXPECT_EQ(hypha_hooks_for_test(g_end[1]), 0u, "its hook is off the list");
    if (!hy_reap(0)) return;
    hy_close(0);
    hy_close(1);
}

// hypha_buggy_short_read_no_wake: a read that leaves part of the message has
// freed room, and a message that fits in it must go.
void test_hypha_blocking_short_read_wakes_writer(void) {
    TEST_ASSERT(hy_make_blocking(), "create");
    TEST_ASSERT(hy_fill_queue(), "the queue is full");
    TEST_ASSERT(hy_block(0, 0, true, 100), "a writer of 100 bytes sleeps");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 200), 200L, "a short read frees 204 bytes, and finishes nothing");
    TEST_ASSERT(hy_returned(0), "the writer wakes");
    TEST_EXPECT_EQ(hy_rc(0), 100L, "and sends the whole of it");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 2048), 1848L, "the rest of the first message is untouched");
    TEST_ASSERT(hy_same(hy_buf()->in, 1, 200, 1848), "in order");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 2048), 2040L, "the second");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 2048), 100L, "and the writer's, behind them");
    TEST_ASSERT(hy_same(hy_buf()->in, 100, 0, 100), "whole");
    if (!hy_reap(0)) return;
    hy_close(0);
    hy_close(1);
}

// hypha_buggy_wake_one_writer, and NeverMixed's state: a writer whose message
// does not fit sleeps beside one whose message does. The large one waits at the
// head of the list, where a wake for one writer alone would go.
void test_hypha_blocking_wakes_the_writer_that_fits(void) {
    TEST_ASSERT(hy_make_blocking(), "create");
    TEST_ASSERT(hy_fill_queue(), "the queue is full");
    TEST_ASSERT(hy_block(0, 0, true, 100), "a small writer sleeps");
    TEST_ASSERT(hy_block(1, 0, true, 2048), "and after it a large one");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 200), 200L, "room for the small one alone");
    bool small = hy_returned(0);
    TEST_YIELD_UNTIL_SOFT(test_dying_parked(&g_hy_slot[1]));
    bool large_waits = test_dying_parked(&g_hy_slot[1]) && hy_rc(1) == HY_PENDING;
    long a = hy_recv(1, hy_buf()->in, 2048), b = hy_recv(1, hy_buf()->in, 2048);
    bool large = hy_returned(1);
    TEST_ASSERT(small, "the small writer wakes");
    TEST_EXPECT_EQ(hy_rc(0), 100L, "and sends");
    TEST_ASSERT(large_waits, "the large one looked, found too little, and slept again");
    TEST_ASSERT(a == 1848L && b == 2040L, "two whole reads free the rest");
    TEST_ASSERT(large, "and now it goes");
    TEST_EXPECT_EQ(hy_rc(1), 2048L, "whole");
    if (!hy_reap(0) || !hy_reap(1)) return;
    hy_close(0);
    hy_close(1);
}

// Wake-all at a close, where no later event could make up for a lost wake.
void test_hypha_blocking_close_wakes_everyone(void) {
    TEST_ASSERT(hy_make_blocking(), "create");
    for (u32 i = 0; i < 3; i++)
        TEST_ASSERT(hy_block(i, 1, false, 64), "three readers sleep on one end");
    TEST_EXPECT_EQ(hypha_hooks_for_test(g_end[1]), 3u, "three hooks");
    hy_close(0);
    for (u32 i = 0; i < 3; i++) {
        TEST_ASSERT(hy_returned(i), "the close wakes each of them");
        TEST_EXPECT_EQ(hy_rc(i), 0L, "with the end");
    }
    for (u32 i = 0; i < 3; i++) if (!hy_reap(i)) return;
    hy_close(1);

    TEST_ASSERT(hy_make_blocking(), "create another");
    TEST_ASSERT(hy_fill_queue(), "fill it");
    for (u32 i = 0; i < 3; i++)
        TEST_ASSERT(hy_block(i, 0, true, 1 + i), "three writers sleep on one end");
    hy_close(1);
    for (u32 i = 0; i < 3; i++) {
        TEST_ASSERT(hy_returned(i), "the close wakes each of them");
        TEST_EXPECT_EQ(hy_rc(i), (long)-T_E_PIPE, "with EPIPE, and nothing sent");
    }
    for (u32 i = 0; i < 3; i++) if (!hy_reap(i)) return;
    hy_close(0);
}

// Death: a kill ends the wait (I-9, #811), and leaves no hook behind.
void test_hypha_blocking_kill_ends_the_wait(void) {
    TEST_ASSERT(hy_make_blocking(), "create");
    TEST_ASSERT(hy_fill_queue(), "the queue is full");
    TEST_ASSERT(hy_block(0, 0, true, 100), "a writer sleeps");
    TEST_ASSERT(hy_block(1, 0, false, 100), "and a reader of the other direction, through the same end");
    test_dying_kill(&g_hy_slot[0]);
    test_dying_kill(&g_hy_slot[1]);
    TEST_ASSERT(hy_returned(0) && hy_returned(1), "both return");
    TEST_EXPECT_EQ(hy_rc(0), -1L, "the write, to unwind");
    TEST_EXPECT_EQ(hy_rc(1), -1L, "the read too");
    TEST_EXPECT_EQ(hypha_hooks_for_test(g_end[0]), 0u, "no hook is left on the end");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 2048), 2048L, "the queue is as it was: the first message");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 2048), 2040L, "the second");
    hy_waits(1, false);
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 2048), (long)-T_E_AGAIN, "and nothing of the killed writer's");
    if (!hy_reap(0) || !hy_reap(1)) return;
    hy_close(0);
    hy_close(1);
}

// A long run in both sizes, over two CPUs where there are two: order, whole
// messages, and no wait that nobody ends.
#define HY_STREAM 4000u
static volatile u32 g_hy_stream_bad, g_hy_stream_got;

static u32 hy_stream_len(u32 m) {
    return 4 + (m * 2654435761u >> 7) % 2040u;
}
static void hy_stream_send(void *arg) {
    (void)arg;
    for (u32 m = 0; m < HY_STREAM; m++) {
        u32 n = hy_stream_len(m);
        hy_fill(fx_hy_call()[0].buf, m, n);
        if (hy_send(0, fx_hy_call()[0].buf, n) != (long)n) {
            __atomic_fetch_add(&g_hy_stream_bad, 1u, __ATOMIC_RELAXED);
            break;
        }
    }
}
static void hy_stream_recv(void *arg) {
    (void)arg;
    for (u32 m = 0; m < HY_STREAM; m++) {
        u32 n = hy_stream_len(m), at = 0;
        // Every third message in pieces.
        u32 piece = m % 3 ? 2048u : 1 + n / 3;
        while (at < n) {
            long r = hy_recv(1, fx_hy_call()[1].buf, piece);
            if (r <= 0 || (u32)r > n - at || !hy_same(fx_hy_call()[1].buf, m, at, (u32)r)) {
                __atomic_fetch_add(&g_hy_stream_bad, 1u, __ATOMIC_RELAXED);
                return;
            }
            at += (u32)r;
        }
        __atomic_fetch_add(&g_hy_stream_got, 1u, __ATOMIC_RELEASE);
    }
}

void test_hypha_blocking_stream(void) {
    g_hy_stream_bad = g_hy_stream_got = 0;
    TEST_ASSERT(hy_make_blocking(), "create");
    TEST_ASSERT(test_dying_start(&g_hy_slot[0], hy_stream_send, NULL, false), "start the writer");
    TEST_ASSERT(test_dying_start(&g_hy_slot[1], hy_stream_recv, NULL, false), "start the reader");
    // The budget is for one step's progress, not for the whole run.
    for (u32 seen = 0; !test_dying_done(&g_hy_slot[1]); ) {
        TEST_YIELD_UNTIL(test_dying_done(&g_hy_slot[1]) ||
                         __atomic_load_n(&g_hy_stream_got, __ATOMIC_ACQUIRE) != seen);
        seen = __atomic_load_n(&g_hy_stream_got, __ATOMIC_ACQUIRE);
    }
    u32 got = g_hy_stream_got, bad = g_hy_stream_bad;
    if (bad) hy_close(1);               // a writer still asleep has nobody to wait for
    if (!hy_reap(0) || !hy_reap(1)) return;
    hy_close(0);
    hy_close(1);
    TEST_EXPECT_EQ(bad, 0u, "every message arrived whole and in order");
    TEST_EXPECT_EQ(got, HY_STREAM, "all of them");
}

// hypha_buggy_shut_no_wake, both: another thread closes the descriptor while two
// are asleep in calls on it. Only their own end's list can tell them.
void test_hypha_blocking_close_ends_calls_inside(void) {
    TEST_ASSERT(hy_make_blocking(), "create");
    TEST_ASSERT(hy_fill_queue(), "end 1's queue is full");
    TEST_ASSERT(hy_block(0, 0, false, 64), "a reader sleeps in end 0");
    TEST_ASSERT(hy_block(1, 0, true, 100), "and a writer");
    TEST_EXPECT_EQ(hypha_hooks_for_test(g_end[0]), 2u, "both wait through it");
    TEST_EXPECT_EQ(devhypha.fd_close(g_end[0], false), 0, "its last descriptor closes");
    TEST_ASSERT(hy_returned(0) && hy_returned(1), "both return");
    TEST_EXPECT_EQ(hy_rc(0), (long)-T_E_BADF, "the read: the descriptor is gone");
    TEST_EXPECT_EQ(hy_rc(1), (long)-T_E_BADF, "the write too, and it sent nothing");
    TEST_EXPECT_EQ(hypha_hooks_for_test(g_end[0]), 0u, "with their hooks off the list");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 2048), 2048L, "the other end still reads what was sent");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 2048), 2040L, "all of it");
    TEST_EXPECT_EQ(hy_recv(1, hy_buf()->in, 2048), 0L, "then the end, though a Spoor is left");
    if (!hy_reap(0) || !hy_reap(1)) return;
    hy_close(0);
    hy_close(1);
}

// signal(7)'s list (ARCH 8.8.3), as on a pipe: a caught note ends a Linux
// caller's wait with EINTR and nothing moved; a native caller's rides it out.
static long caught_hypha_read(void *arg) {
    (void)arg;
    return hy_recv(1, hy_buf()->in, 64);
}
static void caught_hypha_feed(void *arg) {
    (void)arg;
    (void)hy_send(0, hy_buf()->out, 3);
}
static long caught_hypha_write(void *arg) {
    (void)arg;
    return hy_send(0, hy_buf()->out, 100);
}
static void caught_hypha_drain(void *arg) {
    (void)arg;
    (void)hy_recv(1, hy_buf()->in, 2048);
}

void test_hypha_blocking_caught_note_ends_the_wait(void) {
    TEST_ASSERT(hy_make_blocking(), "create");
    struct Proc *lin = test_caught_proc(true);
    struct test_caught_leg rd = test_caught_run(lin, caught_hypha_read, NULL, caught_hypha_feed, NULL, false);
    struct Proc *nat = test_caught_proc(false);
    struct test_caught_leg ctl = test_caught_run(nat, caught_hypha_read, NULL, caught_hypha_feed, NULL, false);
    bool full = hy_fill_queue();
    struct Proc *lin2 = test_caught_proc(true);
    struct test_caught_leg wr = test_caught_run(full ? lin2 : NULL, caught_hypha_write, NULL,
                                                caught_hypha_drain, NULL, false);
    test_caught_proc_free(lin, &rd);
    test_caught_proc_free(nat, &ctl);
    test_caught_proc_free(lin2, &wr);
    if (rd.stranded || ctl.stranded || wr.stranded) {
        g_end[0] = g_end[1] = NULL;     // leaked: a stranded leg may still use them
        test_fail("a leg never returned");
        return;
    }
    long a = hy_recv(1, hy_buf()->in, 2048), b = hy_recv(1, hy_buf()->in, 2048);
    hy_close(0);
    long c = hy_recv(1, hy_buf()->in, 2048);
    hy_close(1);

    TEST_ASSERT(rd.parked && rd.posted && rd.on_post, "a caught note ends a Linux read");
    TEST_EXPECT_EQ(rd.rc, (long)-T_E_INTR, "with EINTR");
    TEST_ASSERT(ctl.parked && ctl.posted && ctl.rode_out, "control: a native read sleeps on");
    TEST_EXPECT_EQ(ctl.rc, 3L, "control: until its message");
    TEST_ASSERT(full, "fixture: the queue was full");
    TEST_ASSERT(wr.parked && wr.posted && wr.on_post, "a caught note ends a Linux write");
    TEST_EXPECT_EQ(wr.rc, (long)-T_E_INTR, "with EINTR");
    TEST_ASSERT(a == 2048L && b == 2040L && c == 0L, "and nothing of it was sent");
}

// The runner's: the sweep's claim on this suite's slots, a second ender for a
// thread its kill did not end, and the release after it.
bool test_hypha_owns_thread(const struct test_dying *d) {
    for (u32 i = 0; i < sizeof(g_hy_slot) / sizeof(g_hy_slot[0]); i++)
        if (d == &g_hy_slot[i]) return true;
    return false;
}

// Room for a writer and a message for a reader, both ways. The ends stay open:
// the thread may still be in a call on one.
void test_hypha_end_waits(const struct test_dying *d) {
    (void)d;
    for (int i = 0; i < 2; i++) {
        if (!g_end[i]) continue;
        hy_waits(i, false);
        while (hy_recv(i, hy_buf()->in, sizeof(hy_buf()->in)) > 0) { }
        if (g_end[1 - i]) {
            hy_waits(1 - i, false);
            (void)hy_send(1 - i, hy_buf()->out, 1);
        }
    }
}

bool test_hypha_release(void) {
    bool left = g_end[0] || g_end[1];
    (void)hypha_fail_alloc_for_test(0);
    hy_close(0);
    hy_close(1);
    return left;
}

// =============================================================================
// The system calls.
// =============================================================================

void test_sys_hypha_installs_two_ends(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t e[2] = { -1, -1 }, f[2] = { -1, -1 };
    s64 rc   = sys_hypha_for_proc(p, 0, 0, e);
    s64 rc2  = sys_hypha_for_proc(p, SYS_HANDLE_CLOSE_ON_EXEC, 4096, f);
    int cx0  = handle_get_cloexec(p, e[0]) + handle_get_cloexec(p, e[1]);
    int cx2  = handle_get_cloexec(p, f[0]) + handle_get_cloexec(p, f[1]);
    struct Handle h = { 0 };
    bool held = handle_get(p, e[1], &h) == 0;
    bool end  = held && h.kind == KOBJ_SPOOR && ((struct Spoor *)h.obj)->dev == &devhypha;
    rights_t rights = held ? h.rights : 0;
    if (held) handle_put(&h);
    s64  wr   = sys_write_for_proc(p, e[0], (const u8 *)"hello", 5);
    u8   b[8] = { 0 };
    s64  rd   = sys_read_for_proc(p, e[1], b, sizeof(b));
    bool slow = file_is_slow_for_test(p, (u64)e[1]);

    u64 freed = hypha_total_freed();
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_ASSERT(rc == 0 && rc2 == 0, "two hyphae");
    TEST_ASSERT(e[0] == 0 && e[1] == 1 && f[0] == 2 && f[1] == 3, "on the lowest free numbers");
    TEST_EXPECT_EQ(cx0, 0, "kept over exec unless asked");
    TEST_EXPECT_EQ(cx2, 2, "both ends of the other closed by it");
    TEST_ASSERT(end, "an end is an open file of the hypha's Dev");
    TEST_EXPECT_EQ(rights, (rights_t)(RIGHT_READ | RIGHT_WRITE | RIGHT_TRANSFER), "which may be read, written and handed on");
    TEST_ASSERT(wr == 5 && rd == 5 && b[0] == 'h' && b[4] == 'o', "what one end writes the other reads");
    TEST_ASSERT(slow, "a read of it may wait for a peer: a caught note may end it");
    TEST_EXPECT_EQ(hypha_total_freed(), freed + 2, "the Proc's end frees both");
}

void test_sys_hypha_refusals_publish_nothing(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64    made = hypha_total_allocated();
    u64    i0   = handle_table_installs(p);
    hidx_t e[2] = { -1, -1 };
    s64 flag = sys_hypha_for_proc(p, 2, 0, e);
    s64 high = sys_hypha_for_proc(p, 1ull << 32, 0, e);
    s64 size = sys_hypha_for_proc(p, 0, 4095, e);
    (void)hypha_fail_alloc_for_test(3);
    s64 mem  = sys_hypha_for_proc(p, 0, 0, e);
    (void)hypha_fail_alloc_for_test(0);
    bool res = handle_is_reserved(p, 0) || handle_is_reserved(p, 1);

    handle_table_limit_for_test(p, HANDLE_TEST_LIMIT);
    while (handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL) >= 0) { }
    (void)handle_close(p, HANDLE_TEST_LIMIT - 1);
    u64  i1   = handle_table_installs(p);
    s64  one  = sys_hypha_for_proc(p, 0, 0, e);
    bool top  = handle_is_reserved(p, HANDLE_TEST_LIMIT - 1);
    u64  i2   = handle_table_installs(p);
    u64  made1 = hypha_total_allocated();
    (void)handle_close(p, 7);
    s64  two  = sys_hypha_for_proc(p, 0, 0, e);

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);

    TEST_ASSERT(flag == -T_E_INVAL && high == -T_E_INVAL, "a flag it does not know: EINVAL");
    TEST_EXPECT_EQ(size, (s64)-T_E_INVAL, "a queue out of range: EINVAL");
    TEST_EXPECT_EQ(mem, (s64)-T_E_NOMEM, "no memory: ENOMEM");
    TEST_ASSERT(!res, "no number stays reserved");
    TEST_ASSERT(i1 - i0 == HANDLE_TEST_LIMIT, "and none was installed before the table was filled");
    TEST_EXPECT_EQ(one, (s64)-T_E_MFILE, "one free number is not enough: EMFILE");
    TEST_ASSERT(!top && i2 == i1, "and it is still free");
    TEST_EXPECT_EQ(made1, made, "no refusal made a hypha");
    TEST_ASSERT(two == 0 && e[0] == 7 && e[1] == HANDLE_TEST_LIMIT - 1, "two are");
}

// What a Proc pays for the files its table names (I-32): each once, however many
// handles; refused whole at the limit; given back with the last handle.
static struct Proc *held_proc(u32 budget) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    p->principal_id = 0x1234u;
    p->page_budget  = budget;
    if (test_proc_own_account(p)) return p;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    return NULL;
}
// What p's table counts, what its slots add up to, and what its claims cost its account.
static bool held_is(struct Proc *p, u32 pages) {
    return handle_held_pages(p) == pages && handle_held_recount(p) == pages &&
           test_proc_retains(p) == pages;
}
static void held_proc_free(struct Proc *p) {
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

void test_sys_hypha_held_memory_is_limited(void) {
    struct Proc *p = held_proc(35);
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t e[2], f[2] = { -1, -1 }, s[2], x[2];
    u64  made = hypha_total_allocated(), freed = hypha_total_freed();
    s64  one  = sys_hypha_for_proc(p, 0, 0, e);                    // 16 pages an end
    bool c1   = held_is(p, 32);
    u64  i1   = handle_table_installs(p);
    s64  two  = sys_hypha_for_proc(p, 0, 0, f);
    bool c2   = held_is(p, 32) && handle_table_installs(p) == i1;
    bool res  = handle_is_reserved(p, 2) || handle_is_reserved(p, 3);
    u64  tried = hypha_total_allocated();
    s64  fits = sys_hypha_for_proc(p, 0, 4096, s);                 // 1 page an end
    bool c3   = held_is(p, 34);
    s64  over = sys_hypha_for_proc(p, 0, 4096, x);                 // one of its two would fit
    bool c4   = held_is(p, 34);
    p->principal_id = PRINCIPAL_SYSTEM;
    s64  tcb  = sys_hypha_for_proc(p, 0, 0, x);
    bool c5   = held_is(p, 66);
    held_proc_free(p);

    TEST_ASSERT(one == 0 && c1, "two ends cost two queues");
    TEST_EXPECT_EQ(two, (s64)-T_E_NOMEM, "past the limit: ENOMEM");
    TEST_ASSERT(c2 && !res && f[0] == -1, "nothing installed, reserved, counted or returned");
    TEST_EXPECT_EQ(tried, made + 1, "and nothing was allocated to find that out");
    TEST_ASSERT(fits == 0 && c3, "control: a smaller one still fits");
    TEST_ASSERT(over == -T_E_NOMEM && c4, "both ends or neither");
    TEST_ASSERT(tcb == 0 && c5, "the system's own are counted and not limited");
    TEST_EXPECT_EQ(hypha_total_allocated() - made, hypha_total_freed() - freed, "the Proc's end frees all");
}

// With the pool full a user's process is refused and the system's is not.
void test_sys_hypha_a_full_pool(void) {
    struct Proc *p = held_proc(8);
    TEST_ASSERT(p != NULL, "proc_alloc");
    (void)image_cache_evict_idle_for_test();
    u32 park = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(park);
    hidx_t e[2], f[2];
    s64  user = sys_hypha_for_proc(p, 0, 4096, e);
    bool none = held_is(p, 0);
    p->principal_id = PRINCIPAL_SYSTEM;
    s64  tcb  = sys_hypha_for_proc(p, 0, 4096, f);
    p->principal_id = 0x1234u;
    capacity_pool_unpark_for_test(park);
    s64  room = sys_hypha_for_proc(p, 0, 4096, e);
    held_proc_free(p);

    TEST_EXPECT_EQ(user, (s64)-T_E_NOMEM, "a user's process: ENOMEM");
    TEST_ASSERT(none, "and it holds nothing");
    TEST_EXPECT_EQ(tcb, (s64)0, "the system's own gets its hypha");
    TEST_EXPECT_EQ(room, (s64)0, "control: with room the user's does too");
}

void test_sys_hypha_held_once_for_each_file(void) {
    struct Proc *p = held_proc(34);
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t e[2], s[2];
    bool ok = sys_hypha_for_proc(p, 0, 0, e) == 0 && sys_hypha_for_proc(p, 0, 4096, s) == 0;
    bool full = held_is(p, 34);

    hidx_t d   = handle_dup(p, e[0], RIGHT_READ);
    int    d2  = handle_dup_posix_checked(p, e[0], 20, false);
    bool   dup = held_is(p, 34);
    (void)handle_close(p, e[0]);
    (void)handle_close(p, d);
    bool still = held_is(p, 34);
    (void)handle_close(p, d2);
    bool freed = held_is(p, 18);

    // dup2 over the only handle of one end, then over one of two.
    int  t1   = handle_dup_to_checked(p, s[0], e[1], false);
    bool over = held_is(p, 2);
    int  t2   = handle_dup_to_checked(p, s[1], e[1], false);
    bool kept = held_is(p, 2);

    // A swap in place counts the file that comes and the file that goes.
    struct Spoor *in[2];
    bool mk = hypha_create(8192, true, &in[0], &in[1]) == 0;
    struct Handle was = { 0 };
    bool got = handle_get(p, e[1], &was) == 0;
    int  sw  = handle_replace(p, s[1], was.obj, KOBJ_SPOOR, RIGHT_READ, in[0]);
    bool swc = held_is(p, 4);                   // s[1]'s end is still named at e[1]
    p->page_budget = 5;
    int  no  = handle_replace(p, e[1], was.obj, KOBJ_SPOOR, RIGHT_READ, in[1]);
    bool noc = held_is(p, 4);
    p->page_budget = 6;
    int  go  = handle_replace(p, e[1], was.obj, KOBJ_SPOOR, RIGHT_READ, in[1]);
    bool goc = held_is(p, 5);                   // and that was its last name
    if (got) handle_put(&was);
    // For a file another number names, and for the one the number names already.
    got = handle_get(p, s[0], &was) == 0;
    spoor_ref(in[0]);
    int  sh  = handle_replace(p, s[0], was.obj, KOBJ_SPOOR, RIGHT_READ, in[0]);
    bool shc = held_is(p, 4);
    if (got) handle_put(&was);
    if (sh != 0) spoor_clunk(in[0]);
    spoor_ref(in[1]);
    int  me  = handle_replace(p, e[1], in[1], KOBJ_SPOOR, RIGHT_READ, in[1]);
    bool mec = held_is(p, 4);
    if (me != 0) spoor_clunk(in[1]);
    if (go != 0) spoor_clunk(in[1]);
    held_proc_free(p);

    TEST_ASSERT(ok && full, "two hyphae fill the limit");
    TEST_ASSERT(d >= 0 && d2 == 20 && dup, "a dup costs nothing, at the limit too");
    TEST_ASSERT(still, "and the file is paid for while any of its handles is left");
    TEST_ASSERT(freed, "and no longer");
    TEST_ASSERT(t1 == e[1] && over, "a dup over a file's only handle gives its pages back");
    TEST_ASSERT(t2 == e[1] && kept, "over one of two it does not");
    TEST_ASSERT(mk && sw == 0 && swc, "a swap pays for the newcomer");
    TEST_ASSERT(no == -1 && noc, "or is refused, and nothing has changed");
    TEST_ASSERT(go == 0 && goc, "and gives back what only the old file cost");
    TEST_ASSERT(sh == 0 && shc, "a swap for a file held already costs nothing");
    TEST_ASSERT(me == 0 && mec, "nor does one for the same file");
}

// The two installs of a file that is made elsewhere: one at a time, as a spawn's
// thunk does it, and a group, as a claim will.
void test_sys_hypha_held_by_every_install(void) {
    struct Proc *p = held_proc(3);
    TEST_ASSERT(p != NULL, "proc_alloc");
    struct Spoor *in[2];
    if (hypha_create(8192, true, &in[0], &in[1]) != 0) {
        held_proc_free(p);
        TEST_ASSERT(false, "create");
        return;
    }
    hidx_t a = handle_reserve(p, 0), b = handle_reserve(p, 0), c = handle_reserve(p, 0);
    const struct handle_file twice[2] = { { a, RIGHT_READ, in[0] }, { b, RIGHT_READ, in[0] } };
    spoor_ref(in[0]);
    int  grp  = handle_install_reserved_files(p, twice, 2, true, 0);
    bool one  = held_is(p, 2);
    int  cx   = handle_get_cloexec(p, a) + handle_get_cloexec(p, b);
    const struct handle_file more = { c, RIGHT_READ, in[1] };
    int  no   = handle_install_reserved_files(p, &more, 1, false, 0);
    bool kept = handle_is_reserved(p, c) && held_is(p, 2);
    handle_unreserve(p, c);

    hidx_t lim  = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, in[1]);
    bool   limc = held_is(p, 2);
    p->page_budget = 4;
    handle_table_limit_for_test(p, HANDLE_TEST_LIMIT);
    while (handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL) >= 0) { }
    hidx_t full  = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, in[1]);
    bool   fullc = held_is(p, 2);
    (void)handle_close(p, 9);
    hidx_t fits  = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, in[1]);
    bool   fitsc = held_is(p, 4);
    if (fits < 0) spoor_clunk(in[1]);
    (void)handle_close(p, 11);
    spoor_ref(in[1]);
    hidx_t again  = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, in[1]);
    bool   againc = held_is(p, 4);
    if (again < 0) spoor_clunk(in[1]);

    // The first file that a table pays for may come by a swap.
    struct Proc  *q   = held_proc(2);
    hidx_t        w   = q ? (hidx_t)sys_waterhole_for_proc(q, 0, 0) : -1;
    struct Handle was = { 0 };
    int  sw = -1;
    if (fits >= 0 && w >= 0 && handle_get(q, w, &was) == 0) {
        spoor_ref(in[1]);
        sw = handle_replace(q, w, was.obj, KOBJ_SPOOR, RIGHT_READ, in[1]);
        if (sw != 0) spoor_clunk(in[1]);
        handle_put(&was);
    }
    bool swc = sw == 0 && held_is(q, 2) && handle_close(q, w) == 0 && held_is(q, 0);
    if (q) held_proc_free(q);
    held_proc_free(p);

    TEST_ASSERT(grp == 0 && one, "one file at two numbers of a group costs once");
    TEST_EXPECT_EQ(cx, 2, "and both take the group's close-on-exec");
    TEST_ASSERT(no == -T_E_NOMEM && kept, "a refused group keeps its reservations and costs nothing");
    TEST_ASSERT(lim == -T_E_NOMEM && limc, "a single install past the limit: ENOMEM");
    TEST_ASSERT(full == -T_E_MFILE && fullc, "into a full table: EMFILE, and nothing stays counted");
    TEST_ASSERT(fits == 9 && fitsc, "control: with a number and room it goes in");
    TEST_ASSERT(again == 11 && againc, "and once more for nothing, at the limit");
    TEST_ASSERT(swc, "a swap that brings a table its first pays, until the close");
}

// A file whose last close takes a fork while it runs: the pages are the closing
// Proc's until the close is over, and no child's.
static struct Proc *g_held_kid;
static struct Proc *g_held_parent;
static bool         g_held_in_close;
static struct retain_unit *g_held_unit;     // of its one file
static struct retainee held_dev_held(struct Spoor *c) {
    (void)c;
    return (struct retainee){ &g_held_unit, 3 };
}
static int held_dev_close(struct Spoor *c) {
    (void)c;
    retain_object_gone(&g_held_unit);
    return 0;
}
static int held_dev_fd_close(struct Spoor *c, bool heard) {
    (void)c; (void)heard;
    (void)handle_table_copy_into(g_held_kid, g_held_parent);
    g_held_in_close = handle_held_pages(g_held_parent) == 5 &&
                      handle_held_recount(g_held_parent) == 2 && held_is(g_held_kid, 2);
    return 0;
}
static struct Dev g_held_dev = {
    .dc         = 'h',
    .name       = "held",
    .close      = held_dev_close,
    .fd_close   = held_dev_fd_close,
    .held       = held_dev_held,
};

// A move leaves the file with as many names as it had, so the count stands, whatever the
// target was: free, another counted file, or a second name of the same one.
void test_sys_hypha_held_moved(void) {
    struct Proc *p = held_proc(60);
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t e[2], f[2];
    bool made = sys_hypha_for_proc(p, 0, 0, e) == 0 && sys_hypha_for_proc(p, 0, 4096, f) == 0;
    const bool c0 = held_is(p, 34);
    const int  nb = made ? handle_set_nonblock(p, e[0], true) : -1;
    struct handle_status st = { 0 };
    int  free_slot = handle_move_to(p, e[0], 20, false);
    bool c1    = held_is(p, 34) && handle_get_status(p, 20, &st) == 0 && st.nonblock;
    bool gone  = handle_get_status(p, e[0], &st) != 0;
    int  taken = handle_move_to(p, 20, f[0], false);        // a one-page end leaves
    bool c2    = held_is(p, 33) && handle_get_status(p, f[0], &st) == 0 && st.nonblock;
    hidx_t two = handle_dup(p, f[0], RIGHT_READ | RIGHT_WRITE);
    bool c3    = held_is(p, 33);
    int  own   = handle_move_to(p, f[0], two, false);       // onto its own second name
    bool c4    = held_is(p, 33) && handle_get_status(p, two, &st) == 0 && st.nonblock;
    int  shut  = handle_close(p, two);
    bool c5    = held_is(p, 17);
    held_proc_free(p);

    TEST_ASSERT(made && c0 && nb == 0, "two hyphae, one end of which does not wait");
    TEST_ASSERT(free_slot == 20 && c1, "onto a free number: counted once, and it still does not wait");
    TEST_ASSERT(gone, "the old number is free");
    TEST_ASSERT(taken == f[0] && c2, "onto a counted file: that one's page goes back and no more");
    TEST_ASSERT(two >= 0 && c3, "control: a second name costs nothing");
    TEST_ASSERT(own == two && c4, "onto its own second name: still counted once");
    TEST_ASSERT(shut == 0 && c5, "and it goes back with the last name");
}

void test_sys_hypha_held_until_released(void) {
    struct Proc  *p = held_proc(5), *kid = held_proc(5), *kid2 = held_proc(5);
    struct Spoor *c = spoor_alloc(&g_held_dev);
    if (!p || !kid || !kid2 || !c) {
        if (p) held_proc_free(p);
        if (kid) held_proc_free(kid);
        if (kid2) held_proc_free(kid2);
        if (c) spoor_clunk(c);
        TEST_ASSERT(false, "fixture");
        return;
    }
    hidx_t e[2];
    s64    rc = sys_hypha_for_proc(p, 0, 4096, e);
    hidx_t h  = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, c);
    if (h < 0) spoor_clunk(c);
    bool   all = held_is(p, 5);
    g_held_kid      = kid;
    g_held_parent   = p;
    g_held_in_close = false;
    (void)handle_close(p, h);
    bool   gone = held_is(p, 2);
    (void)handle_table_copy_into(kid2, p);
    bool   next = held_is(kid2, 2);
    held_proc_free(kid);
    held_proc_free(kid2);
    held_proc_free(p);

    TEST_ASSERT(rc == 0 && h >= 0 && all, "a hypha and a file of three pages");
    TEST_ASSERT(g_held_in_close, "while it closes the parent still pays, and a child born then does not");
    TEST_ASSERT(gone, "then nobody does");
    TEST_ASSERT(next, "and the next child's count is right too");
}

// The count is the handles' and not the references': a call in flight, or anything
// else that keeps the Spoor, holds no queue once the last handle has gone.
void test_sys_hypha_held_ends_with_the_last_handle(void) {
    struct Proc *p = held_proc(1000);
    TEST_ASSERT(p != NULL, "proc_alloc");
    hidx_t e[2];
    s64 rc = sys_hypha_for_proc(p, 0, HYPHA_QUEUE_MAX, e);
    struct Handle in_call = { 0 };
    bool got   = handle_get(p, e[0], &in_call) == 0;
    u64  pages = test_free_pages_settled();
    int  cl    = handle_close(p, e[0]);
    u64  back  = test_free_pages_settled() - pages;
    bool cnt   = held_is(p, 64);
    u8   b[4];
    s64  peer  = sys_read_for_proc(p, e[1], b, sizeof(b));
    long call  = got ? devhypha.read(in_call.obj, b, sizeof(b), 0) : 0;
    if (got) handle_put(&in_call);
    held_proc_free(p);

    TEST_ASSERT(rc == 0 && got && cl == 0, "a handle closes under a call that uses it");
    TEST_ASSERT(cnt, "the Proc stops paying for its queue");
    TEST_EXPECT_EQ(back, (u64)64, "because the queue is free");
    TEST_EXPECT_EQ(peer, (s64)0, "the other end sees the close at once");
    TEST_EXPECT_EQ(call, (long)-T_E_BADF, "and the call finds its descriptor closed");
}

// p resolves names from the runner's root.
static bool held_proc_root(struct Proc *p) {
    struct Spoor *root = territory_root_ref(current_thread()->proc->territory);
    p->territory = territory_alloc();
    bool ok = root && p->territory && territory_chroot(p->territory, root) == 0;
    if (root) spoor_clunk(root);
    return ok;
}

// A child pays from birth for what it is given.
void test_sys_hypha_held_by_a_child(void) {
    struct Proc *p = held_proc(32), *kid = held_proc(32);
    if (!p || !kid) {
        if (p) held_proc_free(p);
        if (kid) held_proc_free(kid);
        TEST_ASSERT(false, "proc_alloc");
        return;
    }
    hidx_t e[2];
    s64    rc = sys_hypha_for_proc(p, 0, 0, e);
    hidx_t d  = handle_dup(p, e[0], RIGHT_READ);

    // fork: the same files, each once.
    int  copied = handle_table_copy_into(kid, p);
    bool forked = held_is(kid, 32) && held_is(p, 32);
    (void)handle_close(kid, e[0]);
    (void)handle_close(kid, d);
    bool apart  = held_is(kid, 16) && held_is(p, 32);

    // A spawn's child: the files are in its table before it can run.
    const u32 both[2] = { (u32)e[0], (u32)e[1] }, same[2] = { (u32)e[0], (u32)d };
    struct handle_endowment give = { .from = p, .fds = same, .n = 2, .limit = 16 };
    struct Proc *born = held_proc(32), *full = held_proc(32);
    int  twice = born ? handle_table_endow(born, &give) : -1;
    bool once  = born && held_is(born, 16);
    if (born) (void)handle_close(born, 0);
    bool still = born && held_is(born, 16);
    if (born) (void)handle_close(born, 1);
    bool none  = born && held_is(born, 0);
    give.fds   = both;
    give.limit = 31;
    int  over  = full ? handle_table_endow(full, &give) : 0;
    bool empty = full && held_is(full, 0) && handle_table_count(full->handles) == 0;
    if (born) held_proc_free(born);
    if (full) held_proc_free(full);

    // And from the call: refused before there is a child.
    bool rooted = held_proc_root(p);
    u64  spoors = spoor_total_allocated() - spoor_total_freed();
    p->page_budget = 31;
    int  big   = sys_spawn_with_fds_for_proc(p, "/bin/hello", 10, both, 2);
    int  big2  = sys_spawn_full_for_proc(p, "/bin/hello", 10, both, 2, 0);
    bool after = held_is(p, 32) &&
                 spoor_total_allocated() - spoor_total_freed() == spoors;
    p->page_budget = 32;
    int  fits  = sys_spawn_with_fds_for_proc(p, "/bin/hello", 10, both, 2);
    int  st    = -1;
    bool ended = fits > 0 && wait_pid_for(fits, 0, &st) == fits;
    held_proc_free(kid);
    s64 wr = sys_write_for_proc(p, e[0], (const u8 *)"x", 1);
    held_proc_free(p);

    TEST_ASSERT(rc == 0 && d >= 0, "a hypha and a second handle on one end");
    TEST_ASSERT(copied == 3 && forked, "a forked child pays for the same files, each once");
    TEST_ASSERT(apart, "and for its own handles only");
    TEST_ASSERT(twice == 0 && once, "a spawned one too, though it gets one end twice");
    TEST_ASSERT(still && none, "until it has closed both");
    TEST_ASSERT(over == -T_E_NOMEM && empty, "more than it may hold: ENOMEM, and none of them");
    TEST_ASSERT(rooted, "fixture: a namespace with a program in it");
    TEST_ASSERT(big == -T_E_NOMEM && big2 == -T_E_NOMEM, "a spawn that gives too much: ENOMEM");
    TEST_ASSERT(after, "no refusal kept or dropped anything");
    TEST_ASSERT(ended, "control: at the limit there is a child");
    TEST_EXPECT_EQ(wr, (s64)1, "and both ends still work");
}

// While a spawn looks its program up it can wait for a server of the spawner's own.
// It holds none of the files then: one that is closed under it ends there and then.
static struct Proc *g_hx_proc;
static hidx_t       g_hx_close, g_hx_peer;
static bool         g_hx_walked, g_hx_counted;
static s64          g_hx_read;
static struct Walkqid *hx_dev_walk(struct Spoor *c, struct Spoor *nc, const char **name, int n) {
    (void)c; (void)nc; (void)name; (void)n;
    if (!g_hx_walked) {
        u8 b;
        g_hx_walked  = handle_close(g_hx_proc, g_hx_close) == 0;
        g_hx_counted = held_is(g_hx_proc, 1);
        g_hx_read    = sys_read_for_proc(g_hx_proc, g_hx_peer, &b, 1);
    }
    return NULL;
}
static struct Dev g_hx_dev = { .dc = 'h', .name = "slow tree", .walk = hx_dev_walk,
                               .close = held_dev_close };

void test_sys_hypha_no_file_is_on_its_way(void) {
    struct Proc  *p    = held_proc(32);
    struct Spoor *tree = spoor_alloc(&g_hx_dev);
    hidx_t e[2] = { -1, -1 };
    bool fixture = p && tree && sys_hypha_for_proc(p, 0, 4096, e) == 0 &&
                   handle_set_nonblock(p, e[1], true) == 0 &&
                   (p->territory = territory_alloc()) != NULL;
    int  rc = 0, gone = 0;
    bool rooted = false;
    if (fixture) {
        tree->qid.type = QTDIR;
        fixture = territory_chroot(p->territory, tree) == 0;
        g_hx_proc    = p;
        g_hx_close   = e[0];
        g_hx_peer    = e[1];
        g_hx_walked  = g_hx_counted = false;
        g_hx_read    = -7777;
        const u32 fd = (u32)e[0];
        rc = sys_spawn_with_fds_for_proc(p, "/prog", 5, &fd, 1);
        territory_unref(p->territory);
        p->territory = NULL;
        rooted = held_proc_root(p);
        gone   = sys_spawn_with_fds_for_proc(p, "/bin/hello", 10, &fd, 1);
    }
    if (tree) spoor_clunk(tree);
    if (p) held_proc_free(p);

    TEST_ASSERT(fixture && rooted, "fixture");
    TEST_ASSERT(rc < 0 && g_hx_walked, "the lookup ran, and closed the file");
    TEST_ASSERT(g_hx_counted, "which the spawner then pays for no longer");
    TEST_EXPECT_EQ(g_hx_read, (s64)0, "because it has ended: its peer reads the end");
    TEST_EXPECT_EQ(gone, -1, "and a spawn that names it now finds no file");
}

// The byte I/O calls from EL0's side: a child with memory of its own, its real
// handlers, and no kernel buffer to be had. Kernel tests run as the system
// principal, which the budget exempts, so the child gives that up first.
#define HS_LEGS 40
static volatile s64 g_hs[HS_LEGS];
static u32 g_hs_n;

static s64 hs_call(u64 nr, u64 a, u64 b, u64 c) {
    struct exception_context x;
    for (int i = 0; i < 31; i++) x.regs[i] = 0;
    x.regs[0] = a;
    x.regs[1] = b;
    x.regs[2] = c;
    x.regs[8] = nr;
    TEST_SYSCALL_DISPATCH(&x);
    return (s64)x.regs[0];
}
static void hs_note(s64 v) {
    if (g_hs_n < HS_LEGS) g_hs[g_hs_n++] = v;
}
// A child still in a call when the budget is spent waits where it should not: it is
// ended, and the test fails.
#define HS_BUDGET_NS TEST_YIELD_BUDGET_NS
static bool hs_run(void (*child)(void *)) {
    g_hs_n = 0;
    for (u32 i = 0; i < HS_LEGS; i++) g_hs[i] = -7777;
    int pid = rfork(RFPROC, child, NULL), st = -1, got = 0;
    if (pid <= 0) return false;
    struct test_limit end = test_limit(HS_BUDGET_NS);
    while ((got = wait_pid_for(pid, WAIT_WNOHANG, &st)) == 0 && test_limit_left(&end)) sched();
    if (got != 0) return got == pid && st == 0;
    struct Proc *c = proc_find_by_pid(pid);         // ours to reap, so it is there
    irq_state_t  s = proc_table_lock_acquire();
    if (c && c->state == PROC_STATE_ALIVE) proc_group_terminate(c, NOTE_SIG_KILL, "killed");
    proc_table_lock_release(s);
    (void)wait_pid_for(pid, 0, &st);
    return false;
}

// No kernel buffer past a page for p's calls: its budget is used up, and the pool
// they would then come out of has one page left. The caller touched its memory before.
static u32 g_hs_parked;
static bool hs_room_end(struct Proc *p) {
    (void)image_cache_evict_idle_for_test();
    u32 used = capacity_pool_charged(), all = capacity_pool_pages();
    if (all < used + 2u) return false;
    g_hs_parked = all - used - 1u;
    capacity_pool_park_for_test(g_hs_parked);
    __atomic_store_n(&p->bounce_bytes, (u64)PROC_BOUNCE_MAX, __ATOMIC_RELAXED);
    return true;
}
static void hs_room_back(struct Proc *p) {
    capacity_pool_unpark_for_test(g_hs_parked);
    g_hs_parked = 0;
    __atomic_store_n(&p->bounce_bytes, 0, __ATOMIC_RELAXED);
}

static void hs_shorten_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    hidx_t e[2], rd = -1, wr = -1;
    const u64 freed = hypha_total_freed();
    s64 va = sys_burrow_attach_for_proc(self, 64 * KIB);
    if (va <= 0 || sys_hypha_for_proc(self, 0, 0, e) != 0 ||
        sys_pipe_for_proc(self, &rd, &wr) != 0 || !test_user_pages_in((u64)va, 64 * KIB) ||
        handle_set_nonblock(self, wr, true) != 0 ||
        handle_set_nonblock(self, e[1], true) != 0) exits("fixture");
    self->principal_id = 0x1234u;
    const u64 u = (u64)va;

    hs_note(hs_call(SYS_WRITE, (u64)e[0], u, 8 * KIB));         // 0  with a buffer
    hs_note(hs_call(SYS_READ, (u64)e[1], u, 64 * KIB));         // 1

    if (!hs_room_end(self)) exits("fixture");
    hs_note(hs_call(SYS_WRITE, (u64)e[0], u, 8 * KIB));         // 2  without one
    hs_note(hs_call(SYS_READ, (u64)e[1], u, 64 * KIB));         // 3
    hs_note(hs_call(SYS_WRITE, (u64)e[0], u, 4 * KIB));         // 4  needs none
    hs_note(hs_call(SYS_READ, (u64)e[1], u, 64 * KIB));         // 5
    hs_note(hs_call(SYS_READ, (u64)e[1], u, 4 * KIB));          // 6
    hs_note(hs_call(SYS_READ, (u64)e[1], u, 4 * KIB));          // 7
    hs_note(hs_call(SYS_WRITE, (u64)wr, u, 8 * KIB));           // 8  a pipe
    hs_note(hs_call(SYS_READ, (u64)rd, u, 8 * KIB));            // 9
    hs_note(hs_call(SYS_WRITE, 900, u, 8 * KIB));               // 10 no file
    hs_note(hs_call(SYS_READ, 900, u, 8 * KIB));                // 11
    hs_note((s64)__atomic_load_n(&self->bounce_bytes, __ATOMIC_RELAXED));   // 12
    hs_room_back(self);

    hs_note(hs_call(SYS_WRITE, (u64)e[0], u, 33 * KIB));        // 13
    hs_note(hs_call(SYS_READ, (u64)e[1], u, 64 * KIB));         // 14
    hs_note((s64)__atomic_load_n(&self->bounce_bytes, __ATOMIC_RELAXED));   // 15

    // The budget alone used up: the pool has room for the call.
    __atomic_store_n(&self->bounce_bytes, (u64)PROC_BOUNCE_MAX, __ATOMIC_RELAXED);
    hs_note(hs_call(SYS_WRITE, (u64)e[0], u, 8 * KIB));         // 16
    hs_note(hs_call(SYS_READ, (u64)e[1], u, 64 * KIB));         // 17
    hs_note((s64)__atomic_load_n(&self->bounce_bytes, __ATOMIC_RELAXED));   // 18
    __atomic_store_n(&self->bounce_bytes, 0, __ATOMIC_RELAXED);

    // An end is shut with its last handle, whoever still refers to it. What a failed call
    // had kept shows in the hypha, which is then never freed.
    hs_note(hs_call(SYS_CLOSE, (u64)e[0], 0, 0));               // 19
    hs_note(hs_call(SYS_READ, (u64)e[1], u, 4 * KIB));          // 20
    hs_note(hs_call(SYS_CLOSE, (u64)e[1], 0, 0));               // 21
    hs_note((s64)(hypha_total_freed() - freed));                // 22
    hs_note(sys_hypha_for_proc(self, 0, 0, e));                 // 23
    if (!hs_room_end(self)) exits("fixture");
    hs_note(hs_call(SYS_READ, (u64)e[1], u, 64 * KIB));         // 24
    hs_room_back(self);
    hs_note(hs_call(SYS_CLOSE, (u64)e[1], 0, 0));               // 25
    hs_note(hs_call(SYS_WRITE, (u64)e[0], u, 1));               // 26
    hs_note(hs_call(SYS_CLOSE, (u64)e[0], 0, 0));               // 27
    hs_note((s64)(hypha_total_freed() - freed));                // 28
    self->principal_id = PRINCIPAL_SYSTEM;
    exits("ok");
}

void test_sys_hypha_calls_are_never_shortened(void) {
    TEST_ASSERT(hs_run(hs_shorten_child), "the child ran its calls");
    TEST_EXPECT_EQ(g_hs[0], (s64)8192, "control: a message past 4 KiB, with a kernel buffer");
    TEST_EXPECT_EQ(g_hs[1], (s64)8192, "control: read whole");
    TEST_EXPECT_EQ(g_hs[2], (s64)-T_E_NOMEM, "with none the write fails");
    TEST_EXPECT_EQ(g_hs[3], (s64)-T_E_NOMEM, "and so does a read that would need one");
    TEST_EXPECT_EQ(g_hs[4], (s64)4096, "a message of 4 KiB needs none");
    TEST_EXPECT_EQ(g_hs[5], (s64)-T_E_NOMEM, "a large read still fails, with a message waiting");
    TEST_EXPECT_EQ(g_hs[6], (s64)4096, "and took nothing: it is all there");
    TEST_EXPECT_EQ(g_hs[7], (s64)-T_E_AGAIN, "nor did the failed write send part of itself");
    TEST_EXPECT_EQ(g_hs[8], (s64)4096, "control: a pipe's write is shortened");
    TEST_EXPECT_EQ(g_hs[9], (s64)4096, "control: and its read");
    TEST_EXPECT_EQ(g_hs[10], (s64)-T_E_BADF, "a number with no file is EBADF there too");
    TEST_EXPECT_EQ(g_hs[11], (s64)-T_E_BADF, "both ways");
    TEST_EXPECT_EQ(g_hs[12], (s64)PROC_BOUNCE_MAX, "the budget is as it was");
    TEST_EXPECT_EQ(g_hs[13], (s64)-T_E_MSGSIZE, "past the largest message: EMSGSIZE");
    TEST_EXPECT_EQ(g_hs[14], (s64)-T_E_AGAIN, "nothing was sent");
    TEST_EXPECT_EQ(g_hs[15], (s64)0, "and every charge was given back");
    TEST_EXPECT_EQ(g_hs[16], (s64)8192, "with the budget used up and room in the pool it goes");
    TEST_EXPECT_EQ(g_hs[17], (s64)8192, "as one message, and is read as one");
    TEST_EXPECT_EQ(g_hs[18], (s64)PROC_BOUNCE_MAX, "the budget counts none of it");
    TEST_EXPECT_EQ(g_hs[19], (s64)0, "the end that the failed write went to closes");
    TEST_EXPECT_EQ(g_hs[20], (s64)0, "and the other reads the end");
    TEST_EXPECT_EQ(g_hs[21], (s64)0, "which closes too");
    TEST_EXPECT_EQ(g_hs[22], (s64)1, "and the hypha is freed: the write kept nothing");
    TEST_EXPECT_EQ(g_hs[23], (s64)0, "a second hypha");
    TEST_EXPECT_EQ(g_hs[24], (s64)-T_E_NOMEM, "whose read finds no buffer");
    TEST_EXPECT_EQ(g_hs[25], (s64)0, "that end closes");
    TEST_EXPECT_EQ(g_hs[26], (s64)-T_E_PIPE, "and the other can write no more");
    TEST_EXPECT_EQ(g_hs[27], (s64)0, "it closes too");
    TEST_EXPECT_EQ(g_hs[28], (s64)2, "and that hypha is freed: nor did the read");
}

// readv and writev of a Linux Proc, and SYS_VECTOR_IO: one call, one transfer.
#define HV_ARRAY  0u            // the iovec array, in the child's memory
#define HV_DATA   4096u         // and the bytes its entries name
static struct { u64 base, len; } g_hv_iov[8];

static bool hv_put(u64 u, u32 count) {
    return uaccess_copy_out(u + HV_ARRAY, (const u8 *)g_hv_iov, count * sizeof(g_hv_iov[0])) == 0;
}
static void hv_entry(u32 i, u64 base, u64 len) {
    g_hv_iov[i].base = base;
    g_hv_iov[i].len  = len;
}
static bool g_hv_native;
static s64 hv_raw(u64 linux_nr, hidx_t fd, u64 at, u64 count) {
    if (!g_hv_native) return hs_call(linux_nr, (u64)fd, at, count);
    struct exception_context x;
    for (int i = 0; i < 31; i++) x.regs[i] = 0;
    x.regs[0] = (u64)fd;
    x.regs[1] = at;
    x.regs[2] = count;
    x.regs[4] = linux_nr == VIV_LINUX_WRITEV ? SYS_VECTOR_WRITE : 0;
    x.regs[8] = SYS_VECTOR_IO;
    TEST_SYSCALL_DISPATCH(&x);
    return (s64)x.regs[0];
}
static s64 hv_call(u64 linux_nr, hidx_t fd, u64 u, u32 count) {
    if (!hv_put(u, count)) return -7776;
    return hv_raw(linux_nr, fd, u + HV_ARRAY, count);
}

// A read that always fills what it is given. With `stored` unset it stands for a
// file that can make its reader wait, and a second read of it might never return.
static u32 g_hv_reads;
static long hv_dev_read(struct Spoor *c, void *buf, long n, s64 off) {
    (void)c; (void)off;
    g_hv_reads++;
    for (long i = 0; i < n; i++) ((u8 *)buf)[i] = (u8)g_hv_reads;
    return n;
}
static int hv_dev_close(struct Spoor *c) { (void)c; return 0; }
static bool hv_dev_stored(struct Spoor *c) { (void)c; return true; }
static struct Dev g_hv_dev[2] = {
    { .dc = 'h', .name = "waits", .read = hv_dev_read, .close = hv_dev_close },
    { .dc = 'h', .name = "stored", .read = hv_dev_read, .close = hv_dev_close, .stored = hv_dev_stored },
};

static void hv_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    hidx_t e[2], rd = -1, wr = -1;
    s64 va = sys_burrow_attach_for_proc(self, 256 * KIB);
    if (va <= 0 || sys_hypha_for_proc(self, 0, 0, e) != 0 ||
        sys_pipe_for_proc(self, &rd, &wr) != 0 ||
        !test_user_pages_in((u64)va, 256 * KIB)) exits("fixture");
    if (handle_set_nonblock(self, e[1], true) != 0 || handle_set_nonblock(self, rd, true) != 0 ||
        handle_set_nonblock(self, wr, true) != 0) exits("fixture");
    const u64 u = (u64)va, d = u + HV_DATA;
    hy_fill(hy_buf()->out, 9, 3000);
    if (uaccess_copy_out(d, hy_buf()->out, 3000) != 0) exits("fixture");
    if (!g_hv_native) self->phenotype = PHENO_LINUX;

    // Three entries, one of them empty, make one message.
    hv_entry(0, d, 1000);
    hv_entry(1, 0, 0);
    hv_entry(2, d + 1000, 2000);
    hs_note(hv_call(VIV_LINUX_WRITEV, e[0], u, 3));             // 0
    hs_note(sys_read_for_proc(self, e[1], hy_buf()->in, sizeof(hy_buf()->in))); // 1
    hs_note(hy_same(hy_buf()->in, 9, 0, 3000));                         // 2

    // One message fills the first entry exactly; a second one waits.
    hs_note(sys_write_for_proc(self, e[0], hy_buf()->out, 100));        // 3
    hs_note(sys_write_for_proc(self, e[0], hy_buf()->out + 100, 50));   // 4
    hv_entry(0, d + 8000, 100);
    hv_entry(1, d + 9000, 100);
    hs_note(hv_call(VIV_LINUX_READV, e[1], u, 2));              // 5
    hs_note(sys_read_for_proc(self, e[1], hy_buf()->in, sizeof(hy_buf()->in))); // 6

    // One message over two entries.
    hs_note(sys_write_for_proc(self, e[0], hy_buf()->out, 150));        // 7
    hs_note(hv_call(VIV_LINUX_READV, e[1], u, 2));              // 8
    bool landed = uaccess_copy_in(hy_buf()->in, d + 8000, 100) == 0 && hy_same(hy_buf()->in, 9, 0, 100) &&
                  uaccess_copy_in(hy_buf()->in, d + 9000, 50) == 0 && hy_same(hy_buf()->in, 9, 100, 50);
    hs_note(landed);                                            // 9

    // An address that does not answer: nothing is sent.
    hv_entry(0, d, 100);
    hv_entry(1, u + 256 * KIB + (1ull << 30), 100);
    hs_note(hv_call(VIV_LINUX_WRITEV, e[0], u, 2));             // 10
    hs_note(sys_read_for_proc(self, e[1], hy_buf()->in, sizeof(hy_buf()->in))); // 11
    // Longer than any message, and than the staging buffer.
    hv_entry(0, d, 100 * KIB);
    hv_entry(1, d, 100 * KIB);
    hs_note(hv_call(VIV_LINUX_WRITEV, e[0], u, 2));             // 12

    // A pipe holds what the first entry asks for and no more: that is the answer.
    hs_note(sys_write_for_proc(self, wr, hy_buf()->out, 100));          // 13
    hv_entry(0, d + 8000, 100);
    hv_entry(1, d + 9000, 100);
    if (handle_set_nonblock(self, rd, false) != 0) exits("fixture");
    hs_note(hv_call(VIV_LINUX_READV, rd, u, 2));                // 14
    if (handle_set_nonblock(self, rd, true) != 0) exits("fixture");
    // 1000 bytes are free: 600 and 600 go together or not at all.
    hs_note(sys_write_for_proc(self, wr, hy_buf()->out, 3096));         // 15
    hv_entry(0, d, 600);
    hv_entry(1, d, 600);
    hs_note(hv_call(VIV_LINUX_WRITEV, wr, u, 2));               // 16
    hs_note(sys_read_for_proc(self, rd, hy_buf()->in, sizeof(hy_buf()->in)));   // 17
    hs_note(hv_call(VIV_LINUX_WRITEV, wr, u, 2));               // 18
    hs_note(sys_read_for_proc(self, rd, hy_buf()->in, sizeof(hy_buf()->in)));   // 19

    // The domain is judged first, and an empty call still looks the file up.
    hs_note(hv_call(VIV_LINUX_WRITEV, 900, u, 2));              // 20
    hv_entry(0, 0, 0);
    hs_note(hv_call(VIV_LINUX_WRITEV, 900, u, 1));              // 21
    hs_note(hv_call(VIV_LINUX_WRITEV, wr, u, 1));               // 22
    hs_note(hv_raw(VIV_LINUX_READV, rd, u,
                   (g_hv_native ? SYS_VECTOR_MAX : VIV_UIO_MAXIOV) + 1)); // 23

    // No kernel buffer for more than 4 KiB: a message is refused, never cut.
    hs_note(sys_write_for_proc(self, e[0], hy_buf()->out, 150));        // 24
    self->principal_id = 0x1234u;
    if (!hs_room_end(self)) exits("fixture");
    hv_entry(0, d, 5000);
    hv_entry(1, d, 3000);
    hs_note(hv_call(VIV_LINUX_WRITEV, e[0], u, 2));             // 25
    hs_note(hv_call(VIV_LINUX_READV, e[1], u, 2));              // 26
    hs_note(hv_call(VIV_LINUX_WRITEV, wr, u, 2));               // 27
    hs_note((s64)__atomic_load_n(&self->bounce_bytes, __ATOMIC_RELAXED)); // 28
    // A read that filled the 4 KiB there are, on a file that can wait and one that cannot.
    s64 full[2];
    u32 reads[2];
    for (u32 i = 0; i < 2; i++) {
        struct Spoor *c = spoor_alloc(&g_hv_dev[i]);
        hidx_t h = c ? handle_alloc(self, KOBJ_SPOOR, RIGHT_READ, c) : -1;
        if (h < 0) exits("fixture");
        g_hv_reads = 0;
        full[i]  = hv_call(VIV_LINUX_READV, h, u, 2);
        reads[i] = g_hv_reads;
        (void)handle_close(self, h);
    }
    hs_room_back(self);
    hs_note(sys_read_for_proc(self, e[1], hy_buf()->in, sizeof(hy_buf()->in))); // 29
    hs_note(sys_read_for_proc(self, e[1], hy_buf()->in, sizeof(hy_buf()->in))); // 30
    hs_note(hv_call(VIV_LINUX_WRITEV, e[0], u, 2));             // 31
    hs_note(sys_read_for_proc(self, e[1], hy_buf()->in, sizeof(hy_buf()->in))); // 32
    for (u32 i = 0; i < 2; i++) {
        hs_note(full[i]);                                       // 33, 35
        hs_note(reads[i]);                                      // 34, 36
    }
    self->principal_id = PRINCIPAL_SYSTEM;

    self->phenotype = PHENO_NATIVE;
    exits("ok");
}

static void hv_expect(bool native) {
    g_hv_native = native;
    const bool ran = hs_run(hv_child);
    g_hv_native = false;               // the tests after this one make Linux calls
    TEST_ASSERT(ran, "the child ran its calls");
    TEST_EXPECT_EQ(g_hs[0], (s64)3000, "writev of three entries");
    TEST_EXPECT_EQ(g_hs[1], (s64)3000, "is one message");
    TEST_EXPECT_EQ(g_hs[2], (s64)1, "of all their bytes in order");
    TEST_ASSERT(g_hs[3] == 100 && g_hs[4] == 50, "fixture: two messages");
    TEST_EXPECT_EQ(g_hs[5], (s64)100, "readv returns one, though it had room for both");
    TEST_EXPECT_EQ(g_hs[6], (s64)50, "and leaves the other");
    TEST_EXPECT_EQ(g_hs[7], (s64)150, "fixture: one message");
    TEST_EXPECT_EQ(g_hs[8], (s64)150, "readv spreads it over its entries");
    TEST_EXPECT_EQ(g_hs[9], (s64)1, "each byte in its place");
    TEST_EXPECT_EQ(g_hs[10], (s64)-T_E_FAULT, "an entry that does not answer: EFAULT");
    TEST_EXPECT_EQ(g_hs[11], (s64)-T_E_AGAIN, "and no part of the message was sent");
    TEST_EXPECT_EQ(g_hs[12], (s64)-T_E_MSGSIZE, "a total past the largest message: EMSGSIZE");
    TEST_EXPECT_EQ(g_hs[13], (s64)100, "fixture: 100 bytes in a pipe");
    TEST_EXPECT_EQ(g_hs[14], (s64)100, "a blocking readv returns them, and does not wait for more");
    TEST_EXPECT_EQ(g_hs[15], (s64)3096, "fixture: a pipe with 1000 bytes free");
    TEST_EXPECT_EQ(g_hs[16], (s64)-T_E_AGAIN, "a writev of 1200, under PIPE_BUF, is atomic: none of it goes");
    TEST_EXPECT_EQ(g_hs[17], (s64)3096, "the pipe holds only what it held");
    TEST_EXPECT_EQ(g_hs[18], (s64)1200, "control: with room it goes whole");
    TEST_EXPECT_EQ(g_hs[19], (s64)1200, "control: all of it");
    TEST_EXPECT_EQ(g_hs[20], (s64)-T_E_BADF, "no such file: EBADF");
    TEST_EXPECT_EQ(g_hs[21], (s64)-T_E_BADF, "an empty call too");
    TEST_EXPECT_EQ(g_hs[22], (s64)0, "which on a live file answers 0");
    TEST_EXPECT_EQ(g_hs[23], (s64)-T_E_INVAL, "too many entries: EINVAL");
    TEST_EXPECT_EQ(g_hs[24], (s64)150, "fixture: one message");
    TEST_EXPECT_EQ(g_hs[25], (s64)-T_E_NOMEM, "with no kernel buffer a writev of 8000 fails");
    TEST_EXPECT_EQ(g_hs[26], (s64)-T_E_NOMEM, "and so does a readv that would need one");
    TEST_EXPECT_EQ(g_hs[27], (s64)4096, "control: a pipe's writev is shortened");
    TEST_EXPECT_EQ(g_hs[28], (s64)PROC_BOUNCE_MAX, "the budget is as it was");
    TEST_EXPECT_EQ(g_hs[29], (s64)150, "the readv took nothing");
    TEST_EXPECT_EQ(g_hs[30], (s64)-T_E_AGAIN, "and the writev sent no part of itself");
    TEST_EXPECT_EQ(g_hs[31], (s64)8000, "control: with a buffer it goes");
    TEST_EXPECT_EQ(g_hs[32], (s64)8000, "as one message");
    TEST_ASSERT(g_hs[33] == 4096 && g_hs[34] == 1, "a file that can wait is read once, though its read was full");
    TEST_ASSERT(g_hs[35] == 8000 && g_hs[36] == 2, "control: one that cannot is read to the end");
}

void test_sys_hypha_vectored_call_is_one_transfer(void) { hv_expect(false); }
void test_sys_hypha_native_vector_is_one_transfer(void) { hv_expect(true); }

// The longest vectored write: 1024 entries that all name the same memory, to a file
// that takes everything at once, as /dev/null does.
#define HW_ENTRY (256 * KIB)
static u32  g_hw_writes, g_hw_die_at;
static bool g_hw_beside;
static long hw_dev_write(struct Spoor *c, const void *buf, long n, s64 off) {
    (void)c; (void)buf; (void)off;
    if (++g_hw_writes == 1 && g_hw_die_at == 0) (void)test_beside_start();
    if (test_beside_ran()) g_hw_beside = true;
    if (g_hw_writes == g_hw_die_at)
        __atomic_store_n(&current_thread()->proc->group_exit_msg, "killed", __ATOMIC_RELEASE);
    return n;
}
static struct Dev g_hw_dev = { .dc = 'h', .name = "takes all", .write = hw_dev_write,
                               .close = hv_dev_close };

static void hw_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    struct Spoor *c = spoor_alloc(&g_hw_dev);
    hidx_t h = c ? handle_alloc(self, KOBJ_SPOOR, RIGHT_WRITE, c) : -1;
    s64 va = sys_burrow_attach_for_proc(self, HW_ENTRY);
    if (h < 0 || va <= 0) exits("fixture");
    const u64 u = (u64)va;
    hv_entry(0, u, HW_ENTRY);
    for (u32 i = 0; i < VIV_UIO_MAXIOV; i++)
        if (uaccess_copy_out(u + i * sizeof(g_hv_iov[0]), (const u8 *)g_hv_iov,
                             sizeof(g_hv_iov[0])) != 0) exits("fixture");
    self->phenotype = PHENO_LINUX;

    g_hw_beside = false;
    g_hw_die_at = 0;
    g_hw_writes = 0;
    hs_note(hs_call(VIV_LINUX_WRITEV, (u64)h, u, VIV_UIO_MAXIOV));  // 0
    hs_note(g_hw_writes);                                           // 1
    hs_note(g_hw_beside);                                           // 2
    g_hw_die_at = 5;
    g_hw_writes = 0;
    s64 rc = hs_call(VIV_LINUX_WRITEV, (u64)h, u, VIV_UIO_MAXIOV);
    __atomic_store_n(&self->group_exit_msg, NULL, __ATOMIC_RELEASE);
    hs_note(rc);                                                    // 3
    hs_note(g_hw_writes);                                           // 4
    hs_note(hs_call(VIV_LINUX_WRITEV, (u64)h, u, 3));               // 5

    self->phenotype = PHENO_NATIVE;
    exits("ok");
}

void test_sys_hypha_long_vectored_call_ends(void) {
    bool ran = hs_run(hw_child);
    bool beside = test_beside_end();
    TEST_ASSERT(ran, "the child ran its calls");
    TEST_ASSERT(beside, "fixture: a thread was queued beside the first call");
    TEST_EXPECT_EQ(g_hs[0], (s64)(VIV_UIO_MAXIOV * (u64)HW_ENTRY), "256 MiB in one call");
    TEST_EXPECT_EQ(g_hs[1], (s64)(VIV_UIO_MAXIOV * (u64)HW_ENTRY / SYS_RW_MAX),
                   "in steps of a full buffer, each of them one write");
    TEST_EXPECT_EQ(g_hs[2], (s64)1, "and it gives its CPU to a thread that waits for it");
    TEST_EXPECT_EQ(g_hs[3], (s64)(5 * (u64)SYS_RW_MAX), "killed in its fifth write, it says what went out");
    TEST_EXPECT_EQ(g_hs[4], (s64)5, "and makes no sixth");
    TEST_EXPECT_EQ(g_hs[5], (s64)(3 * HW_ENTRY), "control: a shorter one goes whole");
}

// A read waits with a buffer the size of a message, not of the caller's memory: a few
// threads that wait would otherwise use up what the process has for its sends.
static long g_hr_asked;
static u64  g_hr_bounce;
static long hr_dev_read(struct Spoor *c, void *buf, long n, s64 off) {
    (void)c; (void)off;
    g_hr_asked  = n;
    g_hr_bounce = __atomic_load_n(&current_thread()->proc->bounce_bytes, __ATOMIC_RELAXED);
    ((u8 *)buf)[0] = 1;
    return 1;
}
static struct Dev g_hr_dev[2] = {
    { .dc = 'h', .name = "messages", .read = hr_dev_read, .close = hv_dev_close, .whole_messages = 8192 },
    { .dc = 'h', .name = "bytes", .read = hr_dev_read, .close = hv_dev_close },
};
static void hr_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    s64 va = sys_burrow_attach_for_proc(self, 256 * KIB);
    if (va <= 0) exits("fixture");
    const u64 u = (u64)va;
    self->principal_id = 0x1234u;
    for (u32 i = 0; i < 2; i++) {
        struct Spoor *c = spoor_alloc(&g_hr_dev[i]);
        hidx_t h = c ? handle_alloc(self, KOBJ_SPOOR, RIGHT_READ, c) : -1;
        if (h < 0) exits("fixture");
        hs_note(hs_call(SYS_READ, (u64)h, u + HV_DATA, 64 * KIB));  // 0, 7
        hs_note(g_hr_asked);                                        // 1, 8
        hs_note((s64)g_hr_bounce);                                  // 2, 9
        self->phenotype = PHENO_LINUX;
        hv_entry(0, u + HV_DATA, 40 * KIB);
        hv_entry(1, u + HV_DATA, 24 * KIB);
        hs_note(hv_call(VIV_LINUX_READV, h, u, 2));                 // 3, 10
        self->phenotype = PHENO_NATIVE;
        hs_note(g_hr_asked);                                        // 4, 11
        hs_note((s64)g_hr_bounce);                                  // 5, 12
        hs_note((s64)__atomic_load_n(&self->bounce_bytes, __ATOMIC_RELAXED)); // 6, 13
    }
    self->principal_id = PRINCIPAL_SYSTEM;
    exits("ok");
}

void test_sys_hypha_a_read_holds_one_message(void) {
    TEST_ASSERT(hs_run(hr_child), "the child ran its calls");
    TEST_ASSERT(g_hs[0] == 1 && g_hs[1] == 8192 && g_hs[2] == 8192,
                "a read of 64 KiB, of a file whose largest message is 8: 8 are asked for and held");
    TEST_ASSERT(g_hs[3] == 1 && g_hs[4] == 8192 && g_hs[5] == 8192, "and so for a readv");
    TEST_ASSERT(g_hs[7] == 1 && g_hs[8] == 65536 && g_hs[9] == 65536, "control: a file of bytes, 64");
    TEST_ASSERT(g_hs[10] == 1 && g_hs[11] == 65536 && g_hs[12] == 65536, "control: and its readv");
    TEST_ASSERT(g_hs[6] == 0 && g_hs[13] == 0, "all of it is given back");
}

// =============================================================================
// Whose "do not wait" is: each holder's own.
// =============================================================================

static bool hn_set(struct Proc *p, hidx_t h) {
    struct handle_status st;
    return handle_get_status(p, h, &st) == 0 && st.nonblock;
}

// One call through a handle, on a thread of its own, so that a call which waits is an
// answer (HY_PENDING): it is ended then.
static struct { struct Proc *p; hidx_t h; bool write; u32 n; bool stuck; } g_hn;
static void hn_entry(void *arg) {
    (void)arg;
    s64 r = g_hn.write ? sys_write_for_proc(g_hn.p, g_hn.h, fx_hy_call()[0].buf, g_hn.n)
                       : sys_read_for_proc(g_hn.p, g_hn.h, fx_hy_call()[0].buf, g_hn.n);
    __atomic_store_n(&fx_hy_call()[0].rc, (long)r, __ATOMIC_RELEASE);
}
static long hn_call(struct Proc *p, hidx_t h, bool write, u32 n) {
    if (g_hn.stuck) return -7775;
    g_hn.p     = p;
    g_hn.h     = h;
    g_hn.write = write;
    g_hn.n     = n;
    __atomic_store_n(&fx_hy_call()[0].rc, HY_PENDING, __ATOMIC_RELEASE);
    if (!test_dying_start(&g_hy_slot[0], hn_entry, NULL, /*dead_now=*/false)) return -7776;
    TEST_YIELD_UNTIL_SOFT(hy_rc(0) != HY_PENDING || test_dying_parked(&g_hy_slot[0]));
    long r = hy_rc(0);
    if (r == HY_PENDING) test_dying_kill(&g_hy_slot[0]);
    g_hn.stuck = !hy_reap(0);
    return r;
}

void test_sys_hypha_each_holder_waits_or_not(void) {
    enum { AT = 40 };
    struct Proc *p = held_proc(1000), *kid = held_proc(1000), *born = held_proc(1000);
    hidx_t e[2] = { -1, -1 }, rd = -1, wr = -1, first = -1;
    bool fix = p && kid && born && sys_hypha_for_proc(p, 0, 4096, e) == 0 &&
               sys_pipe_for_proc(p, &rd, &wr) == 0 &&
               (first = handle_dup_posix(p, e[1], 0, false)) >= 0;
    bool made = false, own = false, copied = false, over = false, reused = false, swap = false;
    bool pipe = false, forked = false, spawned = false, apart = false, shared = false;
    long r[8] = { 0 };
    g_hn.stuck = false;
    if (fix) {
        // One process, one end, several numbers.
        made = !hn_set(p, e[1]) && !hn_set(p, first);
        (void)handle_set_nonblock(p, e[1], true);
        own  = hn_set(p, e[1]) && !hn_set(p, first);
        hidx_t later = handle_dup_posix(p, e[1], 0, false);
        copied = hn_set(p, later) && handle_dup_to(p, e[1], AT, false) == AT && hn_set(p, AT);
        over   = handle_dup_to(p, first, AT, false) == AT && !hn_set(p, AT);
        (void)handle_close(p, later);
        reused = handle_dup_posix(p, first, later, false) == later && !hn_set(p, later);
        struct Handle was = { 0 }, in = { 0 };
        (void)handle_set_nonblock(p, AT, true);
        if (hn_set(p, AT) && handle_get(p, AT, &was) == 0 && handle_get(p, e[0], &in) == 0) {
            if (handle_replace(p, AT, was.obj, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, in.obj) == 0)
                swap = !hn_set(p, AT);
            else
                handle_put(&in);
        }
        handle_put(&was);

        // A pipe's is the open file's: every number shares it, and every process.
        hidx_t rd2 = handle_dup_posix(p, rd, 0, false);
        (void)handle_set_nonblock(p, rd, true);
        pipe = hn_set(p, rd) && hn_set(p, rd2);

        // Other processes: a fork's child has a copy, a spawn's starts afresh.
        forked  = handle_table_copy_into(kid, p) > 0 && hn_set(kid, e[1]) && !hn_set(kid, first) &&
                  hn_set(kid, rd);
        const u32 fd = (u32)e[1];
        struct handle_endowment give = { .from = p, .fds = &fd, .n = 1, .limit = 1000 };
        spawned = handle_table_endow(born, &give) == 0 && !hn_set(born, 0);
        (void)handle_set_nonblock(kid, e[1], false);
        (void)handle_set_nonblock(kid, rd, false);
        apart   = !hn_set(kid, e[1]) && hn_set(p, e[1]);
        shared  = !hn_set(kid, rd) && !hn_set(p, rd);

        // And calls do as their own handle says: on an empty queue, and on a full one.
        r[0] = hn_call(p, e[1], false, 64);
        r[1] = hn_call(p, first, false, 64);
        r[2] = hn_call(kid, e[1], false, 64);
        r[3] = hn_call(born, 0, false, 64);
        r[4] = hn_call(p, e[1], true, 2048);
        r[5] = hn_call(p, e[1], true, 2040);
        r[6] = hn_call(p, e[1], true, 64);
        r[7] = hn_call(born, 0, true, 64);
    }
    if (g_hn.stuck) return;             // the thread may still use the Procs
    if (p)    held_proc_free(p);
    if (kid)  held_proc_free(kid);
    if (born) held_proc_free(born);

    TEST_ASSERT(fix && made, "one end under two numbers, and calls through both wait");
    TEST_ASSERT(own, "told not to, one of them does not: the other is as it was");
    TEST_ASSERT(copied, "a duplicate starts as its source stands");
    TEST_ASSERT(over && reused, "and never as the number stood before");
    TEST_ASSERT(swap, "nor does a file swapped in at the number");
    TEST_ASSERT(pipe, "control: a pipe's two numbers share theirs");
    TEST_ASSERT(forked, "a fork's child has the parent's, number by number");
    TEST_ASSERT(spawned, "a file given at a spawn starts afresh");
    TEST_ASSERT(apart, "the child's change is its own");
    TEST_ASSERT(shared, "control: of a pipe it is the parent's too");
    TEST_EXPECT_EQ(r[0], (long)-T_E_AGAIN, "so the parent's read is answered");
    TEST_EXPECT_EQ(r[1], HY_PENDING, "one through its other number waits");
    TEST_EXPECT_EQ(r[2], HY_PENDING, "and the child's");
    TEST_EXPECT_EQ(r[3], HY_PENDING, "and the spawned one's");
    TEST_ASSERT(r[4] == 2048 && r[5] == 2040, "fixture: two messages fill the queue");
    TEST_EXPECT_EQ(r[6], (long)-T_E_AGAIN, "a write is answered where the handle says so");
    TEST_EXPECT_EQ(r[7], HY_PENDING, "and waits where it does not");
}

static void hn_child(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    hidx_t e[2];
    s64 va = sys_burrow_attach_for_proc(self, 64 * KIB);
    if (va <= 0 || sys_hypha_for_proc(self, 0, 0, e) != 0 ||
        handle_set_nonblock(self, e[1], true) != 0) exits("fixture");
    const u64 u = (u64)va;
    hs_note(hs_call(SYS_READ, (u64)e[1], u, 100));              // 0
    hs_note(hs_call(SYS_READ, (u64)e[1], u, 64 * KIB));         // 1
    hs_note(hs_call(SYS_WRITE, (u64)e[1], u, 32 * KIB));        // 2
    hs_note(hs_call(SYS_WRITE, (u64)e[1], u, 28 * KIB));        // 3
    hs_note(hs_call(SYS_WRITE, (u64)e[1], u, 4 * KIB));         // 4
    hs_note(hs_call(SYS_WRITE, (u64)e[1], u, 8 * KIB));         // 5
    hv_entry(0, u + HV_DATA, 100);
    hv_entry(1, u + 2 * HV_DATA, 8 * KIB);
    self->phenotype = PHENO_LINUX;
    hs_note(hv_call(VIV_LINUX_READV, e[1], u, 2));              // 6
    hs_note(hv_call(VIV_LINUX_WRITEV, e[1], u, 2));             // 7
    self->phenotype = PHENO_NATIVE;
    exits("ok");
}

// Each way a call reaches the Dev carries what its handle says.
void test_sys_hypha_no_call_waits_when_told(void) {
    TEST_ASSERT(hs_run(hn_child), "every call came back");
    TEST_EXPECT_EQ(g_hs[0], (s64)-T_E_AGAIN, "a small read of an empty queue");
    TEST_EXPECT_EQ(g_hs[1], (s64)-T_E_AGAIN, "a large one");
    TEST_ASSERT(g_hs[2] == 32768 && g_hs[3] == 28672, "fixture: the other queue is nearly full");
    TEST_EXPECT_EQ(g_hs[4], (s64)-T_E_AGAIN, "a small write that finds no room");
    TEST_EXPECT_EQ(g_hs[5], (s64)-T_E_AGAIN, "a large one");
    TEST_EXPECT_EQ(g_hs[6], (s64)-T_E_AGAIN, "a readv");
    TEST_EXPECT_EQ(g_hs[7], (s64)-T_E_AGAIN, "a writev");
}

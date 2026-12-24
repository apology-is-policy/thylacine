// P6-pouch-wait-addr: SYS_TORPOR_WAIT / SYS_TORPOR_WAKE tests.
//
// Test layout:
//
//   - kproc-side (single-threaded) tests for paths that don't reach a
//     successful uaccess_load_u32: argument validation, EFAULT on an
//     unmapped user VA, WAKE on an empty bucket. The fault path refuses
//     to demand-page into kproc's TTBR0 (`p->as->pgtable_root == 0` short-
//     circuits userland_demand_page), so these tests cover the negative
//     paths only.
//
//   - Consumer-thread tests for paths that DO need the uaccess load to
//     succeed. The boot thread proc_alloc()s a fresh Proc, installs an
//     anon page in it via the burrow-attach API, then spawns a consumer
//     thread on that Proc. The consumer thread inherits the Proc's
//     TTBR0; uaccess_load_u32 demand-pages cleanly. (Two threads in one
//     Proc — a sibling-thread sharing the address space is the
//     pthread_create case sub-chunk 9 builds on; this test stands as
//     the v1.0 dress rehearsal.)
//
// Coverage:
//
//   torpor.wait_rejects_bad_args            — null Proc / null addr /
//                                              misaligned / above
//                                              USER_VA_TOP / timeout
//                                              over cap → -EINVAL
//   torpor.wait_rejects_unmapped_va         — valid user-VA shape, no
//                                              VMA → -EFAULT
//   torpor.wake_rejects_bad_args            — null Proc / bad addr
//                                              → -EINVAL
//   torpor.wake_empty_bucket_returns_zero   — no waiters → 0; count==0
//                                              → 0
//   torpor.wait_value_mismatch_fast_path    — consumer-thread test;
//                                              value != expected
//                                              → 0 without sleeping
//   torpor.wait_timeout_zero_returns_etimedout — consumer-thread test;
//                                              value == expected,
//                                              timeout_us == 0 → -ETIMEDOUT
//                                              via the tsleep
//                                              past-deadline-immediate path
//   torpor.wait_wake_handoff                — consumer-thread test;
//                                              full register-sleep-wake-
//                                              resume chain.

#include "test.h"

#include <thylacine/burrow.h>
#include <thylacine/dev.h>
#include <thylacine/addrspace.h>
#include <thylacine/exec.h>
#include <thylacine/handle.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>
#include <thylacine/thread.h>
#include <thylacine/torpor.h>
#include <thylacine/types.h>
#include <thylacine/vma.h>

#include "../../arch/arm64/gic.h"
#include "../../arch/arm64/timer.h"
#include "../../arch/arm64/uaccess.h"
#include <thylacine/syscall.h>

// ---------------------------------------------------------------------------
// torpor.wait_rejects_bad_args
// ---------------------------------------------------------------------------

void test_torpor_wait_rejects_bad_args(void) {
    TEST_EXPECT_EQ(sys_torpor_wait_for_proc(NULL, 0x10000000ull, 0, -1),
                   (s64)TORPOR_ERR_EINVAL,
        "wait with NULL Proc rejected");
    TEST_EXPECT_EQ(sys_torpor_wait_for_proc(kproc(), 0, 0, -1),
                   (s64)TORPOR_ERR_EINVAL,
        "wait with addr_va == 0 rejected");
    TEST_EXPECT_EQ(sys_torpor_wait_for_proc(kproc(), 0x10000001ull, 0, -1),
                   (s64)TORPOR_ERR_EINVAL,
        "wait with 1-byte-misaligned addr rejected");
    TEST_EXPECT_EQ(sys_torpor_wait_for_proc(kproc(), 0x10000002ull, 0, -1),
                   (s64)TORPOR_ERR_EINVAL,
        "wait with 2-byte-misaligned addr rejected");
    TEST_EXPECT_EQ(sys_torpor_wait_for_proc(kproc(), UACCESS_USER_VA_TOP, 0, -1),
                   (s64)TORPOR_ERR_EINVAL,
        "wait with addr == USER_VA_TOP rejected");
    TEST_EXPECT_EQ(
        sys_torpor_wait_for_proc(kproc(), UACCESS_USER_VA_TOP - 1, 0, -1),
        (s64)TORPOR_ERR_EINVAL,
        "wait with addr straddling USER_VA_TOP rejected");
    TEST_EXPECT_EQ(
        sys_torpor_wait_for_proc(kproc(), 0x10000000ull, 0,
                                 (s64)(TORPOR_MAX_TIMEOUT_US + 1ull)),
        (s64)TORPOR_ERR_EINVAL,
        "wait with timeout above the cap rejected");
}

// ---------------------------------------------------------------------------
// torpor.wait_rejects_unmapped_va
// ---------------------------------------------------------------------------

void test_torpor_wait_rejects_unmapped_va(void) {
    // F5 (P3 audit): the EFAULT contract depends on this test running
    // on a kproc thread — the user-VA load walks current's TTBR0; for
    // EFAULT to bite, current must be kproc (pgtable_root == 0 short-
    // circuits userland_demand_page). Pin the precondition.
    TEST_ASSERT(current_thread() != NULL &&
                current_thread()->proc == kproc(),
        "torpor.wait_rejects_unmapped_va must run on a kproc thread");

    // 0x10000000 is a valid user-VA shape but kproc has no VMA covering
    // it. uaccess_load_u32 → fault → demand-page refuses (kproc's
    // pgtable_root == 0) → uaccess returns -1 → torpor maps to -EFAULT.
    // This also exercises the userland_demand_page kproc-refusal path.
    TEST_EXPECT_EQ(
        sys_torpor_wait_for_proc(kproc(), 0x10000000ull, 0, -1),
        (s64)TORPOR_ERR_EFAULT,
        "wait on an unmapped user VA returns EFAULT");
}

// ---------------------------------------------------------------------------
// torpor.wake_rejects_bad_args
// ---------------------------------------------------------------------------

void test_torpor_wake_rejects_bad_args(void) {
    TEST_EXPECT_EQ(sys_torpor_wake_for_proc(NULL, 0x10000000ull, 1),
                   (s64)TORPOR_ERR_EINVAL,
        "wake with NULL Proc rejected");
    TEST_EXPECT_EQ(sys_torpor_wake_for_proc(kproc(), 0, 1),
                   (s64)TORPOR_ERR_EINVAL,
        "wake with addr_va == 0 rejected");
    TEST_EXPECT_EQ(sys_torpor_wake_for_proc(kproc(), 0x10000001ull, 1),
                   (s64)TORPOR_ERR_EINVAL,
        "wake with misaligned addr rejected");
    TEST_EXPECT_EQ(sys_torpor_wake_for_proc(kproc(), UACCESS_USER_VA_TOP, 1),
                   (s64)TORPOR_ERR_EINVAL,
        "wake with addr == USER_VA_TOP rejected");
}

// ---------------------------------------------------------------------------
// torpor.wake_empty_bucket_returns_zero
// ---------------------------------------------------------------------------

void test_torpor_wake_empty_bucket_returns_zero(void) {
    // No waiters registered → walk finds nothing → return 0. count == 0
    // is a no-op (returns 0 without locking).
    TEST_EXPECT_EQ(sys_torpor_wake_for_proc(kproc(), 0x10000000ull, 100),
                   (s64)0,
        "wake on an empty bucket returns 0");
    TEST_EXPECT_EQ(sys_torpor_wake_for_proc(kproc(), 0x10000000ull, 0),
                   (s64)0,
        "wake with count == 0 returns 0");
}

// ---------------------------------------------------------------------------
// Consumer-thread fixture — shared by the uaccess-success tests below.
// ---------------------------------------------------------------------------
//
// Each test proc_allocs a fresh Proc, attaches an anon page in it
// (sys_burrow_attach_for_proc — same path pouch would use), creates a
// consumer thread on that Proc, and lets the boot thread interact with
// it. Boot's TTBR0 stays on kproc; the consumer's TTBR0 swaps to the
// fresh Proc's on its first cpu_switch_context — so the consumer's
// uaccess_load_u32 demand-pages through the fresh Proc's VMA list.
//
// Per-test globals (one consumer at a time; tests run serially):
//   g_torpor_proc      — the fresh Proc whose VMAs the consumer touches.
//   g_torpor_vaddr     — the attached user VA inside g_torpor_proc.
//   g_torpor_expected  — the value the consumer passes as `expected`.
//   g_torpor_timeout   — the timeout the consumer passes (µs / -1).
//   g_torpor_done      — consumer's progress beacon (boot reads).
//   g_torpor_wait_rc   — return code the consumer's WAIT produced.

static struct Proc  *g_torpor_proc;
static u64           g_torpor_vaddr;
static u32           g_torpor_expected;
static s64           g_torpor_timeout;
static volatile u32  g_torpor_done;
static volatile s64  g_torpor_wait_rc;
static volatile bool g_torpor_exited;   // #109: terminal-park reap handshake

static void torpor_consumer_entry(void) {
    g_torpor_done++;       // → 1: pre-wait
    g_torpor_wait_rc = sys_torpor_wait_for_proc(g_torpor_proc,
                                                g_torpor_vaddr,
                                                g_torpor_expected,
                                                g_torpor_timeout);
    g_torpor_done++;       // → 2: post-wait
    // #109: terminal EXITING park (was for(;;)sched()); reaped by the teardown.
    test_thread_park_terminal(&g_torpor_exited);
}

// Set up the per-test consumer fixture. Returns 0 on success, -1 on a
// setup failure (caller's TEST_ASSERT short-circuits the test then).
static int torpor_consumer_setup(u32 expected, s64 timeout_us) {
    g_torpor_proc      = NULL;
    g_torpor_vaddr     = 0;
    g_torpor_expected  = expected;
    g_torpor_timeout   = timeout_us;
    g_torpor_done      = 0;
    g_torpor_exited    = false;
    g_torpor_wait_rc   = (s64)-999;

    g_torpor_proc = proc_alloc();
    if (!g_torpor_proc) return -1;

    s64 r = sys_burrow_attach_for_proc(g_torpor_proc, PAGE_SIZE);
    if (r <= 0) {
        test_proc_free_drained(g_torpor_proc);
        g_torpor_proc = NULL;
        return -1;
    }
    g_torpor_vaddr = (u64)r;
    return 0;
}

// Tear down: wait for the consumer thread to be freed, then free the proc
// (which drains its VMAs). Caller passes the consumer thread; safe to pass NULL.
static void torpor_consumer_teardown(struct Thread *consumer) {
    if (consumer) test_thread_join_last(g_torpor_proc, &g_torpor_exited);
    if (g_torpor_proc) {
        test_proc_free_drained(g_torpor_proc);
        g_torpor_proc = NULL;
    }
}

// ---------------------------------------------------------------------------
// torpor.wait_value_mismatch_fast_path
// ---------------------------------------------------------------------------
//
// Consumer's WAIT compares the (demand-zero anon) page word against
// `expected = 0xDEADBEEF`; mismatch → returns 0 immediately without
// sleeping. The consumer runs to completion in a single sched() yield.

void test_torpor_wait_value_mismatch_fast_path(void) {
    TEST_EXPECT_EQ(torpor_consumer_setup(/*expected=*/0xDEADBEEFu,
                                         /*timeout_us=*/-1),
                   0, "consumer fixture setup");

    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");

    struct Thread *consumer = thread_create(g_torpor_proc,
                                            torpor_consumer_entry);
    TEST_ASSERT(consumer != NULL, "thread_create(consumer) failed");
    ready(consumer);

    // Consumer runs, takes the bucket's lock, loads the user VA (demand-zero,
    // reads 0), 0 != 0xDEADBEEF → fast path returns 0 without sleeping.
    // SMP (#20): ready() may place the consumer on a peer CPU's runqueue,
    // so one local sched() does not guarantee it ran — yield until it
    // completes. Bounded (#134): an unbounded spin here hangs the boot with
    // no message if the consumer never completes.
    TEST_YIELD_UNTIL(g_torpor_done >= 2u);

    TEST_EXPECT_EQ(g_torpor_done, 2u,
        "consumer must have completed (no sleep)");
    TEST_EXPECT_EQ(g_torpor_wait_rc, (s64)TORPOR_OK,
        "value-mismatch fast path returns 0");

    torpor_consumer_teardown(consumer);
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree empty after consumer freed");
}

// ---------------------------------------------------------------------------
// torpor.wait_timeout_zero_returns_etimedout
// ---------------------------------------------------------------------------
//
// Consumer's WAIT compares value (0) against expected (0) — match;
// timeout_us == 0 → deadline lapses at the tsleep-entry past-deadline
// check; tsleep returns TIMEDOUT; torpor maps to -ETIMEDOUT. No actual
// sleep happens.

void test_torpor_wait_timeout_zero_returns_etimedout(void) {
    TEST_EXPECT_EQ(torpor_consumer_setup(/*expected=*/0u, /*timeout_us=*/0),
                   0, "consumer fixture setup");

    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");

    struct Thread *consumer = thread_create(g_torpor_proc,
                                            torpor_consumer_entry);
    TEST_ASSERT(consumer != NULL, "thread_create(consumer) failed");
    ready(consumer);

    // SMP (#20): yield until the consumer completes — see
    // wait_value_mismatch_fast_path.
    TEST_YIELD_UNTIL(g_torpor_done >= 2u);

    TEST_EXPECT_EQ(g_torpor_done, 2u,
        "consumer must have completed (no real sleep)");
    TEST_EXPECT_EQ(g_torpor_wait_rc, (s64)TORPOR_ERR_ETIMEDOUT,
        "timeout_us == 0 returns ETIMEDOUT");

    torpor_consumer_teardown(consumer);
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree empty after consumer freed");
}

// ---------------------------------------------------------------------------
// torpor.wait_wake_handoff
// ---------------------------------------------------------------------------
//
// End-to-end register-sleep-wake-resume chain. Consumer thread on the
// fresh Proc tsleeps inside torpor_wait with a far deadline; boot thread
// WAKEs via sys_torpor_wake_for_proc. The wake walks the bucket, finds
// the consumer's registered waiter, sets awoken + calls wakeup on the
// private rendez. Consumer returns TORPOR_OK.

void test_torpor_wait_wake_handoff(void) {
    TEST_EXPECT_EQ(torpor_consumer_setup(
        /*expected=*/0u,
        /*timeout_us=*/60ll * 1000000ll),   // 60 s — wake wins this race
                   0, "consumer fixture setup");

    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");

    struct Thread *consumer = thread_create(g_torpor_proc,
                                            torpor_consumer_entry);
    TEST_ASSERT(consumer != NULL, "thread_create(consumer) failed");
    int ctid = consumer->tid;
    ready(consumer);

    // Consumer: runs, increments to 1, takes the bucket's lock, loads (0 == 0
    // match), registers in the bucket, tsleeps with the far deadline →
    // SLEEPING. SMP (#20): it may run on a peer CPU — yield until it is
    // observably SLEEPING (registration precedes the SLEEPING
    // transition, so SLEEPING implies registered).
    TEST_YIELD_UNTIL(test_thread_sleeping(g_torpor_proc, ctid));

    TEST_EXPECT_EQ(g_torpor_done, 1u,
        "consumer must have run once before sleeping");
    TEST_ASSERT(test_thread_sleeping(g_torpor_proc, ctid),
        "consumer must be SLEEPING inside torpor_wait");

    // WAKE: walks the bucket, finds the consumer's waiter, sets
    // awoken + wakeup(rendez). Consumer transitions RUNNABLE.
    s64 wake_rc = sys_torpor_wake_for_proc(g_torpor_proc, g_torpor_vaddr, 1);
    TEST_EXPECT_EQ(wake_rc, (s64)1, "wake reports one waiter woken");

    // Consumer resumes inside tsleep (cond true now), returns
    // TSLEEP_AWOKEN; torpor_wait unlinks the waiter + returns TORPOR_OK;
    // consumer increments to 2 and parks. SMP (#20): it may resume on a
    // peer CPU, so a RUNNABLE point-check here is unsound (it can
    // already be RUNNING or parked) — completion is the sound witness.
    TEST_YIELD_UNTIL(g_torpor_done >= 2u);

    TEST_EXPECT_EQ(g_torpor_done, 2u,
        "consumer must have completed wait and parked");
    TEST_EXPECT_EQ(g_torpor_wait_rc, (s64)TORPOR_OK,
        "torpor_wait must return TORPOR_OK after the wake");

    torpor_consumer_teardown(consumer);
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree empty after consumer freed");
}

// ---------------------------------------------------------------------------
// torpor.wake_two_waiters_count_bound — F9 (P3 audit) coverage.
// ---------------------------------------------------------------------------
//
// Two consumer threads on the same Proc sleep on the same `(Proc, addr_va)`.
// First WAKE(count=1) transitions exactly one — F1 (P2 audit): wakeup()'s
// return value is now the count source, so the count is precise. The
// other consumer stays SLEEPING. A second WAKE(count=1) transitions the
// other. Both return TORPOR_OK on their own resume.
//
// Verifies: (i) the bucket walk visits multiple waiters on the same key;
// (ii) the `count` bound stops the walk; (iii) WAKE() wakes exactly N
// matched (not "N matched-and-skipped-because-awoken"); (iv) the
// `awoken == 0` filter prevents re-waking on the subsequent call.

static volatile u32  g_torpor_done_a;
static volatile u32  g_torpor_done_b;
static volatile s64  g_torpor_rc_a;
static volatile s64  g_torpor_rc_b;
static volatile bool g_torpor_exited_a;  // #109: terminal-park reap handshake (consumer A)
static volatile bool g_torpor_exited_b;  // #109: terminal-park reap handshake (consumer B)

static void torpor_consumer_a_entry(void) {
    g_torpor_done_a++;
    g_torpor_rc_a = sys_torpor_wait_for_proc(g_torpor_proc, g_torpor_vaddr,
                                             /*expected=*/0,
                                             /*timeout_us=*/60ll * 1000000ll);
    g_torpor_done_a++;
    test_thread_park_terminal(&g_torpor_exited_a);  // #109: EXITING park
}

static void torpor_consumer_b_entry(void) {
    g_torpor_done_b++;
    g_torpor_rc_b = sys_torpor_wait_for_proc(g_torpor_proc, g_torpor_vaddr,
                                             /*expected=*/0,
                                             /*timeout_us=*/60ll * 1000000ll);
    g_torpor_done_b++;
    test_thread_park_terminal(&g_torpor_exited_b);  // #109: EXITING park
}

void test_torpor_wake_two_waiters_count_bound(void) {
    g_torpor_done_a = 0; g_torpor_rc_a = (s64)-999; g_torpor_exited_a = false;
    g_torpor_done_b = 0; g_torpor_rc_b = (s64)-999; g_torpor_exited_b = false;
    g_torpor_proc   = NULL;
    g_torpor_vaddr  = 0;

    g_torpor_proc = proc_alloc();
    TEST_ASSERT(g_torpor_proc != NULL, "proc_alloc failed");
    s64 r = sys_burrow_attach_for_proc(g_torpor_proc, PAGE_SIZE);
    TEST_ASSERT(r > 0, "burrow_attach failed");
    g_torpor_vaddr = (u64)r;

    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");

    struct Thread *ca = thread_create(g_torpor_proc, torpor_consumer_a_entry);
    struct Thread *cb = thread_create(g_torpor_proc, torpor_consumer_b_entry);
    TEST_ASSERT(ca != NULL && cb != NULL, "thread_create failed");
    int atid = ca->tid, btid = cb->tid;
    ready(ca);
    ready(cb);

    // Both consumers run and end up SLEEPING in the bucket. SMP (#20):
    // ready() may place a consumer on a peer CPU's runqueue, so N local
    // sched() calls do NOT guarantee N consumer runs (the observed
    // 1-in-10 ubsan-smp4 failure: B runnable on cpu3, not yet
    // dispatched when boot asserted after two sched() calls). Yield
    // until both are observably SLEEPING — registration precedes the
    // SLEEPING transition, so this also guarantees both are in the
    // bucket before the first WAKE (wake1 == 1 stays deterministic).
    TEST_YIELD_UNTIL(test_thread_sleeping(g_torpor_proc, atid) &&
                     test_thread_sleeping(g_torpor_proc, btid));

    TEST_EXPECT_EQ(g_torpor_done_a, 1u, "consumer A reached pre-wait");
    TEST_EXPECT_EQ(g_torpor_done_b, 1u, "consumer B reached pre-wait");
    TEST_EXPECT_EQ(ca->state, THREAD_SLEEPING, "A must be SLEEPING");
    TEST_EXPECT_EQ(cb->state, THREAD_SLEEPING, "B must be SLEEPING");

    // First WAKE(count=1) wakes exactly ONE. They raced to the bucket, so
    // which is not known here; torpor.wake_takes_the_oldest orders them.
    // SMP (#20): the woken consumer may resume on a peer CPU, so a
    // RUNNABLE point-check right here is unsound (it can already be
    // RUNNING or parked) — the sound partition is over COMPLETION:
    // yield until exactly one has finished its wait; the other must
    // still be waiting (no spurious wakes; only wake2 can release it).
    s64 wake1 = sys_torpor_wake_for_proc(g_torpor_proc, g_torpor_vaddr, 1);
    TEST_EXPECT_EQ(wake1, (s64)1,
        "first WAKE(count=1) reports exactly one woken");

    // De Morgan: `while (a < 2 && b < 2)` waits until EITHER completes.
    TEST_YIELD_UNTIL(g_torpor_done_a >= 2u || g_torpor_done_b >= 2u);

    int a_woke_first = (g_torpor_done_a == 2u);
    TEST_ASSERT((g_torpor_done_a == 2u) != (g_torpor_done_b == 2u),
        "exactly one of {A, B} completes after first WAKE");

    if (a_woke_first) {
        TEST_EXPECT_EQ(g_torpor_rc_a, (s64)TORPOR_OK, "A returned OK");
        TEST_EXPECT_EQ(g_torpor_done_b, 1u, "B is still waiting");
        TEST_EXPECT_EQ(cb->state, THREAD_SLEEPING, "B remains SLEEPING");
    } else {
        TEST_EXPECT_EQ(g_torpor_rc_b, (s64)TORPOR_OK, "B returned OK");
        TEST_EXPECT_EQ(g_torpor_done_a, 1u, "A is still waiting");
        TEST_EXPECT_EQ(ca->state, THREAD_SLEEPING, "A remains SLEEPING");
    }

    // Second WAKE(count=1) wakes the remaining consumer (deterministic:
    // the survivor was just asserted SLEEPING + registered; its 60 s
    // deadline cannot lapse).
    s64 wake2 = sys_torpor_wake_for_proc(g_torpor_proc, g_torpor_vaddr, 1);
    TEST_EXPECT_EQ(wake2, (s64)1,
        "second WAKE(count=1) reports exactly one woken");

    // SMP (#20): yield until both have completed. De Morgan: `while (a < 2 ||
    // b < 2)` waits until BOTH are done -- the opposite of the wait above.
    TEST_YIELD_UNTIL(g_torpor_done_a >= 2u && g_torpor_done_b >= 2u);

    TEST_EXPECT_EQ(g_torpor_rc_a, (s64)TORPOR_OK, "A returned OK overall");
    TEST_EXPECT_EQ(g_torpor_rc_b, (s64)TORPOR_OK, "B returned OK overall");

    // Third WAKE — bucket emptied — returns 0.
    s64 wake3 = sys_torpor_wake_for_proc(g_torpor_proc, g_torpor_vaddr, 100);
    TEST_EXPECT_EQ(wake3, (s64)0,
        "third WAKE on emptied bucket returns 0");

    TEST_YIELD_UNTIL(__atomic_load_n(&g_torpor_exited_a, __ATOMIC_ACQUIRE));
    test_thread_join_last(g_torpor_proc, &g_torpor_exited_b);
    test_proc_free_drained(g_torpor_proc);
    g_torpor_proc = NULL;
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree empty after both consumers freed");
}

// ---------------------------------------------------------------------------
// torpor.caught_note_ends_wait -- signal(7)'s list (ARCH 8.8.3)
// ---------------------------------------------------------------------------
//
// futex WAIT is a listed call. A caught note ends a Linux waiter's WAIT with
// TORPOR_ERR_EINTR, distinct from the WAKE's TORPOR_OK; a native waiter rides
// it out and ends on the WAKE.

static struct Proc *g_ctw_proc;
static u64          g_ctw_vaddr;

static long ctw_wait(void *arg) {
    (void)arg;
    // The demand-zero word reads 0 == expected, so the WAIT sleeps.
    return (long)sys_torpor_wait_for_proc(current_thread()->proc, g_ctw_vaddr, 0u, -1);
}

static void ctw_wake(void *arg) {
    (void)arg;
    (void)sys_torpor_wake_for_proc(g_ctw_proc, g_ctw_vaddr, 1u);
}

static struct test_caught_leg ctw_leg(bool linux_pheno) {
    struct Proc *p  = test_caught_proc(linux_pheno);
    s64          va = p ? sys_burrow_attach_for_proc(p, PAGE_SIZE) : -1;
    g_ctw_proc  = p;
    g_ctw_vaddr = va > 0 ? (u64)va : 0;
    struct test_caught_leg leg = test_caught_run(va > 0 ? p : NULL, ctw_wait, NULL,
                                                 ctw_wake, NULL, false);
    test_caught_proc_free(p, &leg);
    return leg;
}

void test_torpor_caught_note_ends_wait(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct test_caught_leg leg = ctw_leg(true);
    struct test_caught_leg ctl = ctw_leg(false);

    TEST_ASSERT(leg.parked && leg.posted && leg.joined,
        "the Linux waiter slept on the word, the note posted, the WAIT returned");
    TEST_ASSERT(leg.on_post, "a caught note ends a Linux futex WAIT (ARCH 8.8.3)");
    TEST_EXPECT_EQ(leg.rc, (long)TORPOR_ERR_EINTR,
        "TORPOR_ERR_EINTR, not the WAKE's TORPOR_OK");
    TEST_ASSERT(ctl.parked && ctl.posted && ctl.joined,
        "control: the native waiter slept, the note posted, the WAIT returned");
    TEST_ASSERT(ctl.rode_out, "control: woken with the note pending, the native waiter slept again");
    TEST_EXPECT_EQ(ctl.rc, (long)TORPOR_OK, "control: the native WAIT ends on the WAKE");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// ---------------------------------------------------------------------------
// C8: the order, the key, the count and the record's lifetime.
// ---------------------------------------------------------------------------

#define TQ_WAITERS 3u
static struct Thread *g_tq_t[TQ_WAITERS];
static volatile u32   g_tq_ticket;
static volatile u32   g_tq_done[TQ_WAITERS];
static volatile s64   g_tq_rc[TQ_WAITERS];
static volatile bool  g_tq_exited[TQ_WAITERS];
static volatile u64   g_tq_va;
static volatile s64   g_tq_timeout_us;

static void tq_entry(void) {
    u32 me = __atomic_fetch_add(&g_tq_ticket, 1u, __ATOMIC_ACQ_REL);
    g_tq_rc[me] = sys_torpor_wait_for_proc(current_thread()->proc, g_tq_va, 0, g_tq_timeout_us);
    __atomic_store_n(&g_tq_done[me], 1u, __ATOMIC_RELEASE);
    test_thread_park_terminal(&g_tq_exited[me]);
}

static void tq_reset(u64 va, s64 timeout_us) {
    g_tq_ticket = 0; g_tq_va = va; g_tq_timeout_us = timeout_us;
    for (u32 i = 0; i < TQ_WAITERS; i++) {
        g_tq_t[i] = NULL; g_tq_done[i] = 0; g_tq_rc[i] = (s64)-999; g_tq_exited[i] = false;
    }
}

// Start waiter `i` in `p` and let it reach the bucket before the next one starts.
static bool tq_start(struct Proc *p, u32 i) {
    g_tq_t[i] = thread_create(p, tq_entry);
    if (!g_tq_t[i]) return false;
    int tid = g_tq_t[i]->tid;
    ready(g_tq_t[i]);
    u64 dl = timer_now_ns() + TEST_YIELD_BUDGET_NS;
    while (!test_thread_sleeping(p, tid) && timer_now_ns() < dl) sched();
    return test_thread_sleeping(p, tid);
}

static bool tq_done(u32 i) { return __atomic_load_n(&g_tq_done[i], __ATOMIC_ACQUIRE) != 0; }

static bool tq_finished(u32 i) {
    u64 dl = timer_now_ns() + TEST_YIELD_BUDGET_NS;
    while (!tq_done(i) && timer_now_ns() < dl) sched();
    return tq_done(i);
}

// A wake takes the oldest waiter, so a mutex's first waiter cannot starve (F-9).
void test_torpor_wake_takes_the_oldest(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    s64 r = sys_burrow_attach_for_proc(p, PAGE_SIZE);
    TEST_ASSERT(r > 0, "burrow_attach failed");
    tq_reset((u64)r, 60ll * 1000000ll);

    bool started = true;
    for (u32 i = 0; i < TQ_WAITERS; i++) started = tq_start(p, i) && started;

    s64  wake[TQ_WAITERS];
    bool order = started;
    for (u32 i = 0; i < TQ_WAITERS; i++) {
        wake[i] = sys_torpor_wake_for_proc(p, g_tq_va, 1);
        order = tq_finished(i) && order;
        for (u32 j = i + 1u; j < TQ_WAITERS; j++) order = !tq_done(j) && order;
    }
    (void)sys_torpor_wake_for_proc(p, g_tq_va, (u32)~0u);
    for (u32 i = 0; i < TQ_WAITERS; i++)
        if (g_tq_t[i]) test_thread_join_last(p, &g_tq_exited[i]);
    test_proc_free_drained(p);

    TEST_ASSERT(started, "the three waiters reached the bucket in turn");
    TEST_EXPECT_EQ(wake[0], (s64)1, "the first wake woke one");
    TEST_EXPECT_EQ(wake[2], (s64)1, "and so did the last");
    TEST_ASSERT(order, "each wake took the oldest, and left the younger waiting");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// The key is the space, not the Proc (F-10): a sharer wakes it, and a stranger at the
// same address does not. Sharing as rfork(RFPROC|RFMEM) does: the same AddrSpace, ref'd.
static void tq_share_space(struct Proc *q, struct Proc *with) {
    addrspace_unref(q->as);
    addrspace_ref(with->as);
    q->as = with->as;
}

void test_torpor_key_is_the_address_space(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = proc_alloc(), *sharer = proc_alloc(), *stranger = proc_alloc();
    s64 r = (p && sharer && stranger) ? sys_burrow_attach_for_proc(p, PAGE_SIZE) : 0;
    if (r <= 0) {
        if (p) test_proc_free_drained(p);
        if (sharer) test_proc_free_drained(sharer);
        if (stranger) test_proc_free_drained(stranger);
    }
    TEST_ASSERT(r > 0, "the fixture failed");
    tq_share_space(sharer, p);
    tq_reset((u64)r, 60ll * 1000000ll);

    bool started  = tq_start(p, 0);
    s64  strange  = sys_torpor_wake_for_proc(stranger, g_tq_va, 1);
    bool stood    = !tq_done(0);
    s64  shared   = sys_torpor_wake_for_proc(sharer, g_tq_va, 1);
    bool finished = tq_finished(0);
    s64  rc       = g_tq_rc[0];

    (void)sys_torpor_wake_for_proc(p, g_tq_va, (u32)~0u);
    if (g_tq_t[0]) test_thread_join_last(p, &g_tq_exited[0]);
    test_proc_free_drained(p);
    test_proc_free_drained(sharer);
    test_proc_free_drained(stranger);

    TEST_ASSERT(started, "the waiter reached the bucket");
    TEST_EXPECT_EQ(strange, (s64)0, "a Proc with its own space wakes nobody");
    TEST_ASSERT(stood, "and the waiter stands");
    TEST_EXPECT_EQ(shared, (s64)1, "a Proc sharing the space wakes it");
    TEST_ASSERT(finished, "and its wait ends");
    TEST_EXPECT_EQ(rc, (s64)TORPOR_OK, "as a wake");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// A wake counts only a waiter its mark found asleep, and goes on past one it did not.
// A stopped waiter stays in the bucket and is not on its rendez, which makes it the
// deterministic case of a waiter past its sleep. Its Proc is stopped and a sharer's
// waiter is younger, so a wake(1) that counted the first mark would strand the second.
static struct Proc *volatile g_tqs_proc;
static volatile u64  g_tqs_va;
static volatile u32  g_tqs_done;
static volatile s64  g_tqs_rc;

static void tqs_stopped_thunk(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    if (proc_setpgid(self, 0, 0) != 0) exits("setpgid failed");
    s64 va = sys_burrow_attach_for_proc(self, PAGE_SIZE);
    if (va <= 0) exits("burrow_attach failed");
    __atomic_store_n(&g_tqs_va, (u64)va, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tqs_proc, self, __ATOMIC_RELEASE);
    g_tqs_rc = sys_torpor_wait_for_proc(self, (u64)va, 0, 60ll * 1000000ll);
    __atomic_store_n(&g_tqs_done, 1u, __ATOMIC_RELEASE);
    exits("ok");
}

void test_torpor_wake_counts_only_a_sleeper(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    g_tqs_proc = NULL; g_tqs_va = 0; g_tqs_done = 0; g_tqs_rc = (s64)-999;
    tq_reset(0, 60ll * 1000000ll);

    int pid = rfork(RFPROC, tqs_stopped_thunk, NULL);
    TEST_ASSERT(pid > 0, "rfork failed");

    // Every step from here is bounded and only recorded. The child and the sharer are
    // released below whatever happened, so the asserts come after that.
    struct Proc *stopped = NULL;
    u64 dl = timer_now_ns() + TEST_YIELD_BUDGET_NS;
    while (!(stopped = __atomic_load_n(&g_tqs_proc, __ATOMIC_ACQUIRE)) && timer_now_ns() < dl)
        sched();
    struct Thread *th = NULL;
    int stid = 0;
    if (stopped) {
        irq_state_t ts = proc_threads_lock(stopped);
        th = stopped->threads;
        stid = th ? th->tid : 0;
        proc_threads_unlock(stopped, ts);
    }
    bool slept = false;
    dl = timer_now_ns() + TEST_YIELD_BUDGET_NS;
    while (th && !(slept = test_thread_sleeping(stopped, stid)) && timer_now_ns() < dl) sched();

    int fan = slept ? proc_job_stop_pgrp((u32)pid) : -1;
    bool parked = false;
    dl = timer_now_ns() + TEST_YIELD_BUDGET_NS;
    while (fan == 1 && !parked && timer_now_ns() < dl) {
        irq_state_t ws = spin_lock_irqsave(&th->wait_lock);
        parked = th->rendez_blocked_on == &th->debug_rendez;
        spin_unlock_irqrestore(&th->wait_lock, ws);
        if (!parked) sched();
    }

    struct Proc *sharer = parked ? proc_alloc() : NULL;
    bool started = false, finished = false;
    s64 woken = (s64)-999, again = (s64)-999;
    if (sharer) {
        tq_share_space(sharer, stopped);
        g_tq_va = g_tqs_va;
        started  = tq_start(sharer, 0);
        woken    = sys_torpor_wake_for_proc(sharer, g_tqs_va, 1);
        finished = tq_finished(0);
        again    = sys_torpor_wake_for_proc(sharer, g_tqs_va, (u32)~0u);
    }

    int cont = fan == 1 ? proc_job_cont_pgrp((u32)pid) : -1;
    if (stopped) (void)sys_torpor_wake_for_proc(stopped, g_tqs_va, (u32)~0u);
    dl = timer_now_ns() + TEST_YIELD_BUDGET_NS;
    while (!__atomic_load_n(&g_tqs_done, __ATOMIC_ACQUIRE) && timer_now_ns() < dl) sched();
    s64 stopped_rc = g_tqs_rc;
    int st = -42;
    int reaped = wait_pid_for(pid, 0, &st);
    if (g_tq_t[0]) test_thread_join_last(sharer, &g_tq_exited[0]);
    if (sharer) test_proc_free_drained(sharer);

    TEST_ASSERT(slept, "the first waiter published its Proc and slept");
    TEST_EXPECT_EQ(fan, 1, "the fan stops the first waiter's group");
    TEST_ASSERT(parked, "the first waiter is parked for the stop");
    TEST_ASSERT(started, "the younger waiter reached the bucket");
    TEST_EXPECT_EQ(woken, (s64)1, "the wake counted the sleeper alone");
    TEST_ASSERT(finished, "and the sleeper's wait ended: the stopped waiter did not use it up");
    TEST_EXPECT_EQ(again, (s64)0, "both had left the bucket");
    TEST_EXPECT_EQ(cont, 1, "cont the group");
    TEST_EXPECT_EQ(stopped_rc, (s64)TORPOR_OK, "the stopped waiter read its mark on resume");
    TEST_EXPECT_EQ(reaped, pid, "reap the stopped waiter");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// A wake's batch holds a stack record after it has dropped the lock. The wake stalls on a
// peer with its mark made, and the bucket stays free: E-7's point, so a second wake comes
// back while the stall lasts, where a wake done under the lock would hold it until the
// stall ends. A second wake source then runs the waiter here, and it must wait on the
// hold rather than leave the frame the wake can still reach.
//
// The wake is non-preemptible, so it needs its own CPU. In the test phase ready() queues
// it on this one and no peer is sure to wake, so it is placed on a peer and kicked.
static volatile s64  g_tqw_woken;
static volatile bool g_tqw_exited;
static struct Proc  *g_tqw_proc;

static void tqw_entry(void) {
    g_tqw_woken = sys_torpor_wake_for_proc(g_tqw_proc, g_tq_va, 1);
    test_thread_park_terminal(&g_tqw_exited);
}

void test_torpor_record_outlives_the_wake(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    s64 r = sys_burrow_attach_for_proc(p, PAGE_SIZE);
    if (r <= 0) test_proc_free_drained(p);
    TEST_ASSERT(r > 0, "burrow_attach failed");
    tq_reset((u64)r, 60ll * 1000000ll);
    g_tqw_proc = p; g_tqw_woken = (s64)-999; g_tqw_exited = false;

    bool started = tq_start(p, 0);
    struct Thread *sleeper = g_tq_t[0];
    u64 spins_before = torpor_held_spins_for_test();
    torpor_stall_wakes_for_test(true);
    struct Thread *w = thread_create(p, tqw_entry);
    bool stalled = false;
    if (w) {
        unsigned peer = (smp_cpu_idx_self() + 1u) % smp_cpu_count();
        ready_on(peer, w);
        (void)gic_send_ipi(peer, IPI_RESCHED);
        // No sched() here: a yield onto an empty tree could steal the wake back.
        u64 dl = timer_now_ns() + TEST_YIELD_BUDGET_NS;
        while (!(stalled = torpor_wake_stalled_for_test()) && timer_now_ns() < dl)
            __asm__ __volatile__("yield" ::: "memory");
    }

    s64  other = sys_torpor_wake_for_proc(p, g_tq_va, 1);
    bool free_in_stall = torpor_wake_stalled_for_test();

    // The cascade's own wake, under the wait_lock that keeps the rendez alive.
    if (sleeper) {
        irq_state_t ws = spin_lock_irqsave(&sleeper->wait_lock);
        struct Rendez *rz = sleeper->rendez_blocked_on;
        if (rz) (void)wakeup(rz);
        spin_unlock_irqrestore(&sleeper->wait_lock, ws);
    }

    // The wake queued it on this CPU, so this yield runs it, unless an idle peer took it
    // first; either way not on the waker's CPU, which is all it needs. Done is read
    // before the stall: done, with the stall still standing, means it left under the hold.
    u64 dl = timer_now_ns() + TEST_YIELD_BUDGET_NS;
    while (torpor_held_spins_for_test() == spins_before && !tq_done(0) &&
           torpor_wake_stalled_for_test() && timer_now_ns() < dl)
        sched();
    bool spun = torpor_held_spins_for_test() != spins_before;
    bool left_in_hold = tq_done(0) && torpor_wake_stalled_for_test();

    torpor_stall_wakes_for_test(false);
    bool finished = tq_finished(0);
    dl = timer_now_ns() + TEST_YIELD_BUDGET_NS;
    while (g_tqw_woken == (s64)-999 && timer_now_ns() < dl) sched();
    s64 woken = g_tqw_woken, rc = g_tq_rc[0];

    (void)sys_torpor_wake_for_proc(p, g_tq_va, (u32)~0u);
    if (w) test_thread_join_last(p, &g_tqw_exited);
    if (sleeper) test_thread_join_last(p, &g_tq_exited[0]);
    test_proc_free_drained(p);

    TEST_ASSERT(started, "the waiter reached the bucket");
    TEST_ASSERT(stalled, "the wake reached its stall, with its mark made");
    TEST_EXPECT_EQ(other, (s64)0, "a second wake found nobody: the first took the waiter off");
    TEST_ASSERT(free_in_stall, "and it came straight back: no wake holds the bucket's lock");
    TEST_ASSERT(spun, "the waiter ran, and found the wake holding its record");
    TEST_ASSERT(!left_in_hold, "the waiter did not leave while the wake held its record");
    TEST_ASSERT(finished, "lifting the stall let the waiter go");
    TEST_EXPECT_EQ(woken, (s64)1, "the wake counted it");
    TEST_EXPECT_EQ(rc, (s64)TORPOR_OK, "and the waiter read the mark");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// A mark lands under the rendez's lock. A waiter holds that lock from reading its cond
// through registering on the rendez, so a mark comes before the read, which sees it, or
// after the registering, and finds it asleep. A mark outside the lock can land between:
// it finds nobody asleep, so the wake counts nothing and wakes nothing, and the waiter
// sleeps on a mark it has already missed (I-9).
//
// The waiter runs here and stops in that window, masked and under the lock. So the wake
// comes from a peer.
static volatile s64  g_tqc_woken;
static volatile bool g_tqc_exited;
static struct Proc  *g_tqc_proc;

static void tqc_entry(void) {
    u64 dl = timer_now_ns() + TEST_YIELD_BUDGET_NS;
    while (!torpor_cond_stalled_for_test() && timer_now_ns() < dl)
        __asm__ __volatile__("yield" ::: "memory");
    g_tqc_woken = sys_torpor_wake_for_proc(g_tqc_proc, g_tq_va, 1);
    test_thread_park_terminal(&g_tqc_exited);
}

void test_torpor_mark_takes_the_rendez_lock(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    s64 r = sys_burrow_attach_for_proc(p, PAGE_SIZE);
    if (r <= 0) test_proc_free_drained(p);
    TEST_ASSERT(r > 0, "burrow_attach failed");
    // Past a yield budget, so a stranded waiter reads as not finished, and short enough
    // that it then leaves on its own deadline: a wake can no longer find it.
    tq_reset((u64)r, 3ll * 1000000ll);
    g_tqc_proc = p; g_tqc_woken = (s64)-999; g_tqc_exited = false;

    struct Thread *w = thread_create(p, tqc_entry);
    g_tq_t[0] = thread_create(p, tq_entry);
    if (w && g_tq_t[0]) torpor_stall_cond_for_test();
    if (w) {
        unsigned peer = (smp_cpu_idx_self() + 1u) % smp_cpu_count();
        ready_on(peer, w);
        (void)gic_send_ipi(peer, IPI_RESCHED);
    }
    if (g_tq_t[0]) ready(g_tq_t[0]);
    bool finished = tq_finished(0);

    u64 dl = timer_now_ns() + TEST_YIELD_BUDGET_NS;
    while (g_tqc_woken == (s64)-999 && timer_now_ns() < dl) sched();
    s64 woken = g_tqc_woken, rc = g_tq_rc[0];

    dl = timer_now_ns() + 4000000000ull;
    while (!tq_done(0) && timer_now_ns() < dl) sched();
    if (w) test_thread_join_last(p, &g_tqc_exited);
    if (g_tq_t[0]) test_thread_join_last(p, &g_tq_exited[0]);
    test_proc_free_drained(p);

    TEST_ASSERT(w != NULL && g_tq_t[0] != NULL, "thread_create failed");
    TEST_ASSERT(torpor_cond_stalled_for_test(), "CONTROL: the waiter stopped in the window");
    TEST_ASSERT(torpor_cond_saw_try_for_test(), "CONTROL: the wake came to mark it there");
    TEST_ASSERT(!torpor_cond_saw_mark_for_test(), "no mark landed in the window");
    TEST_EXPECT_EQ(woken, (s64)1, "the wake counted the waiter");
    TEST_ASSERT(finished, "and its wait ended");
    TEST_EXPECT_EQ(rc, (s64)TORPOR_OK, "as a wake");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// A peer's MAP_FIXED over the word, between the wait's first load and its lock. The load
// under the lock misses on a file page it may not wait for. The wait comes back as if
// spuriously, having read nothing, and the next call faults the word in. A read under
// the lock would be an extinction on a real server, which sleeps; this stub does not,
// so the read count is what tells.
#define TR_WORD_BYTE 0xABu
static volatile int  g_tr_reads;
static volatile int  g_tr_map_rc;
static volatile s64  g_tr_rc[2];
static volatile int  g_tr_reads_at[2];
static struct Burrow *g_tr_file;

static long tr_read(struct Spoor *c, void *buf, long n, s64 off) {
    (void)c; (void)off;
    g_tr_reads++;
    u8 *b = (u8 *)buf;
    for (long i = 0; i < n; i++) b[i] = TR_WORD_BYTE;
    return n;
}

static struct Dev g_tr_dev = { .dc = '?', .name = "tr", .read = tr_read };

static void tr_replace(void *arg) {
    struct Proc *p = (struct Proc *)arg;
    struct Burrow *gone = NULL;
    spin_lock(&p->as->lock);
    g_tr_map_rc = burrow_map_fixed(p, g_tr_file, g_torpor_vaddr, PAGE_SIZE, VMA_PROT_READ,
                                   0, &gone);
    spin_unlock(&p->as->lock);
    if (gone) burrow_free_deferred(gone);
}

static void tr_entry(void) {
    struct Proc *p = current_thread()->proc;
    torpor_after_prefault_for_test(tr_replace, p);
    for (int i = 0; i < 2; i++) {
        g_tr_rc[i] = sys_torpor_wait_for_proc(p, g_torpor_vaddr, 0, 1000000);
        g_tr_reads_at[i] = g_tr_reads;
    }
    __atomic_store_n(&g_torpor_done, 1u, __ATOMIC_RELEASE);
    test_thread_park_terminal(&g_torpor_exited);
}

void test_torpor_word_replaced_under_the_wait(void) {
    TEST_EXPECT_EQ(torpor_consumer_setup(0, 1000000), 0, "consumer fixture setup");
    g_tr_reads = 0;
    g_tr_map_rc = -999;
    g_tr_rc[0] = g_tr_rc[1] = (s64)-999;
    g_tr_reads_at[0] = g_tr_reads_at[1] = -1;
    struct Spoor *s = spoor_alloc(&g_tr_dev);
    TEST_ASSERT(s != NULL, "spoor_alloc");
    g_tr_file = burrow_create_file(s, 0, PAGE_SIZE, false);
    TEST_ASSERT(g_tr_file != NULL, "burrow_create_file");

    struct Thread *consumer = thread_create(g_torpor_proc, tr_entry);
    TEST_ASSERT(consumer != NULL, "thread_create failed");
    ready(consumer);
    TEST_YIELD_UNTIL(__atomic_load_n(&g_torpor_done, __ATOMIC_ACQUIRE) != 0u);
    bool done = __atomic_load_n(&g_torpor_done, __ATOMIC_ACQUIRE) != 0u;

    torpor_consumer_teardown(consumer);
    burrow_unref(g_tr_file);
    g_tr_file = NULL;

    TEST_ASSERT(done, "the waiter came back");
    TEST_EXPECT_EQ(g_tr_map_rc, 0, "the MAP_FIXED landed in the window");
    TEST_EXPECT_EQ(g_tr_rc[0], (s64)TORPOR_OK, "the first wait returned as if spuriously");
    TEST_EXPECT_EQ(g_tr_reads_at[0], 0, "and read nothing under the bucket's lock");
    TEST_EXPECT_EQ(g_tr_rc[1], (s64)TORPOR_OK, "the second saw the file's word, not 0");
    TEST_ASSERT(g_tr_reads_at[1] > 0, "having faulted it in with no lock held");
}

// ---------------------------------------------------------------------------
// Memory that spaces share: the key is the memory and the offset in it.
// ---------------------------------------------------------------------------

static s64 tm_map(struct Proc *p, hidx_t h, u32 pages) {
    return sys_burrow_map_file_for_proc(p, (u64)h, 0, (u64)pages * PAGE_SIZE,
                                        BURROW_PROT_READ | BURROW_PROT_WRITE, BURROW_MAP_SHARED, 0);
}
static void tm_reap(struct Proc *p, u32 i) {
    if (g_tq_t[i]) test_thread_join_last(p, &g_tq_exited[i]);
}

// Two spaces map one waterhole at different addresses and wait on one word. A wake
// through either takes the older waiter, whichever space it is in. A wake at another
// offset takes nobody, nor does one at a waiter's own address in a space where that
// is private memory.
void test_torpor_key_is_the_shared_memory(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = proc_alloc(), *q = proc_alloc(), *r = proc_alloc();
    bool all = p && q && r;
    s64  h   = all ? sys_waterhole_for_proc(p, 2ull * PAGE_SIZE, 0) : -1;
    bool two = h >= 0 && handle_table_copy_into(q, p) >= 1;
    s64  pad = two ? sys_burrow_attach_for_proc(q, 8ull * PAGE_SIZE) : -1;
    s64  a   = two ? tm_map(p, (hidx_t)h, 2) : -1;
    s64  b   = two ? tm_map(q, (hidx_t)h, 2) : -1;
    s64  own = all ? sys_burrow_attach_for_proc(r, 2ull * PAGE_SIZE) : -1;
    bool ok  = pad > 0 && a > 0 && b > 0 && a != b && own == a;
    u64  at_p = (u64)a + PAGE_SIZE + 4u, at_q = (u64)b + PAGE_SIZE + 4u;

    tq_reset(at_p, 60ll * 1000000ll);
    bool started = ok && tq_start(p, 0);
    g_tq_va = at_q;
    started = started && tq_start(q, 1);
    s64  word   = started ? sys_torpor_wake_for_proc(q, at_q - 4u, 2) : -1;
    s64  page   = started ? sys_torpor_wake_for_proc(q, at_q - PAGE_SIZE, 2) : -1;
    s64  priv   = started ? sys_torpor_wake_for_proc(r, at_p, 2) : -1;
    bool stood  = started && !tq_done(0) && !tq_done(1);
    s64  first  = started ? sys_torpor_wake_for_proc(q, at_q, 1) : -1;
    bool one    = started && tq_finished(0) && !tq_done(1);
    s64  second = started ? sys_torpor_wake_for_proc(p, at_p, 1) : -1;
    bool both   = started && tq_finished(1);
    s64  rc0 = g_tq_rc[0], rc1 = g_tq_rc[1];

    if (ok) {
        (void)sys_torpor_wake_for_proc(p, at_p, (u32)~0u);
        (void)sys_torpor_wake_for_proc(q, at_q, (u32)~0u);
    }
    tm_reap(p, 0);
    tm_reap(q, 1);
    if (p) test_proc_free_drained(p);
    if (q) test_proc_free_drained(q);
    if (r) test_proc_free_drained(r);

    TEST_ASSERT(ok, "one waterhole at two addresses, and a stranger with private memory at one");
    TEST_ASSERT(started, "a waiter asleep in each space");
    TEST_ASSERT(word == 0 && page == 0, "another word of the memory wakes nobody");
    TEST_EXPECT_EQ(priv, (s64)0, "nor does the same address in private memory");
    TEST_ASSERT(stood, "and both stand");
    TEST_ASSERT(first == 1 && one, "a wake in one space takes the older waiter, in the other");
    TEST_ASSERT(second == 1 && both, "and the next, from there, the younger");
    TEST_ASSERT(rc0 == TORPOR_OK && rc1 == TORPOR_OK, "each as a wake");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// MAP_SHARED | MAP_ANONYMOUS across a fork, which is how a pthread mutex is shared
// between processes: the child wakes the parent. The private page beside it is the
// control, one variable away: each side has its own.
void test_torpor_key_across_a_fork(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    s64  sva = (p && q) ? sys_mmap_anon_core(p, PAGE_SIZE, VMA_PROT_RW, VMA_PROT_RW, true) : -1;
    s64  pva = (p && q) ? sys_mmap_anon_core(p, PAGE_SIZE, VMA_PROT_RW, VMA_PROT_RW, false) : -1;
    struct AddrSpace *kid = (sva > 0 && pva > 0) ? addrspace_clone(p->as, false) : NULL;
    struct AddrSpace *qown = q ? q->as : NULL;
    if (kid) q->as = kid;

    tq_reset((u64)sva, 60ll * 1000000ll);
    bool started = kid && tq_start(p, 0);
    g_tq_va = (u64)pva;
    started = started && tq_start(p, 1);
    s64  priv   = started ? sys_torpor_wake_for_proc(q, (u64)pva, 1) : -1;
    s64  shared = started ? sys_torpor_wake_for_proc(q, (u64)sva, 1) : -1;
    bool woken  = started && tq_finished(0) && !tq_done(1);
    s64  mine   = started ? sys_torpor_wake_for_proc(p, (u64)pva, 1) : -1;
    bool both   = started && tq_finished(1);

    if (kid) {
        (void)sys_torpor_wake_for_proc(p, (u64)sva, (u32)~0u);
        (void)sys_torpor_wake_for_proc(p, (u64)pva, (u32)~0u);
    }
    tm_reap(p, 0);
    tm_reap(p, 1);
    if (kid) {
        q->as = qown;
        addrspace_unref(kid);
    }
    if (p) test_proc_free_drained(p);
    if (q) test_proc_free_drained(q);

    TEST_ASSERT(kid != NULL, "a shared page, a private one, and a fork");
    TEST_ASSERT(started, "the parent waits on each");
    TEST_EXPECT_EQ(priv, (s64)0, "control: the child's wake of its own private word takes nobody");
    TEST_ASSERT(shared == 1 && woken, "its wake of the shared word takes the parent's waiter");
    TEST_ASSERT(mine == 1 && both, "control: the parent's own wake takes the other");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// A shared mapping cut in two: each part still names the memory and its own offset in
// it. The other space keeps all of it.
void test_torpor_key_after_a_cut(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    s64  sva = (p && q) ? sys_mmap_anon_core(p, 3ull * PAGE_SIZE, VMA_PROT_RW, VMA_PROT_RW, true) : -1;
    struct AddrSpace *kid = sva > 0 ? addrspace_clone(p->as, false) : NULL;
    struct AddrSpace *qown = q ? q->as : NULL;
    if (kid) q->as = kid;
    s64  cut   = kid ? sys_munmap_range_for_proc(p, (u64)sva + PAGE_SIZE, PAGE_SIZE) : -1;
    u32  parts = kid ? vma_keyed_count_for_test(p->as) : 0;
    u32  whole = kid ? vma_keyed_count_for_test(q->as) : 0;

    u64  head = (u64)sva + 4u, tail = (u64)sva + 2u * PAGE_SIZE + 4u;
    tq_reset(head, 60ll * 1000000ll);
    bool started = cut == 0 && tq_start(p, 0);
    g_tq_va = tail;
    started = started && tq_start(p, 1);
    s64  mid   = started ? sys_torpor_wake_for_proc(q, (u64)sva + PAGE_SIZE + 4u, 2) : -1;
    s64  last  = started ? sys_torpor_wake_for_proc(q, tail, 2) : -1;
    bool one   = started && tq_finished(1) && !tq_done(0);
    s64  first = started ? sys_torpor_wake_for_proc(q, head, 2) : -1;
    bool both  = started && tq_finished(0);

    if (kid) {
        (void)sys_torpor_wake_for_proc(p, head, (u32)~0u);
        (void)sys_torpor_wake_for_proc(p, tail, (u32)~0u);
    }
    tm_reap(p, 0);
    tm_reap(p, 1);
    if (kid) {
        q->as = qown;
        addrspace_unref(kid);
    }
    if (p) test_proc_free_drained(p);
    if (q) test_proc_free_drained(q);

    TEST_ASSERT(kid != NULL && cut == 0, "three shared pages, a fork, and the middle one gone here");
    TEST_ASSERT(parts == 2u && whole == 1u, "two mappings of it here, one there");
    TEST_ASSERT(started, "a waiter in each part");
    TEST_EXPECT_EQ(mid, (s64)0, "control: the page between them has none");
    TEST_ASSERT(last == 1 && one, "the other space's wake takes the one in the last page");
    TEST_ASSERT(first == 1 && both, "and then the one in the first");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// Whose word it is costs a look at the shared mappings, not at the private ones.
void test_torpor_key_asks_the_shared_alone(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    const u32 n = 64;
    s64  priv = 0;
    u32  made = 0;
    for (u32 i = 0; i < n; i++) {
        s64 va = sys_burrow_attach_for_proc(p, PAGE_SIZE);
        if (va > priv) { priv = va; made++; }
    }
    s64  h = sys_waterhole_for_proc(p, 2ull * PAGE_SIZE, 0);
    s64  a = tm_map(p, (hidx_t)h, 2), b = tm_map(p, (hidx_t)h, 2);
    u32  keyed = vma_keyed_count_for_test(p->as);
    u64  at[4];
    g_vma_insert_steps_owner_for_test = current_thread();
    at[0] = g_vma_lookup_steps_for_test;
    s64  w0 = sys_torpor_wake_for_proc(p, (u64)priv, 1);
    at[1] = g_vma_lookup_steps_for_test;
    s64  w1 = b > 0 ? sys_torpor_wake_for_proc(p, (u64)b, 1) : -1;
    at[2] = g_vma_lookup_steps_for_test;
    spin_lock(&p->as->lock);
    bool found = vma_lookup_in(p->as, (u64)priv) != NULL;
    spin_unlock(&p->as->lock);
    at[3] = g_vma_lookup_steps_for_test;
    g_vma_insert_steps_owner_for_test = NULL;
    test_proc_free_drained(p);

    TEST_ASSERT(made == n && a > 0 && b > 0 && keyed == 2u, "64 private mappings and two shared");
    TEST_ASSERT(w0 == 0 && w1 == 0, "nobody waits");
    TEST_EXPECT_EQ(at[1] - at[0], 2ull, "a private word: both shared mappings, no other");
    TEST_ASSERT(at[2] > at[1] && at[2] - at[1] <= 2u, "a shared word: no more than those");
    TEST_ASSERT(found && at[3] - at[2] >= n, "control: the whole space is a longer walk");
}

// A sleeping waiter keeps no memory: nobody would be counted for it. Its key can come
// back to nothing, not even to new memory in the old one's place.
void test_torpor_sleeper_keeps_no_memory(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = proc_alloc(), *q = proc_alloc();
    s64  h  = (p && q) ? sys_waterhole_for_proc(p, 64ull * PAGE_SIZE, 0) : -1;
    s64  a  = h >= 0 ? tm_map(p, (hidx_t)h, 64) : -1;
    tq_reset((u64)a, 1500000ll);
    bool started = a > 0 && tq_start(p, 0);

    u64  free0 = test_free_pages_settled(), dead0 = burrow_total_destroyed();
    s64  un    = started ? sys_burrow_detach_for_proc(p, (u64)a, 64ull * PAGE_SIZE) : -1;
    int  cl    = started ? handle_close(p, (hidx_t)h) : -1;
    u64  dead  = burrow_total_destroyed() - dead0;
    u64  back  = test_free_pages_settled() - free0;
    s64  woke  = 0;
    u32  made  = 0;
    for (u32 i = 0; started && i < 8; i++) {
        s64 h2 = sys_waterhole_for_proc(q, 64ull * PAGE_SIZE, 0);
        s64 b  = h2 >= 0 ? tm_map(q, (hidx_t)h2, 64) : -1;
        if (b > 0) {
            made++;
            s64 n = sys_torpor_wake_for_proc(q, (u64)b, (u32)~0u);
            woke += n;
            (void)sys_burrow_detach_for_proc(q, (u64)b, 64ull * PAGE_SIZE);
        }
        if (h2 >= 0) (void)handle_close(q, (hidx_t)h2);
    }
    bool asleep = started && !tq_done(0);
    bool ended  = started && tq_finished(0);
    s64  rc     = g_tq_rc[0];
    tm_reap(p, 0);
    if (p) test_proc_free_drained(p);
    if (q) test_proc_free_drained(q);

    TEST_ASSERT(started, "a waiter asleep on a word of a waterhole");
    TEST_ASSERT(un == 0 && cl == 0 && dead == 1, "whose memory goes with its last handle and mapping");
    TEST_ASSERT(back >= 64u, "every page of it");
    TEST_ASSERT(made == 8u && woke == 0, "a wake in eight new ones takes nobody");
    TEST_ASSERT(asleep, "the waiter having slept through it all");
    TEST_ASSERT(ended && rc == TORPOR_ERR_ETIMEDOUT, "until its own time was up");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

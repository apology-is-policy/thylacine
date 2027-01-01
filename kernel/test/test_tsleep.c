// Deadline-bounded Rendez sleep (tsleep) tests (P5-tsleep).
//
// Five tests covering the contract in rendez.h / specs/tsleep.tla:
//
//   tsleep.fast_path_cond_true
//     cond already true at entry → tsleep returns TSLEEP_AWOKEN without
//     enqueuing. The deadline is irrelevant on the fast path.
//
//   tsleep.no_deadline_degrades
//     deadline_ns == 0 → tsleep is exactly sleep() (ARCH §8.8); cond
//     true → TSLEEP_AWOKEN, no enqueue.
//
//   tsleep.past_deadline_immediate
//     A deadline already in the past + cond false → tsleep returns
//     TSLEEP_TIMEDOUT immediately, never enqueuing on the Rendez or a
//     timer base.
//
//   tsleep.woken_before_deadline
//     Two-thread handoff. A consumer tsleeps with a far deadline; boot
//     sets cond and wakeup()s it before the deadline. The consumer
//     resumes, sees cond true, returns TSLEEP_AWOKEN — cond wins the
//     race against the (unreached) deadline. The consumer takes its own
//     timer entry off on its way out (tsleep.tla NoStaleTimerEntry).
//
//   tsleep.timeout_via_tick
//     Two-thread handoff. A consumer tsleeps with a short deadline;
//     boot never wakes it. The scheduler-tick scan (timerwait_tick)
//     expires the deadline and wakes the consumer, which returns
//     TSLEEP_TIMEDOUT. The end-to-end proof that a hung producer cannot
//     wedge a tsleep waiter (CORVUS-DESIGN §6.2; tsleep.tla
//     TsleepTerminates).

#include "test.h"

#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/spinlock.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

#include "../../arch/arm64/gic.h"
#include "../../arch/arm64/timer.h"

// ---------------------------------------------------------------------------
// cond predicates.
// ---------------------------------------------------------------------------

static volatile int g_tsl_cond;

static int tsl_cond_check(void *arg) { (void)arg; return g_tsl_cond; }
static int tsl_cond_true(void *arg)  { (void)arg; return 1; }
static int tsl_cond_false(void *arg) { (void)arg; return 0; }

// ---------------------------------------------------------------------------
// tsleep.fast_path_cond_true
// ---------------------------------------------------------------------------

void test_tsleep_fast_path_cond_true(void) {
    struct Rendez r = RENDEZ_INIT;

    TEST_EXPECT_EQ(current_thread()->state, THREAD_RUNNING,
        "boot must be RUNNING at test entry");

    // A real (future) deadline — but cond is already true, so the fast
    // path returns before the deadline is ever consulted.
    int ret = tsleep(&r, tsl_cond_true, NULL,
                     timer_now_ns() + 1000000000ull);

    TEST_EXPECT_EQ(ret, TSLEEP_AWOKEN,
        "cond true at entry → TSLEEP_AWOKEN fast path");
    TEST_EXPECT_EQ(current_thread()->state, THREAD_RUNNING,
        "fast path must not change state");
    TEST_ASSERT(r.waiter == NULL,
        "fast path must not enqueue a waiter");
    TEST_ASSERT(current_thread()->rendez_blocked_on == NULL,
        "fast path must not set the rendez backref");
}

// ---------------------------------------------------------------------------
// tsleep.no_deadline_degrades
// ---------------------------------------------------------------------------

void test_tsleep_no_deadline_degrades(void) {
    struct Rendez r = RENDEZ_INIT;

    // deadline_ns == 0 → tsleep is exactly sleep(). cond true → returns
    // TSLEEP_AWOKEN via sleep()'s fast path; no enqueue.
    int ret = tsleep(&r, tsl_cond_true, NULL, 0);

    TEST_EXPECT_EQ(ret, TSLEEP_AWOKEN,
        "no-deadline tsleep degrades to sleep → TSLEEP_AWOKEN");
    TEST_EXPECT_EQ(current_thread()->state, THREAD_RUNNING,
        "no-deadline fast path must not change state");
    TEST_ASSERT(r.waiter == NULL,
        "no-deadline fast path must not enqueue a waiter");
}

// ---------------------------------------------------------------------------
// tsleep.past_deadline_immediate
// ---------------------------------------------------------------------------

void test_tsleep_past_deadline_immediate(void) {
    struct Rendez r = RENDEZ_INIT;

    // deadline_ns == 1 — a timestamp long in the past (uptime is many
    // seconds by the time tests run). cond is false, so tsleep must
    // return TSLEEP_TIMEDOUT without ever transitioning to SLEEPING.
    int ret = tsleep(&r, tsl_cond_false, NULL, 1);

    TEST_EXPECT_EQ(ret, TSLEEP_TIMEDOUT,
        "past deadline + cond false → TSLEEP_TIMEDOUT");
    TEST_EXPECT_EQ(current_thread()->state, THREAD_RUNNING,
        "immediate timeout must not change state");
    TEST_ASSERT(r.waiter == NULL,
        "immediate timeout must not enqueue a waiter");
    TEST_ASSERT(current_thread()->rendez_blocked_on == NULL,
        "immediate timeout must not set the rendez backref");
}

// ---------------------------------------------------------------------------
// tsleep.woken_before_deadline + tsleep.timeout_via_tick — shared state.
// ---------------------------------------------------------------------------
//
//   g_tsl_cond     — the condition; producer sets to 1 before wakeup.
//   g_tsl_ran      — consumer increments: pre-tsleep → 1, post-tsleep → 2.
//   g_tsl_ret      — the value tsleep returned in the consumer.
//   g_tsl_deadline — absolute deadline (ns) boot passes to the consumer.
//   g_tsl_rendez   — the Rendez.

static volatile u32  g_tsl_ran;
static volatile int  g_tsl_ret;
static u64           g_tsl_deadline;
static struct Rendez g_tsl_rendez;
// The consumer's own rendez backref as its tsleep returned. Read after the reap:
// the slot thread is freed at its last switch-out, so it is never read after.
static struct Rendez *volatile g_tsl_backref;

// The consumer runs in a test_dying slot: a thread of a fresh Proc, so a kill
// ends its tsleep (#811), and the runner's sweep kills and reaps one a failed
// test left -- before the next test re-initialises the rendez it sleeps on.
static struct test_dying g_tsl_slot;

static void tsl_consumer_entry(void *arg) {
    (void)arg;
    g_tsl_ran++;                                         // → 1: pre-tsleep
    g_tsl_ret = tsleep(&g_tsl_rendez, tsl_cond_check, NULL, g_tsl_deadline);
    g_tsl_backref = __atomic_load_n(&current_thread()->rendez_blocked_on, __ATOMIC_RELAXED);
    g_tsl_ran++;                                         // → 2: post-tsleep
}

// Waits for the consumer's fn to return, then reaps it. False if it never
// returned -- the slot is the sweep's then -- or if the reap failed.
static bool tsl_reap(void) {
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_tsl_slot));
    if (!test_dying_done(&g_tsl_slot)) return false;
    test_dying_reap(&g_tsl_slot);
    return g_tsl_slot.proc == NULL;
}

// ---------------------------------------------------------------------------
// tsleep.woken_before_deadline
// ---------------------------------------------------------------------------

void test_tsleep_woken_before_deadline(void) {
    g_tsl_cond     = 0;
    g_tsl_ran      = 0;
    g_tsl_ret      = -1;
    g_tsl_backref  = &g_tsl_rendez;   // until the consumer records its own
    rendez_init(&g_tsl_rendez);
    // A far deadline — the wakeup must win this race.
    g_tsl_deadline = timer_now_ns() + 60ull * 1000000000ull;   // +60 s

    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");

    TEST_ASSERT(test_dying_start(&g_tsl_slot, tsl_consumer_entry, NULL, /*dead_now=*/false),
                "start the consumer");

    // Yield to consumer: it runs, increments to 1, tsleeps (cond 0,
    // deadline far) → SLEEPING; sched picks boot back.
    TEST_YIELD_UNTIL(g_tsl_ran >= 1u && test_dying_parked(&g_tsl_slot));

    TEST_EXPECT_EQ(g_tsl_ran, 1u,
        "consumer must have run once before sleeping");
    TEST_ASSERT(test_dying_parked(&g_tsl_slot),
        "consumer must be SLEEPING inside tsleep");
    TEST_ASSERT(test_dying_is(&g_tsl_slot, g_tsl_rendez.waiter),
        "consumer must be the rendez waiter");

    // Producer: set cond, wake. The wakeup beats the 60 s deadline.
    g_tsl_cond = 1;
    int n = wakeup(&g_tsl_rendez);

    TEST_EXPECT_EQ(n, 1, "wakeup reported exactly one waiter woken");
    TEST_ASSERT(!test_dying_parked(&g_tsl_slot),
        "consumer left the rendez after wakeup");
    TEST_ASSERT(g_tsl_rendez.waiter == NULL,
        "rendez waiter must be cleared after wakeup");
    // #811 (ARCH §8.8.1): the waker no longer clears rendez_blocked_on; the
    // owner clears it on its tsleep-resume under wait_lock. Until the consumer
    // resumes (the sched() below) its backref still points at the rendez.
    TEST_ASSERT(test_dying_view(&g_tsl_slot).blocked_on == &g_tsl_rendez,
        "consumer rendez backref persists until the owner resumes (#811)");

    // Yield: consumer resumes inside tsleep, re-checks cond (now true),
    // returns TSLEEP_AWOKEN, increments to 2, parks.
    TEST_YIELD_UNTIL(g_tsl_ran >= 2u);

    TEST_EXPECT_EQ(g_tsl_ran, 2u,
        "consumer must have run again post-wake");
    TEST_EXPECT_EQ(g_tsl_ret, TSLEEP_AWOKEN,
        "tsleep must return TSLEEP_AWOKEN — cond met before the deadline");

    TEST_ASSERT(tsl_reap(), "the consumer returned and was reaped");
    // #811: the owner cleared its backref on its tsleep-resume.
    TEST_ASSERT(g_tsl_backref == NULL,
        "consumer rendez backref cleared on the owner's tsleep-resume (#811)");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree empty after consumer freed");
}

// ---------------------------------------------------------------------------
// tsleep.timeout_via_tick
// ---------------------------------------------------------------------------

void test_tsleep_timeout_via_tick(void) {
    g_tsl_cond     = 0;
    g_tsl_ran      = 0;
    g_tsl_ret      = -1;
    g_tsl_backref  = &g_tsl_rendez;   // until the consumer records its own
    rendez_init(&g_tsl_rendez);
    // A short deadline; boot never wakes the consumer — the scheduler-
    // tick scan must.
    g_tsl_deadline = timer_now_ns() + 10ull * 1000000ull;      // +10 ms

    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");

    TEST_ASSERT(test_dying_start(&g_tsl_slot, tsl_consumer_entry, NULL, /*dead_now=*/false),
                "start the consumer");

    // Yield to consumer: runs, increments to 1, tsleeps (cond 0,
    // deadline +10 ms) → SLEEPING; sched picks boot back.
    TEST_YIELD_UNTIL(g_tsl_ran >= 1u && test_dying_parked(&g_tsl_slot));

    TEST_EXPECT_EQ(g_tsl_ran, 1u,
        "consumer must have run once before sleeping");
    TEST_ASSERT(test_dying_parked(&g_tsl_slot),
        "consumer must be SLEEPING inside tsleep");
    TEST_ASSERT(test_dying_is(&g_tsl_slot, g_tsl_rendez.waiter),
        "consumer must be the rendez waiter");

    // Spin yielding until the timer-tick scan times the consumer out and
    // it runs to completion. Real time advances as we spin; sched_tick →
    // timerwait_tick wakes the consumer ~10 ms in, and the next sched()
    // here switches to it. The iteration cap turns a stuck timeout into
    // a clean test failure rather than a hang.
    for (u64 i = 0; i < 100000000ull && g_tsl_ran < 2u; i++) sched();

    TEST_EXPECT_EQ(g_tsl_ran, 2u,
        "consumer must have timed out and run to completion");
    TEST_EXPECT_EQ(g_tsl_ret, TSLEEP_TIMEDOUT,
        "tsleep must return TSLEEP_TIMEDOUT — deadline passed, no wakeup");
    TEST_ASSERT(g_tsl_rendez.waiter == NULL,
        "rendez waiter must be cleared after the timeout wake");

    TEST_ASSERT(tsl_reap(), "the consumer returned and was reaped");
    TEST_ASSERT(g_tsl_backref == NULL,
        "consumer rendez backref must be cleared after the timeout wake");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree empty after consumer freed");
}

// ---------------------------------------------------------------------------
// tsleep.herd_timeout
// ---------------------------------------------------------------------------
//
// Several consumers, each in a deadlined tsleep on its own Rendez with a
// common deadline, all time out on the same tick — exercising
// timerwait_tick's one-at-a-time wake loop across multiple iterations
// (P5-tsleep-scale / audit F6: the scan wakes a herd one thread per
// base lock acquisition, not all under one hold).

#define TSL_HERD_N 3

static struct Rendez g_tsl_herd_rendez[TSL_HERD_N];
static volatile int  g_tsl_herd_ret[TSL_HERD_N];
static volatile u32  g_tsl_herd_done;
static u64           g_tsl_herd_deadline;
static volatile bool g_tsl_herd_exited[TSL_HERD_N];  // #109: per-consumer terminal-park handshake

static void tsl_herd_consumer(void *arg) {
    unsigned i = (unsigned)(uintptr_t)arg;
    g_tsl_herd_ret[i] = tsleep(&g_tsl_herd_rendez[i], tsl_cond_false, NULL,
                               g_tsl_herd_deadline);
    __atomic_fetch_add(&g_tsl_herd_done, 1u, __ATOMIC_RELAXED);
    test_kthread_park_terminal(&g_tsl_herd_exited[i]);  // #109: EXITING park
}

void test_tsleep_herd_timeout(void) {
    g_tsl_herd_done = 0;
    for (unsigned i = 0; i < TSL_HERD_N; i++) {
        rendez_init(&g_tsl_herd_rendez[i]);
        g_tsl_herd_ret[i] = -1;
        g_tsl_herd_exited[i] = false;
    }
    g_tsl_herd_deadline = timer_now_ns() + 10ull * 1000000ull;   // +10 ms

    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");

    struct Thread *c[TSL_HERD_N];
    for (unsigned i = 0; i < TSL_HERD_N; i++) {
        c[i] = test_kthread_create_with_arg(tsl_herd_consumer,
                                      (void *)(uintptr_t)i);
        TEST_ASSERT(c[i] != NULL,
            "thread_create_with_arg(herd consumer) failed");
        ready(c[i]);
    }

    // Yield until every consumer has run, tsleeped, been timed out by
    // timerwait_tick once the common deadline passes, and run to
    // completion. The cap turns a stuck herd into a clean test failure.
    for (u64 spin = 0;
         spin < 100000000ull && g_tsl_herd_done < (u32)TSL_HERD_N;
         spin++) {
        sched();
    }

    TEST_EXPECT_EQ(g_tsl_herd_done, (u32)TSL_HERD_N,
        "every herd consumer must have timed out and finished");
    for (unsigned i = 0; i < TSL_HERD_N; i++) {
        TEST_EXPECT_EQ(g_tsl_herd_ret[i], TSLEEP_TIMEDOUT,
            "each herd consumer's tsleep must return TSLEEP_TIMEDOUT");
    }

    bool joined = true;
    for (unsigned i = 0; i < TSL_HERD_N; i++)
        if (!test_kthread_join_free(c[i], &g_tsl_herd_exited[i])) joined = false;
    if (!joined) return;
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree empty after the herd is freed");
}

// ---------------------------------------------------------------------------
// timerwait.earliest_deadline -- the TI-1 nearest-deadline scan.
// ---------------------------------------------------------------------------
//
// Empty list -> 0; two deadlined sleepers -> the minimum sleep_deadline (the
// nearer one); back to 0 once both are woken + freed. The deadline is exact
// (read straight off the parked Thread's stored counter value), so the min
// assertion is deterministic, not timing-sensitive. The idle loop (TI-2) arms
// its one-shot to this value.

#define ED_N 2

static volatile int  g_ed_cond;
static volatile u32  g_ed_done;
static u64           g_ed_deadline[ED_N];
static struct Rendez g_ed_rendez[ED_N];
static volatile bool g_ed_exited[ED_N];

static int ed_cond_check(void *arg) { (void)arg; return g_ed_cond; }

static void ed_consumer(void *arg) {
    unsigned i = (unsigned)(uintptr_t)arg;
    tsleep(&g_ed_rendez[i], ed_cond_check, NULL, g_ed_deadline[i]);
    __atomic_fetch_add(&g_ed_done, 1u, __ATOMIC_RELAXED);
    test_kthread_park_terminal(&g_ed_exited[i]);
}

// The runner's ender for the timer-wait tests (test_kthreads_end): a consumer a
// test that failed left asleep has its condition set and is woken, so it runs to
// its park long before its deadline. A Rendez no test has set up is zeroed, which
// is its initial state.
void timerwait_test_end_kthreads(void) {
    g_ed_cond = 1;
    for (unsigned i = 0; i < ED_N; i++) (void)wakeup(&g_ed_rendez[i]);
}

// timerwait.ender_wakes_a_stranded_consumer
//   A deadlined consumer its test left asleep is woken by the runner's ender and
//   runs to its park long before its deadline.
void test_timerwait_ender_wakes_a_stranded_consumer(void) {
    g_ed_cond = 0;
    g_ed_done = 0;
    rendez_init(&g_ed_rendez[0]);
    g_ed_exited[0] = false;
    g_ed_deadline[0] = timer_now_ns() + 60ull * 1000000000ull;
    struct Thread *c = test_kthread_create_with_arg(ed_consumer, (void *)(uintptr_t)0);
    TEST_ASSERT(c != NULL, "thread_create_with_arg(ed consumer) failed");
    ready(c);
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&c->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING);
    bool asleep = __atomic_load_n(&c->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING;
    (void)test_kthreads_end();
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_ed_exited[0], __ATOMIC_ACQUIRE));
    bool parked = __atomic_load_n(&g_ed_exited[0], __ATOMIC_ACQUIRE);
    if (!parked) {
        g_ed_cond = 1;
        (void)wakeup(&g_ed_rendez[0]);
    }
    bool freed = test_kthread_join_free(c, &g_ed_exited[0]);
    TEST_ASSERT(asleep, "premise: the consumer slept");
    TEST_ASSERT(parked, "the ender woke a stranded consumer before its deadline");
    TEST_ASSERT(freed, "control: the consumer was freed");
}

void test_timerwait_earliest_deadline(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");
    // A console without an interrupt has a thread that looks every 2 ms, while something is in its ring.
    for (struct test_limit since = test_limit(50000000ull); timerwait_earliest_deadline() != 0 && test_limit_left(&since);) sched();
    TEST_EXPECT_EQ(timerwait_earliest_deadline(), 0ull,
        "no deadlined sleeper -> earliest deadline 0");

    g_ed_cond = 0;
    g_ed_done = 0;
    for (unsigned i = 0; i < ED_N; i++) {
        rendez_init(&g_ed_rendez[i]);
        g_ed_exited[i] = false;
    }
    // Two distinct far deadlines; consumer 1 (the +30 s sleeper) is the nearer.
    g_ed_deadline[0] = timer_now_ns() + 60ull * 1000000000ull;
    g_ed_deadline[1] = timer_now_ns() + 30ull * 1000000000ull;

    struct Thread *c[ED_N];
    for (unsigned i = 0; i < ED_N; i++) {
        c[i] = test_kthread_create_with_arg(ed_consumer, (void *)(uintptr_t)i);
        TEST_ASSERT(c[i] != NULL, "thread_create_with_arg(ed consumer) failed");
        ready(c[i]);
    }

    // Yield until both consumers have parked in tsleep (SLEEPING + linked on
    // this CPU's timer base). The cap turns a stuck park into a clean failure.
    for (u64 spin = 0; spin < 100000000ull &&
         !(c[0]->state == THREAD_SLEEPING && c[1]->state == THREAD_SLEEPING);
         spin++) {
        sched();
    }
    TEST_EXPECT_EQ(c[0]->state, THREAD_SLEEPING, "consumer 0 must be SLEEPING");
    TEST_EXPECT_EQ(c[1]->state, THREAD_SLEEPING, "consumer 1 must be SLEEPING");

    // The earliest deadline is the minimum stored sleep_deadline -- consumer 1.
    u64 expect_min = c[0]->sleep_deadline < c[1]->sleep_deadline
                   ? c[0]->sleep_deadline : c[1]->sleep_deadline;
    TEST_EXPECT_EQ(timerwait_earliest_deadline(), expect_min,
        "earliest deadline must equal the minimum sleep_deadline");
    TEST_EXPECT_EQ(timerwait_earliest_deadline(), c[1]->sleep_deadline,
        "consumer 1 (the +30 s sleeper) must be the nearest deadline");

    // Wake both: set cond, wakeup each. They resume in tsleep, see cond true,
    // return TSLEEP_AWOKEN, increment done, park. (cond false would re-sleep.)
    g_ed_cond = 1;
    for (unsigned i = 0; i < ED_N; i++) wakeup(&g_ed_rendez[i]);
    for (u64 spin = 0; spin < 100000000ull && g_ed_done < (u32)ED_N; spin++) {
        sched();
    }
    TEST_EXPECT_EQ(g_ed_done, (u32)ED_N,
        "both consumers must have resumed and finished");

    bool joined = true;
    for (unsigned i = 0; i < ED_N; i++)
        if (!test_kthread_join_free(c[i], &g_ed_exited[i])) joined = false;
    if (!joined) return;
    TEST_EXPECT_EQ(timerwait_earliest_deadline(), 0ull,
        "earliest deadline back to 0 after both sleepers wake + free");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree empty after both consumers freed");
}

// ---------------------------------------------------------------------------
// timerbase.* -- the per-CPU timer bases (specs/tsleep.tla).
// ---------------------------------------------------------------------------
//
// No secondary's tick runs in the test phase, so every sleeper here, whatever CPU it
// runs on, links on cpu0's base, and that is the base the walk reads. A wake leaves the
// entry on the base; its owner takes it off, and a tick that finds it first wakes nothing.

#define TB_N    6
#define TB_S    1000000000ull
#define TB_MS   1000000ull
#define TB_TRIES 6u

static volatile int  g_tb_cond[TB_N];
static struct Rendez g_tb_rendez[TB_N];
static u64           g_tb_deadline[TB_N];
static volatile int  g_tb_ret[TB_N];
static volatile int  g_tb_cpu[TB_N];
static volatile bool g_tb_done[TB_N];
static volatile bool g_tb_exited[TB_N];

static int tb_cond(void *arg) { return g_tb_cond[(unsigned)(uintptr_t)arg]; }

static void tb_consumer(void *arg) {
    unsigned i = (unsigned)(uintptr_t)arg;
    g_tb_cpu[i] = (int)smp_cpu_idx_self();
    g_tb_ret[i] = tsleep(&g_tb_rendez[i], tb_cond, arg, g_tb_deadline[i]);
    __atomic_store_n(&g_tb_done[i], true, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_tb_exited[i]);
}

static struct Thread *tb_create(unsigned i, u64 deadline_ns) {
    rendez_init(&g_tb_rendez[i]);
    g_tb_cond[i]     = 0;
    g_tb_ret[i]      = -1;
    g_tb_cpu[i]      = -1;
    g_tb_deadline[i] = deadline_ns;
    g_tb_done[i]     = false;
    g_tb_exited[i]   = false;
    return test_kthread_create_with_arg(tb_consumer, (void *)(uintptr_t)i);
}

// On this CPU, to its sleep: *c is NULL on a failure. A short deadline may be gone
// before the consumer gets to sleep, so done ends the wait too.
static void tb_start(struct Thread **c, unsigned i, u64 deadline_ns) {
    struct Thread *t = tb_create(i, deadline_ns);
    *c = NULL;
    TEST_ASSERT(t != NULL, "thread_create_with_arg(timerbase consumer) failed");
    ready(t);
    TEST_YIELD_UNTIL(t->state == THREAD_SLEEPING ||
                     __atomic_load_n(&g_tb_done[i], __ATOMIC_ACQUIRE));
    *c = t;
}

// On a secondary, to its sleep. A spin: only the IPI's dispatch there is being waited for.
static void tb_start_on_peer(struct Thread **c, unsigned i, u64 deadline_ns, unsigned peer) {
    struct Thread *t = tb_create(i, deadline_ns);
    *c = NULL;
    TEST_ASSERT(t != NULL, "thread_create_with_arg(timerbase consumer) failed");
    ready_on(peer, t);
    (void)gic_send_ipi(peer, IPI_RESCHED);
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (t->state != THREAD_SLEEPING &&
           !__atomic_load_n(&g_tb_done[i], __ATOMIC_ACQUIRE) && test_limit_left(&dl))
        __asm__ __volatile__("yield" ::: "memory");
    *c = t;
}

static void tb_expect_base(struct Thread *const *want, unsigned n, const char *what) {
    struct Thread *got[TB_N];
    struct Thread *tail = NULL;
    u64 earliest = ~0ull;
    unsigned count = timer_base_walk_for_test(got, TB_N, &tail, &earliest);
    TEST_EXPECT_EQ(count, n, what);
    for (unsigned k = 0; k < n; k++) TEST_EXPECT_EQ(got[k], want[k], what);
    TEST_EXPECT_EQ(tail, n ? want[n - 1] : NULL, what);
    TEST_EXPECT_EQ(earliest, n ? want[0]->sleep_deadline : 0ull, what);
}

// The wake leaves the entry; the owner, running, takes it off before it returns.
static void tb_finish(struct Thread *c, unsigned i) {
    g_tb_cond[i] = 1;
    TEST_EXPECT_EQ(wakeup(&g_tb_rendez[i]), 1, "wakeup found the sleeper");
    TEST_YIELD_UNTIL(__atomic_load_n(&g_tb_done[i], __ATOMIC_ACQUIRE));
    TEST_EXPECT_EQ(g_tb_ret[i], TSLEEP_AWOKEN, "the woken consumer saw its condition");
    TEST_EXPECT_EQ(c->timer_base_cpu, 0u, "the consumer left no entry behind");
}

void test_timerbase_sorted_and_fifo(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    tb_expect_base(NULL, 0, "no timed sleeper at test entry");

    u64 now = timer_now_ns();
    // c[1] and c[3] share one value: equal deadlines expire in the order they slept.
    u64 d[TB_N] = { now + 40 * TB_S, now + 20 * TB_S, now + 30 * TB_S,
                    now + 20 * TB_S, now + 25 * TB_S, now + 50 * TB_S };
    struct Thread *c[TB_N];
    for (unsigned i = 0; i < 4; i++) {
        tb_start(&c[i], i, d[i]);
        TEST_ASSERT(c[i] != NULL && c[i]->state == THREAD_SLEEPING,
            "a far-deadline consumer must reach its sleep");
    }
    struct Thread *four[] = { c[1], c[3], c[2], c[0] };
    tb_expect_base(four, 4, "sorted by deadline, then by the order they slept");

    tb_finish(c[3], 3);
    struct Thread *no_middle[] = { c[1], c[2], c[0] };
    tb_expect_base(no_middle, 3, "off the middle: both neighbours relinked");

    tb_finish(c[0], 0);
    struct Thread *no_tail[] = { c[1], c[2] };
    tb_expect_base(no_tail, 2, "off the tail: the tail moved back");

    tb_finish(c[1], 1);
    struct Thread *no_head[] = { c[2] };
    tb_expect_base(no_head, 1, "off the head: head and earliest moved on");

    tb_start(&c[4], 4, d[4]);
    TEST_ASSERT(c[4] != NULL, "consumer 4 must start");
    struct Thread *new_head[] = { c[4], c[2] };
    tb_expect_base(new_head, 2, "a nearer deadline links at the head");

    tb_start(&c[5], 5, d[5]);
    TEST_ASSERT(c[5] != NULL, "consumer 5 must start");
    struct Thread *new_tail[] = { c[4], c[2], c[5] };
    tb_expect_base(new_tail, 3, "a later deadline links at the tail");

    tb_finish(c[4], 4);
    tb_finish(c[2], 2);
    tb_finish(c[5], 5);
    tb_expect_base(NULL, 0, "the base is empty after the last owner left");

    bool joined = true;
    for (unsigned i = 0; i < TB_N; i++)
        if (!test_kthread_join_free(c[i], &g_tb_exited[i])) joined = false;
    if (!joined) return;
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after the consumers freed");
}

void test_timerbase_wake_takes_no_timer_lock(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Rendez empty = RENDEZ_INIT;
    struct Thread *timed, *plain;
    tb_start(&timed, 0, timer_now_ns() + 60 * TB_S);
    TEST_ASSERT(timed != NULL && timed->state == THREAD_SLEEPING,
        "the deadlined consumer must reach its sleep");
    tb_start(&plain, 1, 0);
    TEST_ASSERT(plain != NULL && plain->state == THREAD_SLEEPING,
        "the plain consumer must reach its sleep");

    // A wake that took this lock would spin here on a lock this thread holds, to the
    // boot's timeout. No TEST_ macro under it: one would return with the lock held.
    irq_state_t s = timer_base_lock_for_test();
    int n_empty = wakeup(&empty);
    g_tb_cond[0] = 1;
    int n_timed = wakeup(&g_tb_rendez[0]);
    g_tb_cond[1] = 1;
    int n_plain = wakeup(&g_tb_rendez[1]);
    u16 mark = __atomic_load_n(&timed->timer_base_cpu, __ATOMIC_RELAXED);
    bool still_sleeping = timed->state == THREAD_SLEEPING;
    timer_base_unlock_for_test(s);

    TEST_EXPECT_EQ(n_empty, 0, "an empty rendez wakes nobody");
    TEST_EXPECT_EQ(n_timed, 1, "the deadlined sleeper was woken");
    TEST_EXPECT_EQ(n_plain, 1, "the plain sleeper was woken");
    TEST_ASSERT(!still_sleeping, "the wake took effect under the held base lock");
    TEST_EXPECT_NE(mark, 0u, "the wake left the timer entry for its owner");

    TEST_YIELD_UNTIL(__atomic_load_n(&g_tb_done[0], __ATOMIC_ACQUIRE) &&
                     __atomic_load_n(&g_tb_done[1], __ATOMIC_ACQUIRE));
    TEST_EXPECT_EQ(g_tb_ret[0], TSLEEP_AWOKEN, "the deadlined consumer saw its condition");
    TEST_EXPECT_EQ(g_tb_ret[1], TSLEEP_AWOKEN, "the plain consumer saw its condition");
    TEST_EXPECT_EQ(timed->timer_base_cpu, 0u, "the owner took its entry off");
    tb_expect_base(NULL, 0, "the base is empty after the owner left");

    TEST_KTHREAD_JOIN(timed, &g_tb_exited[0]);
    TEST_KTHREAD_JOIN(plain, &g_tb_exited[1]);
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after the consumers freed");
}

void test_timerbase_stale_entry_fires_no_wake(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    tb_expect_base(NULL, 0, "no timed sleeper at test entry");

    // The wake must beat the deadline for the entry to go stale. When the tick gets
    // there first the attempt proves nothing, so the next takes a longer deadline.
    struct Thread *c = NULL;
    bool won = false;
    for (unsigned attempt = 0; attempt < TB_TRIES && !won; attempt++) {
        tb_start(&c, 0, timer_now_ns() + (2ull * TB_MS << attempt));
        TEST_ASSERT(c != NULL, "the consumer must start");
        if (wakeup(&g_tb_rendez[0]) == 1) {
            won = true;
        } else {
            TEST_YIELD_UNTIL(__atomic_load_n(&g_tb_done[0], __ATOMIC_ACQUIRE));
            TEST_KTHREAD_JOIN(c, &g_tb_exited[0]);
        }
    }
    TEST_ASSERT(won, "the wake never beat the deadline in any attempt");

    // This thread holds the CPU past the deadline with IRQs on: the tick finds the entry
    // expired while its owner, runnable, has not run to take it off.
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    spin_preempt_inc();
    while (__atomic_load_n(&c->timer_base_cpu, __ATOMIC_RELAXED) != 0 && test_limit_left(&dl))
        __asm__ __volatile__("yield" ::: "memory");
    u16  mark     = __atomic_load_n(&c->timer_base_cpu, __ATOMIC_RELAXED);
    int  state    = (int)c->state;
    bool timedout = c->sleep_timedout;
    g_tb_cond[0]  = 1;
    spin_preempt_dec();

    TEST_EXPECT_EQ(mark, 0u, "the tick took the stale entry off");
    TEST_EXPECT_EQ(state, (int)THREAD_RUNNABLE, "and left its owner runnable, not woken twice");
    TEST_ASSERT(!timedout, "and did not record a timeout on a thread already woken");

    TEST_YIELD_UNTIL(__atomic_load_n(&g_tb_done[0], __ATOMIC_ACQUIRE));
    TEST_EXPECT_EQ(g_tb_ret[0], TSLEEP_AWOKEN, "the owner returned AWOKEN, its wake intact");
    tb_expect_base(NULL, 0, "the base is empty after the stale entry went");

    TEST_KTHREAD_JOIN(c, &g_tb_exited[0]);
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after the consumer freed");
}

void test_timerbase_secondary_links_on_cpu0(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    tb_expect_base(NULL, 0, "no timed sleeper at test entry");
    const unsigned peer = 1;

    struct Thread *c;
    tb_start_on_peer(&c, 0, timer_now_ns() + 60 * TB_S, peer);
    TEST_ASSERT(c != NULL, "the consumer must start");
    TEST_EXPECT_EQ(c->state, THREAD_SLEEPING, "the consumer must reach its sleep on the peer");
    TEST_EXPECT_EQ(g_tb_cpu[0], (int)peer, "the consumer must have run on the peer");
    TEST_EXPECT_EQ(c->timer_base_cpu, 1u, "a secondary with no tick links on cpu0's base");
    struct Thread *one[] = { c };
    tb_expect_base(one, 1, "cpu0's base holds the secondary's sleeper");
    tb_finish(c, 0);
    TEST_KTHREAD_JOIN(c, &g_tb_exited[0]);

    // The deadline must outlast the walk to the peer for the tick to be what ends the
    // wait: sleep_timedout says it was.
    bool by_tick = false;
    for (unsigned attempt = 0; attempt < TB_TRIES && !by_tick; attempt++) {
        tb_start_on_peer(&c, 0, timer_now_ns() + (10ull * TB_MS << attempt), peer);
        TEST_ASSERT(c != NULL, "the consumer must start");
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (!__atomic_load_n(&g_tb_done[0], __ATOMIC_ACQUIRE) && test_limit_left(&dl)) sched();
        TEST_ASSERT(__atomic_load_n(&g_tb_done[0], __ATOMIC_ACQUIRE),
            "cpu0's tick must end a secondary's timed sleep");
        TEST_EXPECT_EQ(g_tb_ret[0], TSLEEP_TIMEDOUT, "no one woke it: the deadline ended it");
        by_tick = c->sleep_timedout;
        TEST_KTHREAD_JOIN(c, &g_tb_exited[0]);
    }
    TEST_ASSERT(by_tick, "no attempt's deadline outlasted the walk to the peer");
    tb_expect_base(NULL, 0, "the base is empty after the timeout");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after the consumer freed");
}

// timerbase.a_cpu_at_rest_runs_what_it_wakes, timerbase.a_small_cpu_at_rest_runs_it_too,
// timerbase.two_that_wake_at_once_run_at_once
//   Sleepers whose deadlines cpu0's idle serves, with placement on as in production. One
//   that it wakes runs there, and no peer gets an interrupt for it, also where the thread
//   is a heavy one and cpu0 smaller than its peers. Of two that it wakes
//   at once the second does not wait behind the first: each stays awake until it has seen
//   the other so, with no tick in between, which would have a peer take the one that waits.
#define TR_ROUNDS 12u
static struct Rendez     g_tr_rendez[2], g_tr_end;
static u64               g_tr_start;
static unsigned          g_tr_n;
static volatile int      g_tr_cpu[TR_ROUNDS];
static volatile u64      g_tr_by[TR_ROUNDS];
static volatile unsigned g_tr_awake[2];
static volatile bool     g_tr_met[2][TR_ROUNDS];
static volatile unsigned g_tr_strayed, g_tr_ended;
static volatile bool     g_tr_exited[2], g_tr_ran;

static bool tr_meets(unsigned i, unsigned round) {
    irq_state_t s = spin_lock_irqsave(NULL);
    __atomic_store_n(&g_tr_awake[i], round, __ATOMIC_RELEASE);
    u64 until = timer_now_ns() + 5u * TB_MS;
    bool met;
    do met = __atomic_load_n(&g_tr_awake[1u - i], __ATOMIC_ACQUIRE) >= round;
    while (!met && timer_now_ns() < until);
    spin_unlock_irqrestore(NULL, s);
    return met;
}

static void tr_sleeper(void *arg) {
    unsigned i = (unsigned)(uintptr_t)arg;
    for (unsigned r = 0; r < TR_ROUNDS; r++) {
        bool here = smp_cpu_idx_self() == 0;
        u64 before = sched_cpu_ctxt(0);
        current_thread()->util = SCHED_CAPACITY_SCALE;
        (void)tsleep(&g_tr_rendez[i], tsl_cond_false, NULL, g_tr_start + (r + 1u) * 10u * TB_MS);
        int cpu = (int)smp_cpu_idx_self();
        if (g_tr_n == 2u) {
            g_tr_met[i][r] = tr_meets(i, r + 1u);
            continue;
        }
        g_tr_cpu[r] = cpu;
        g_tr_by[r] = timer_now_ns() - (g_tr_start + (r + 1u) * 10u * TB_MS);
        // cpu0 has switched to its idle since and to nothing else: that woke this one. A
        // cpu0 that its host held gives it away.
        if (here && cpu != 0 && g_tr_by[r] <= TB_MS && sched_cpu_ctxt(0) - before == 1u)
            __atomic_fetch_add(&g_tr_strayed, 1u, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&g_tr_ended, 1u, __ATOMIC_RELEASE);
    (void)wakeup(&g_tr_end);
    test_kthread_park_terminal(&g_tr_exited[i]);
}

static int tr_all_ended(void *arg) {
    return __atomic_load_n(&g_tr_ended, __ATOMIC_ACQUIRE) == (unsigned)(uintptr_t)arg;
}

static u64 tr_peer_kicks(void) {
    u64 sum = 0;
    for (unsigned c = 1; c < DTB_MAX_CPUS; c++) sum += g_ipi_resched_count[c];
    return sum;
}

static bool tr_a_peer_is_idle(void) {
    for (int k = 0; k < 200; k++) {
        for (unsigned p = 1; p < DTB_MAX_CPUS; p++)
            if (sched_idle_in_wfi(p)) return true;
        timer_busy_wait_ticks(1);
    }
    return false;
}

// `n` sleepers through their rounds, from cpu0 on, which is `small` or as big as its
// peers; how many interrupts those got.
static void tr_run(unsigned n, bool small, u64 *kicks) {
    struct Thread *c[2];
    u32 caps[DTB_MAX_CPUS];
    for (unsigned p = 0; p < DTB_MAX_CPUS; p++) caps[p] = p == 0 ? SCHED_CAPACITY_SCALE / 2u : SCHED_CAPACITY_SCALE;
    g_tr_ran = false;
    TEST_ASSERT(tr_a_peer_is_idle(), "premise: a peer is idle");
    rendez_init(&g_tr_end);
    g_tr_ended = g_tr_strayed = 0;
    g_tr_awake[0] = g_tr_awake[1] = 0;
    g_tr_n = n;
    for (unsigned i = 0; i < n; i++) {
        rendez_init(&g_tr_rendez[i]);
        g_tr_exited[i] = false;
        c[i] = test_kthread_create_with_arg(tr_sleeper, (void *)(uintptr_t)i);
        TEST_ASSERT(c[i] != NULL, "thread_create_with_arg(sleeper) failed");
    }
    g_tr_start = timer_now_ns() + 10u * TB_MS;
    for (unsigned i = 0; i < n; i++) ready(c[i]);
    if (small) sched_capacity_override_for_test(caps, DTB_MAX_CPUS);
    sched_set_notify_enabled(true);
    *kicks = tr_peer_kicks();
    (void)tsleep(&g_tr_end, tr_all_ended, (void *)(uintptr_t)n, timer_now_ns() + 10u * TB_S);
    *kicks = tr_peer_kicks() - *kicks;
    sched_set_notify_enabled(false);
    if (small) sched_capacity_init();
    TEST_ASSERT(tr_all_ended((void *)(uintptr_t)n), "every sleeper went through its rounds");
    for (unsigned i = 0; i < n; i++) TEST_KTHREAD_JOIN(c[i], &g_tr_exited[i]);
    g_tr_ran = true;
}

static void tr_one_stays(bool small) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    u64 kicks = 0;
    tr_run(1, small, &kicks);
    if (!g_tr_ran) return;
    unsigned kept = 0;
    for (unsigned r = 0; r < TR_ROUNDS; r++) kept += g_tr_cpu[r] == 0;
    TEST_EXPECT_EQ(g_tr_strayed, 0u, "a thread that an idle CPU wakes runs on that CPU");
    TEST_ASSERT(kept > TR_ROUNDS / 2u, "and did so in most rounds");
    TEST_ASSERT(kicks < TR_ROUNDS / 2u, "no peer is interrupted for it");
}

// timerbase.a_cpu_that_comes_late_gives_its_thread_away
//   cpu0 keeps its interrupts masked over a sleeper's deadline, as a CPU that its host does
//   not run, and goes to sleep. Its idle serves the deadline then, at rest and late: the
//   sleeper runs on a peer, although cpu0 looks for work before that one comes. A sleeper
//   that it wakes in time stays, behind the late ones too.
// timerbase.a_cpu_that_came_late_keeps_what_it_wakes_in_time
//   The same with a second sleeper, whose deadline comes 0.45 ms behind that late look.
static u64          g_tl_at[2];
static volatile int g_tl_from[2], g_tl_cpu[2];

static void tl_sleeper(void *arg) {
    unsigned i = (unsigned)(uintptr_t)arg;
    g_tl_from[i] = (int)smp_cpu_idx_self();
    (void)tsleep(&g_tr_rendez[i], tsl_cond_false, NULL, g_tl_at[i]);
    g_tl_cpu[i] = (int)smp_cpu_idx_self();
    // The last one alone ends the round: cpu0 is at rest until then.
    if (__atomic_fetch_add(&g_tr_ended, 1u, __ATOMIC_ACQ_REL) + 1u == g_tr_n) (void)wakeup(&g_tr_end);
    test_kthread_park_terminal(&g_tr_exited[i]);
}

// `n` sleepers of cpu0's. The last is counted where it ran: one alone if cpu0 came late or in time
// as it should have by its own account, for the host's timers have a say in how late; a second if
// cpu0 had come late for the first within SCHED_CALL_NS before.
static void tl_round(unsigned n, bool held, unsigned *away, unsigned *stayed) {
    struct Thread *c[2];
    g_tr_ran = false;
    TEST_ASSERT(tr_a_peer_is_idle(), "premise: a peer is idle");
    rendez_init(&g_tr_end);
    g_tr_ended = 0;
    g_tr_n = n;
    for (unsigned i = 0; i < n; i++) {
        rendez_init(&g_tr_rendez[i]);
        g_tr_exited[i] = false;
        c[i] = test_kthread_create_with_arg(tl_sleeper, (void *)(uintptr_t)i);
        TEST_ASSERT(c[i] != NULL, "thread_create_with_arg(sleeper) failed");
    }
    g_tl_at[0] = timer_now_ns() + 10u * TB_MS;
    const u64 until = g_tl_at[0] + 2u * SCHED_LATE_NS;
    g_tl_at[1] = until + SCHED_CALL_NS / 2u;
    for (unsigned i = 0; i < n; i++) ready(c[i]);
    for (unsigned i = 0; i < n; i++)
        TEST_YIELD_UNTIL(__atomic_load_n(&c[i]->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING);
    sched_set_notify_enabled(true);
    irq_state_t s = spin_lock_irqsave(NULL);
    const u64 was = sched_late_at_for_test(0);
    while (held && timer_now_ns() < until) { }
    (void)tsleep(&g_tr_end, tr_all_ended, (void *)(uintptr_t)n, timer_now_ns() + 10u * TB_S);
    const u64 late_at = sched_late_at_for_test(was);
    spin_unlock_irqrestore(NULL, s);
    sched_set_notify_enabled(false);
    TEST_ASSERT(tr_all_ended((void *)(uintptr_t)n), "every sleeper ran again");
    for (unsigned i = 0; i < n; i++) TEST_KTHREAD_JOIN(c[i], &g_tr_exited[i]);
    bool counts = g_tl_from[0] == 0;
    if (n == 1u) counts = counts && (late_at != 0) == held;
    else counts = counts && g_tl_from[1] == 0 && late_at != 0 && late_at < g_tl_at[1] &&
                  g_tl_at[1] - late_at < SCHED_CALL_NS / 4u * 3u;
    if (counts) ++*(g_tl_cpu[n - 1u] ? away : stayed);
    g_tr_ran = true;
}

void test_timerbase_a_cpu_that_comes_late_gives_its_thread_away(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    for (unsigned held = 2u; held-- > 0;) {
        unsigned away = 0, stayed = 0;
        for (unsigned r = 0; r < TR_ROUNDS; r++) {
            tl_round(1, held, &away, &stayed);
            if (!g_tr_ran) return;
        }
        TEST_ASSERT(away + stayed > TR_ROUNDS / 2u, "premise: cpu0 woke it, late or in time as it should");
        if (held) TEST_ASSERT(away > stayed, "a thread that a CPU wakes late goes to another");
        else TEST_ASSERT(stayed > away, "one that it wakes in time stays, after late ones too");
    }
}

void test_timerbase_a_cpu_that_came_late_keeps_what_it_wakes_in_time(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    unsigned away = 0, stayed = 0;
    for (unsigned r = 0; r < 4u * TR_ROUNDS && away + stayed < TR_ROUNDS; r++) {
        tl_round(2, true, &away, &stayed);
        if (!g_tr_ran) return;
    }
    TEST_ASSERT(away + stayed > TR_ROUNDS / 2u, "premise: cpu0 came late for one sleeper and in time for the next");
    TEST_ASSERT(stayed > away, "a CPU that came late just now gives away what it wakes in time");
}

void test_timerbase_a_cpu_at_rest_runs_what_it_wakes(void) { tr_one_stays(false); }
void test_timerbase_a_small_cpu_at_rest_runs_it_too(void) { tr_one_stays(true); }

// timerbase.a_cpu_whose_timer_is_coarse_keeps_what_it_wakes -- every sleep of cpu0's ends late by half
// of it, as macOS ends them. cpu0 is run all the while, and no other CPU would be in time. It does not
// know its timer yet.
void test_timerbase_a_cpu_whose_timer_is_coarse_keeps_what_it_wakes(void) {
    sched_coarse_timer_for_test(true, false);
    tr_one_stays(false);
    sched_coarse_timer_for_test(false, false);
    if (!g_tr_ran) return;
    unsigned coarse = 0;
    for (unsigned r = 0; r < TR_ROUNDS; r++) coarse += g_tr_by[r] > SCHED_LATE_NS;
    TEST_ASSERT(coarse > TR_ROUNDS / 4u, "premise: the sleeps ended over two ticks late");
}

// timerbase.a_cpu_learns_that_its_timer_is_coarse -- the same timer, and the CPU may conclude from its
// sleeps what it is: it asks for less, and what sleeps there runs in time from the second round on.
void test_timerbase_a_cpu_learns_that_its_timer_is_coarse(void) {
    sched_coarse_timer_for_test(true, true);
    tr_one_stays(false);
    sched_coarse_timer_for_test(false, true);
    if (!g_tr_ran) return;
    unsigned in_time = 0;
    for (unsigned r = 0; r < TR_ROUNDS; r++) in_time += g_tr_by[r] <= SCHED_LATE_NS;
    TEST_ASSERT(in_time > TR_ROUNDS / 2u, "a CPU whose timer is coarse lets its sleepers wait for it");
}

void test_timerbase_two_that_wake_at_once_run_at_once(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    u64 kicks = 0;
    tr_run(2, false, &kicks);
    if (!g_tr_ran) return;
    unsigned met = 0;
    for (unsigned r = 0; r < TR_ROUNDS; r++) met += g_tr_met[0][r] && g_tr_met[1][r];
    TEST_ASSERT(met > TR_ROUNDS / 2u, "of two that an idle CPU wakes at once neither waits behind the other");
}

// The runner's ender for this suite (test_kthreads_end): a consumer a test that
// failed left asleep has its condition set and is woken, so it runs to its park.
// A Rendez no test has set up is zeroed, which is its initial state.
void timerbase_test_end_kthreads(void) {
    for (unsigned i = 0; i < TB_N; i++) {
        g_tb_cond[i] = 1;
        (void)wakeup(&g_tb_rendez[i]);
    }
}

// timerbase.ender_wakes_a_stranded_consumer
//   A consumer its test left asleep, on a peer where there is one, is woken by the
//   runner's ender and runs to its park rather than stopping the suite; unpinned,
//   the wake queues it on the waking CPU. The deadline outlasts every wait here.
void test_timerbase_ender_wakes_a_stranded_consumer(void) {
    bool smp = smp_cpu_count() >= 2;
    struct Thread *c;
    if (smp) tb_start_on_peer(&c, 0, timer_now_ns() + 40 * TB_S, 1);
    else tb_start(&c, 0, timer_now_ns() + 40 * TB_S);
    TEST_ASSERT(c != NULL, "the consumer must start");
    bool asleep = c->state == THREAD_SLEEPING;
    (void)test_kthreads_end();
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_tb_done[0], __ATOMIC_ACQUIRE));
    bool done = __atomic_load_n(&g_tb_done[0], __ATOMIC_ACQUIRE);
    int ret = g_tb_ret[0];
    if (!done) {
        g_tb_cond[0] = 1;
        (void)wakeup(&g_tb_rendez[0]);
    }
    TEST_KTHREAD_JOIN(c, &g_tb_exited[0]);
    TEST_ASSERT(asleep, "premise: the consumer slept");
    TEST_ASSERT(done, "the ender woke a stranded consumer and it ran");
    TEST_EXPECT_EQ(ret, TSLEEP_AWOKEN, "the wake, not its deadline, ended its sleep");
}

// ---------------------------------------------------------------------------
// tickless.target_cnt -- the TI-2 idle one-shot arm decision (pure).
// ---------------------------------------------------------------------------
//
// min(nearest deadline, now + backstop), or just the backstop when no deadline.
// Pure, so every branch is driven deterministically without the live timer/list.

void test_tickless_target_cnt(void) {
    u64 now      = 1000000;
    u64 backstop = 6250000;   // an arbitrary backstop delta in counter ticks

    // No deadline (0 sentinel) -> arm to the backstop.
    TEST_EXPECT_EQ(tickless_target_cnt(now, 0, backstop), now + backstop,
        "no deadline -> arm to now + backstop");

    // A deadline nearer than the backstop -> arm to the deadline.
    TEST_EXPECT_EQ(tickless_target_cnt(now, now + 1000, backstop), now + 1000,
        "near deadline -> arm to the deadline");

    // A deadline farther than the backstop -> arm to the backstop.
    TEST_EXPECT_EQ(tickless_target_cnt(now, now + backstop + 1, backstop),
        now + backstop,
        "far deadline -> arm to the backstop");

    // A deadline exactly at the backstop boundary -> the backstop (strict <).
    TEST_EXPECT_EQ(tickless_target_cnt(now, now + backstop, backstop),
        now + backstop,
        "deadline == backstop -> the backstop (strict <)");

    // A past deadline (< now) -> selected as-is; the timer_arm_oneshot_cnt clamp
    // turns it into a fire-ASAP, so an overdue sleeper is serviced immediately.
    TEST_EXPECT_EQ(tickless_target_cnt(now, now - 500, backstop), now - 500,
        "past deadline -> selected as-is (the one-shot clamp fires it ASAP)");
}

// How long an idle CPU sleeps before it looks again: longer while nothing comes,
// shorter with each thread that does.
void test_tickless_idle_depth(void) {
    const u64 shortest = TICKLESS_IDLE_BACKSTOP_NS;
    struct idle_sleep s = {0};
    TEST_EXPECT_EQ(idle_sleep_next_ns(&s, 0, false), shortest, "it begins with the shortest");
    for (unsigned i = 1; i <= TICKLESS_IDLE_DEEPEST; i++) {
        s.slept_out = true;
        TEST_EXPECT_EQ(idle_sleep_next_ns(&s, 0, false), shortest << i, "a sleep that lasted doubles the next");
        TEST_EXPECT_EQ(idle_sleep_next_ns(&s, 0, false), shortest << i, "one that was ended early changes nothing");
    }
    s.slept_out = true;
    TEST_EXPECT_EQ(idle_sleep_next_ns(&s, 0, false), shortest << TICKLESS_IDLE_DEEPEST, "and not past the longest");
    TEST_EXPECT_EQ(idle_sleep_next_ns(&s, 0, true), shortest, "over a peer's work it is the shortest");
    TEST_EXPECT_EQ(idle_sleep_next_ns(&s, 0, false), shortest << TICKLESS_IDLE_DEEPEST, "and only there");
    for (unsigned i = 1; i <= TICKLESS_IDLE_DEEPEST; i++) {
        s.slept_out = (i & 1u) != 0;
        TEST_EXPECT_EQ(idle_sleep_next_ns(&s, 2u * i, false), shortest << (TICKLESS_IDLE_DEEPEST - i),
                       "a thread that ran halves it, whether the last one lasted or not");
    }
    TEST_EXPECT_EQ(idle_sleep_next_ns(&s, 99u, false), shortest, "and not below the shortest");
    s.slept_out = true;
    TEST_EXPECT_EQ(idle_sleep_next_ns(&s, 99u, false), shortest << 1, "a thread is counted once");
}

// tickless.coarse_timer -- what a CPU asks for, and allows its host, when sleeps end late by half, 10 ms
// at most; and how it finds out that they do.
void test_tickless_coarse_timer(void) {
    const u64 ms = timer_ns_to_counter(1000ull * 1000ull), now = 1000ull * ms, far = now + 500ull * ms;
    const u64 whole = timer_ns_to_counter(TICKLESS_IDLE_WHOLE_NS), most = timer_ns_to_counter(SCHED_SLACK_NS);
    const struct idle_sleep exact = {0}, coarse = { .coarse = 1 };
    struct idle_plan p = idle_sleep_plan(&exact, now, now + 9u * ms, 128u * ms);
    TEST_EXPECT_EQ(p.target, now + 9u * ms, "with an exact timer a CPU asks for what it wants");
    TEST_EXPECT_EQ(p.slack, 9u * ms / 2u, "and allows half of it, for it may not know its timer yet");
    TEST_EXPECT_EQ(idle_sleep_plan(&exact, now, far, 128u * ms).slack, most, "and not over 10 ms");
    for (u64 left = whole / 4u; left < 400u * ms; left += left / 3u) {
        p = idle_sleep_plan(&coarse, now, now + left, 500u * ms);
        const u64 asked = p.target - now, top = asked / 2u < most ? asked / 2u : most;
        TEST_EXPECT_EQ(p.slack, 0ull, "what was asked for less is not allowed for again");
        if (left * 2u / 3u < whole) {
            TEST_EXPECT_EQ(asked, left, "a short rest is slept in one piece");
            continue;
        }
        TEST_ASSERT(asked >= whole, "a CPU asks for less than tells it anything");
        TEST_ASSERT(asked + top <= left, "a coarse timer ends the sleep behind its deadline");
        TEST_ASSERT(asked + top + 2u >= left, "a CPU asks for less than it has to");
    }
    p = idle_sleep_plan(&coarse, now, now + 9u * ms, 4u * ms);
    TEST_EXPECT_EQ(p.target, now + 4u * ms, "the re-poll comes first if it is nearer");
    TEST_EXPECT_EQ(idle_sleep_plan(&coarse, now, 0, 4u * ms).target, now + 4u * ms, "no deadline, no haste");
    TEST_EXPECT_EQ(idle_sleep_plan(&coarse, now, now - ms, 4u * ms).target, now - ms, "what is past is due");

    struct idle_sleep s = {0};
    idle_sleep_ended(&s, 4u * ms, ms);
    TEST_EXPECT_EQ(s.coarse, 0u, "a quarter of the sleep is no sign of a coarse timer");
    idle_sleep_ended(&s, ms, ms);
    TEST_EXPECT_EQ(s.coarse, 0u, "and a short sleep is none of anything");
    idle_sleep_ended(&s, 4u * ms, 2u * ms);
    TEST_EXPECT_EQ(s.coarse, TICKLESS_IDLE_DOUBTS, "one sleep that ends late by half tells");
    for (unsigned i = 1; i <= TICKLESS_IDLE_DOUBTS; i++) {
        idle_sleep_ended(&s, 128u * ms, 0);
        TEST_EXPECT_EQ(s.coarse, TICKLESS_IDLE_DOUBTS - i, "each that ends in time takes of the doubt");
    }
    const u64 late = timer_ns_to_counter(SCHED_LATE_NS);
    idle_sleep_ended(&s, 128u * ms, late);
    TEST_EXPECT_EQ(s.coarse, 0u, "a long sleep may end 2 ms late");
    idle_sleep_ended(&s, 128u * ms, late + 1u);
    TEST_EXPECT_EQ(s.coarse, TICKLESS_IDLE_DOUBTS, "and no later, or it tells");
}

// tickless.a_doubt_ends -- a CPU whose timer is exact was held once, and has one sleeper with that period
// from then on. Asking for less makes its sleeps shorter than those that raise a doubt.
void test_tickless_a_doubt_ends(void) {
    const u64 now = 1ull << 40, far = timer_ns_to_counter(1000000000ull);
    const u64 period[] = { 300, 500, 600, 760, 800, 1000, 1500, 2000, 2500, 2900, 4000, 9000, 20000, 60000, 300000 };
    for (unsigned i = 0; i < sizeof(period) / sizeof(period[0]); i++) {
        struct idle_sleep s = { .coarse = TICKLESS_IDLE_DOUBTS };
        unsigned most_wakes = 0;
        for (unsigned r = 0; r < TICKLESS_IDLE_DOUBTS; r++) {
            unsigned wakes = 0;
            for (u64 left = timer_ns_to_counter(period[i] * 1000u); left; wakes++) {
                const u64 asked = idle_sleep_plan(&s, now, now + left, far).target - now;
                TEST_ASSERT(asked != 0 && asked <= left && wakes < 9u, "each sleep brings the deadline nearer");
                idle_sleep_ended(&s, asked, 0);
                left -= asked;
            }
            if (wakes > most_wakes) most_wakes = wakes;
        }
        TEST_ASSERT(most_wakes <= 5u, "a doubt costs four wakes more at a deadline, at most");
        if (period[i] >= 500u) TEST_EXPECT_EQ(s.coarse, 0u, "a CPU with short sleeps alone is in doubt for good");
        else TEST_EXPECT_EQ(most_wakes, 1u, "and where it stays it costs nothing");
    }
}

// This CPU's own idle, while its one thread sleeps: 4, 8 and 16 ms fit into 40, so it goes
// three steps down. Another thread that runs here in between takes one back, and then the
// next round has it, as on a coarse timer, where only two fit. With a thread each millisecond
// it comes back up.
void test_tickless_idle_cpu_sleeps_longer(void) {
    struct Rendez r = RENDEZ_INIT;
    struct Thread *me = current_thread();
    const bool pinned = me->cpu_pinned;
    const unsigned cpu = smp_cpu_idx_self();
    me->cpu_pinned = true;              // with the gate up a wake may go to another CPU
    unsigned deepest = 0;
    sched_set_notify_enabled(true);     // the test phase parks with the tick on
    for (u64 t0 = timer_now_ns(); deepest < 3u && timer_now_ns() - t0 < 2000000000ull; ) {
        (void)tsleep(&r, tsl_cond_false, NULL, timer_now_ns() + 40000000ull);
        const unsigned d = sched_test_idle_depth(cpu);
        if (d > deepest) deepest = d;
    }
    unsigned visits = 0;
    for (; sched_test_idle_depth(cpu) != 0 && visits < 64u; visits++)
        (void)tsleep(&r, tsl_cond_false, NULL, timer_now_ns() + 1000000ull);
    const unsigned at_last = sched_test_idle_depth(cpu);
    sched_set_notify_enabled(false);
    me->cpu_pinned = pinned;
    TEST_EXPECT_EQ(smp_cpu_idx_self(), cpu, "premise: the thread stayed");
    TEST_ASSERT(deepest >= 3u, "an idle CPU sleeps longer each time");
    TEST_EXPECT_EQ(at_last, 0u, "and one that threads visit is back at the shortest");
}

// A reader on another CPU sees the park that is under way: in the test phase a secondary
// has no tick and lies in one for as long as nobody wakes it.
void test_tickless_idle_time_of_a_park(void) {
    const u64 at_start = 2ull * 70u - 2ull * 1000u + 1u;   // 70 ns so far, parked at 1000
    TEST_EXPECT_EQ(idle_clock_at(2u * 70u, 5000u), 70u, "awake, the clock does not count");
    TEST_EXPECT_EQ(idle_clock_at(at_start, 1000u), 70u, "a park begins with what there was");
    TEST_EXPECT_EQ(idle_clock_at(at_start, 1030u), 100u, "and goes on with the clock");
    TEST_EXPECT_EQ(idle_clock_at(at_start - 1u + 2u * 1030u, 9000u), 100u, "until its end");
    if (smp_cpu_count() < 2u) return;

    unsigned good = 0;
    for (unsigned i = 0; i < 400u && good < 8u; i++) {
        const u64 switches = sched_cpu_ctxt(1), a = sched_cpu_idle_ns(1), t0 = timer_now_ns();
        const bool parked = sched_idle_in_wfi(1);
        while (timer_now_ns() - t0 < 2000000ull) { }
        const u64 b = sched_cpu_idle_ns(1);
        TEST_ASSERT(b >= a, "what was told is never taken back");
        if (parked && sched_idle_in_wfi(1) && sched_cpu_ctxt(1) == switches)
            good = b - a >= 1000000ull ? good + 1u : 0u;
    }
    TEST_EXPECT_EQ(good, 8u, "the time of a CPU that lies in a park goes on");
}

// The runner's claim on this suite's slot: a consumer a failed test left is
// killed and reaped by its sweep, which leaves its rendez empty for the next
// test's init. Nothing else of it outlives the test, so there is no release.
bool test_tsleep_owns_thread(const struct test_dying *d) {
    return d == &g_tsl_slot;
}

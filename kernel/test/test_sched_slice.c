// What a slice costs (ARCH 8.2, I-8): a thread is charged for all it runs, however
// often it sleeps in between, and one that has used up its slice goes behind every
// thread that was already waiting for the CPU. The runner is the waiting thread in
// most of these: every thread here is pinned to its CPU, so no peer can hide a
// starved one by taking it away.

#include "test.h"

#include "../../arch/arm64/timer.h"

#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/spinlock.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

// ---------------------------------------------------------------------------
// Two threads that pass a turn back and forth: each sleeps until the turn is its
// own, takes it, wakes the other. Neither ever runs for long, yields or is
// preempted. They stop at a cap on what the two have run, so that a scheduler
// that starves the runner fails the test and does not hang the suite.
// ---------------------------------------------------------------------------

#define PAIR_CAP_NS (100ull * 1000ull * 1000ull)     // sixteen slices

static struct {
    struct Rendez  rest[2];
    struct Thread *t[2];
    volatile bool  exited[2];
    volatile u32   turn;
    volatile u32   turns;            // how many have been taken
    volatile bool  stop;
    volatile bool  capped;           // the cap stopped them
} g_pair;

static int pair_may_go(void *arg) {
    return g_pair.stop || g_pair.turn == (u32)(uintptr_t)arg;
}

static u64 pair_ran(void) {
    return __atomic_load_n(&g_pair.t[0]->run_ns, __ATOMIC_RELAXED) +
           __atomic_load_n(&g_pair.t[1]->run_ns, __ATOMIC_RELAXED);
}

static void pair_main(void *arg) {
    u32 me = (u32)(uintptr_t)arg;
    // The runner's mask is not theirs. A tick here would end a slice that a test has
    // all but used up, and the thread would go behind the runner without its turn.
    (void)spin_lock_irqsave(NULL);
    for (;;) {
        (void)sleep(&g_pair.rest[me], pair_may_go, arg);
        if (g_pair.stop) break;
        g_pair.turns++;
        if (pair_ran() >= PAIR_CAP_NS) g_pair.capped = g_pair.stop = true;
        g_pair.turn = 1u - me;
        (void)wakeup(&g_pair.rest[1u - me]);
    }
    test_kthread_park_terminal(&g_pair.exited[me]);
}

static bool pair_asleep(u32 i) {
    return __atomic_load_n(&g_pair.t[i]->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING;
}

// Makes the pair and lets each reach its sleep; the turn is nobody's until
// pair_go. False, with the test failed, if it could not.
static bool pair_make(void) {
    g_pair.turn = 2u;
    g_pair.turns = 0;
    g_pair.stop = g_pair.capped = false;
    for (u32 i = 0; i < 2u; i++) {
        rendez_init(&g_pair.rest[i]);
        g_pair.exited[i] = false;
        g_pair.t[i] = test_kthread_create_with_arg(pair_main, (void *)(uintptr_t)i);
        if (g_pair.t[i]) g_pair.t[i]->cpu_pinned = true;
    }
    if (!g_pair.t[0] || !g_pair.t[1]) return false;
    ready(g_pair.t[0]);
    ready(g_pair.t[1]);
    struct test_limit end = test_limit(TEST_YIELD_BUDGET_NS);
    while (!pair_asleep(0) || !pair_asleep(1)) {
        if (!test_limit_left(&end)) return false;
        sched();
    }
    return true;
}

static void pair_go(void) {
    g_pair.turn = 0;
    (void)wakeup(&g_pair.rest[0]);
}

static bool pair_end(void) {
    g_pair.stop = true;
    bool ok = true;
    for (u32 i = 0; i < 2u; i++) {
        if (!g_pair.t[i]) { ok = false; continue; }
        (void)wakeup(&g_pair.rest[i]);
        ok = test_kthread_join_free(g_pair.t[i], &g_pair.exited[i]) && ok;
    }
    return ok;
}

// sched_slice.a_pair_that_sleeps_is_charged
//   The runner yields once while the pair passes its turn. It must be back long
//   before the pair has run sixteen slices: each is owed one, and then waits.
void test_sched_slice_pair_is_charged(void) {
    bool made = pair_make();
    bool early = false;
    u32 turns = 0;
    if (made) {
        irq_state_t s = spin_lock_irqsave(NULL);
        pair_go();
        sched();
        early = !g_pair.capped;
        turns = g_pair.turns;
        spin_unlock_irqrestore(NULL, s);
    }
    bool ended = pair_end();
    TEST_ASSERT(made, "premise: the pair was made and slept");
    TEST_ASSERT(turns > 0, "premise: the pair ran before the runner did");
    TEST_ASSERT(early, "a waiting thread ran while two others kept waking each other");
    TEST_ASSERT(ended, "control: the pair was joined");
}

// sched_slice.a_spent_sleeper_goes_behind
//   The same with each of the pair at the end of its slice, so the count is exact:
//   one turn each, and neither goes again before the runner, which has waited since
//   before their slices were used up.
void test_sched_slice_spent_goes_behind(void) {
    bool made = pair_make();
    bool capped = true;
    u32 turns = 0;
    if (made) {
        irq_state_t s = spin_lock_irqsave(NULL);
        g_pair.t[0]->slice_remaining = 1;
        g_pair.t[1]->slice_remaining = 1;
        pair_go();
        sched();
        turns = g_pair.turns;
        capped = g_pair.capped;
        spin_unlock_irqrestore(NULL, s);
    }
    bool ended = pair_end();
    TEST_ASSERT(made, "premise: the pair was made and slept");
    TEST_ASSERT(!capped, "the pair did not run to its cap");
    TEST_EXPECT_EQ(turns, 2u, "each took one turn on what was left of its slice, then waited");
    TEST_ASSERT(ended, "control: the pair was joined");
}

// ---------------------------------------------------------------------------
// A chain of threads that have never run: each readies the next and exits.
// ---------------------------------------------------------------------------

#define CHAIN 8u

static struct {
    struct Thread *t[CHAIN];
    volatile bool  exited[CHAIN];
    volatile u32   ran;
} g_chain;

static void chain_main(void *arg) {
    u32 me = (u32)(uintptr_t)arg;
    g_chain.ran++;
    if (me + 1u < CHAIN) ready(g_chain.t[me + 1u]);
    test_kthread_park_terminal(&g_chain.exited[me]);
}

// sched_slice.a_new_thread_waits_its_turn
//   The runner yields to the first; every later one is readied while the runner
//   waits, so none of them may go ahead of it. A chain as long as a shell script
//   would otherwise hold the CPU for as long as it went on.
void test_sched_slice_new_thread_waits(void) {
    g_chain.ran = 0;
    bool made = true;
    for (u32 i = 0; i < CHAIN; i++) {
        g_chain.exited[i] = false;
        g_chain.t[i] = test_kthread_create_with_arg(chain_main, (void *)(uintptr_t)i);
        if (g_chain.t[i]) g_chain.t[i]->cpu_pinned = true;
        else made = false;
    }
    u32 ran = CHAIN;
    bool all = false;
    if (made) {
        irq_state_t s = spin_lock_irqsave(NULL);
        ready(g_chain.t[0]);
        sched();
        ran = g_chain.ran;
        spin_unlock_irqrestore(NULL, s);
        all = true;
        for (u32 i = 0; i < CHAIN; i++)
            all = test_kthread_join_free(g_chain.t[i], &g_chain.exited[i]) && all;
    } else {
        for (u32 i = 0; i < CHAIN; i++)
            if (g_chain.t[i]) thread_free(g_chain.t[i]);
    }
    TEST_ASSERT(made, "premise: the chain was made");
    TEST_ASSERT(ran <= 1u, "no thread readied after the runner began to wait went ahead of it");
    TEST_ASSERT(all, "control: the whole chain ran and was joined");
}

// ---------------------------------------------------------------------------
// What a sleep does not cost.
// ---------------------------------------------------------------------------

static struct {
    struct Rendez  rest;
    volatile bool  go, stop;
    volatile u32   n;
    volatile char  log[4];           // who ran, in order
    volatile bool  s_exited, d_exited;
} g_nap;

static int nap_may_go(void *arg) { (void)arg; return g_nap.go || g_nap.stop; }

static void nap_note(char who) {
    if (g_nap.n < sizeof g_nap.log) g_nap.log[g_nap.n] = who;
    g_nap.n++;
}

static void nap_sleeper(void) {
    for (;;) {
        (void)sleep(&g_nap.rest, nap_may_go, NULL);
        if (g_nap.stop) break;
        g_nap.go = false;
        nap_note('S');
    }
    test_kthread_park_terminal(&g_nap.s_exited);
}

static void nap_late(void) {
    nap_note('D');
    test_kthread_park_terminal(&g_nap.d_exited);
}

static bool nap_asleep(struct Thread *t) {
    return __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING;
}

// A sleeping thread on its first slice: it was charged for what it ran, all of that
// came off the slice, and the slice is the one it was granted.
static bool nap_first_slice(struct Thread *t, s64 key) {
    return t->run_ns > 0 && t->vd_t == key &&
           t->slice_remaining == (s64)THREAD_SLICE_NS - (s64)t->run_ns;
}

// sched_slice.a_brief_sleeper_keeps_its_place
//   A thread with some of its slice left sleeps and is woken after another was
//   queued: it goes first, since its slice was granted first, and neither the sleep
//   nor the wake refilled it. A slice the host used up for it (it stalled the CPU)
//   proves nothing, so that try is repeated.
void test_sched_slice_brief_sleeper(void) {
    bool made = true, slept = true, judged = false, first = false, kept = false, joined = true;
    for (int i = 0; i < 8 && made && slept && joined && !judged; i++) {
        rendez_init(&g_nap.rest);
        g_nap.go = g_nap.stop = g_nap.s_exited = g_nap.d_exited = false;
        g_nap.n = 0;
        struct Thread *s = test_kthread_create(nap_sleeper);
        struct Thread *d = s ? test_kthread_create(nap_late) : NULL;
        if (!d) { made = false; if (s) thread_free(s); break; }
        s->cpu_pinned = d->cpu_pinned = true;
        ready(s);
        struct test_limit end = test_limit(TEST_YIELD_BUDGET_NS);
        while (!nap_asleep(s) && test_limit_left(&end)) sched();
        slept = nap_asleep(s);

        irq_state_t irq = spin_lock_irqsave(NULL);
        s64 key = s->vd_t;
        bool before = slept && nap_first_slice(s, key);
        ready(d);
        g_nap.go = true;
        (void)wakeup(&g_nap.rest);
        sched();
        first = g_nap.n == 2u && g_nap.log[0] == 'S' && g_nap.log[1] == 'D';
        kept = before && nap_asleep(s) && nap_first_slice(s, key);
        judged = !sched_slice_spent((s64)THREAD_SLICE_NS - (s64)s->run_ns);
        spin_unlock_irqrestore(NULL, irq);

        g_nap.stop = true;
        (void)wakeup(&g_nap.rest);
        joined = test_kthread_join_free(s, &g_nap.s_exited);
        joined = test_kthread_join_free(d, &g_nap.d_exited) && joined;
    }
    TEST_ASSERT(made, "premise: the threads were made");
    TEST_ASSERT(slept, "premise: the sleeper slept");
    TEST_ASSERT(judged, "premise: one try in eight left some of its slice");
    TEST_ASSERT(first, "a thread woken with some of its slice left goes ahead of a later one");
    TEST_ASSERT(kept, "its key stayed, and all it ran came off its slice, over both runs");
    TEST_ASSERT(joined, "control: both were joined");
}

// sched_slice.all_the_time_is_charged
//   Two threads yield to each other on one CPU, and no third one runs. What the two
//   were charged is the time that passed, to the nanosecond: a switch charged to
//   nobody would be missing from the sum.
#define TRADE_ROUNDS 16u

static struct { volatile bool stop, exited; } g_trade;

static void trade_main(void) {
    (void)spin_lock_irqsave(NULL);      // only the yields switch
    while (!g_trade.stop) sched();
    test_kthread_park_terminal(&g_trade.exited);
}

void test_sched_slice_all_time_charged(void) {
    struct Thread *me = current_thread();
    g_trade.stop = g_trade.exited = false;
    struct Thread *t = test_kthread_create(trade_main);
    TEST_ASSERT(t != NULL, "premise: the thread was made");
    t->cpu_pinned = true;
    ready(t);
    bool alone = false;
    u64 passed = 0, charged = 0;
    for (int i = 0; i < 8 && !alone; i++) {
        irq_state_t s = spin_lock_irqsave(NULL);
        sched();                        // both have run, and have a stamp
        unsigned cpu = smp_cpu_idx_self();
        u64 switches = sched_cpu_ctxt(cpu), turns = t->nsched;
        u64 from = me->switched_in_at, before = me->run_ns + t->run_ns;
        for (u32 r = 0; r < TRADE_ROUNDS; r++) sched();
        alone = sched_cpu_ctxt(cpu) - switches == 2u * TRADE_ROUNDS &&
                t->nsched - turns == TRADE_ROUNDS;
        passed = me->switched_in_at - from;
        charged = me->run_ns + t->run_ns - before;
        spin_unlock_irqrestore(NULL, s);
    }
    g_trade.stop = true;
    bool joined = test_kthread_join_free(t, &g_trade.exited);
    TEST_ASSERT(alone, "premise: in one try of eight the two were alone on the CPU");
    TEST_ASSERT(passed > 0, "premise: time passed");
    TEST_EXPECT_EQ(charged, passed, "the two were charged for all the time there was");
    TEST_ASSERT(joined, "control: the thread was joined");
}

// sched_slice.a_tick_ends_a_used_slice
//   The runner alone on its CPU, with nothing left of its slice: the next tick ends
//   it, and the switch, to the idle thread and back, grants the next. That one was
//   whole: no more is gone from it than the time since.
void test_sched_slice_tick_ends_it(void) {
    struct Thread *t = current_thread();
    irq_state_t s = spin_lock_irqsave(NULL);
    t->slice_remaining = 1;
    s64 key = t->vd_t;
    spin_unlock_irqrestore(NULL, s);
    struct test_limit end = test_limit(TEST_YIELD_BUDGET_NS);
    while (__atomic_load_n(&t->vd_t, __ATOMIC_RELAXED) == key && test_limit_left(&end)) { }
    s = spin_lock_irqsave(NULL);
    s64 now_key = t->vd_t, left = t->slice_remaining, since = (s64)t->switched_in_at - now_key;
    spin_unlock_irqrestore(NULL, s);
    TEST_ASSERT(now_key > key, "a used slice ended at a tick, and the next is keyed later");
    TEST_ASSERT(left <= (s64)THREAD_SLICE_NS && left >= (s64)THREAD_SLICE_NS - since,
        "a whole slice was granted, and no more came off it than the time since");
}

// sched_slice.under_half_a_tick_is_over
void test_sched_slice_spent_boundary(void) {
    TEST_EXPECT_EQ(sched_slice_spent(THREAD_SLICE_NS), false, "a whole slice is not over");
    TEST_EXPECT_EQ(sched_slice_spent(SCHED_TICK_NS / 2), false, "nor one with half a tick left");
    TEST_EXPECT_EQ(sched_slice_spent(SCHED_TICK_NS / 2 - 1), true, "one with less is");
    TEST_EXPECT_EQ(sched_slice_spent(0), true, "and one with nothing");
    TEST_EXPECT_EQ(sched_slice_spent(-(s64)THREAD_SLICE_NS), true, "and one that ran over");
}

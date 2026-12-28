// context-switch leaf-API tests (P2-A).
//
// Two tests:
//
//   context.create_destroy
//     thread_create / thread_free without ever switching into the new
//     thread. Validates: counters advance, stack is allocated/freed,
//     proc thread_count tracks correctly.
//
//   context.round_trip
//     Boot kthread switches into a fresh kthread; the fresh kthread
//     runs an entry that increments a shared counter and switches back.
//     Validates the entire context-switch primitive end-to-end:
//     cpu_switch_context save + load, thread_trampoline reach via ret,
//     blr-to-entry under BTI, return-via-thread_switch round trip.
//
// The shared counter is `volatile` so the compiler can't fold the
// increment into the test's view of state — the value MUST be observed
// after the second thread runs.

#include "test.h"

#include "../../arch/arm64/timer.h"

#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

static volatile u32   g_test_state;
static struct Thread *g_test_main;

// Held on arrival, not by its creator: context.switch_irq_safe needs a tick inside the
// switch to be free to preempt.
static void test_thread_entry(void) {
    test_thread_direct(current_thread());
    g_test_state++;
    thread_switch(g_test_main);
    // Unreachable in the test — boot kthread doesn't switch back to us.
    // If a future test does, the entry would fall off the end and the
    // trampoline's WFE halt picks up.
}

void test_context_create_destroy(void) {
    u64 created_before   = thread_total_created();
    u64 destroyed_before = thread_total_destroyed();
    int tcount_before    = kproc()->thread_count;

    struct Thread *t = test_kthread_create(test_thread_entry);
    TEST_ASSERT(t != NULL,
        "thread_create returned NULL");
    TEST_EXPECT_EQ(t->state, THREAD_RUNNABLE,
        "fresh thread must be RUNNABLE");
    TEST_ASSERT(t->kstack_base != NULL,
        "fresh thread must own a kstack");
    TEST_EXPECT_EQ(t->kstack_size, (size_t)THREAD_KSTACK_TOTAL_SIZE,
        "fresh thread's kstack allocation must be THREAD_KSTACK_TOTAL_SIZE "
        "(P2-Dc: 32 KiB = 16 KiB usable + 16 KiB guard)");
    TEST_EXPECT_EQ(t->proc, kproc(),
        "fresh thread's proc must be kproc");
    TEST_EXPECT_EQ(thread_total_created(), created_before + 1,
        "created counter did not advance");
    TEST_EXPECT_EQ(kproc()->thread_count, tcount_before + 1,
        "proc thread_count did not advance");

    thread_free(t);
    TEST_EXPECT_EQ(thread_total_destroyed(), destroyed_before + 1,
        "destroyed counter did not advance");
    TEST_EXPECT_EQ(kproc()->thread_count, tcount_before,
        "proc thread_count did not retreat");
}

void test_context_round_trip(void) {
    g_test_main  = current_thread();
    TEST_ASSERT(g_test_main != NULL,
        "current_thread() returned NULL (thread_init not called?)");
    TEST_EXPECT_EQ(g_test_main, kthread(),
        "test must run from kthread");
    TEST_EXPECT_EQ(g_test_main->state, THREAD_RUNNING,
        "kthread must be RUNNING at test entry");

    g_test_state = 0;

    struct Thread *t = test_kthread_create(test_thread_entry);
    TEST_ASSERT(t != NULL,
        "thread_create returned NULL");

    // The switch + return round trip. After thread_switch(t) returns,
    // we are back in g_test_main and t has run its entry once.
    thread_switch(t);

    u32  ran        = g_test_state;
    bool restored   = current_thread() == g_test_main;
    bool main_runs  = g_test_main->state == THREAD_RUNNING;
    bool t_waits    = t->state == THREAD_RUNNABLE;
    u64  dispatched = __atomic_load_n(&t->nsched, __ATOMIC_RELAXED);

    // The second thread is suspended inside its thread_switch call.
    // We don't resume it; freeing its descriptor + stack reclaims the
    // resources cleanly -- before any assertion, so a red one leaves no
    // suspended thread for the runner's sweep.
    thread_free(t);

    TEST_EXPECT_EQ(ran, 1u, "second thread did not increment shared counter");
    TEST_ASSERT(restored, "current_thread not restored after switch-back");
    TEST_ASSERT(main_runs, "main thread state must be RUNNING after resume");
    TEST_ASSERT(t_waits, "second thread must be RUNNABLE after switching back");
    TEST_EXPECT_EQ(dispatched, (u64)1,
        "a direct switch counts as the thread's dispatch (nsched)");
}

// context.switch_irq_safe (#101 regression). thread_switch must mask IRQs
// across its torn window (current_thread()==next while the CPU still runs
// prev's ctx). This test FORCES a timer-tick preempt into that window via the
// g_thread_switch_test_window_ns hook (thread_switch busy-spins there while the
// hook is armed). The test phase runs IRQs-unmasked + preemptible (vectors.S
// IRQ-from-EL1 tail -> preempt_check_irq -> sched()), so:
//   - WITH the #101 mask: the forced spin runs IRQ-masked, the tick is deferred,
//     no in-window sched() -> the round trip completes cleanly (PASS).
//   - WITHOUT the mask (pre-fix): a preempt lands in the window, sched() saves
//     prev's live state into next->ctx -> corruption -> canary smash, a hard
//     suite FAIL (EXTINCTION).
// Proven both ways: the temp unconditional-spin experiment smashed pre-fix and
// PASSed post-fix (1165/1165). Deterministic fail-pre/pass-post guard.
void test_context_switch_irq_safe(void) {
    g_test_main = current_thread();
    TEST_ASSERT(g_test_main != NULL,
        "current_thread() returned NULL");
    TEST_EXPECT_EQ(g_test_main, kthread(),
        "test must run from kthread");

    g_test_state = 0;

    struct Thread *t = test_kthread_create(test_thread_entry);
    TEST_ASSERT(t != NULL,
        "thread_create returned NULL");

    // 30 ms > any scheduler slice: a timer tick is guaranteed to expire the
    // slice + fire preempt_check_irq while thread_switch sits in its torn
    // window. The hook fires on BOTH the switch-in (to t) and the switch-back
    // (to g_test_main), so both windows are stressed.
    __atomic_store_n(&g_thread_switch_test_window_ns, 30000000ull, __ATOMIC_RELAXED);

    thread_switch(t);

    // Disarm before asserting / freeing so the reclaim path doesn't spin.
    __atomic_store_n(&g_thread_switch_test_window_ns, 0ull, __ATOMIC_RELAXED);

    // Read, free, then judge: a red leaves no thread suspended in its switch.
    u32  ran       = g_test_state;
    bool restored  = current_thread() == g_test_main;
    bool main_runs = g_test_main->state == THREAD_RUNNING;
    bool t_waits   = t->state == THREAD_RUNNABLE;
    thread_free(t);

    TEST_EXPECT_EQ(ran, 1u,
        "second thread did not increment shared counter (switch corrupted?)");
    TEST_ASSERT(restored,
        "current_thread not restored after switch-back (switch corrupted?)");
    TEST_ASSERT(main_runs,
        "main thread state must be RUNNING after resume");
    TEST_ASSERT(t_waits,
        "second thread must be RUNNABLE after switching back");
}

// A thread entered by thread_switch that outstays its slice. The tick that ends the
// slice asks for a preemption, and only the hold turns it down: preempted, the thread
// would be queued, and the ask gone by the time it looked.
#define DIRECT_SPIN_MAX_NS TEST_YIELD_BUDGET_NS

static void direct_spins_entry(void) {
    u64  t0  = timer_now_ns();
    bool due = false;
    while (!due && timer_now_ns() - t0 < DIRECT_SPIN_MAX_NS)
        due = sched_need_resched_pending(smp_cpu_idx_self());
    g_test_state = due ? 1u : 2u;
    for (;;) thread_switch(g_test_main);
}

void test_context_direct_not_preempted(void) {
    g_test_main = current_thread();
    TEST_EXPECT_EQ(g_test_main, kthread(), "test must run from kthread");
    g_test_state = 0;
    struct Thread *t = test_kthread_create(direct_spins_entry);
    TEST_ASSERT(t != NULL, "thread_create returned NULL");
    test_thread_direct(t);
    thread_switch(t);

    u32  saw    = g_test_state;
    bool queued = !thread_free_allowed(t);
    if (!queued) thread_free(t);
    TEST_ASSERT(!queued, "a tick preempted a thread entered by thread_switch, and it was queued");
    TEST_EXPECT_EQ(saw, 1u, "its slice did not run out in a second: nothing was asked of the hold");
}

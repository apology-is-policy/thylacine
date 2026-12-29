// Plan 9 wait/wake (sleep + wakeup over Rendez) tests (P2-Bb).
//
// Three tests covering the core invariants:
//
//   rendez.sleep_immediate_cond_true
//     The fast path: cond is already true at sleep entry. sleep returns
//     without state transition; the rendez stays empty; the calling
//     thread stays RUNNING. Mirrors scheduler.tla WaitOnCond's
//     `IF cond THEN UNCHANGED vars` branch — and structurally is the
//     proof that the impl can never produce the missed-wakeup race
//     (cond check is atomic with sleep transition under r->lock).
//
//   rendez.basic_handoff
//     Two-thread producer/consumer over a Rendez. Boot creates a
//     consumer thread, ready()s it, yields to it. Consumer enters
//     sleep with cond=false; transitions SLEEPING; sched picks boot
//     back. Boot sets cond=true, wakeup()s — consumer goes RUNNABLE.
//     Boot yields again; consumer resumes inside sleep, sees cond=true,
//     exits the sleep loop, yields back to boot. Boot asserts the
//     full lifecycle: counter advances, state transitions match the
//     spec actions, no leaks.
//
//   rendez.wakeup_no_waiter
//     Idempotency / no-op: wakeup on an empty Rendez returns 0 without
//     side effects.

#include "test.h"

#include <thylacine/notes.h>   // LS-5c: notes_post arm + NOTE_BIT_INTERRUPT
#include <thylacine/poll.h>    // caught_note_ends_wait4: the child_waiters wake
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/syscall.h>  // viv_sigaction_settled_for_test
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vivarium.h>  // caught_wake_*: a Linux sigtab row per leg

#include "../../arch/arm64/exception.h"  // caught_note_tail_*: a synthetic EL0-return frame
#include "../../arch/arm64/timer.h"   // LS-5c: far tsleep deadline (timer_now_ns)
#include "../../mm/slub.h"            // caught_wake_*: kzalloc a sigtab proc_free frees

// ---------------------------------------------------------------------------
// rendez.sleep_immediate_cond_true
// ---------------------------------------------------------------------------

static int cond_always_true(void *arg) {
    (void)arg;
    return 1;
}

void test_rendez_sleep_immediate_cond_true(void) {
    struct Rendez r = RENDEZ_INIT;

    TEST_EXPECT_EQ(current_thread()->state, THREAD_RUNNING,
        "boot must be RUNNING at test entry");
    TEST_ASSERT(r.waiter == NULL,
        "fresh rendez has no waiter");
    TEST_ASSERT(current_thread()->rendez_blocked_on == NULL,
        "boot has no rendez backref pre-sleep");

    sleep(&r, cond_always_true, NULL);

    TEST_EXPECT_EQ(current_thread()->state, THREAD_RUNNING,
        "fast path must not change state");
    TEST_ASSERT(r.waiter == NULL,
        "fast path must not enqueue a waiter");
    TEST_ASSERT(current_thread()->rendez_blocked_on == NULL,
        "fast path must not set rendez backref");
}

// ---------------------------------------------------------------------------
// rendez.basic_handoff
// ---------------------------------------------------------------------------
//
// Shared state between boot kthread (test runner) + consumer thread.
//
//   g_handoff_cond    — the condition variable. Producer sets to 1
//                        before calling wakeup. cond fn returns it.
//   g_handoff_run_cnt — counter incremented by consumer. Pre-sleep:
//                        ++ → 1. Post-wake: ++ → 2.
//   g_handoff_rendez  — the Rendez instance.

static volatile int      g_handoff_cond;
static volatile u32      g_handoff_run_cnt;
static struct Rendez     g_handoff_rendez;
static volatile bool     g_handoff_exited;

static int handoff_cond_check(void *arg) {
    (void)arg;
    return g_handoff_cond;
}

static void handoff_consumer_entry(void) {
    g_handoff_run_cnt++;                         // → 1: pre-sleep run
    sleep(&g_handoff_rendez, handoff_cond_check, NULL);
    g_handoff_run_cnt++;                         // → 2: post-wake run
    sched();                                     // yield back to boot
    // Its test frees it queued here. Run again, which only a test that failed or
    // let it go allows, it parks for the sweep.
    test_kthread_park_terminal(&g_handoff_exited);
}

void test_rendez_basic_handoff(void) {
    g_handoff_cond    = 0;
    g_handoff_run_cnt = 0;
    rendez_init(&g_handoff_rendez);

    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");

    struct Thread *consumer = test_kthread_create(handoff_consumer_entry);
    TEST_ASSERT(consumer != NULL,
        "thread_create(consumer) failed");
    consumer->cpu_pinned = true;   // queued here, counted here: no peer's idle steals it
    TEST_EXPECT_EQ(consumer->state, THREAD_RUNNABLE,
        "fresh consumer must be RUNNABLE");

    ready(consumer);
    TEST_EXPECT_EQ(sched_runnable_count(), 1u,
        "consumer must be in run tree after ready");

    // Yield to consumer. sched: boot → RUNNABLE+insert; pick consumer;
    // switch. Consumer runs, increments counter to 1, calls sleep.
    // sleep observes cond=0, transitions consumer → SLEEPING under
    // r->lock, drops lock, calls sched. sched picks boot (only
    // runnable thread); switches back. We resume here.
    TEST_YIELD_UNTIL(g_handoff_run_cnt >= 1u && consumer->state == THREAD_SLEEPING);

    // Resumed in boot. Consumer ran once and is now SLEEPING on
    // g_handoff_rendez.
    TEST_EXPECT_EQ(g_handoff_run_cnt, 1u,
        "consumer must have run once before sleeping");
    TEST_EXPECT_EQ(consumer->state, THREAD_SLEEPING,
        "consumer must be SLEEPING after entering sleep");
    TEST_EXPECT_EQ(g_handoff_rendez.waiter, consumer,
        "consumer must be the rendez waiter");
    TEST_EXPECT_EQ(consumer->rendez_blocked_on, &g_handoff_rendez,
        "consumer's rendez backref points to handoff rendez");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "no other runnable thread (consumer is SLEEPING; boot is RUNNING)");

    // Producer side: set cond and wake.
    g_handoff_cond = 1;
    int n = wakeup(&g_handoff_rendez);

    TEST_EXPECT_EQ(n, 1,
        "wakeup reported exactly one waiter woken");
    TEST_EXPECT_NE(consumer->state, THREAD_SLEEPING,
        "consumer left the rendez after wakeup");
    TEST_ASSERT(g_handoff_rendez.waiter == NULL,
        "rendez waiter must be cleared after wakeup");
    // #811 (ARCH §8.8.1): the WAKER no longer clears rendez_blocked_on -- only
    // the owning Thread clears it, on its sleep-resume under wait_lock, so the
    // group-terminate cascade can read it lock-safely. Until the consumer
    // resumes (the sched() below) its backref still points at the rendez.
    TEST_ASSERT(consumer->rendez_blocked_on == &g_handoff_rendez,
        "consumer's rendez backref persists until the owner resumes (#811)");
    TEST_EXPECT_EQ(sched_runnable_count(), 1u,
        "consumer must be back in the run tree");

    // Yield. Consumer resumes inside sleep's loop, reacquires r->lock,
    // re-evaluates cond (now true), exits the loop, returns from
    // sleep. Increments counter to 2. Calls sched to come back. We
    // resume here.
    TEST_YIELD_UNTIL(g_handoff_run_cnt >= 2u);

    TEST_EXPECT_EQ(g_handoff_run_cnt, 2u,
        "consumer must have run again post-wake");
    TEST_EXPECT_EQ(current_thread(), kthread(),
        "back in boot kthread after final yield");
    TEST_EXPECT_NE(consumer->state, THREAD_SLEEPING,
        "consumer is not blocked (suspended inside sched after handoff)");
    // #811: the owner cleared its backref on resume (under wait_lock) before
    // returning from sleep.
    TEST_ASSERT(consumer->rendez_blocked_on == NULL,
        "consumer's rendez backref cleared on the owner's sleep-resume (#811)");

    // Claimed off its run tree, then freed.
    (void)test_kthread_claim_free(consumer);
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree empty after consumer freed");
}

// The runner's ender for this suite (test_kthreads_end): a consumer a test that
// failed left asleep has its condition set and is woken, so it runs on and, run
// again, parks. A Rendez no test has set up is zeroed, which is its initial state.
void rendez_test_end_kthreads(void) {
    g_handoff_cond = 1;
    (void)wakeup(&g_handoff_rendez);
}

// rendez.ender_wakes_a_stranded_consumer
//   A consumer its test left asleep is woken by the suite's ender, runs on past its
//   sleep, and, run again, parks.
void test_rendez_ender_wakes_a_stranded_consumer(void) {
    g_handoff_cond = 0;
    g_handoff_run_cnt = 0;
    g_handoff_exited = false;
    rendez_init(&g_handoff_rendez);
    struct Thread *c = test_kthread_create(handoff_consumer_entry);
    TEST_ASSERT(c != NULL, "thread_create failed");
    c->cpu_pinned = true;
    ready(c);
    TEST_YIELD_UNTIL_SOFT(g_handoff_run_cnt >= 1u &&
                          __atomic_load_n(&c->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING);
    bool asleep = g_handoff_run_cnt == 1u &&
                  __atomic_load_n(&c->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING;
    (void)test_kthreads_end();
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_handoff_exited, __ATOMIC_ACQUIRE));
    bool parked = __atomic_load_n(&g_handoff_exited, __ATOMIC_ACQUIRE);
    bool woke = g_handoff_run_cnt == 2u;
    if (!parked) {
        g_handoff_cond = 1;
        (void)wakeup(&g_handoff_rendez);
    }
    bool freed = test_kthread_join_free(c, &g_handoff_exited);
    TEST_ASSERT(asleep, "premise: the consumer slept");
    TEST_ASSERT(parked && woke, "the ender woke a stranded consumer, and run again it parked");
    TEST_ASSERT(freed, "control: the consumer was freed");
}

// ---------------------------------------------------------------------------
// rendez.death_interrupts_sleep  (#811, ARCH §8.8.1)
// ---------------------------------------------------------------------------
//
// The deterministic regression for the universal death-interruptible-sleep
// mechanism: a peer parked INDEFINITELY in a never-satisfiable sleep() (the
// poll(-1) / pipe / devnotes_read hang class) is woken by its Proc's
// group-termination cascade and returns SLEEP_INTR. Without #811 the cascade
// woke only torpor sleepers, so this consumer would stay SLEEPING forever and
// its group-exiting Proc would never reap (the #809-audit F1 hang). The test
// FAILS on pre-#811 code (consumer remains SLEEPING after
// proc_group_terminate) and passes after.

static volatile u32   g_death_run_cnt;
static volatile int   g_death_sleep_rc;
static struct Rendez  g_death_rendez;
static struct Proc   *g_death_proc;
static volatile bool  g_death_exited;   // #109: terminal-park reap handshake
static volatile bool  g_death_unhooked; // its own backref was clear after the sleep

static int death_cond_false(void *arg) {
    (void)arg;
    return 0;                                    // never satisfiable
}

static void death_consumer_entry(void) {
    g_death_run_cnt++;                           // → 1: pre-sleep run
    // Park on a Rendez no producer will ever wake. The ONLY exit is the
    // #811 death-wake: proc_group_terminate flags g_death_proc and the
    // universal cascade wakes us; sleep's resume-path group_exit_msg check
    // returns SLEEP_INTR (do NOT loop on a false cond -- that is the point).
    g_death_sleep_rc = sleep(&g_death_rendez, death_cond_false, NULL);
    g_death_unhooked = current_thread()->rendez_blocked_on == NULL;
    g_death_run_cnt++;                           // → 2: post-INTR run
    // #109: terminal EXITING park (was a RUNNABLE for(;;)sched()); the joiner
    // reaps via test_thread_join_last.
    test_thread_park_terminal(&g_death_exited);
}

void test_rendez_death_interrupts_sleep(void) {
    g_death_run_cnt  = 0;
    g_death_sleep_rc = 0x7fffffff;               // sentinel: sleep never returned
    g_death_exited   = false;
    g_death_unhooked = false;
    rendez_init(&g_death_rendez);

    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");

    // A genuine (non-kproc) Proc: proc_group_terminate's kproc guard skips
    // kproc, so the cascade can only be exercised on a real Proc. thread_create
    // links the consumer into g_death_proc->threads (the list the cascade
    // walks); no proc-table link is needed.
    g_death_proc = proc_alloc();
    TEST_ASSERT(g_death_proc != NULL, "proc_alloc failed");

    struct Thread *consumer = thread_create(g_death_proc, death_consumer_entry);
    TEST_ASSERT(consumer != NULL, "thread_create(consumer) failed");
    int ctid = consumer->tid;
    ready(consumer);

    // Yield: consumer runs, increments to 1, parks SLEEPING on g_death_rendez
    // (its register-then-observe sees group_exit_msg == NULL, so it sleeps).
    TEST_YIELD_UNTIL(g_death_run_cnt >= 1u && test_thread_sleeping(g_death_proc, ctid));

    struct test_thread_view v = test_thread_view(g_death_proc, ctid);
    TEST_EXPECT_EQ(g_death_run_cnt, 1u, "consumer ran once before sleeping");
    TEST_EXPECT_EQ(v.state, THREAD_SLEEPING,
        "consumer must be SLEEPING (parked on the never-woken rendez)");
    TEST_EXPECT_EQ(v.blocked_on, &g_death_rendez,
        "consumer's backref points at the never-woken rendez");

    // Reproduce the #811 cascade's per-sleeper effect WITHOUT the machine-wide
    // smp_resched_others() broadcast that proc_group_terminate issues: this test
    // is the resume path, not the broadcast. A peer that took the woken consumer
    // would be harmless, since it is joined, never freed queued. The cascade does
    // exactly two things to a sleeping peer: publish the Proc's group_exit_msg
    // (the set-once CAS) and wakeup() the peer's rendez_blocked_on. Do both
    // here. The full proc_group_terminate -- the p->threads walk + the
    // broadcast IPI + the last-out reap -- is exercised end-to-end by the
    // /pouch-hello-exitgroup E2E prover and the joey/stratumd boot path.
    __atomic_store_n(&g_death_proc->group_exit_msg, "killed", __ATOMIC_RELEASE);
    int woke = wakeup(&g_death_rendez);

    // The wake readied the indefinite sleeper. Pre-#811 it is ALSO readied --
    // but on resume it re-checks the false cond and re-sleeps (the hang). The
    // #811 close is that on resume it observes group_exit_msg and returns
    // SLEEP_INTR instead (asserted after the yield below): run_cnt reaches 2.
    TEST_EXPECT_EQ(woke, 1, "the per-sleeper wake reports exactly one waiter");
    TEST_ASSERT(!test_thread_sleeping(g_death_proc, ctid),
        "sleeper readied by the cascade-equivalent wake");

    // Yield: consumer resumes inside sleep; the resume-path group_exit_msg
    // check fires -> SLEEP_INTR, increments to 2, parks.
    TEST_YIELD_UNTIL(g_death_run_cnt >= 2u);

    TEST_EXPECT_EQ(g_death_run_cnt, 2u, "consumer resumed after the death-wake");
    TEST_EXPECT_EQ(g_death_sleep_rc, SLEEP_INTR,
        "sleep returned SLEEP_INTR for the group-terminating Proc (#811)");
    TEST_ASSERT(g_death_unhooked,
        "consumer cleared its backref on the death-interrupted resume");

    test_thread_join_last(g_death_proc, &g_death_exited);
    test_proc_free_drained(g_death_proc);
    g_death_proc = NULL;
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree empty after cleanup");
}

// ---------------------------------------------------------------------------
// rendez.wakeup_no_waiter
// ---------------------------------------------------------------------------

void test_rendez_wakeup_no_waiter(void) {
    struct Rendez r = RENDEZ_INIT;

    int n = wakeup(&r);
    TEST_EXPECT_EQ(n, 0,
        "wakeup with no waiter must return 0");
    TEST_ASSERT(r.waiter == NULL,
        "rendez waiter must remain NULL");

    // Idempotent: a second wakeup is also a no-op.
    n = wakeup(&r);
    TEST_EXPECT_EQ(n, 0,
        "second wakeup must also return 0");
}

// ---------------------------------------------------------------------------
// rendez.intr_terminate_* — LS-5c (P3-terminate, ARCH 8.8.2): the widened
// #811 wake. A terminate-disposition `interrupt` (notes_post arms the
// PROC_FLAG_INTR_TERMINATE_PENDING latch) wakes a blocked sleeper exactly
// like group-exit death: sleep returns SLEEP_INTR and the thread unwinds to
// its EL0-return tail (where, in production, the LS-5b dispatch terminates
// it). Unlike the death test above, these drive the REAL waker
// (proc_interrupt_terminate_wake) -- it issues no IPI broadcast, so it is
// safe under the deterministic single-CPU harness.
// ---------------------------------------------------------------------------

static volatile u32   g_intr_run_cnt;
static volatile int   g_intr_sleep_rc;
static struct Rendez  g_intr_rendez;
static struct Proc   *g_intr_proc;
static volatile bool  g_intr_exited;    // #109: terminal-park handshake (shared by the intr_* consumers)
static volatile bool  g_intr_unhooked;  // its own backref was clear after the sleep

static void intr_consumer_entry(void) {
    g_intr_run_cnt++;                            // -> 1: pre-sleep run
    g_intr_sleep_rc = sleep(&g_intr_rendez, death_cond_false, NULL);
    g_intr_unhooked = current_thread()->rendez_blocked_on == NULL;
    g_intr_run_cnt++;                            // -> 2: post-INTR run
    test_thread_park_terminal(&g_intr_exited);  // #109: EXITING park
}

// The blocked-sleeper leg: consumer parks SLEEPING; boot posts a REAL
// `interrupt` (arms the latch -- fresh Proc, no handler, not self-managing)
// and runs the REAL wake walk under g_proc_table_lock. The consumer resumes,
// its resume-path thread_die_pending check fires, sleep returns SLEEP_INTR.
void test_rendez_intr_terminate_interrupts_sleep(void) {
    g_intr_run_cnt  = 0;
    g_intr_sleep_rc = 0x7fffffff;
    g_intr_exited   = false;
    g_intr_unhooked = false;
    rendez_init(&g_intr_rendez);

    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");

    g_intr_proc = proc_alloc();
    TEST_ASSERT(g_intr_proc != NULL, "proc_alloc failed");

    struct Thread *consumer = thread_create(g_intr_proc, intr_consumer_entry);
    TEST_ASSERT(consumer != NULL, "thread_create(consumer) failed");
    int ctid = consumer->tid;
    ready(consumer);
    TEST_YIELD_UNTIL(g_intr_run_cnt >= 1u && test_thread_sleeping(g_intr_proc, ctid));

    TEST_EXPECT_EQ(g_intr_run_cnt, 1u, "consumer ran once before sleeping");
    TEST_ASSERT(test_thread_sleeping(g_intr_proc, ctid),
        "consumer must be SLEEPING (parked on the never-woken rendez)");

    // The REAL production sequence: post (arms the latch under q->lock),
    // then the wake walk under g_proc_table_lock -- exactly what
    // postnote_walk_cb / proc_console_post_interrupt do.
    TEST_EXPECT_EQ(notes_post(g_intr_proc, "interrupt", 0u, NULL, true), 0,
        "interrupt post accepted");
    TEST_ASSERT(proc_intr_terminate_pending(g_intr_proc),
        "the post armed the terminate latch");
    irq_state_t s = proc_table_lock_acquire();
    proc_interrupt_terminate_wake(g_intr_proc);
    proc_table_lock_release(s);

    TEST_ASSERT(!test_thread_sleeping(g_intr_proc, ctid),
        "sleeper readied by the terminate wake");
    TEST_YIELD_UNTIL(g_intr_run_cnt >= 2u);

    TEST_EXPECT_EQ(g_intr_run_cnt, 2u, "consumer resumed after the wake");
    TEST_EXPECT_EQ(g_intr_sleep_rc, SLEEP_INTR,
        "sleep returned SLEEP_INTR for the terminate-pending Proc (LS-5c)");
    TEST_ASSERT(g_intr_unhooked,
        "consumer cleared its backref on the interrupted resume");

    test_thread_join_last(g_intr_proc, &g_intr_exited);
    test_proc_free_drained(g_intr_proc);
    g_intr_proc = NULL;
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// The register-then-observe leg (I-9): the latch is armed BEFORE the thread
// ever sleeps. Its first sleep registers, re-observes the latch under
// wait_lock, undoes the registration, and returns SLEEP_INTR -- with NO wake
// call at all (the waker ran before the sleeper registered; the walk found
// nothing; the post-register check is what closes the race).
void test_rendez_intr_terminate_register_observe(void) {
    g_intr_run_cnt  = 0;
    g_intr_sleep_rc = 0x7fffffff;
    g_intr_exited   = false;
    g_intr_unhooked = false;
    rendez_init(&g_intr_rendez);

    g_intr_proc = proc_alloc();
    TEST_ASSERT(g_intr_proc != NULL, "proc_alloc failed");

    // Arm FIRST (the waker's walk would find no sleeper and wake nothing).
    TEST_EXPECT_EQ(notes_post(g_intr_proc, "interrupt", 0u, NULL, true), 0,
        "interrupt post accepted");
    TEST_ASSERT(proc_intr_terminate_pending(g_intr_proc), "latch armed");

    struct Thread *consumer = thread_create(g_intr_proc, intr_consumer_entry);
    TEST_ASSERT(consumer != NULL, "thread_create(consumer) failed");
    ready(consumer);
    TEST_YIELD_UNTIL(g_intr_run_cnt >= 2u);

    // One yield: the consumer's FIRST sleep observed the latch at its
    // post-register check and returned synchronously -- never SLEEPING.
    TEST_EXPECT_EQ(g_intr_run_cnt, 2u,
        "consumer's first sleep returned without ever parking");
    TEST_EXPECT_EQ(g_intr_sleep_rc, SLEEP_INTR,
        "register-then-observe returned SLEEP_INTR (no wake was issued)");
    TEST_ASSERT(g_intr_rendez.waiter == NULL,
        "the undone registration left the rendez empty");

    test_thread_join_last(g_intr_proc, &g_intr_exited);
    test_proc_free_drained(g_intr_proc);
    g_intr_proc = NULL;
}

// The masked leg: a thread that masked `interrupt` is NOT interrupted by the
// latch (masking defers) -- the wake walk still wakes it (by design: the
// walk does not read masks), but its resume-path predicate reads its own
// mask, loops, re-registers, and sleeps again. Death (group_exit_msg) then
// overrides the mask (N-4: death is not deferrable) -- the cleanup leg.
static void intr_masked_consumer_entry(void) {
    g_intr_run_cnt++;                            // -> 1: pre-sleep run
    current_thread()->note_mask |= (1u << NOTE_BIT_INTERRUPT);
    g_intr_sleep_rc = sleep(&g_intr_rendez, death_cond_false, NULL);
    g_intr_run_cnt++;                            // -> 2: post-INTR run
    test_thread_park_terminal(&g_intr_exited);  // #109: EXITING park
}

void test_rendez_intr_terminate_masked_sleeps_through(void) {
    g_intr_run_cnt  = 0;
    g_intr_sleep_rc = 0x7fffffff;
    g_intr_exited   = false;
    g_intr_unhooked = false;
    rendez_init(&g_intr_rendez);

    g_intr_proc = proc_alloc();
    TEST_ASSERT(g_intr_proc != NULL, "proc_alloc failed");

    struct Thread *consumer =
        thread_create(g_intr_proc, intr_masked_consumer_entry);
    TEST_ASSERT(consumer != NULL, "thread_create(consumer) failed");
    int ctid = consumer->tid;
    ready(consumer);
    TEST_YIELD_UNTIL(test_thread_sleeping(g_intr_proc, ctid));

    TEST_ASSERT(test_thread_sleeping(g_intr_proc, ctid), "masked consumer parked");

    // Arm + wake. The walk wakes the masked sleeper (benign spurious wake);
    // its own-mask predicate keeps it alive: it re-registers and re-sleeps.
    TEST_EXPECT_EQ(notes_post(g_intr_proc, "interrupt", 0u, NULL, true), 0,
        "interrupt post accepted");
    TEST_ASSERT(proc_intr_terminate_pending(g_intr_proc),
        "latch armed (masks are per-thread; the proc-level arm ignores them)");
    irq_state_t s = proc_table_lock_acquire();
    proc_interrupt_terminate_wake(g_intr_proc);
    proc_table_lock_release(s);
    TEST_YIELD_UNTIL(g_intr_run_cnt >= 1u && test_thread_sleeping(g_intr_proc, ctid));

    struct test_thread_view v = test_thread_view(g_intr_proc, ctid);
    TEST_EXPECT_EQ(g_intr_run_cnt, 1u,
        "masked consumer absorbed the wake and re-slept (no INTR)");
    TEST_EXPECT_EQ(v.state, THREAD_SLEEPING,
        "masked consumer is SLEEPING again");
    TEST_ASSERT(v.blocked_on == &g_intr_rendez,
        "masked consumer re-registered on the rendez");
    TEST_EXPECT_EQ(g_intr_sleep_rc, 0x7fffffff,
        "sleep has not returned for the masked consumer");

    // Cleanup leg = death overrides the mask: publish group_exit_msg + wake
    // (the hand-rolled cascade-equivalent the death test uses; the full
    // proc_group_terminate would broadcast an IPI and wake idle secondaries).
    __atomic_store_n(&g_intr_proc->group_exit_msg, "killed", __ATOMIC_RELEASE);
    (void)wakeup(&g_intr_rendez);
    TEST_YIELD_UNTIL(g_intr_run_cnt >= 2u);

    TEST_EXPECT_EQ(g_intr_run_cnt, 2u, "death-wake resumed the masked consumer");
    TEST_EXPECT_EQ(g_intr_sleep_rc, SLEEP_INTR,
        "death overrides the interrupt mask (SLEEP_INTR)");

    test_thread_join_last(g_intr_proc, &g_intr_exited);
    test_proc_free_drained(g_intr_proc);
    g_intr_proc = NULL;
}

// The tsleep leg: the deadline-bounded sleep takes the same widened
// register-then-observe + resume-path checks (the surface `/sleep` blocks
// in, via torpor). A far-deadline tsleep'er is woken by the terminate wake
// and returns TSLEEP_INTR long before its deadline.
static void intr_tsleep_consumer_entry(void) {
    g_intr_run_cnt++;                            // -> 1: pre-sleep run
    g_intr_sleep_rc = tsleep(&g_intr_rendez, death_cond_false, NULL,
                             timer_now_ns() + 60ull * 1000000000ull);
    g_intr_unhooked = current_thread()->rendez_blocked_on == NULL;
    g_intr_run_cnt++;                            // -> 2: post-INTR run
    test_thread_park_terminal(&g_intr_exited);  // #109: EXITING park
}

// Group death, hand-rolled as the death test does it (proc_group_terminate
// would broadcast an IPI and wake the idle secondaries): publish the message,
// then wake whatever rendez the thread sleeps on.
// The threads of these tests are named by tid in g_intr_proc: each is freed at
// its last switch-out, so no pointer to one is kept past its ready().
static void intr_publish_death_and_wake(int tid) {
    __atomic_store_n(&g_intr_proc->group_exit_msg, "killed", __ATOMIC_RELEASE);
    test_thread_wake(g_intr_proc, tid, false);
}

static void intr_consumer_reap(void) {
    TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 2u);
    test_thread_join_last(g_intr_proc, &g_intr_exited);
    test_proc_free_drained(g_intr_proc);
    g_intr_proc = NULL;
}

static void intr_consumer_kill_reap(int tid) {
    intr_publish_death_and_wake(tid);
    intr_consumer_reap();
}

// It looks, ends its thread, and only then asserts: a sleeper left behind keeps
// its deadline queued, and the timer tests read the queue's earliest.
void test_rendez_intr_terminate_interrupts_tsleep(void) {
    g_intr_run_cnt  = 0;
    g_intr_sleep_rc = 0x7fffffff;
    g_intr_exited   = false;
    g_intr_unhooked = false;
    rendez_init(&g_intr_rendez);

    g_intr_proc = proc_alloc();
    TEST_ASSERT(g_intr_proc != NULL, "proc_alloc failed");

    struct Thread *consumer =
        thread_create(g_intr_proc, intr_tsleep_consumer_entry);
    TEST_ASSERT(consumer != NULL, "thread_create(consumer) failed");
    int ctid = consumer->tid;
    ready(consumer);
    TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 1u && test_thread_sleeping(g_intr_proc, ctid));
    bool parked = g_intr_run_cnt == 1u && test_thread_sleeping(g_intr_proc, ctid);

    bool posted = notes_post(g_intr_proc, "interrupt", 0u, NULL, true) == 0;
    irq_state_t s = proc_table_lock_acquire();
    proc_interrupt_terminate_wake(g_intr_proc);
    proc_table_lock_release(s);
    TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 2u);
    bool resumed  = g_intr_run_cnt == 2u;
    int  rc       = g_intr_sleep_rc;
    bool unhooked = g_intr_unhooked;

    if (!resumed) intr_publish_death_and_wake(ctid);
    intr_consumer_reap();

    TEST_ASSERT(parked, "consumer parked on the far-deadline tsleep");
    TEST_ASSERT(posted, "interrupt post accepted");
    TEST_ASSERT(resumed, "consumer resumed after the wake");
    TEST_EXPECT_EQ(rc, TSLEEP_INTR,
        "tsleep returned TSLEEP_INTR for the terminate-pending Proc (LS-5c)");
    TEST_ASSERT(unhooked,
        "consumer cleared its backref on the interrupted resume");
}

// ---------------------------------------------------------------------------
// rendez.death_only_* + rendez.stopped_sleeper_holds_latch +
// rendez.{latch,stop}_wake_skips_stop_park -- DEBUG-FS-DESIGN 5g:
// sleep_death_only, the sleep of the stop parks and the parent suspends,
// returns for group death alone. A terminate latch's wake that reaches it is
// absorbed: it re-checks its condition and sleeps again. The latch's wake walk
// passes over a thread in a stop park altogether, since that park could only
// absorb it, and so does the stop cascade's sleeper walk. Each test records
// what it saw, reaps its threads, and only then asserts, so a failing leg does
// not strand a thread for the tests after it.
// ---------------------------------------------------------------------------

static void death_only_consumer_entry(void) {
    g_intr_run_cnt++;                            // -> 1: pre-sleep run
    g_intr_sleep_rc = sleep_death_only(&g_intr_rendez, death_cond_false, NULL);
    g_intr_run_cnt++;                            // -> 2: post-INTR run
    test_thread_park_terminal(&g_intr_exited);
}

static bool intr_consumer_parked_on(int tid, struct Rendez *r) {
    struct test_thread_view v = test_thread_view(g_intr_proc, tid);
    return v.present && v.state == THREAD_SLEEPING && v.blocked_on == r;
}

// Parked for a stop: asleep on its own debug_rendez.
static bool intr_consumer_stop_parked(int tid) {
    struct test_thread_view v = test_thread_view(g_intr_proc, tid);
    return v.present && v.state == THREAD_SLEEPING && v.on_debug_rendez;
}

// The thread's dispatch count: stored atomically at every switch-in for
// cross-thread readers (thread.h nsched), so it moves exactly when it runs. A
// thread already freed ran past its sleep, so it reads as moved.
static u64 intr_stamp(int tid) {
    struct test_thread_view v = test_thread_view(g_intr_proc, tid);
    return v.present ? v.nsched : ~0ull;
}

// Yield for a window in which a thread readied onto this CPU would be run: the
// scheduler's tick is milliseconds, and this thread gives the CPU away at once.
#define INTR_QUIET_NS (20ull * 1000ull * 1000ull)
static void intr_yield_window(void) {
    struct test_limit deadline = test_limit(INTR_QUIET_NS);
    while (test_limit_left(&deadline))
        sched();
}

// The latch lands while the thread sleeps: its wake readies the thread, which
// re-checks and sleeps again. A woken thread is switched in, so its stamp moves
// (monotonic, unlike its state, which reads SLEEPING again once it re-sleeps).
// Group death then returns it.
void test_rendez_death_only_absorbs_latch(void) {
    g_intr_run_cnt  = 0;
    g_intr_sleep_rc = 0x7fffffff;
    g_intr_exited   = false;
    g_intr_unhooked = false;
    rendez_init(&g_intr_rendez);

    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");
    g_intr_proc = proc_alloc();
    TEST_ASSERT(g_intr_proc != NULL, "proc_alloc failed");
    struct Thread *consumer = thread_create(g_intr_proc, death_only_consumer_entry);
    TEST_ASSERT(consumer != NULL, "thread_create(consumer) failed");
    int ctid = consumer->tid;
    ready(consumer);
    TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 1u &&
                          intr_consumer_parked_on(ctid, &g_intr_rendez));
    bool slept = g_intr_run_cnt == 1u && intr_consumer_parked_on(ctid, &g_intr_rendez);
    u64 since = intr_stamp(ctid);

    bool latched = notes_post(g_intr_proc, "interrupt", 0u, NULL, true) == 0 &&
                   proc_intr_terminate_pending(g_intr_proc);
    irq_state_t s = proc_table_lock_acquire();
    proc_interrupt_terminate_wake(g_intr_proc);
    proc_table_lock_release(s);
    TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 2u ||
                          (intr_stamp(ctid) != since &&
                           intr_consumer_parked_on(ctid, &g_intr_rendez)));
    bool woken   = intr_stamp(ctid) != since;
    bool reslept = g_intr_run_cnt == 1u &&
                   intr_consumer_parked_on(ctid, &g_intr_rendez);
    int rc_latched = g_intr_sleep_rc;

    intr_consumer_kill_reap(ctid);
    int rc_death = g_intr_sleep_rc;

    TEST_ASSERT(slept, "premise: the consumer slept in sleep_death_only");
    TEST_ASSERT(latched, "premise: the post armed the terminate latch");
    TEST_ASSERT(woken, "premise: the latch's wake ran the sleeper");
    TEST_ASSERT(reslept,
        "the latch did not return sleep_death_only: the thread slept again");
    TEST_EXPECT_EQ(rc_latched, 0x7fffffff, "nothing returned before the death");
    TEST_EXPECT_EQ(rc_death, SLEEP_INTR, "group death returned it (SLEEP_INTR)");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// The latch is armed before the thread sleeps. sleep() returns at once for that
// (rendez.intr_terminate_register_observe); the death-only sleep parks, and
// group death still ends it.
void test_rendez_death_only_sleeps_past_latch(void) {
    g_intr_run_cnt  = 0;
    g_intr_sleep_rc = 0x7fffffff;
    g_intr_exited   = false;
    g_intr_unhooked = false;
    rendez_init(&g_intr_rendez);

    g_intr_proc = proc_alloc();
    TEST_ASSERT(g_intr_proc != NULL, "proc_alloc failed");
    bool latched = notes_post(g_intr_proc, "interrupt", 0u, NULL, true) == 0 &&
                   proc_intr_terminate_pending(g_intr_proc);
    struct Thread *consumer = thread_create(g_intr_proc, death_only_consumer_entry);
    TEST_ASSERT(consumer != NULL, "thread_create(consumer) failed");
    int ctid = consumer->tid;
    ready(consumer);
    TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 2u ||
                          intr_consumer_parked_on(ctid, &g_intr_rendez));
    bool parked = g_intr_run_cnt == 1u &&
                  intr_consumer_parked_on(ctid, &g_intr_rendez);

    intr_consumer_kill_reap(ctid);
    int rc_death = g_intr_sleep_rc;

    TEST_ASSERT(latched, "premise: the latch was armed before the thread slept");
    TEST_ASSERT(parked,
        "a latch armed before the sleep did not return sleep_death_only: the "
        "thread parked");
    TEST_EXPECT_EQ(rc_death, SLEEP_INTR, "group death returned it (SLEEP_INTR)");
}

static void stop_consumer_entry(void) {
    g_intr_run_cnt++;                            // -> 1: pre-sleep run
    g_intr_sleep_rc = sleep(&g_intr_rendez, death_cond_false, NULL);
    g_intr_run_cnt++;                            // -> 2: post-INTR run
    test_thread_park_terminal(&g_intr_exited);
}

// A job stop, hand-rolled as its cascade does it for a sleeper: the RELEASE
// store of the flag, then a wake of the rendez the thread sleeps on.
static void intr_job_stop_sleeper(struct Rendez *r) {
    __atomic_store_n(&g_intr_proc->job_stop_req, 1, __ATOMIC_RELEASE);
    (void)wakeup(r);
}

// A thread that others wait for puts a stop off (Thread.stop_held): the stop's wake finds
// it asleep and it sleeps on, in sleep() and in tsleep(), until what it waits for comes.
// The first sleep behind that parks for the stop.
// (tsleep with no deadline is sleep's loop, so the timed round has one, past every wait here.)
#define HELD_FAR_NS (600ull * 1000000000ull)
static volatile bool g_held_go;
static bool          g_held_timed;
static int held_cond(void *arg) { (void)arg; return g_held_go ? 1 : 0; }

static void held_consumer_entry(void) {
    current_thread()->stop_held = true;
    g_intr_run_cnt++;                            // -> 1
    g_intr_sleep_rc = g_held_timed
        ? (tsleep(&g_intr_rendez, held_cond, NULL, timer_now_ns() + HELD_FAR_NS) == TSLEEP_AWOKEN
               ? SLEEP_OK : SLEEP_INTR)
        : sleep(&g_intr_rendez, held_cond, NULL);
    current_thread()->stop_held = false;
    g_intr_run_cnt++;                            // -> 2
    (void)sleep(&g_intr_rendez, death_cond_false, NULL);
    test_thread_park_terminal(&g_intr_exited);
}

void test_rendez_a_held_stop_parks_no_sleep(void) {
    for (u32 i = 0; i < 2; i++) {
        g_intr_run_cnt  = 0;
        g_intr_sleep_rc = 0x7fffffff;
        g_intr_exited   = false;
        g_intr_unhooked = false;
        g_held_go       = false;
        g_held_timed    = i != 0;
        rendez_init(&g_intr_rendez);
        g_intr_proc = proc_alloc();
        TEST_ASSERT(g_intr_proc != NULL, "proc_alloc failed");
        struct Thread *consumer = thread_create(g_intr_proc, held_consumer_entry);
        TEST_ASSERT(consumer != NULL, "thread_create(consumer) failed");
        int ctid = consumer->tid;
        ready(consumer);
        TEST_YIELD_UNTIL_SOFT(intr_consumer_parked_on(ctid, &g_intr_rendez));
        bool slept = intr_consumer_parked_on(ctid, &g_intr_rendez);
        u64  since = intr_stamp(ctid);

        intr_job_stop_sleeper(&g_intr_rendez);
        TEST_YIELD_UNTIL_SOFT(intr_stamp(ctid) != since &&
                              (intr_consumer_parked_on(ctid, &g_intr_rendez) || intr_consumer_stop_parked(ctid)));
        bool woken   = intr_stamp(ctid) != since;
        bool reslept = g_intr_run_cnt == 1u && intr_consumer_parked_on(ctid, &g_intr_rendez);
        g_held_go = true;
        (void)wakeup(&g_intr_rendez);
        TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 2u && intr_consumer_stop_parked(ctid));
        u32  ran    = g_intr_run_cnt;
        bool parked = intr_consumer_stop_parked(ctid);
        __atomic_store_n(&g_intr_proc->job_stop_req, 0, __ATOMIC_RELEASE);
        test_thread_wake(g_intr_proc, ctid, true);
        intr_consumer_kill_reap(ctid);

        TEST_ASSERT(slept, "premise: the thread sleeps");
        TEST_ASSERT(woken, "premise: the stop woke it");
        TEST_ASSERT(reslept, "it sleeps on for what it waits for");
        TEST_EXPECT_EQ(ran, 2u, "which ends the sleep, though the stop stands");
        TEST_EXPECT_EQ(g_intr_sleep_rc, SLEEP_OK, "as if there were none");
        TEST_ASSERT(parked, "and the next sleep parks for it");
    }
}

// The nested stop park (DEBUG-FS-DESIGN 5c.2): a thread asleep in an ordinary
// sleep is stopped and detours to park on its own debug_rendez. A latch lands:
// the thread stays stopped. Once the stop clears, the ordinary sleep re-checks,
// and its own die-check unwinds for the latch.
void test_rendez_stopped_sleeper_holds_latch(void) {
    g_intr_run_cnt  = 0;
    g_intr_sleep_rc = 0x7fffffff;
    g_intr_exited   = false;
    g_intr_unhooked = false;
    rendez_init(&g_intr_rendez);

    g_intr_proc = proc_alloc();
    TEST_ASSERT(g_intr_proc != NULL, "proc_alloc failed");
    struct Thread *consumer = thread_create(g_intr_proc, stop_consumer_entry);
    TEST_ASSERT(consumer != NULL, "thread_create(consumer) failed");
    int ctid = consumer->tid;
    ready(consumer);
    TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 1u &&
                          intr_consumer_parked_on(ctid, &g_intr_rendez));
    bool slept = g_intr_run_cnt == 1u && intr_consumer_parked_on(ctid, &g_intr_rendez);

    intr_job_stop_sleeper(&g_intr_rendez);
    TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 2u ||
                          intr_consumer_stop_parked(ctid));
    bool stop_parked = intr_consumer_stop_parked(ctid);

    bool latched = notes_post(g_intr_proc, "interrupt", 0u, NULL, true) == 0 &&
                   proc_intr_terminate_pending(g_intr_proc);
    irq_state_t s = proc_table_lock_acquire();
    proc_interrupt_terminate_wake(g_intr_proc);
    proc_table_lock_release(s);
    intr_yield_window();
    bool held = g_intr_run_cnt == 1u &&
                intr_consumer_stop_parked(ctid);

    __atomic_store_n(&g_intr_proc->job_stop_req, 0, __ATOMIC_RELEASE);
    test_thread_wake(g_intr_proc, ctid, true);
    TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 2u);
    u32 run_cleared = g_intr_run_cnt;
    int rc_cleared  = g_intr_sleep_rc;

    intr_consumer_kill_reap(ctid);

    TEST_ASSERT(slept, "premise: the consumer slept in an ordinary sleep");
    TEST_ASSERT(stop_parked, "premise: the stop parked the sleeper on its debug_rendez");
    TEST_ASSERT(latched, "premise: the post armed the terminate latch");
    TEST_ASSERT(held, "the latch left the stopped sleeper parked on its debug_rendez");
    TEST_EXPECT_EQ(run_cleared, 2u,
        "once the stop cleared, the ordinary sleep returned for the latch");
    TEST_EXPECT_EQ(rc_cleared, SLEEP_INTR, "it returned SLEEP_INTR, the latch's unwind");
}

// The skip tests' control thread: a death-only sleep outside any stop park,
// which the walk under test must reach.
static volatile u32  g_skip_run_cnt;
static volatile int  g_skip_sleep_rc;
static struct Rendez g_skip_rendez;
static volatile bool g_skip_exited;

static void skip_control_entry(void) {
    g_skip_run_cnt++;                            // -> 1: pre-sleep run
    g_skip_sleep_rc = sleep_death_only(&g_skip_rendez, death_cond_false, NULL);
    g_skip_run_cnt++;                            // -> 2: post-INTR run
    test_thread_park_terminal(&g_skip_exited);
}

// The latch's walk, after the post that arms it.
static bool skip_walk_latch(void) {
    bool latched = notes_post(g_intr_proc, "interrupt", 0u, NULL, true) == 0 &&
                   proc_intr_terminate_pending(g_intr_proc);
    irq_state_t s = proc_table_lock_acquire();
    proc_interrupt_terminate_wake(g_intr_proc);
    proc_table_lock_release(s);
    return latched;
}

// A debugger's stop over the job stop already in force, by the real cascade:
// its sleeper walk is the walk under test.
static bool skip_walk_stop(void) {
    irq_state_t s = proc_table_lock_acquire();
    proc_debug_stop_deliver(g_intr_proc);
    proc_table_lock_release(s);
    return __atomic_load_n(&g_intr_proc->debug_stop_req, __ATOMIC_ACQUIRE) != 0;
}

// Two threads of one Proc, one variable apart: the stopped one sleeps in its
// stop park, the control in a death-only sleep outside one. The walk reaches
// the control -- it runs, absorbs the wake, and meets the stop in its own
// detour -- and passes over the stopped thread, which is never switched in: a
// stop park could only absorb the wake, and running it for that would unsettle
// a confirmed stop.
static void skip_stop_park_run(bool (*walk)(void), const char *armed_msg) {
    g_intr_run_cnt  = 0;
    g_intr_sleep_rc = 0x7fffffff;
    g_intr_exited   = false;
    g_intr_unhooked = false;
    rendez_init(&g_intr_rendez);
    g_skip_run_cnt  = 0;
    g_skip_sleep_rc = 0x7fffffff;
    g_skip_exited   = false;
    rendez_init(&g_skip_rendez);

    g_intr_proc = proc_alloc();
    TEST_ASSERT(g_intr_proc != NULL, "proc_alloc failed");
    struct Thread *stopped = thread_create(g_intr_proc, stop_consumer_entry);
    TEST_ASSERT(stopped != NULL, "thread_create(stopped) failed");
    struct Thread *control = thread_create(g_intr_proc, skip_control_entry);
    TEST_ASSERT(control != NULL, "thread_create(control) failed");
    int stid = stopped->tid, ktid = control->tid;
    ready(stopped);
    ready(control);
    TEST_YIELD_UNTIL_SOFT(intr_consumer_parked_on(stid, &g_intr_rendez) &&
                          intr_consumer_parked_on(ktid, &g_skip_rendez));
    bool slept = g_intr_run_cnt == 1u && g_skip_run_cnt == 1u &&
                 intr_consumer_parked_on(stid, &g_intr_rendez) &&
                 intr_consumer_parked_on(ktid, &g_skip_rendez);

    intr_job_stop_sleeper(&g_intr_rendez);
    TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 2u ||
                          intr_consumer_stop_parked(stid));
    bool stop_parked = intr_consumer_stop_parked(stid);
    u64 stopped_since = intr_stamp(stid);
    u64 control_since = intr_stamp(ktid);

    bool armed = walk();
    TEST_YIELD_UNTIL_SOFT(g_skip_run_cnt >= 2u ||
                          (intr_stamp(ktid) != control_since &&
                           intr_consumer_stop_parked(ktid)));
    intr_yield_window();
    bool reached = g_skip_run_cnt == 1u && intr_stamp(ktid) != control_since &&
                   intr_consumer_stop_parked(ktid);
    bool passed = g_intr_run_cnt == 1u && intr_stamp(stid) == stopped_since &&
                  intr_consumer_stop_parked(stid);

    intr_publish_death_and_wake(stid);
    intr_publish_death_and_wake(ktid);
    TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 2u && g_skip_run_cnt >= 2u);
    int rc_stopped = g_intr_sleep_rc;
    int rc_control = g_skip_sleep_rc;
    TEST_YIELD_UNTIL(__atomic_load_n(&g_intr_exited, __ATOMIC_ACQUIRE));
    test_thread_join_last(g_intr_proc, &g_skip_exited);
    test_proc_free_drained(g_intr_proc);
    g_intr_proc = NULL;

    TEST_ASSERT(slept, "premise: both threads slept");
    TEST_ASSERT(stop_parked, "premise: the stop parked one thread on its debug_rendez");
    TEST_ASSERT(armed, armed_msg);
    TEST_ASSERT(reached,
        "control: the walk ran the thread outside a stop park, which absorbed "
        "the wake and parked for the stop");
    TEST_ASSERT(passed,
        "the walk passed over the thread in its stop park: never switched in");
    TEST_EXPECT_EQ(rc_stopped, SLEEP_INTR, "group death returned the stopped thread");
    TEST_EXPECT_EQ(rc_control, SLEEP_INTR, "group death returned the control");
}

void test_rendez_latch_wake_skips_stop_park(void) {
    skip_stop_park_run(skip_walk_latch, "premise: the post armed the terminate latch");
}

// A second stop changes nothing a stop park waits on, so the stop cascade's
// sleeper walk passes it over too.
void test_rendez_stop_wake_skips_stop_park(void) {
    skip_stop_park_run(skip_walk_stop, "premise: the debugger's stop was delivered");
}

// ---------------------------------------------------------------------------
// rendez.exit_close_ignores_stop + rendez.exit_close_park_ends_on_death --
// DEBUG-FS-DESIGN 5g, death wins in the exit close. A dying Proc's closer reads
// no death in its sleeps (exit_close_active), and group death clears no stop,
// so the park predicate answers false in a dying group: a closer there never
// parks for a stop, and one that parked while its group lived leaves the park
// when the group dies. Record, reap, then assert, as above.
// ---------------------------------------------------------------------------

static volatile bool g_ec_done;

static int ec_cond(void *arg) {
    (void)arg;
    return __atomic_load_n(&g_ec_done, __ATOMIC_ACQUIRE);
}

// A closer: the ordinary sleep of a close hook, under exit_close_active.
static void exit_close_consumer_entry(void) {
    struct Thread *self = current_thread();
    self->exit_close_active = true;
    g_intr_run_cnt++;                            // -> 1: pre-sleep run
    g_intr_sleep_rc = sleep(&g_intr_rendez, ec_cond, NULL);
    self->exit_close_active = false;
    g_intr_run_cnt++;                            // -> 2: post-sleep run
    test_thread_park_terminal(&g_intr_exited);
}

// Whatever the run saw, end the closer's sleep and reap it: the close's
// condition turns true, the stop clears, and both rendez are woken.
static void exit_close_consumer_reap(int tid) {
    __atomic_store_n(&g_ec_done, true, __ATOMIC_RELEASE);
    __atomic_store_n(&g_intr_proc->job_stop_req, 0, __ATOMIC_RELEASE);
    test_thread_wake(g_intr_proc, tid, true);
    (void)wakeup(&g_intr_rendez);
    TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 2u);
    test_thread_join_last(g_intr_proc, &g_intr_exited);
    test_proc_free_drained(g_intr_proc);
    g_intr_proc = NULL;
}

static void exit_close_setup(void) {
    g_intr_run_cnt  = 0;
    g_intr_sleep_rc = 0x7fffffff;
    g_intr_exited   = false;
    g_intr_unhooked = false;
    g_ec_done       = false;
    rendez_init(&g_intr_rendez);
}

// A closer in a dying group, with a job stop pending, sleeps in its close: the
// stop does not park it, and the close's own wake returns it.
void test_rendez_exit_close_ignores_stop(void) {
    exit_close_setup();
    g_intr_proc = proc_alloc();
    TEST_ASSERT(g_intr_proc != NULL, "proc_alloc failed");
    __atomic_store_n(&g_intr_proc->job_stop_req, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_intr_proc->group_exit_msg, "killed", __ATOMIC_RELEASE);
    struct Thread *consumer = thread_create(g_intr_proc, exit_close_consumer_entry);
    TEST_ASSERT(consumer != NULL, "thread_create(consumer) failed");
    int ctid = consumer->tid;
    ready(consumer);
    TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 1u &&
                          (intr_consumer_parked_on(ctid, &g_intr_rendez) ||
                           intr_consumer_stop_parked(ctid)));
    bool in_close = g_intr_run_cnt == 1u && intr_consumer_parked_on(ctid, &g_intr_rendez);
    bool parked   = intr_consumer_stop_parked(ctid);

    u32 run_woken = 0;
    int rc_woken  = 0x7fffffff;
    if (in_close) {
        __atomic_store_n(&g_ec_done, true, __ATOMIC_RELEASE);
        (void)wakeup(&g_intr_rendez);
        TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 2u);
        run_woken = g_intr_run_cnt;
        rc_woken  = g_intr_sleep_rc;
    }

    exit_close_consumer_reap(ctid);

    TEST_ASSERT(in_close || parked, "premise: the closer ran and slept");
    TEST_ASSERT(!parked, "the stop did not park the dying Proc's closer");
    TEST_EXPECT_EQ(run_woken, 2u, "the close's wake returned the closer");
    TEST_EXPECT_EQ(rc_woken, SLEEP_OK, "it returned SLEEP_OK: the close goes on");
}

// A closer whose group still lives honours a stop: it parks. The group then
// dies, and the death cascade's wake ends the park -- the closer sleeps on in
// its close, and the close's own wake returns it.
void test_rendez_exit_close_park_ends_on_death(void) {
    exit_close_setup();
    g_intr_proc = proc_alloc();
    TEST_ASSERT(g_intr_proc != NULL, "proc_alloc failed");
    __atomic_store_n(&g_intr_proc->job_stop_req, 1, __ATOMIC_RELEASE);
    struct Thread *consumer = thread_create(g_intr_proc, exit_close_consumer_entry);
    TEST_ASSERT(consumer != NULL, "thread_create(consumer) failed");
    int ctid = consumer->tid;
    ready(consumer);
    TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 1u &&
                          intr_consumer_stop_parked(ctid));
    bool parked = g_intr_run_cnt == 1u &&
                  intr_consumer_stop_parked(ctid);

    bool left = false;
    u32 run_woken = 0;
    int rc_woken  = 0x7fffffff;
    if (parked) {
        u64 since = intr_stamp(ctid);
        intr_publish_death_and_wake(ctid);
        // The woken closer runs, so its stamp moves, and sleeps again: in its
        // close, or back in the park.
        TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 2u ||
                              (intr_stamp(ctid) != since &&
                               (intr_consumer_parked_on(ctid, &g_intr_rendez) ||
                                intr_consumer_stop_parked(ctid))));
        left = g_intr_run_cnt == 1u && intr_consumer_parked_on(ctid, &g_intr_rendez);
    }
    if (left) {
        __atomic_store_n(&g_ec_done, true, __ATOMIC_RELEASE);
        (void)wakeup(&g_intr_rendez);
        TEST_YIELD_UNTIL_SOFT(g_intr_run_cnt >= 2u);
        run_woken = g_intr_run_cnt;
        rc_woken  = g_intr_sleep_rc;
    }

    exit_close_consumer_reap(ctid);

    TEST_ASSERT(parked, "premise: the live group's closer parked for the stop");
    TEST_ASSERT(left,
        "the group's death ended the closer's stop park: it sleeps on in its close");
    TEST_EXPECT_EQ(run_woken, 2u, "the close's wake returned the closer");
    TEST_EXPECT_EQ(rc_woken, SLEEP_OK, "it returned SLEEP_OK: the close goes on");
}

// ---------------------------------------------------------------------------
// rendez.reader_recv_unwinds_death{,_sleep} -- ARCH 8.8.1.1 (the seam-90
// close): the die-check reads no reader latch. A thread inside the elected 9P
// reader's recv unwinds for a death at any byte of a frame, as every sleeper
// does; the client keeps the partial frame for the next reader.
// ---------------------------------------------------------------------------
//
// The thread carries the latch state the superseded rule blocked through: in
// the reader's recv (stop_no_park) with stop_unwinds clear, which was "bytes of
// the frame consumed". reader_recv_frame no longer produces that state (it sets
// stop_unwinds for the whole recv), so these pin the scheduler half: whatever
// the latches say, a death unwinds. RED on the old rule: the tsleep leg slept
// until its deadline (TSLEEP_TIMEDOUT), the sleep leg re-slept on the death's
// wake. The client half -- a real reader mid-frame, killed and stopped -- is
// 9p_srvconn_transport.reader_unwinds_mid_frame_*.

static volatile int  g_rf_run_cnt;
static volatile int  g_rf_sleep_rc;
static volatile int  g_rf_cond;
static volatile bool g_rf_exited;
static volatile bool g_rf_unhooked;   // its own backref was clear after the sleep
static struct Rendez g_rf_rendez;
static struct Proc  *g_rf_proc;

static int rf_cond(void *arg) { (void)arg; return g_rf_cond; }

static void rf_reader_latches(bool on) {
    struct Thread *self = current_thread();
    self->stop_no_park = on;
    self->stop_unwinds = false;
}

// tsleep: the death is published before the reader sleeps, so the
// register-then-observe die-check is the one that must fire.
static void rf_tsleep_entry(void) {
    rf_reader_latches(true);
    g_rf_run_cnt++;                              // -> 1: pre-tsleep
    g_rf_sleep_rc = tsleep(&g_rf_rendez, rf_cond, NULL,
                           timer_now_ns() + 10ull * 1000000ull);   // +10 ms
    g_rf_unhooked = current_thread()->rendez_blocked_on == NULL;
    rf_reader_latches(false);
    g_rf_run_cnt++;                              // -> 2: post-tsleep
    test_thread_park_terminal(&g_rf_exited);
}

void test_rendez_reader_recv_unwinds_death(void) {
    g_rf_run_cnt  = 0;
    g_rf_sleep_rc = 0x7fffffff;
    g_rf_cond     = 0;
    g_rf_exited   = false;
    g_rf_unhooked = false;
    rendez_init(&g_rf_rendez);

    g_rf_proc = proc_alloc();
    TEST_ASSERT(g_rf_proc != NULL, "proc_alloc failed");
    __atomic_store_n(&g_rf_proc->group_exit_msg, "killed", __ATOMIC_RELEASE);

    struct Thread *reader = thread_create(g_rf_proc, rf_tsleep_entry);
    TEST_ASSERT(reader != NULL, "thread_create(reader) failed");
    ready(reader);
    // The deadline bounds the old rule's block-through, so this wait ends
    // either way; the verdict is which return it saw.
    TEST_YIELD_UNTIL_SOFT(g_rf_run_cnt >= 2);
    bool joinable  = g_rf_run_cnt >= 2;
    int  rc        = g_rf_sleep_rc;
    bool backref   = g_rf_unhooked;
    bool no_waiter = g_rf_rendez.waiter == NULL;
    if (joinable) {
        test_thread_join_last(g_rf_proc, &g_rf_exited);
        test_proc_free_drained(g_rf_proc);
        g_rf_proc = NULL;
    }

    TEST_ASSERT(joinable, "the reader returned and was joined");
    TEST_EXPECT_EQ(rc, TSLEEP_INTR,
        "a dying reader with the old mid-frame latches unwinds at the "
        "register-then-observe check (TSLEEP_INTR), not at its deadline");
    TEST_ASSERT(backref, "the reader cleared its backref");
    TEST_ASSERT(no_waiter, "the rendez holds no waiter after the unwind");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// sleep: the reader sleeps first, then the death is published and its wake
// delivered with the cond still false, so the prompt-path die-check is the one
// that must fire. The production recv reaches sleep() when the transport has
// no deadline (the steady state).
static void rf_sleep_entry(void) {
    rf_reader_latches(true);
    g_rf_run_cnt++;                              // -> 1: pre-sleep
    g_rf_sleep_rc = sleep(&g_rf_rendez, rf_cond, NULL);
    rf_reader_latches(false);
    g_rf_run_cnt++;                              // -> 2: post-sleep
    test_thread_park_terminal(&g_rf_exited);
}

void test_rendez_reader_recv_unwinds_death_sleep(void) {
    g_rf_run_cnt  = 0;
    g_rf_sleep_rc = 0x7fffffff;
    g_rf_cond     = 0;
    g_rf_exited   = false;
    g_rf_unhooked = false;
    rendez_init(&g_rf_rendez);

    g_rf_proc = proc_alloc();
    TEST_ASSERT(g_rf_proc != NULL, "proc_alloc failed");
    struct Thread *reader = thread_create(g_rf_proc, rf_sleep_entry);
    TEST_ASSERT(reader != NULL, "thread_create(reader) failed");
    int rtid = reader->tid;
    ready(reader);
    // reader is compared as a value only, while it sleeps (it cannot be freed).
    TEST_YIELD_UNTIL_SOFT(g_rf_run_cnt >= 1 && test_thread_sleeping(g_rf_proc, rtid));
    bool slept = g_rf_run_cnt == 1u && test_thread_sleeping(g_rf_proc, rtid) &&
                 g_rf_rendez.waiter == reader;

    // The death, as the group-termination cascade delivers it to a sleeper.
    __atomic_store_n(&g_rf_proc->group_exit_msg, "killed", __ATOMIC_RELEASE);
    int woke = wakeup(&g_rf_rendez);
    TEST_YIELD_UNTIL_SOFT(g_rf_run_cnt >= 2);
    bool unwound = g_rf_run_cnt >= 2;
    int  rc      = g_rf_sleep_rc;
    // The old rule re-slept here; its cond releases it, so a RED run still
    // joins its thread.
    if (!unwound) {
        g_rf_cond = 1;
        (void)wakeup(&g_rf_rendez);
        TEST_YIELD_UNTIL_SOFT(g_rf_run_cnt >= 2);
    }
    bool joinable = g_rf_run_cnt >= 2;
    if (joinable) {
        test_thread_join_last(g_rf_proc, &g_rf_exited);
        test_proc_free_drained(g_rf_proc);
        g_rf_proc = NULL;
    }

    TEST_ASSERT(slept, "premise: the reader slept with the old mid-frame latches");
    TEST_EXPECT_EQ(woke, 1, "the death's wake reached exactly one waiter");
    TEST_ASSERT(unwound, "the death's wake unwound the reader at once");
    TEST_EXPECT_EQ(rc, SLEEP_INTR, "it returned SLEEP_INTR (the prompt-path die-check)");
    TEST_ASSERT(joinable, "the reader returned and was joined");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// ---------------------------------------------------------------------------
// rendez.caught_wake_* -- item 11 (ARCH 8.8.3): every post that CAUGHT-arms a
// Proc wakes its thread already asleep in an interruptible wait. The sleeper is
// a Linux-phenotype thread in a signal(7)-listed wait (note_interruptible),
// parked BEFORE the post, so its register-then-observe has already run and only
// the post's own wake can reach it. Each path is driven through its production
// entry, with a control one sigtab row away: the same post with nothing caught
// must leave the sleeper asleep. A leg releases and joins its sleeper before
// the test asserts anything, so a RED run leaks no parked thread.
// ---------------------------------------------------------------------------

static volatile u32  g_cw_run;
static volatile int  g_cw_rc;
static volatile bool g_cw_release;
static volatile bool g_cw_exited;
static struct Rendez g_cw_rendez;

static int cw_cond(void *arg) { (void)arg; return g_cw_release ? 1 : 0; }

static void cw_sleeper_entry(void) {
    current_thread()->note_interruptible = true;   // a wait on signal(7)'s list
    g_cw_run++;                                    // -> 1: about to sleep
    g_cw_rc = sleep_noteintr(&g_cw_rendez, cw_cond, NULL);
    g_cw_run++;                                    // -> 2: the sleep returned
    test_thread_park_terminal(&g_cw_exited);
}

struct cw_leg { bool parked; bool woke; bool joined; int rc; };

static struct cw_leg cw_run_leg(struct Proc *p, void (*post)(void *), void *arg) {
    struct cw_leg r = { false, false, false, 0x7fffffff };
    g_cw_run = 0; g_cw_rc = 0x7fffffff; g_cw_release = false; g_cw_exited = false;
    rendez_init(&g_cw_rendez);
    struct Thread *t = thread_create(p, cw_sleeper_entry);
    if (!t) return r;
    int tid = t->tid;
    ready(t);
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (!(g_cw_run >= 1u && test_thread_sleeping(p, tid)) && test_limit_left(&dl))
        sched();
    r.parked = g_cw_run == 1u && test_thread_sleeping(p, tid);
    if (r.parked) {
        post(arg);
        r.woke = !test_thread_sleeping(p, tid);   // the post's own wake readied it
    }
    // A sleeper the post did not wake is released through its cond, which it
    // reads before the caught arm -- so a released sleep ends SLEEP_OK and only
    // the note's wake can produce SLEEP_NOTEINTR.
    if (!r.woke) { g_cw_release = true; (void)wakeup(&g_cw_rendez); }
    dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (g_cw_run < 2u && test_limit_left(&dl)) sched();
    if (g_cw_run < 2u) return r;   // wedged: never free a thread that is still asleep
    r.rc = g_cw_rc;
    test_thread_join_last(p, &g_cw_exited);
    r.joined = test_proc_threads_freed(p);
    return r;
}

static const struct viv_ksigaction g_cw_hand = { .handler = 0x4000u, .flags = 0,
                                                 .restorer = 0, .mask = 0 };
static const struct viv_ksigaction g_cw_ign  = { .handler = VIV_SIG_IGN, .flags = 0,
                                                 .restorer = 0, .mask = 0 };

// A Linux-phenotype Proc with an all-SIG_DFL sigtab of its own (proc_free
// frees it).
static struct Proc *cw_linux_proc(void) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    p->sigtab = (struct viv_sigtab *)kzalloc(sizeof(struct viv_sigtab), 0);
    if (!p->sigtab) { test_proc_free_drained(p); return NULL; }
    p->state     = PROC_STATE_ALIVE;
    p->phenotype = PHENO_LINUX;
    return p;
}

static void cw_post_child_exit(void *arg) {
    irq_state_t s = proc_table_lock_acquire();
    proc_exit_notify_parent_locked((struct Proc *)arg);
    proc_table_lock_release(s);
}
static void cw_post_susp(void *arg) { (void)proc_job_stop_pgrp(((struct Proc *)arg)->pgid); }
static void cw_post_cont(void *arg) { (void)proc_job_cont_pgrp(((struct Proc *)arg)->pgid); }
static void cw_post_orphan(void *arg) { proc_test_orphan_rule((struct Proc *)arg); }

// A child's exit posts child_exit to its parent (proc_exit_notify_parent_locked,
// the exit path's own code). A SIGCHLD handler must interrupt the parent's
// blocked slow call -- viv-pheno-probe L305 end to end.
void test_rendez_caught_wake_child_exit(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *par = cw_linux_proc();
    TEST_ASSERT(par != NULL, "parent alloc");
    struct Proc *kid = proc_alloc();
    TEST_ASSERT(kid != NULL, "child alloc");
    kid->parent = par;   // the notify reads only parent, pid and exit_status

    struct cw_leg ctl = cw_run_leg(par, cw_post_child_exit, kid);   // SIGCHLD SIG_DFL
    bool set = viv_sigtab_set(par->sigtab, VIV_SIGNOTE_CHILD_EXIT, &g_cw_hand);
    struct cw_leg leg = { false, false, false, 0 };
    if (set) leg = cw_run_leg(par, cw_post_child_exit, kid);

    kid->parent = NULL;
    test_proc_free_drained(kid);
    test_proc_free_drained(par);

    TEST_ASSERT(ctl.parked && ctl.joined, "control: the sleeper parked and was released");
    TEST_ASSERT(!ctl.woke, "control: an UNCAUGHT child_exit leaves the sleeper asleep");
    TEST_EXPECT_EQ(ctl.rc, SLEEP_OK, "control: released through its cond");
    TEST_ASSERT(set, "the SIGCHLD handler row was written");
    TEST_ASSERT(leg.parked && leg.joined, "the sleeper parked and returned");
    TEST_ASSERT(leg.woke,
        "a CAUGHT child_exit wakes the parent's thread blocked in an interruptible "
        "wait (ARCH 8.8.3) -- not left for an unrelated wake");
    TEST_EXPECT_EQ(leg.rc, SLEEP_NOTEINTR, "the wait unwinds for the handler");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// rendez.reader_recv_unwinds_caught_note -- ARCH 8.8.1.1 + 8.8.3: a caught note
// unwinds a thread in the 9P reader's recv at any byte of a frame, as it does
// any interruptible sleeper, and latches note_unwound so the client hands the
// reader role off. The reader leg carries the latches the superseded rule
// blocked through (stop_no_park set, stop_unwinds clear); the control is one
// latch away, an ordinary sleeper, which unwinds without the latch. Each leg
// has its own Proc: a caught note stays pending until an EL0 tail no kernel
// thread reaches, and it would unwind the next leg's sleeper before its post.
// RED on the old rule: the reader leg re-slept on the note's wake.
static volatile u32  g_rcn_run;
static volatile int  g_rcn_rc;
static volatile bool g_rcn_release;
static volatile bool g_rcn_exited;
static volatile bool g_rcn_reader;
static volatile bool g_rcn_latched;
static struct Rendez g_rcn_rendez;

static int rcn_cond(void *arg) { (void)arg; return g_rcn_release ? 1 : 0; }

static void rcn_sleeper_entry(void) {
    struct Thread *self = current_thread();
    self->note_interruptible = true;
    self->stop_no_park = g_rcn_reader;
    self->stop_unwinds = false;
    self->note_unwound = false;
    g_rcn_run++;                                   // -> 1: about to sleep
    g_rcn_rc = sleep_noteintr(&g_rcn_rendez, rcn_cond, NULL);
    g_rcn_latched = self->note_unwound;
    self->stop_no_park = false;
    self->note_unwound = false;
    g_rcn_run++;                                   // -> 2: the sleep returned
    test_thread_park_terminal(&g_rcn_exited);
}

struct rcn_leg { bool parked; bool unwound; bool joined; bool latched; int rc; };

static struct rcn_leg rcn_run_leg(bool reader) {
    struct rcn_leg r = { false, false, false, false, 0x7fffffff };
    struct Proc *par = cw_linux_proc();
    struct Proc *kid = par ? proc_alloc() : NULL;
    if (!kid) {
        if (par) { test_proc_free_drained(par); }
        return r;
    }
    kid->parent = par;
    g_rcn_run = 0; g_rcn_rc = 0x7fffffff; g_rcn_release = false;
    g_rcn_exited = false; g_rcn_reader = reader; g_rcn_latched = false;
    rendez_init(&g_rcn_rendez);
    struct Thread *t = viv_sigtab_set(par->sigtab, VIV_SIGNOTE_CHILD_EXIT, &g_cw_hand)
                           ? thread_create(par, rcn_sleeper_entry) : NULL;
    if (t) {
        int tid = t->tid;
        ready(t);
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (!(g_rcn_run >= 1u && test_thread_sleeping(par, tid)) && test_limit_left(&dl))
            sched();
        r.parked = g_rcn_run == 1u && test_thread_sleeping(par, tid);
        if (r.parked) {
            cw_post_child_exit(kid);
            dl = test_limit(TEST_YIELD_BUDGET_NS);
            while (g_rcn_run < 2u && test_limit_left(&dl)) sched();
        }
        r.unwound = g_rcn_run >= 2u;
        // A sleeper the note did not unwind is released through its cond, which
        // it reads before the caught arm, so a released sleep ends SLEEP_OK.
        if (!r.unwound) {
            g_rcn_release = true;
            (void)wakeup(&g_rcn_rendez);
            dl = test_limit(TEST_YIELD_BUDGET_NS);
            while (g_rcn_run < 2u && test_limit_left(&dl)) sched();
        }
        if (g_rcn_run >= 2u) {
            r.rc      = g_rcn_rc;
            r.latched = g_rcn_latched;
            test_thread_join_last(par, &g_rcn_exited);
            r.joined = test_proc_threads_freed(par);
        }
    }
    kid->parent = NULL;
    test_proc_free_drained(kid);
    // Never free a Proc whose thread is still asleep (a wedged leg).
    if (!t || r.joined) { test_proc_free_drained(par); }
    return r;
}

void test_rendez_reader_recv_unwinds_caught_note(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct rcn_leg ctl = rcn_run_leg(false);
    struct rcn_leg leg = rcn_run_leg(true);

    TEST_ASSERT(ctl.parked && ctl.joined, "control: the sleeper parked and returned");
    TEST_ASSERT(ctl.unwound, "control: the caught note unwound an ordinary sleeper");
    TEST_EXPECT_EQ(ctl.rc, SLEEP_NOTEINTR, "control: SLEEP_NOTEINTR");
    TEST_ASSERT(!ctl.latched, "control: no reader, so no note_unwound latch");
    TEST_ASSERT(leg.parked && leg.joined, "the reader parked and returned");
    TEST_ASSERT(leg.unwound,
        "a caught note unwinds the reader with the old mid-frame latches (ARCH "
        "8.8.1.1) -- it does not re-sleep until the frame ends");
    TEST_EXPECT_EQ(leg.rc, SLEEP_NOTEINTR, "the reader's sleep returned SLEEP_NOTEINTR");
    TEST_ASSERT(leg.latched, "the reader latched note_unwound for the role handoff");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// ^Z's fan (proc_job_stop_pgrp) posts tty:susp to a member that catches it
// instead of stopping it; the handler must run now.
void test_rendez_caught_wake_tty_susp(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *m = cw_linux_proc();
    TEST_ASSERT(m != NULL, "member alloc");
    m->sid  = 0x5F31u;   // a fabricated session no table Proc shares
    m->pgid = (u32)m->pid;
    proc_test_link(m);

    // The control IGNORES SIGTSTP rather than defaulting it: at SIG_DFL the fan
    // STOPS the Proc -- another path -- while an ignored susp takes the same
    // posting branch as a caught one and arms nothing.
    bool ign = viv_sigtab_set(m->sigtab, VIV_SIGNOTE_TTY_SUSP, &g_cw_ign);
    struct cw_leg ctl = { false, false, false, 0 };
    if (ign) ctl = cw_run_leg(m, cw_post_susp, m);
    bool set = viv_sigtab_set(m->sigtab, VIV_SIGNOTE_TTY_SUSP, &g_cw_hand);
    struct cw_leg leg = { false, false, false, 0 };
    if (set) leg = cw_run_leg(m, cw_post_susp, m);
    u32 stopped = __atomic_load_n(&m->job_stop_req, __ATOMIC_ACQUIRE);

    proc_test_unlink(m);
    test_proc_free_drained(m);

    TEST_ASSERT(ign && set, "the SIGTSTP rows were written");
    TEST_ASSERT(ctl.parked && ctl.joined, "control: the sleeper parked and was released");
    TEST_ASSERT(!ctl.woke, "control: an IGNORED tty:susp leaves the sleeper asleep");
    TEST_ASSERT(leg.parked && leg.joined, "the sleeper parked and returned");
    TEST_ASSERT(leg.woke, "a CAUGHT tty:susp wakes the member's interruptible sleeper");
    TEST_EXPECT_EQ(leg.rc, SLEEP_NOTEINTR, "the wait unwinds for the handler");
    TEST_EXPECT_EQ(stopped, 0u, "a caught susp posts; it does not stop");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// The tty:cont fan (proc_job_cont_pgrp) to a member with a SIGCONT handler.
void test_rendez_caught_wake_tty_cont(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *m = cw_linux_proc();
    TEST_ASSERT(m != NULL, "member alloc");
    m->sid  = 0x5F32u;
    m->pgid = (u32)m->pid;
    proc_test_link(m);

    struct cw_leg ctl = cw_run_leg(m, cw_post_cont, m);   // SIGCONT SIG_DFL
    bool set = viv_sigtab_set(m->sigtab, VIV_SIGNOTE_TTY_CONT, &g_cw_hand);
    struct cw_leg leg = { false, false, false, 0 };
    if (set) leg = cw_run_leg(m, cw_post_cont, m);

    proc_test_unlink(m);
    test_proc_free_drained(m);

    TEST_ASSERT(ctl.parked && ctl.joined, "control: the sleeper parked and was released");
    TEST_ASSERT(!ctl.woke, "control: an UNCAUGHT tty:cont leaves the sleeper asleep");
    TEST_ASSERT(set, "the SIGCONT handler row was written");
    TEST_ASSERT(leg.parked && leg.joined, "the sleeper parked and returned");
    TEST_ASSERT(leg.woke, "a CAUGHT tty:cont wakes the member's interruptible sleeper");
    TEST_EXPECT_EQ(leg.rc, SLEEP_NOTEINTR, "the wait unwinds for the handler");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// The orphaned-pgrp rule: an exit that orphans a group holding a stopped member
// posts tty:hup THEN tty:cont to every member (POSIX). A member that ignores
// SIGHUP but catches SIGCONT is the case a wake between the two posts misses.
// The stopped member is a SECOND, threadless Proc: a sleeper whose own Proc is
// stopped parks in the stop park instead of the wait under test, and the
// resume would wake it whether or not the note did.
void test_rendez_caught_wake_orphan_hup_cont(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *dying = proc_alloc();
    TEST_ASSERT(dying != NULL, "anchor alloc");
    dying->state = PROC_STATE_ALIVE;
    dying->sid   = 0x5F33u;
    dying->pgid  = (u32)dying->pid;
    proc_test_link(dying);
    struct Proc *m = cw_linux_proc();
    TEST_ASSERT(m != NULL, "member alloc");
    m->sid  = dying->sid;          // same session, its own group: dying anchors it
    m->pgid = (u32)m->pid;
    proc_test_link_child(dying, m);
    struct Proc *stopped = proc_alloc();
    TEST_ASSERT(stopped != NULL, "stopped member alloc");
    stopped->state = PROC_STATE_ALIVE;
    stopped->sid   = m->sid;
    stopped->pgid  = m->pgid;
    proc_test_link_child(dying, stopped);

    bool ign = viv_sigtab_set(m->sigtab, VIV_SIGNOTE_TTY_HUP, &g_cw_ign);
    __atomic_store_n(&stopped->job_stop_req, 1u, __ATOMIC_RELEASE);
    struct cw_leg ctl = { false, false, false, 0 };
    if (ign) ctl = cw_run_leg(m, cw_post_orphan, dying);         // SIGCONT SIG_DFL
    u32 still_ctl = __atomic_load_n(&stopped->job_stop_req, __ATOMIC_ACQUIRE);
    bool set = viv_sigtab_set(m->sigtab, VIV_SIGNOTE_TTY_CONT, &g_cw_hand);
    __atomic_store_n(&stopped->job_stop_req, 1u, __ATOMIC_RELEASE);
    struct cw_leg leg = { false, false, false, 0 };
    if (set) leg = cw_run_leg(m, cw_post_orphan, dying);
    u32 still_leg = __atomic_load_n(&stopped->job_stop_req, __ATOMIC_ACQUIRE);

    proc_test_unlink(stopped);
    test_proc_free_drained(stopped);
    proc_test_unlink(m);
    test_proc_free_drained(m);
    proc_test_unlink(dying);
    test_proc_free_drained(dying);

    TEST_ASSERT(ign && set, "the SIGHUP/SIGCONT rows were written");
    TEST_ASSERT(ctl.parked && ctl.joined, "control: the sleeper parked and was released");
    TEST_EXPECT_EQ(still_ctl, 0u, "control: the rule DID fan out (the stopped member resumed)");
    TEST_ASSERT(!ctl.woke, "control: an ignored hup + an uncaught cont leave it asleep");
    TEST_ASSERT(leg.parked && leg.joined, "the sleeper parked and returned");
    TEST_EXPECT_EQ(still_leg, 0u, "the rule fanned out");
    TEST_ASSERT(leg.woke, "a caught tty:cont after an ignored tty:hup wakes the sleeper");
    TEST_EXPECT_EQ(leg.rc, SLEEP_NOTEINTR, "the wait unwinds for the handler");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// rendez.each_post_wakes -- every way to post a note calls both wakes itself, the one for a
// death and the one for a handler, after notes_post has returned: a poster without one of
// them leaves a blocked thread asleep with its note queued. Each poster has three legs, a
// row of the table apart: the note ignored (the sleeper stays), its default (the wait ends
// for the death) and a handler (it ends for the note).
struct cw_fam {
    struct Proc *par, *m, *stopped;   // the orphan rule fans to a group with a stopped member
    struct Note  note;
    int          direct;
};
static struct Thread g_cw_taker;      // never runs: the thread that took a note and gives it back

static void cw_by_group(void *a) {
    (void)notes_post_pgrp(((struct cw_fam *)a)->m->pgid, NOTE_NAME_INTERRUPT, 0u);
}
static void cw_by_pid(void *a) {
    (void)notes_post_pid(((struct cw_fam *)a)->m->pid, NOTE_NAME_INTERRUPT, 0u);
}
static void cw_by_console(void *a) {
    proc_set_console_owner(((struct cw_fam *)a)->m);
    proc_console_post_interrupt();
    proc_set_console_owner(NULL);
}
static void cw_by_parent(void *a) {
    struct cw_fam *f = a;
    (void)sys_postnote_cross_for_test(f->par, f->m->pid, NOTE_NAME_INTERRUPT);
}
static void cw_by_itself(void *a) {
    (void)sys_postnote_self_for_test(((struct cw_fam *)a)->m, NOTE_NAME_INTERRUPT);
}
static void cw_by_orphan(void *a) { proc_test_orphan_rule(((struct cw_fam *)a)->par); }
static void cw_by_untake(void *a) {
    struct cw_fam *f = a;
    notes_wait_untake(&g_cw_taker, f->direct, &f->note);
}

// Taken before the sleeper starts, or the note itself would keep it from sleeping.
static bool cw_takes_one(struct cw_fam *f) {
    u8 *raw = (u8 *)&g_cw_taker;
    for (u32 i = 0; i < sizeof(g_cw_taker); i++) raw[i] = 0;
    g_cw_taker.magic = THREAD_MAGIC;
    g_cw_taker.proc  = f->m;
    return notes_post(f->m, NOTE_NAME_INTERRUPT, 0u, NULL, true) == 0 &&
           notes_wait_take(&g_cw_taker, 1ull << NOTE_BIT_INTERRUPT, 0, &f->note, &f->direct) == 0;
}

static struct Proc *cw_member(struct Proc *par, u32 pgid) {
    struct Proc *p = cw_linux_proc();
    if (!p) return NULL;
    p->sid  = 0x5F35u;
    p->pgid = pgid ? pgid : (u32)p->pid;
    if (par) proc_test_link_child(par, p); else proc_test_link(p);
    return p;
}

static struct cw_leg cw_post_leg(void (*post)(void *), const struct viv_ksigaction *act) {
    struct cw_leg r = { false, false, false, 0x7fffffff };
    struct cw_fam f = { .direct = -1 };
    f.par     = cw_member(NULL, 0);
    f.m       = f.par ? cw_member(f.par, 0) : NULL;
    f.stopped = f.m ? cw_member(f.par, f.m->pgid) : NULL;
    if (f.stopped) __atomic_store_n(&f.stopped->job_stop_req, 1u, __ATOMIC_RELEASE);
    if (f.stopped &&
        (!act || (viv_sigtab_set(f.m->sigtab, VIV_SIGNOTE_INTERRUPT, act) &&
                  viv_sigtab_set(f.m->sigtab, VIV_SIGNOTE_TTY_HUP, act))) &&
        (post != cw_by_untake || cw_takes_one(&f)))
        r = cw_run_leg(f.m, post, &f);
    struct Proc *all[3] = { f.stopped, f.m, f.par };
    for (u32 i = 0; i < 3u; i++) {
        if (!all[i]) continue;
        proc_test_unlink(all[i]);
        test_proc_free_drained(all[i]);
    }
    return r;
}

void test_rendez_each_post_wakes(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    static const struct { void (*post)(void *); const char *who; } by[] = {
        { cw_by_group,   "a note to a process group" },
        { cw_by_pid,     "a note to a pid" },
        { cw_by_console, "the console's Ctrl-C" },
        { cw_by_parent,  "a parent's SYS_POSTNOTE" },
        { cw_by_itself,  "a Proc's SYS_POSTNOTE to itself" },
        { cw_by_orphan,  "the hangup of an orphaned group" },
        { cw_by_untake,  "a note that its taker gives back" },
    };
    for (u32 i = 0; i < sizeof(by) / sizeof(by[0]); i++) {
        // A note that is ignored is never queued, so nobody can take it and give it back.
        if (by[i].post != cw_by_untake) {
            struct cw_leg ctl = cw_post_leg(by[i].post, &g_cw_ign);
            TEST_ASSERT(ctl.parked && ctl.joined && !ctl.woke && ctl.rc == SLEEP_OK, by[i].who);
        }
        struct cw_leg dies = cw_post_leg(by[i].post, NULL);
        struct cw_leg runs = cw_post_leg(by[i].post, &g_cw_hand);
        TEST_ASSERT(dies.parked && dies.joined && runs.parked && runs.joined, by[i].who);
        TEST_ASSERT(dies.woke && dies.rc == SLEEP_INTR, by[i].who);
        TEST_ASSERT(runs.woke && runs.rc == SLEEP_NOTEINTR, by[i].who);
    }
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// rendez.caught_note_one_unwind -- one caught note unwinds ONE of two
// interruptible sleepers in a Proc, as Linux hands a process-directed signal to
// one thread: main, the oldest (ARCH 8.8.3, dec-2026-10-12-note-target). The
// post wakes main alone; until then it woke both and the first to claim
// unwound, so a child's SIGCHLD could interrupt a worker's ppoll (L285). The
// control is one note away: a caught note of ANOTHER family, posted once main
// has gone, unwinds the peer, so its stillness was the pick's doing and not a
// sleeper that could never unwind.
static volatile u32  g_c2_run[2];
static volatile int  g_c2_rc[2];
static volatile u32  g_c2_evals[2];   // cond reads: a woken sleeper re-reads it
static volatile bool g_c2_release[2];
static volatile bool g_c2_exited[2];
static struct Rendez g_c2_rendez[2];

static int c2_cond(void *arg) {
    u32 i = (u32)(uintptr_t)arg;
    g_c2_evals[i]++;
    return g_c2_release[i] ? 1 : 0;
}

static void c2_sleep(u32 i) {
    current_thread()->note_interruptible = true;
    g_c2_run[i]++;
    g_c2_rc[i] = sleep_noteintr(&g_c2_rendez[i], c2_cond, (void *)(uintptr_t)i);
    g_c2_run[i]++;
    test_thread_park_terminal(&g_c2_exited[i]);
}
static void c2_entry0(void) { c2_sleep(0); }
static void c2_entry1(void) { c2_sleep(1); }

static bool c2_asleep(struct Proc *p, const int tid[2], u32 i) {
    return g_c2_run[i] == 1u && test_thread_sleeping(p, tid[i]);
}
static u32 c2_unwound(void) { return (g_c2_run[0] >= 2u) + (g_c2_run[1] >= 2u); }

void test_rendez_caught_note_one_unwind(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *par = cw_linux_proc();
    TEST_ASSERT(par != NULL, "parent alloc");
    par->sid  = 0x5F34u;   // a fabricated session: the cont fan reaches only par
    par->pgid = (u32)par->pid;
    struct Proc *kid = proc_alloc();
    if (!kid) { test_proc_free_drained(par); }
    TEST_ASSERT(kid != NULL, "child alloc");
    proc_test_link(par);
    kid->parent = par;

    bool set = viv_sigtab_set(par->sigtab, VIV_SIGNOTE_CHILD_EXIT, &g_cw_hand) &&
               viv_sigtab_set(par->sigtab, VIV_SIGNOTE_TTY_CONT, &g_cw_hand);
    struct Thread *t[2] = { NULL, NULL };
    int tid[2] = { 0, 0 };
    for (u32 i = 0; i < 2u; i++) {
        g_c2_run[i] = 0; g_c2_rc[i] = 0x7fffffff; g_c2_evals[i] = 0;
        g_c2_release[i] = false; g_c2_exited[i] = false;
        rendez_init(&g_c2_rendez[i]);
    }
    if (set) {
        t[0] = thread_create(par, c2_entry0);
        t[1] = t[0] ? thread_create(par, c2_entry1) : NULL;
        if (t[0] && !t[1]) { thread_free(t[0]); t[0] = NULL; }   // never readied
        if (t[1]) { tid[0] = t[0]->tid; tid[1] = t[1]->tid; }
    }

    bool parked = false;
    if (t[0] && t[1]) {
        ready(t[0]);
        ready(t[1]);
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (!(parked = c2_asleep(par, tid, 0) && c2_asleep(par, tid, 1)) && test_limit_left(&dl))
            sched();
    }

    // ONE caught child_exit. The walk's wake is synchronous, so the states right
    // after the post say whom it woke; then settle until main has returned.
    u32  unwound    = 0;
    bool main_woke  = false, peer_woke = false, peer_still = false;
    if (parked) {
        u32 ev1 = g_c2_evals[1];
        cw_post_child_exit(kid);
        main_woke = !test_thread_sleeping(par, tid[0]);
        peer_woke = !test_thread_sleeping(par, tid[1]);
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (g_c2_run[0] < 2u && test_limit_left(&dl)) sched();
        unwound    = c2_unwound();
        peer_still = c2_asleep(par, tid, 1) && g_c2_evals[1] == ev1;
    }
    int rc_first = g_c2_rc[0];

    // The control: a caught tty:cont -- another family -- reaches the peer.
    u32 unwound_at_cont = c2_unwound();
    if (parked && unwound == 1u && peer_still) {
        (void)proc_job_cont_pgrp(par->pgid);
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (g_c2_run[1] < 2u && test_limit_left(&dl)) sched();
    }
    int rc_second = g_c2_rc[1];

    // Release whatever is still asleep, and never free a thread that stayed so.
    bool made   = t[0] && t[1];
    bool joined = made;
    for (u32 i = 0; made && i < 2u; i++) {
        if (g_c2_run[i] < 2u) { g_c2_release[i] = true; (void)wakeup(&g_c2_rendez[i]); }
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (g_c2_run[i] < 2u && test_limit_left(&dl)) sched();
        if (g_c2_run[i] < 2u) { joined = false; continue; }
        test_thread_join_reaped(par, tid[i], &g_c2_exited[i]);
        if (test_proc_holds_tid(par, tid[i])) joined = false;
    }
    kid->parent = NULL;
    test_proc_free_drained(kid);
    TEST_ASSERT(!made || joined, "both sleepers returned and were joined");
    proc_test_unlink(par);
    test_proc_free_drained(par);

    TEST_ASSERT(set, "the SIGCHLD and SIGCONT handler rows were written");
    TEST_ASSERT(made, "both sleepers created");
    TEST_ASSERT(parked, "both sleepers parked in an interruptible wait");
    TEST_ASSERT(main_woke, "the post woke main, the oldest thread");
    TEST_ASSERT(!peer_woke, "the post did not wake the peer (L285)");
    TEST_EXPECT_EQ(unwound, 1u,
        "ONE caught child_exit unwinds exactly ONE of two interruptible sleepers "
        "(ARCH 8.8.3: one note, one unwind)");
    TEST_EXPECT_EQ(rc_first, SLEEP_NOTEINTR, "main unwinds for the handler");
    TEST_ASSERT(peer_still, "the peer slept on and never re-read its cond");
    TEST_EXPECT_EQ(unwound_at_cont, 1u, "the peer was still asleep when the next note came");
    TEST_EXPECT_EQ(rc_second, SLEEP_NOTEINTR,
        "control: a caught note of ANOTHER family unwinds the peer");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// ---------------------------------------------------------------------------
// The claim ends at the claimant's EL0-return tail (VIV-EINTR round-2 F1).
// ---------------------------------------------------------------------------

// The EL0-return tail of the call that just returned, run on this kernel
// thread. The sp passes the tail's own checks but sits below a Linux signal
// frame, so a handler is refused before any store and its note stays queued.
static void c3_tail(void) {
    struct exception_context ctx;
    for (size_t k = 0; k < sizeof(ctx); k++) ((u8 *)&ctx)[k] = 0;
    ctx.sp = NOTE_NAME_MAX;
    irq_state_t s = spin_lock_irqsave(NULL);   // the tail runs masked (#713)
    notes_deliver_at_el0_return(&ctx);
    spin_unlock_irqrestore(NULL, s);
}

// rendez.caught_note_tail_discards_and_releases -- the reviewer's chain. A child
// exits under a SIG_DFL SIGCHLD and a resize posts tty:winch under a SIG_DFL
// SIGWINCH (both queued, neither armed), then a caught interrupt lands behind
// them. The sleeper claims the interrupt and unwinds. Its tail must loop past
// BOTH ignored notes to the caught one, as Linux's get_signal does; that note
// cannot be delivered here, and the tail's end must release the claim -- or the
// retried wait refuses the note it claimed and parks, and Ctrl-C is dead.
static volatile u32  g_c3_run;
static volatile int  g_c3_rc1, g_c3_rc2;
static volatile u32  g_c3_left;      // queued notes after the tail
static volatile bool g_c3_release;
static volatile bool g_c3_exited;
static struct Rendez g_c3_rendez;

static int c3_cond(void *arg) { (void)arg; return g_c3_release ? 1 : 0; }

static void c3_entry(void) {
    struct Thread *t = current_thread();
    t->note_interruptible = true;                    // a recv: on signal(7)'s list
    g_c3_run++;                                      // -> 1: the first wait
    g_c3_rc1 = sleep_noteintr(&g_c3_rendez, c3_cond, NULL);
    t->note_interruptible = false;                   // syscall_dispatch's exit
    c3_tail();
    spin_lock(&t->proc->notes->lock);
    g_c3_left = t->proc->notes->count;
    spin_unlock(&t->proc->notes->lock);
    t->note_interruptible = true;
    g_c3_run++;                                      // -> 2: the retry
    g_c3_rc2 = sleep_noteintr(&g_c3_rendez, c3_cond, NULL);
    t->note_interruptible = false;
    g_c3_run++;                                      // -> 3
    test_thread_park_terminal(&g_c3_exited);
}

void test_rendez_caught_note_tail_discards_and_releases(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *par = cw_linux_proc();
    TEST_ASSERT(par != NULL, "parent alloc");
    bool set = viv_sigtab_set(par->sigtab, VIV_SIGNOTE_INTERRUPT, &g_cw_hand);
    g_c3_run = 0; g_c3_rc1 = g_c3_rc2 = 0x7fffffff; g_c3_left = 0xffffffffu;
    g_c3_release = false; g_c3_exited = false;
    rendez_init(&g_c3_rendez);
    struct Thread *t = set ? thread_create(par, c3_entry) : NULL;

    bool parked = false;
    if (t) {
        int tid = t->tid;
        ready(t);
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (!(parked = g_c3_run == 1u && test_thread_sleeping(par, tid)) &&
               test_limit_left(&dl))
            sched();
    }
    bool posted = false;
    if (parked) {
        irq_state_t s = proc_table_lock_acquire();
        int p1 = notes_post(par, NOTE_NAME_CHILD_EXIT, 0u, NULL, true);
        int p2 = notes_post(par, NOTE_NAME_TTY_WINCH, 0u, NULL, true);
        int p3 = notes_post(par, NOTE_NAME_INTERRUPT, 0u, NULL, true);
        proc_caught_note_wake(par);
        proc_table_lock_release(s);
        posted = p1 == 0 && p2 == 0 && p3 == 0;
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (g_c3_run < 3u && test_limit_left(&dl)) sched();
    }
    int rc1 = g_c3_rc1, rc2 = g_c3_rc2;
    u32 left = g_c3_left;

    // Release a sleeper still parked, and never free a thread that stayed so.
    bool joined = (t == NULL);
    if (t) {
        if (g_c3_run < 3u) { g_c3_release = true; (void)wakeup(&g_c3_rendez); }
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (g_c3_run < 3u && test_limit_left(&dl)) sched();
        if (g_c3_run >= 3u) {
            test_thread_join_last(par, &g_c3_exited);
            joined = test_proc_threads_freed(par);
        }
    }
    TEST_ASSERT(joined, "the sleeper returned and was joined");
    test_proc_free_drained(par);

    TEST_ASSERT(set, "the SIGINT handler row was written");
    TEST_ASSERT(parked, "the sleeper parked in an interruptible wait");
    TEST_ASSERT(posted, "child_exit, tty:winch and interrupt were posted");
    TEST_EXPECT_EQ(rc1, SLEEP_NOTEINTR, "the caught interrupt unwinds the wait");
    TEST_EXPECT_EQ(left, 1u,
        "the tail looped past BOTH ignored notes to the caught one, which stays "
        "queued (no frame can be built on a kernel thread)");
    TEST_EXPECT_EQ(rc2, SLEEP_NOTEINTR,
        "the retried wait unwinds again: the tail released the claim, so the note "
        "it could not deliver is not stranded behind it");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// ---------------------------------------------------------------------------
// The notes leg parks for a stop it applies itself (DEBUG-FS-DESIGN 4.2).
// ---------------------------------------------------------------------------

// rendez.tail_parks_for_the_stop_it_applies -- the tail stops before it
// delivers notes, so the default stop of an uncaught tty:susp, which only the
// notes leg can apply, would leave the thread running EL0 code with its stop
// set unless the leg parks for it. The tail runs on this kernel thread, masked
// as in production: it must park on its own debug_rendez and return only once
// the stop is lifted. The control is one variable away: child_exit, which
// stops nothing, returns at once and leaves the Proc unstopped.
static volatile u32  g_d_run;
static volatile bool g_d_returned;
static volatile bool g_d_exited;

static void d_entry(void) {
    struct exception_context ctx;
    for (size_t k = 0; k < sizeof(ctx); k++) ((u8 *)&ctx)[k] = 0;
    ctx.sp = NOTE_NAME_MAX;
    g_d_run++;
    irq_state_t s = spin_lock_irqsave(NULL);   // the tail runs masked (#713)
    notes_deliver_at_el0_return(&ctx);
    spin_unlock_irqrestore(NULL, s);
    g_d_returned = true;
    test_thread_park_terminal(&g_d_exited);
}

// One leg on a fresh anchored group (a leader in the same session, another
// group), so the orphan rule cannot discard the stop. Returns whether the tail
// parked on its debug_rendez before it returned; *returned_early says it came
// back before the stop was lifted, *stopped that the Proc took the stop.
static bool d_leg(const char *note, bool *returned_early, bool *stopped, bool *joined) {
    struct Proc *leader = proc_alloc();
    struct Proc *m = leader ? proc_alloc() : NULL;
    *returned_early = false; *stopped = false; *joined = false;
    if (!leader || !m) {
        if (leader) { test_proc_free_drained(leader); }
        return false;
    }
    proc_test_link(leader);
    m->sid  = (u32)leader->pid;
    m->pgid = (u32)m->pid;
    proc_test_link_child(leader, m);

    g_d_run = 0; g_d_returned = false; g_d_exited = false;
    bool posted = notes_post(m, note, 0u, NULL, true) == 0;
    struct Thread *t = posted ? thread_create(m, d_entry) : NULL;
    bool parked = false;
    if (t) {
        int tid = t->tid;
        ready(t);
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (!g_d_returned && test_limit_left(&dl)) {
            struct test_thread_view v = test_thread_view(m, tid);
            if (g_d_run == 1u && v.present && v.state == THREAD_SLEEPING &&
                v.on_debug_rendez) {
                parked = true;
                break;
            }
            sched();
        }
        *returned_early = g_d_returned;
        *stopped = __atomic_load_n(&m->job_stop_req, __ATOMIC_ACQUIRE) != 0;
        irq_state_t s = proc_table_lock_acquire();
        proc_job_cont_proc(m);
        proc_table_lock_release(s);
        dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (!g_d_returned && test_limit_left(&dl)) sched();
        if (g_d_returned) {
            test_thread_join_last(m, &g_d_exited);
            *joined = test_proc_threads_freed(m);
        }
    }
    // A thread that never came back still lives in m, and proc_free would
    // extinct the suite here, before the asserts could name the failure.
    if (t && !*joined) return parked;
    proc_test_unlink(m);
    test_proc_free_drained(m);
    proc_test_unlink(leader);
    test_proc_free_drained(leader);
    return parked;
}

void test_rendez_tail_parks_for_the_stop_it_applies(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    bool early_c, stopped_c, joined_c;
    bool parked_c = d_leg(NOTE_NAME_CHILD_EXIT, &early_c, &stopped_c, &joined_c);
    // The legs share the g_d_* flags: a control thread still alive would write
    // them under the second leg.
    TEST_ASSERT(joined_c, "control: the tail returned and its thread was joined");
    bool early_s, stopped_s, joined_s;
    bool parked_s = d_leg(NOTE_NAME_TTY_SUSP, &early_s, &stopped_s, &joined_s);

    TEST_ASSERT(!parked_c && early_c, "control: child_exit stops nothing, so the tail returns at once");
    TEST_ASSERT(!stopped_c, "control: and the Proc took no stop");
    TEST_ASSERT(joined_s, "the stopped tail returned once the stop was lifted, and was joined");
    TEST_ASSERT(stopped_s, "the uncaught tty:susp applied its default stop in the notes leg");
    TEST_ASSERT(parked_s,
        "the notes leg parked for the stop it applied, on the thread's own debug_rendez");
    TEST_ASSERT(!early_s, "the tail did not return to EL0 while its stop was set");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// rendez.caught_note_release_wakes_peer -- the release's walk. Two sleepers, one
// caught interrupt: the walk designates main, which unwinds, and leaves the
// peer asleep. Only then does main's tail run; it cannot deliver the note, so
// its release finds the note still queued and walks again, and that walk must
// skip main, whose tail has just passed the note by (ARCH 8.8.3), and wake the
// peer, which unwinds for it. Without the skip main would take its own
// designation back, park here for good, and strand the note.
static volatile u32  g_c4_run[2];
static volatile int  g_c4_rc[2];
static volatile u32  g_c4_evals[2];
static volatile bool g_c4_go;
static volatile bool g_c4_release[2];
static volatile bool g_c4_exited[2];
static struct Rendez g_c4_rendez[2];

static int c4_cond(void *arg) {
    u32 i = (u32)(uintptr_t)arg;
    g_c4_evals[i]++;
    return g_c4_release[i] ? 1 : 0;
}

static void c4_sleep(u32 i) {
    struct Thread *t = current_thread();
    t->note_interruptible = true;
    g_c4_run[i]++;                                   // -> 1: asleep
    g_c4_rc[i] = sleep_noteintr(&g_c4_rendez[i], c4_cond, (void *)(uintptr_t)i);
    t->note_interruptible = false;
    g_c4_run[i]++;                                   // -> 2: the wait returned
    while (!g_c4_go) sched();                        // the test holds the tail
    c3_tail();
    g_c4_run[i]++;                                   // -> 3: the tail ran
    test_thread_park_terminal(&g_c4_exited[i]);
}
static void c4_entry0(void) { c4_sleep(0); }
static void c4_entry1(void) { c4_sleep(1); }

static bool c4_asleep(struct Proc *p, const int tid[2], u32 i) {
    return g_c4_run[i] == 1u && test_thread_sleeping(p, tid[i]);
}

void test_rendez_caught_note_release_wakes_peer(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *par = cw_linux_proc();
    TEST_ASSERT(par != NULL, "parent alloc");
    bool set = viv_sigtab_set(par->sigtab, VIV_SIGNOTE_INTERRUPT, &g_cw_hand);
    struct Thread *t[2] = { NULL, NULL };
    int tid[2] = { 0, 0 };
    g_c4_go = false;
    for (u32 i = 0; i < 2u; i++) {
        g_c4_run[i] = 0; g_c4_rc[i] = 0x7fffffff; g_c4_evals[i] = 0;
        g_c4_release[i] = false; g_c4_exited[i] = false;
        rendez_init(&g_c4_rendez[i]);
    }
    if (set) {
        t[0] = thread_create(par, c4_entry0);
        t[1] = t[0] ? thread_create(par, c4_entry1) : NULL;
        if (t[0] && !t[1]) { thread_free(t[0]); t[0] = NULL; }   // never readied
        if (t[1]) { tid[0] = t[0]->tid; tid[1] = t[1]->tid; }
    }
    bool made = t[0] && t[1];

    bool parked = false;
    if (made) {
        ready(t[0]);
        ready(t[1]);
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (!(parked = c4_asleep(par, tid, 0) && c4_asleep(par, tid, 1)) && test_limit_left(&dl))
            sched();
    }

    // One caught interrupt. Settle until main's wait returned; the peer must
    // still be asleep, never woken.
    u32  unwound    = 0;
    bool peer_still = false;
    if (parked) {
        u32 ev1 = g_c4_evals[1];
        irq_state_t s = proc_table_lock_acquire();
        (void)notes_post(par, NOTE_NAME_INTERRUPT, 0u, NULL, true);
        proc_caught_note_wake(par);
        proc_table_lock_release(s);
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (g_c4_run[0] < 2u && test_limit_left(&dl)) sched();
        unwound    = (g_c4_run[0] >= 2u) + (g_c4_run[1] >= 2u);
        peer_still = c4_asleep(par, tid, 1) && g_c4_evals[1] == ev1;
    }
    // Now main's tail: it cannot deliver, so its release must reach the peer.
    g_c4_go = true;
    if (parked) {
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while ((g_c4_run[0] < 3u || g_c4_run[1] < 3u) && test_limit_left(&dl)) sched();
    }
    int rc_claimant = g_c4_rc[0], rc_peer = g_c4_rc[1];

    bool joined = made;
    for (u32 i = 0; made && i < 2u; i++) {
        if (g_c4_run[i] < 2u) { g_c4_release[i] = true; (void)wakeup(&g_c4_rendez[i]); }
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (g_c4_run[i] < 3u && test_limit_left(&dl)) sched();
        if (g_c4_run[i] < 3u) { joined = false; continue; }
        test_thread_join_reaped(par, tid[i], &g_c4_exited[i]);
        if (test_proc_holds_tid(par, tid[i])) joined = false;
    }
    TEST_ASSERT(!made || joined, "both sleepers returned and were joined");
    test_proc_free_drained(par);

    TEST_ASSERT(set, "the SIGINT handler row was written");
    TEST_ASSERT(made, "both sleepers created");
    TEST_ASSERT(parked, "both sleepers parked in an interruptible wait");
    TEST_EXPECT_EQ(unwound, 1u, "one caught note unwinds one sleeper before any tail runs");
    TEST_ASSERT(peer_still, "the peer slept on, unwoken, while main held the note");
    TEST_EXPECT_EQ(rc_claimant, SLEEP_NOTEINTR, "main unwound for the note");
    TEST_EXPECT_EQ(rc_peer, SLEEP_NOTEINTR,
        "main's tail could not deliver the note, and its release's walk skipped "
        "main and woke the peer, which unwound for it");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// ---------------------------------------------------------------------------
// Which thread takes a caught note (ARCH 8.8.3, dec-2026-10-12-note-target;
// specs/caught_target.tla). Two kernel threads of one Proc stand in for a
// program's threads; t[0] is created first, so it is main, the oldest. Each
// runs the steps the test hands it. Between steps a thread spins in sched()
// with no wait published, as a thread computing at EL0 is between ticks.
// ---------------------------------------------------------------------------
// The note these threads are posted and its family bit: interrupt, unless a test
// runs a leg with a family past the first byte. A Linux fixture catches both.
static const char *g_nt_note = NOTE_NAME_INTERRUPT;
static u32         g_nt_fam  = 1u << NOTE_BIT_INTERRUPT;
#define NT_FAM g_nt_fam
#define NT_TWAIT_NS TEST_FAR_NS  // far past any leg

static bool nt_post(struct Proc *p) {
    irq_state_t s = proc_table_lock_acquire();
    int rc = notes_post(p, g_nt_note, 0u, NULL, true);
    proc_caught_note_wake(p);
    proc_table_lock_release(s);
    return rc == 0 && proc_caught_note_pending(p);
}

enum nt_step {
    NT_UWAIT = 1,   // block in a wait a caught note unwinds (a listed call)
    NT_HWAIT,       // block in a wait that rides a caught note out
    NT_MUWAIT,      // mask the family, then block in a wait that would unwind
    NT_THWAIT,      // block in a timed wait (tsleep) that rides a caught note out
    NT_TUWAIT,      // block in a timed wait (tsleep_noteintr) a caught note unwinds
    NT_POST,        // post a caught interrupt to our own Proc: we are the poster
    NT_EXIT,        // thread_exit_self
    NT_PARK,        // park terminally (the test reclaims us)
};

struct nt_slot {
    volatile u32  step;      // the step to run next
    volatile u32  seq;       // bumped by the test with each step
    volatile u32  started;   // the seq the thread has started
    volatile u32  done;      // the seq the thread has finished
    volatile int  rc;        // the last wait's return
    volatile u32  evals;     // cond reads: a woken sleeper re-reads its cond
    volatile bool release;   // ends the current wait through its cond
    volatile bool exited;
    struct Rendez rendez;
};
static struct nt_slot g_nt[2];
static int            g_nt_tid[2];
static struct Proc   *g_nt_proc;

static int nt_cond(void *arg) {
    struct nt_slot *n = arg;
    n->evals++;
    return n->release ? 1 : 0;
}

static void nt_loop(u32 i) {
    struct nt_slot *n = &g_nt[i];
    struct Thread  *t = current_thread();
    u32 seen = 0;
    for (;;) {
        u32 seq = __atomic_load_n(&n->seq, __ATOMIC_ACQUIRE);
        if (seq == seen) { sched(); continue; }
        seen = seq;
        u32 step = n->step;
        __atomic_store_n(&n->started, seq, __ATOMIC_RELEASE);
        switch (step) {
        case NT_MUWAIT:
            t->note_mask |= NT_FAM;
            /* fall through */
        case NT_UWAIT:
            t->note_interruptible = true;
            n->rc = sleep_noteintr(&n->rendez, nt_cond, n);
            t->note_interruptible = false;
            t->note_mask &= ~(u64)NT_FAM;
            break;
        case NT_HWAIT:
            n->rc = sleep(&n->rendez, nt_cond, n);
            break;
        case NT_TUWAIT:
            t->note_interruptible = true;
            n->rc = tsleep_noteintr(&n->rendez, nt_cond, n, timer_now_ns() + NT_TWAIT_NS);
            t->note_interruptible = false;
            break;
        case NT_THWAIT:
            n->rc = tsleep(&n->rendez, nt_cond, n, timer_now_ns() + NT_TWAIT_NS);
            break;
        case NT_POST:
            (void)nt_post(g_nt_proc);
            break;
        case NT_EXIT:
            __atomic_store_n(&n->done, seq, __ATOMIC_RELEASE);
            thread_exit_self();
            break;
        default:
            __atomic_store_n(&n->done, seq, __ATOMIC_RELEASE);
            test_thread_park_terminal(&n->exited);
        }
        __atomic_store_n(&n->done, seq, __ATOMIC_RELEASE);
    }
}
static void nt_entry0(void) { nt_loop(0); }
static void nt_entry1(void) { nt_loop(1); }

static void nt_step(u32 i, u32 step) {
    g_nt[i].step    = step;
    g_nt[i].release = false;
    __atomic_add_fetch(&g_nt[i].seq, 1u, __ATOMIC_RELEASE);
}

static bool nt_blocked(struct Thread *t, u32 i) {
    return __atomic_load_n(&g_nt[i].started, __ATOMIC_ACQUIRE) == g_nt[i].seq &&
           __atomic_load_n(&g_nt[i].done, __ATOMIC_ACQUIRE) != g_nt[i].seq &&
           __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING;
}
static bool nt_done(u32 i) {
    return __atomic_load_n(&g_nt[i].done, __ATOMIC_ACQUIRE) == g_nt[i].seq;
}

// Yield until thread i has re-read its cond since `ev` and is back asleep. Bounded.
static bool nt_reparked(struct Thread *t, u32 i, u32 ev) {
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (test_limit_left(&dl)) {
        if (__atomic_load_n(&g_nt[i].evals, __ATOMIC_ACQUIRE) > ev && nt_blocked(t, i)) return true;
        sched();
    }
    return false;
}

// Hand thread i a step, then yield until it blocks in it (a wait) or finishes
// it. Bounded; true iff it got there.
static bool nt_run(struct Thread *t, u32 i, u32 step, bool blocks) {
    nt_step(i, step);
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (test_limit_left(&dl)) {
        if (blocks ? nt_blocked(t, i) : nt_done(i)) return true;
        sched();
    }
    return false;
}

static u16 nt_target(const struct Thread *t) {
    return __atomic_load_n(&t->note_target, __ATOMIC_ACQUIRE);
}
static u16 nt_claim(const struct Thread *t) {
    return __atomic_load_n(&t->note_claim, __ATOMIC_ACQUIRE);
}

// A fresh Proc (Linux: it catches interrupt with a handler; native: it reads
// its own notes) with two threads spinning between steps. A thread here leaves
// only through an NT_EXIT or park step, after which nt_teardown names it by tid,
// so the pointers stay valid wherever a test reads them.
static bool nt_setup(bool linux_pheno, struct Thread *t[2]) {
    for (u32 i = 0; i < 2u; i++) {
        struct nt_slot *n = &g_nt[i];
        n->step = 0; n->seq = 0; n->started = 0; n->done = 0;
        n->rc = 0x7fffffff; n->evals = 0; n->release = false; n->exited = false;
        rendez_init(&n->rendez);
        t[i] = NULL;
    }
    g_nt_proc = test_caught_proc(linux_pheno);
    if (!g_nt_proc) return false;
    if (linux_pheno && !viv_sigtab_set(g_nt_proc->sigtab, VIV_SIGNOTE_USR2, &g_cw_hand)) {
        test_proc_free_drained(g_nt_proc);
        g_nt_proc = NULL;
        return false;
    }
    t[0] = thread_create(g_nt_proc, nt_entry0);
    t[1] = t[0] ? thread_create(g_nt_proc, nt_entry1) : NULL;
    if (t[0] && !t[1]) { thread_free(t[0]); t[0] = NULL; }
    if (t[1]) { g_nt_tid[0] = t[0]->tid; g_nt_tid[1] = t[1]->tid; }
    if (!t[0]) {
        test_proc_free_drained(g_nt_proc);
        g_nt_proc = NULL;
        return false;
    }
    ready(t[0]);
    ready(t[1]);
    return true;
}

// End whatever wait each thread is in, park both, reclaim both and the Proc.
// A thread that exited (NT_EXIT) is freed by the resume path of its last
// switch-out; it is waited for by tid and never touched. False if a thread
// never got there: then nothing is freed.
static bool nt_teardown(struct Thread *t[2]) {
    if (!g_nt_proc) return true;
    bool ok = true;
    for (u32 i = 0; i < 2u; i++) {
        if (!t[i]) continue;
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        if (g_nt[i].step == NT_EXIT) {
            t[i] = NULL;
            while (test_proc_holds_tid(g_nt_proc, g_nt_tid[i]) && test_limit_left(&dl))
                sched();
            if (test_proc_holds_tid(g_nt_proc, g_nt_tid[i])) ok = false;
            continue;
        }
        if (!nt_done(i)) { g_nt[i].release = true; (void)wakeup(&g_nt[i].rendez); }
        while (!nt_done(i) && test_limit_left(&dl)) sched();
        if (!nt_done(i)) { ok = false; continue; }
        nt_step(i, NT_PARK);
        t[i] = NULL;
        test_thread_join_reaped(g_nt_proc, g_nt_tid[i], &g_nt[i].exited);
        if (test_proc_holds_tid(g_nt_proc, g_nt_tid[i])) ok = false;
    }
    if (!ok) return false;
    test_proc_free_drained(g_nt_proc);
    g_nt_proc = NULL;
    return true;
}

// Yield until thread i finishes the step it is on; bounded, true iff it did.
static bool nt_wait_done(u32 i) {
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (!nt_done(i) && test_limit_left(&dl)) sched();
    return nt_done(i);
}

// What a post left on the threads' words is the tail's to take, and a kernel thread
// has none: clear them before teardown, as a fatal one would end any later wait.
static void nt_clear_words(struct Thread *t[2]) {
    for (u32 i = 0; i < 2u; i++)
        if (t[i]) __atomic_store_n(&t[i]->note_direct, 0, __ATOMIC_RELEASE);
}

// rendez.direct_note_unwinds_only_its_target -- ARCH 7.6.4. Both threads asleep in
// waits a caught note unwinds, and a post names one: it unwinds, holding no claim,
// and its peer never re-reads its cond. The same post at the peer is the control.
static void nt_direct_unwinds_body(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Thread *t[2];
    bool made = nt_setup(true, t);
    bool asleep0 = made && nt_run(t[0], 0, NT_UWAIT, true);
    bool asleep1 = asleep0 && nt_run(t[1], 1, NT_UWAIT, true);
    u32  ev1  = g_nt[1].evals;
    int  rc0  = asleep1 ? proc_note_thread(g_nt_proc, g_nt_tid[0], g_nt_note, NULL) : -99;
    bool done0 = asleep1 && nt_wait_done(0);
    int  wait0 = g_nt[0].rc;
    bool peer_still = asleep1 && nt_blocked(t[1], 1) && g_nt[1].evals == ev1;
    u16  claim = made ? (u16)(nt_claim(t[0]) | nt_claim(t[1])) : 0;
    u16  tgt   = made ? (u16)(nt_target(t[0]) | nt_target(t[1])) : 0;
    u32  caught = made ? (u32)__atomic_load_n(&g_nt_proc->note_caught, __ATOMIC_ACQUIRE) : 0;
    u16  word0 = made ? __atomic_load_n(&t[0]->note_direct, __ATOMIC_ACQUIRE) : 0;
    u32  queued = made ? g_nt_proc->notes->count : 0;
    int  rc1  = asleep1 ? proc_note_thread(g_nt_proc, g_nt_tid[1], g_nt_note, NULL) : -99;
    bool done1 = asleep1 && nt_wait_done(1);
    int  wait1 = g_nt[1].rc;
    if (made) nt_clear_words(t);
    bool down = nt_teardown(t);

    TEST_ASSERT(made && asleep1, "two threads asleep in unwinding waits");
    TEST_ASSERT(down, "both threads returned and were reclaimed");
    TEST_EXPECT_EQ(rc0, 0, "the post at the first answers 0");
    TEST_ASSERT(done0, "the named thread woke");
    TEST_EXPECT_EQ(wait0, SLEEP_NOTEINTR, "unwound for the note");
    TEST_ASSERT(peer_still, "its peer slept on and never re-read its cond");
    TEST_EXPECT_EQ(claim, 0u, "no thread holds a claim for it");
    TEST_EXPECT_EQ(tgt, 0u, "no thread was designated for it");
    TEST_EXPECT_EQ(caught, 0u, "no family bit armed");
    TEST_EXPECT_EQ(word0, (u16)NT_FAM, "the note waits on the word for the tail");
    TEST_EXPECT_EQ(queued, 0u, "and the queue holds nothing");
    TEST_EXPECT_EQ(rc1, 0, "control: the post at the peer answers 0");
    TEST_ASSERT(done1, "control: the peer woke");
    TEST_EXPECT_EQ(wait1, SLEEP_NOTEINTR, "control: unwound for the note");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

void test_rendez_direct_note_unwinds_only_its_target(void) {
    nt_direct_unwinds_body();
}

// rendez.direct_note_held_waits_ride_it_out -- a wait that will not unwind for a
// caught note leaves the note on the word: a hold wait, a timed hold wait, and an
// unwinding wait with the family masked. A hold wait is only kicked, so its evals
// stay put. The masked wait is roused all the same, because the poster cannot read
// a peer's mask exactly (ARCH 7.6.4): it re-reads, and parks again. Each wait ends
// on its own cond with its normal answer.
void test_rendez_direct_note_held_waits_ride_it_out(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Thread *t[2];
    bool made = nt_setup(true, t);
    bool asleep0 = made && nt_run(t[0], 0, NT_HWAIT, true);
    bool asleep1 = asleep0 && nt_run(t[1], 1, NT_MUWAIT, true);
    u32  ev0 = g_nt[0].evals, ev1 = g_nt[1].evals;
    int  rc0 = asleep1 ? proc_note_thread(g_nt_proc, g_nt_tid[0], NOTE_NAME_INTERRUPT, NULL) : -99;
    int  rc1 = asleep1 ? proc_note_thread(g_nt_proc, g_nt_tid[1], NOTE_NAME_INTERRUPT, NULL) : -99;
    bool reread1 = asleep1 && nt_reparked(t[1], 1, ev1);
    for (u32 i = 0; i < 16u; i++) sched();
    bool still0 = asleep1 && nt_blocked(t[0], 0) && g_nt[0].evals == ev0;
    for (u32 i = 0; made && i < 2u; i++) {
        g_nt[i].release = true;
        (void)wakeup(&g_nt[i].rendez);
    }
    bool done0 = asleep1 && nt_wait_done(0);
    bool done1 = asleep1 && nt_wait_done(1);
    int  wait0 = g_nt[0].rc, wait1 = g_nt[1].rc;
    u16  word0 = made ? __atomic_load_n(&t[0]->note_direct, __ATOMIC_ACQUIRE) : 0;
    u16  word1 = made ? __atomic_load_n(&t[1]->note_direct, __ATOMIC_ACQUIRE) : 0;
    bool timed = done0 && nt_run(t[0], 0, NT_THWAIT, true);
    u32  evt   = g_nt[0].evals;
    int  rct   = timed ? proc_note_thread(g_nt_proc, g_nt_tid[0], NOTE_NAME_INTERRUPT, NULL) : -99;
    for (u32 i = 0; i < 16u; i++) sched();
    bool still_t = timed && nt_blocked(t[0], 0) && g_nt[0].evals == evt;
    if (made) nt_clear_words(t);
    bool down = nt_teardown(t);

    TEST_ASSERT(made && asleep1, "a hold wait and a masked unwinding wait");
    TEST_ASSERT(down, "both threads returned and were reclaimed");
    TEST_EXPECT_EQ(rc0, 0, "the post at the hold wait answers 0");
    TEST_EXPECT_EQ(rc1, 0, "and at the masked wait");
    TEST_ASSERT(still0, "the hold wait rode it out");
    TEST_ASSERT(reread1, "the masked wait was roused, re-read its word and parked again");
    TEST_ASSERT(done0 && done1, "both ended on their conds");
    TEST_EXPECT_EQ(wait0, 0, "with a normal answer");
    TEST_EXPECT_EQ(wait1, 0, "both");
    TEST_EXPECT_EQ(word0, (u16)NT_FAM, "the note stays on the word");
    TEST_EXPECT_EQ(word1, (u16)NT_FAM, "on both");
    TEST_ASSERT(timed, "a timed hold wait");
    TEST_EXPECT_EQ(rct, 0, "the post answers 0");
    TEST_ASSERT(still_t, "and it rode it out too");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// rendez.direct_note_read_at_wait_entry -- I-9: a post before the wait is read by the
// wait, under the lock a post's rouse takes. A thread entering an unwinding wait with
// the note already on its word returns at once, and so does one entering any wait
// with a fatal note there. The controls are the same waits with an empty word,
// above and in rendez.direct_note_unwinds_only_its_target.
void test_rendez_direct_note_read_at_wait_entry(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Thread *t[2];
    bool made = nt_setup(true, t);
    int  rc0  = made ? proc_note_thread(g_nt_proc, g_nt_tid[0], NOTE_NAME_INTERRUPT, NULL) : -99;
    bool u_back = made && nt_run(t[0], 0, NT_UWAIT, false);
    int  u_rc = g_nt[0].rc;
    bool t_back = u_back && nt_run(t[0], 0, NT_TUWAIT, false);
    int  t_rc = g_nt[0].rc;
    int  rc1  = made ? proc_note_thread(g_nt_proc, g_nt_tid[1], NOTE_NAME_TERM, NULL) : -99;
    bool h_back = made && nt_run(t[1], 1, NT_HWAIT, false);
    int  h_rc = g_nt[1].rc;
    bool th_back = h_back && nt_run(t[1], 1, NT_THWAIT, false);
    int  th_rc = g_nt[1].rc;
    if (made) nt_clear_words(t);
    bool down = nt_teardown(t);

    TEST_ASSERT(made, "two threads");
    TEST_ASSERT(down, "both threads returned and were reclaimed");
    TEST_EXPECT_EQ(rc0, 0, "the caught post answers 0");
    TEST_ASSERT(u_back, "an unwinding wait entered with it returns");
    TEST_EXPECT_EQ(u_rc, SLEEP_NOTEINTR, "the sleep unwound");
    TEST_ASSERT(t_back, "a timed unwinding wait too");
    TEST_EXPECT_EQ(t_rc, TSLEEP_NOTEINTR, "the tsleep unwound");
    TEST_EXPECT_EQ(rc1, 0, "the fatal post answers 0");
    TEST_ASSERT(h_back, "a hold wait entered with a fatal note returns");
    TEST_EXPECT_EQ(h_rc, SLEEP_INTR, "the sleep ended to die");
    TEST_ASSERT(th_back, "a timed hold wait too");
    TEST_EXPECT_EQ(th_rc, TSLEEP_INTR, "the tsleep ended to die");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// rendez.direct_note_fatal_ends_any_wait -- `term` has no handler here, so a post at
// a thread in a hold wait ends that wait to die, and only that thread's is woken:
// the group's end comes from its tail, through exits_note. The read that ended it
// committed the death (ARCH 8.8.2), so the peer's wait ends too once it is woken,
// mask and all. A masked fatal note waits behind that one thread's mask, as Linux
// keeps it pending and reaches no group exit: the thread is roused, re-reads, and
// parks again -- on a Proc of its own, where nothing has committed.
void test_rendez_direct_note_fatal_ends_any_wait(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Thread *t[2];
    bool made = nt_setup(true, t);
    bool asleep0 = made && nt_run(t[0], 0, NT_HWAIT, true);
    bool asleep1 = asleep0 && nt_run(t[1], 1, NT_HWAIT, true);
    u32  ev1 = g_nt[1].evals;
    int  rc0 = asleep1 ? proc_note_thread(g_nt_proc, g_nt_tid[0], NOTE_NAME_TERM, NULL) : -99;
    bool done0 = asleep1 && nt_wait_done(0);
    int  wait0 = g_nt[0].rc;
    bool peer_still = asleep1 && nt_blocked(t[1], 1) && g_nt[1].evals == ev1;
    const char *group = made ? __atomic_load_n(&g_nt_proc->group_exit_msg, __ATOMIC_ACQUIRE) : NULL;
    const char *committed = made ? notes_death_committed(g_nt_proc) : NULL;
    bool term_named = committed && committed[0] == 't' && committed[1] == 'e' &&
                      committed[2] == 'r' && committed[3] == 'm' && committed[4] == 0;
    if (made) nt_clear_words(t);

    // The peer, woken with its release set, still meets the committed death.
    bool freed1 = false;
    if (asleep1) {
        g_nt[1].release = true;
        (void)wakeup(&g_nt[1].rendez);
        freed1 = nt_wait_done(1);
    }
    int  wait1 = g_nt[1].rc;
    bool down = nt_teardown(t);

    // The masked leg: t[1] masks term from the test's side, which is safe with it
    // parked between steps, and takes a hold wait.
    struct Thread *m[2];
    bool mmade = nt_setup(true, m);
    if (mmade) m[1]->note_mask |= (u64)(1u << NOTE_BIT_TERM);
    bool asleep_m = mmade && nt_run(m[1], 1, NT_HWAIT, true);
    u32  evm = g_nt[1].evals;
    int  rcm = asleep_m ? proc_note_thread(g_nt_proc, g_nt_tid[1], NOTE_NAME_TERM, NULL) : -99;
    bool masked_still = asleep_m && nt_reparked(m[1], 1, evm);
    bool m_none = mmade && notes_death_committed(g_nt_proc) == NULL;
    if (mmade) nt_clear_words(m);
    if (m[1]) m[1]->note_mask &= ~(u64)(1u << NOTE_BIT_TERM);
    bool mdown = nt_teardown(m);

    TEST_ASSERT(made && asleep1, "two threads asleep in hold waits");
    TEST_ASSERT(down, "both threads returned and were reclaimed");
    TEST_EXPECT_EQ(rc0, 0, "the post answers 0");
    TEST_ASSERT(done0, "the named thread woke");
    TEST_EXPECT_EQ(wait0, SLEEP_INTR, "to die");
    TEST_ASSERT(peer_still, "its peer slept on: the post woke only its target");
    TEST_ASSERT(group == NULL, "and the post itself ended no group");
    TEST_ASSERT(term_named, "the target's read committed the death by term");
    TEST_ASSERT(freed1, "the peer, released, returned");
    TEST_EXPECT_EQ(wait1, SLEEP_INTR, "to die too: a committed death ends every thread's waits");
    TEST_ASSERT(mmade && mdown, "a fresh pair, returned and reclaimed");
    TEST_ASSERT(asleep_m, "a hold wait with term masked");
    TEST_EXPECT_EQ(rcm, 0, "the post answers 0");
    TEST_ASSERT(masked_still, "and the masked thread rode it out");
    TEST_ASSERT(m_none, "committing nothing");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// rendez.direct_note_turns_fatal_when_the_handler_goes -- a caught note a hold wait is
// riding out becomes fatal when its disposition does, long after the post's rouse, and
// only the target reads its word: the disposition's store owes it a wake. A peer with
// an empty word sleeps on. Each way a disposition gets there: rt_sigaction's SIG_DFL,
// SA_RESETHAND at a delivery, and SYS_NOTIFY(0).
void test_rendez_direct_note_turns_fatal_when_the_handler_goes(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Thread *t[2];
    bool made = nt_setup(true, t);
    bool asleep0 = made && nt_run(t[0], 0, NT_HWAIT, true);
    bool asleep1 = asleep0 && nt_run(t[1], 1, NT_HWAIT, true);
    u32  ev1 = g_nt[1].evals;
    int  rc0 = asleep1 ? proc_note_thread(g_nt_proc, g_nt_tid[0], NOTE_NAME_INTERRUPT, NULL) : -99;
    for (u32 i = 0; i < 16u; i++) sched();
    bool rode = asleep1 && nt_blocked(t[0], 0);
    if (asleep1) {
        static const struct viv_ksigaction dfl = {
            .handler = VIV_SIG_DFL, .flags = 0, .restorer = 0, .mask = 0 };
        (void)viv_sigtab_set(g_nt_proc->sigtab, VIV_SIGNOTE_INTERRUPT, &dfl);
        viv_sigaction_settled_for_test(g_nt_proc, VIV_SIGNOTE_INTERRUPT, &dfl);
    }
    bool done0 = asleep1 && nt_wait_done(0);
    int  wait0 = g_nt[0].rc;
    bool peer_still = asleep1 && nt_blocked(t[1], 1) && g_nt[1].evals == ev1;
    if (made) nt_clear_words(t);
    bool down = nt_teardown(t);

    struct Thread *r[2];
    bool rmade = nt_setup(true, r);
    bool rasleep = rmade && nt_run(r[0], 0, NT_HWAIT, true);
    int  rrc = rasleep ? proc_note_thread(g_nt_proc, g_nt_tid[0], NOTE_NAME_INTERRUPT, NULL) : -99;
    for (u32 i = 0; i < 16u; i++) sched();
    bool rrode = rasleep && nt_blocked(r[0], 0);
    if (rasleep) notes_handler_resets_for_test(g_nt_proc, (u32)VIV_SIGNOTE_INTERRUPT);
    bool rdone = rasleep && nt_wait_done(0);
    int  rwait = g_nt[0].rc;
    if (rmade) nt_clear_words(r);
    bool rdown = nt_teardown(r);

    struct Thread *u[2];
    bool nmade = nt_setup(true, u);
    if (nmade) {
        g_nt_proc->phenotype = PHENO_NATIVE;
        notes_set_handler(g_nt_proc, 0x1000ull);
    }
    bool nasleep = nmade && nt_run(u[0], 0, NT_HWAIT, true);
    int  nrc = nasleep ? proc_note_thread(g_nt_proc, g_nt_tid[0], NOTE_NAME_TERM, NULL) : -99;
    for (u32 i = 0; i < 16u; i++) sched();
    bool nrode = nasleep && nt_blocked(u[0], 0);
    if (nasleep) notes_set_handler(g_nt_proc, 0ull);
    bool ndone = nasleep && nt_wait_done(0);
    int  nwait = g_nt[0].rc;
    if (nmade) nt_clear_words(u);
    bool ndown = nt_teardown(u);

    TEST_ASSERT(made && asleep1, "two phenotype threads asleep in hold waits");
    TEST_ASSERT(down, "both returned and were reclaimed");
    TEST_EXPECT_EQ(rc0, 0, "the post answers 0");
    TEST_ASSERT(rode, "control: the wait rides the caught note out");
    TEST_ASSERT(done0, "SIG_DFL ends the wait");
    TEST_EXPECT_EQ(wait0, SLEEP_INTR, "to die");
    TEST_ASSERT(peer_still, "and a peer with an empty word sleeps on");
    TEST_ASSERT(rmade && rasleep, "a phenotype thread asleep in a hold wait");
    TEST_ASSERT(rdown, "SA_RESETHAND: returned and reclaimed");
    TEST_EXPECT_EQ(rrc, 0, "SA_RESETHAND: the post answers 0");
    TEST_ASSERT(rrode, "SA_RESETHAND control: the wait rides the caught note out");
    TEST_ASSERT(rdone, "SA_RESETHAND ends the wait");
    TEST_EXPECT_EQ(rwait, SLEEP_INTR, "SA_RESETHAND: to die");
    TEST_ASSERT(nmade && nasleep, "a native thread asleep in a hold wait");
    TEST_ASSERT(ndown, "native: returned and reclaimed");
    TEST_EXPECT_EQ(nrc, 0, "native: the post answers 0");
    TEST_ASSERT(nrode, "native control: the wait rides the caught note out");
    TEST_ASSERT(ndone, "SYS_NOTIFY(0) ends the wait");
    TEST_EXPECT_EQ(nwait, SLEEP_INTR, "native: to die");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// rendez.direct_note_native_rides_it_out -- item 11c: a native Proc's wait never
// unwinds for a caught note, thread-directed or not. The same wait in a phenotype
// Proc is the control, in rendez.direct_note_unwinds_only_its_target.
void test_rendez_direct_note_native_rides_it_out(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Thread *t[2];
    bool made = nt_setup(true, t);
    if (made) {
        g_nt_proc->phenotype = PHENO_NATIVE;
        __atomic_store_n(&g_nt_proc->handler_va, 0x1000ull, __ATOMIC_RELEASE);
    }
    bool asleep0 = made && nt_run(t[0], 0, NT_UWAIT, true);
    u32  ev0 = g_nt[0].evals;
    int  rc0 = asleep0 ? proc_note_thread(g_nt_proc, g_nt_tid[0], NOTE_NAME_INTERRUPT, NULL) : -99;
    for (u32 i = 0; i < 16u; i++) sched();
    bool still0 = asleep0 && nt_blocked(t[0], 0) && g_nt[0].evals == ev0;
    u16  word0 = made ? __atomic_load_n(&t[0]->note_direct, __ATOMIC_ACQUIRE) : 0;
    if (made) nt_clear_words(t);
    bool down = nt_teardown(t);

    TEST_ASSERT(made && asleep0, "a native thread asleep in a listed call's wait");
    TEST_ASSERT(down, "both threads returned and were reclaimed");
    TEST_EXPECT_EQ(rc0, 0, "the post answers 0");
    TEST_ASSERT(still0, "the wait rode it out");
    TEST_EXPECT_EQ(word0, (u16)NT_FAM, "and the note waits on the word for the tail");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// rendez.caught_note_prefers_awake -- the walk prefers a thread that is not
// blocked: main, awake, is designated and the peer asleep in an unwinding wait
// is not woken (the L285 shape). Main then enters an unwinding wait and unwinds
// at once, its designation turned into its claim. The control, one variable
// away: once main's claim is released, the walk reaches the peer, so the peer's
// stillness was the pick's doing.
static void nt_prefers_awake_body(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Thread *t[2];
    bool made = nt_setup(true, t);
    bool peer_parked = made && nt_run(t[1], 1, NT_UWAIT, true);
    u32  ev1 = g_nt[1].evals;
    bool posted = peer_parked && nt_post(g_nt_proc);
    bool peer_woke  = peer_parked && t[1]->state != THREAD_SLEEPING;
    u16  main_tgt   = made ? nt_target(t[0]) : 0;
    bool main_back  = posted && nt_run(t[0], 0, NT_UWAIT, false);
    int  main_rc    = g_nt[0].rc;
    u16  main_claim = made ? nt_claim(t[0]) : 0;
    u16  main_tgt2  = made ? nt_target(t[0]) : 0;
    bool peer_still = peer_parked && nt_blocked(t[1], 1) && g_nt[1].evals == ev1;
    // The control: release main's claim as its tail would (main is a kernel
    // thread and has none); the note is still queued, so the walk goes on.
    if (main_back) notes_release_claims_for_test(t[0]);
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (peer_parked && !nt_done(1) && test_limit_left(&dl)) sched();
    int  peer_rc = g_nt[1].rc;
    bool down = nt_teardown(t);

    TEST_ASSERT(made && peer_parked && posted, "two threads, the peer asleep, the note posted");
    TEST_ASSERT(down, "both threads returned and were reclaimed");
    TEST_ASSERT(main_tgt & NT_FAM, "main, awake, was designated");
    TEST_ASSERT(!peer_woke, "the peer asleep in an unwinding wait was not woken (L285)");
    TEST_ASSERT(main_back, "main's own unwinding wait returned at once");
    TEST_EXPECT_EQ(main_rc, SLEEP_NOTEINTR, "...unwound for the note");
    TEST_ASSERT((main_claim & NT_FAM) && !(main_tgt2 & NT_FAM),
                "...the designation became main's claim");
    TEST_ASSERT(peer_still, "the peer slept on and never re-read its cond");
    TEST_EXPECT_EQ(peer_rc, SLEEP_NOTEINTR,
                   "control: released, the note goes to the peer, which unwinds");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

void test_rendez_caught_note_prefers_awake(void) {
    nt_prefers_awake_body();
}

// rendez.caught_note_poster_first -- the walk prefers the posting thread. The
// same two awake threads; only the poster differs. Posted from outside the
// Proc, the note goes to main; posted by the peer, to the peer.
void test_rendez_caught_note_poster_first(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Thread *t[2];
    bool made1  = nt_setup(true, t);
    bool posted = made1 && nt_post(g_nt_proc);
    u16  ext0   = made1 ? nt_target(t[0]) : 0, ext1 = made1 ? nt_target(t[1]) : 0;
    bool down1  = nt_teardown(t);

    bool made2  = nt_setup(true, t);
    bool selfp  = made2 && nt_run(t[1], 1, NT_POST, false);
    u16  own0   = made2 ? nt_target(t[0]) : 0, own1 = made2 ? nt_target(t[1]) : 0;
    bool down2  = nt_teardown(t);

    TEST_ASSERT(made1 && posted && made2 && selfp, "both legs posted");
    TEST_ASSERT(down1 && down2, "every thread was reclaimed");
    TEST_ASSERT((ext0 & NT_FAM) && !(ext1 & NT_FAM),
                "posted from outside the Proc, the note goes to main");
    TEST_ASSERT((own1 & NT_FAM) && !(own0 & NT_FAM),
                "posted by the peer, the note goes to the poster");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// rendez.caught_note_designee_keeps -- a wait that can unwind for a family hands
// nothing off. The peer posts, so the peer is designated with main awake; entering
// its unwinding wait it keeps the designation and unwinds at once. Who unwinds cannot
// show a hand-off: the walk prefers the calling thread, so the peer would win the
// family straight back, the claim open to anyone meanwhile. So the walks are counted.
static void nt_designee_keeps_body(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Thread *t[2];
    bool made     = nt_setup(true, t);
    bool posted   = made && nt_run(t[1], 1, NT_POST, false);
    u16  peer_tgt = made ? nt_target(t[1]) : 0;
    u32  walks    = caught_walks_for_test();
    bool back     = posted && nt_run(t[1], 1, NT_UWAIT, false);
    u32  walked   = caught_walks_for_test() - walks;
    int  rc       = g_nt[1].rc;
    u16  claim    = made ? nt_claim(t[1]) : 0;
    u16  main_tgt = made ? nt_target(t[0]) : 0;
    bool down     = nt_teardown(t);

    TEST_ASSERT(made && posted, "two threads, and the peer posted");
    TEST_ASSERT(down, "both threads returned and were reclaimed");
    TEST_ASSERT(peer_tgt & NT_FAM, "the poster was designated");
    TEST_ASSERT(back, "its unwinding wait returned at once");
    TEST_EXPECT_EQ(rc, SLEEP_NOTEINTR, "...unwound for the note");
    TEST_ASSERT(claim & NT_FAM, "...the designation became its claim");
    TEST_ASSERT(!(main_tgt & NT_FAM), "main, awake, was handed nothing");
    TEST_EXPECT_EQ(walked, 0u, "the wait walked no one: it kept the designation");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

void test_rendez_caught_note_designee_keeps(void) {
    nt_designee_keeps_body();
}

// rendez.caught_note_designation_closes_the_family -- one note, one unwind. Main,
// awake, is designated by a post from outside, and the walk claims the family on
// its behalf; a peer then entering an unwinding wait finds the family taken, and
// sleeps. Left open, the peer's own claim would succeed and both would unwind.
static void nt_designation_closes_the_family_body(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Thread *t[2];
    bool made   = nt_setup(true, t);
    bool posted = made && nt_post(g_nt_proc);
    u16  tgt    = made ? nt_target(t[0]) : 0;
    u32  caught = made ? __atomic_load_n(&g_nt_proc->note_caught, __ATOMIC_ACQUIRE) : 0;
    bool parked = posted && nt_run(t[1], 1, NT_UWAIT, true);
    bool down   = nt_teardown(t);

    TEST_ASSERT(made && posted, "two threads, and the note posted from outside");
    TEST_ASSERT(down, "both threads returned and were reclaimed");
    TEST_ASSERT(tgt & NT_FAM, "main, awake, was designated");
    TEST_ASSERT(caught & (NT_FAM << CAUGHT_CLAIM_SHIFT), "the walk claimed the family for it");
    TEST_ASSERT(parked, "the peer's unwinding wait refused the family and slept");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

void test_rendez_caught_note_designation_closes_the_family(void) {
    nt_designation_closes_the_family_body();
}

// rendez.caught_note_handoff -- a designation ends when its thread enters a
// wait that cannot unwind for the family: one that holds, or one that would
// unwind but the family is masked, through sleep or tsleep alike. Main, awake,
// is designated; it then blocks in such a wait, and the hand-off designates the
// peer asleep in an unwinding wait, which unwinds. Main's own wait is
// untouched. The control is caught_note_prefers_awake: main entering an
// unmasked unwinding wait takes the note itself and the peer sleeps on.
static void nt_handoff_leg(u32 main_step, u32 peer_step, int peer_rc, bool *ok,
                           bool *main_tgt, bool *peer_unwound, bool *main_held,
                           bool *main_dropped, bool *down) {
    struct Thread *t[2];
    bool made  = nt_setup(true, t);
    bool pp    = made && nt_run(t[1], 1, peer_step, true);
    bool post  = pp && nt_post(g_nt_proc);
    *main_tgt  = made && (nt_target(t[0]) & NT_FAM);
    bool mb    = post && nt_run(t[0], 0, main_step, true);
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (mb && !nt_done(1) && test_limit_left(&dl)) sched();
    *peer_unwound = mb && nt_done(1) && g_nt[1].rc == peer_rc &&
                    (nt_claim(t[1]) & NT_FAM);
    *main_held    = mb && nt_blocked(t[0], 0);
    *main_dropped = made && !(nt_target(t[0]) & NT_FAM);
    *ok   = made && pp && post && mb;
    *down = nt_teardown(t);
}

static void nt_handoff_body(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    static const char *const why[3] = {
        "main blocked in a wait that holds: the peer was designated and unwound",
        "main masked the family and blocked: the peer was designated and unwound",
        ("main blocked in a timed wait that holds: the peer, in a timed wait that "
         "unwinds, was designated and unwound"),
    };
    bool ok[3], tgt[3], unw[3], held[3], drop[3], down[3];
    nt_handoff_leg(NT_HWAIT,  NT_UWAIT,  SLEEP_NOTEINTR,
                   &ok[0], &tgt[0], &unw[0], &held[0], &drop[0], &down[0]);
    nt_handoff_leg(NT_MUWAIT, NT_UWAIT,  SLEEP_NOTEINTR,
                   &ok[1], &tgt[1], &unw[1], &held[1], &drop[1], &down[1]);
    nt_handoff_leg(NT_THWAIT, NT_TUWAIT, TSLEEP_NOTEINTR,
                   &ok[2], &tgt[2], &unw[2], &held[2], &drop[2], &down[2]);

    for (u32 i = 0; i < 3u; i++) {
        TEST_ASSERT(ok[i] && down[i], "the leg ran and every thread was reclaimed");
        TEST_ASSERT(tgt[i], "main, awake, was designated");
        TEST_ASSERT(unw[i], why[i]);
        TEST_ASSERT(held[i], "main stayed in its wait");
        TEST_ASSERT(drop[i], "main gave its designation up");
    }
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

void test_rendez_caught_note_handoff(void) {
    nt_handoff_body();
}

// rendez.caught_note_exit_drop -- a designation ends at its thread's exit, at
// the THREAD_EXITING commit, and the walk goes on to a thread that can take the
// note. Main, awake and designated, exits through thread_exit_self; the peer,
// asleep in an unwinding wait, is designated and unwinds.
void test_rendez_caught_note_exit_drop(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Thread *t[2];
    bool made = nt_setup(true, t);
    bool pp   = made && nt_run(t[1], 1, NT_UWAIT, true);
    bool post = pp && nt_post(g_nt_proc);
    bool tgt  = made && (nt_target(t[0]) & NT_FAM);
    if (post) nt_step(0, NT_EXIT);
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (post && !nt_done(1) && test_limit_left(&dl)) sched();
    int  peer_rc = g_nt[1].rc;
    bool down = nt_teardown(t);

    TEST_ASSERT(made && pp && post, "two threads, the peer asleep, the note posted");
    TEST_ASSERT(down, "the exited thread and the peer were reclaimed");
    TEST_ASSERT(tgt, "main, awake, was designated");
    TEST_EXPECT_EQ(peer_rc, SLEEP_NOTEINTR,
                   "main exited holding the designation: the peer was designated and unwound");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// rendez.caught_note_holder_rewake -- a claim can outlive its note, when another
// thread's tail delivers it, and its holder must still take the family's next
// note. The peer sits in a wait that holds, so main is the one thread that can
// take a note (an awake peer would be picked first). Main unwinds for one
// interrupt; the note is then taken off the queue as a peer's tail would take
// it; main blocks again in an unwinding wait, holding the claim with nothing
// queued. A second interrupt finds the family claimed,
// so no thread is picked: only the walk's re-wake of the holder ends main's
// wait (caught_target.tla BUGGY_NO_REKICK).
static void nt_holder_rewake_body(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Thread *t[2];
    bool made   = nt_setup(true, t);
    bool held   = made && nt_run(t[1], 1, NT_HWAIT, true);
    bool m1     = held && nt_run(t[0], 0, NT_UWAIT, true);
    bool post1  = m1 && nt_post(g_nt_proc);
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (post1 && !nt_done(0) && test_limit_left(&dl)) sched();
    int  rc1    = g_nt[0].rc;
    bool taken  = false;
    if (post1 && nt_done(0)) {
        struct NoteQueue *q = g_nt_proc->notes;
        struct Note got;
        spin_lock(&q->lock);
        taken = notes_dequeue_locked(g_nt_proc, NULL, &got) == 1;
        spin_unlock(&q->lock);
    }
    bool still  = taken && (nt_claim(t[0]) & NT_FAM);
    bool m2     = still && nt_run(t[0], 0, NT_UWAIT, true);
    bool post2  = m2 && nt_post(g_nt_proc);
    dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (post2 && !nt_done(0) && test_limit_left(&dl)) sched();
    bool back2  = post2 && nt_done(0);
    int  rc2    = g_nt[0].rc;
    bool peer_held = held && nt_blocked(t[1], 1) && !(nt_target(t[1]) & NT_FAM);
    bool down   = nt_teardown(t);

    TEST_ASSERT(made && held && m1 && post1,
                "the peer in a wait that holds, main asleep, the first note posted");
    TEST_ASSERT(peer_held, "the peer rode both notes out, never designated");
    TEST_ASSERT(down, "both threads returned and were reclaimed");
    TEST_EXPECT_EQ(rc1, SLEEP_NOTEINTR, "main unwound for the first note");
    TEST_ASSERT(taken && still, "the note was taken elsewhere; main still holds the claim");
    TEST_ASSERT(m2 && post2, "main blocked again holding the claim; the second note posted");
    TEST_ASSERT(back2, "the walk re-woke the holder without a release");
    TEST_EXPECT_EQ(rc2, SLEEP_NOTEINTR, "...and it unwound for the second note");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

void test_rendez_caught_note_holder_rewake(void) {
    nt_holder_rewake_body();
}

// rendez.caught_note_family_past_the_first_byte -- the paths above with usr2, whose
// bit a byte cannot hold: the word, the walk's designation, the wait entry's keep
// mask, the hand-off and the holder's re-wake. A narrowing cast in any of them turns
// the bit into 0, which compiles, and every test on a family below bit 8 stays green.
void test_rendez_caught_note_family_past_the_first_byte(void) {
    g_nt_note = NOTE_NAME_USR2;
    g_nt_fam  = 1u << NOTE_BIT_USR2;
    nt_direct_unwinds_body();
    nt_prefers_awake_body();
    nt_designee_keeps_body();
    nt_designation_closes_the_family_body();
    nt_handoff_body();
    nt_holder_rewake_body();
    g_nt_note = NOTE_NAME_INTERRUPT;
    g_nt_fam  = 1u << NOTE_BIT_INTERRUPT;
}

// rendez.caught_note_native_kicks_only -- a native Proc's waits never unwind for
// a caught note (item 11c), so its walk designates no one and wakes no one; it
// only kicks a thread that is not blocked. Two shapes, each with a Linux-Proc
// control one variable away. Both threads asleep, one in a wait that would
// unwind in a Linux Proc: the native post leaves both asleep, and the Linux
// one wakes and designates the sleeper. Main awake and the peer asleep: the
// native walk picks main and only kicks it, and the Linux one designates it.
// A designation reads as the target or, once its thread has unwound, the claim.
struct nt_native {
    bool ok, down;
    bool peer_woke;
    u8   held[2];    // designation or claim, per thread
};

static void nt_native_leg(bool linux_pheno, bool main_awake, struct nt_native *o) {
    struct Thread *t[2];
    bool made = nt_setup(linux_pheno, t);
    bool m0   = made && (main_awake || nt_run(t[0], 0, NT_HWAIT, true));
    bool p1   = m0 && nt_run(t[1], 1, NT_UWAIT, true);
    bool post = p1 && nt_post(g_nt_proc);
    o->peer_woke = post && t[1]->state != THREAD_SLEEPING;
    for (u32 i = 0; i < 2u; i++)
        o->held[i] = made ? (u8)((nt_target(t[i]) | nt_claim(t[i])) & NT_FAM) : 0;
    o->ok   = made && m0 && p1 && post;
    o->down = nt_teardown(t);
}

void test_rendez_caught_note_native_kicks_only(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct nt_native nat, lin, nat_awake, lin_awake;
    nt_native_leg(false, false, &nat);
    nt_native_leg(true,  false, &lin);
    nt_native_leg(false, true,  &nat_awake);
    nt_native_leg(true,  true,  &lin_awake);

    TEST_ASSERT(nat.ok && lin.ok && nat_awake.ok && lin_awake.ok, "every leg posted the note");
    TEST_ASSERT(nat.down && lin.down && nat_awake.down && lin_awake.down,
                "every thread was reclaimed");
    TEST_ASSERT(!nat.peer_woke, "native, both asleep: the post woke no sleeper");
    TEST_ASSERT(!nat.held[0] && !nat.held[1], "native, both asleep: the walk designated no one");
    TEST_ASSERT(lin.peer_woke && lin.held[1],
                "control: in a Linux Proc the same post designates and wakes the sleeper");
    TEST_ASSERT(!nat_awake.peer_woke, "native, main awake: the post woke no sleeper");
    TEST_ASSERT(!nat_awake.held[0] && !nat_awake.held[1],
                "native, main awake: the walk kicked main and designated no one");
    TEST_ASSERT(lin_awake.held[0] && !lin_awake.peer_woke,
                "control: in a Linux Proc the same post designates main, awake");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// rendez.caught_note_repick_fallback -- a pick that goes stale (its thread
// entered a wait that holds, or a handler, between the pick and the re-check
// under its wait_lock) is picked again, and after CAUGHT_REPICKS stale picks the
// walk wakes every thread blocked in an unwinding wait: they race for the
// claim, one unwinds, and the other re-reads its cond and sleeps on. Both
// threads sleep in unwinding waits; the stale picks are forced. The control,
// one variable away, forces one stale pick fewer: the last re-pick designates
// main, which unwinds alone while the peer sleeps on.
struct nt_repick {
    bool ok, down;
    u32  left;          // forced stale picks the walk did not consume
    u32  unwound;       // threads whose wait returned SLEEP_NOTEINTR
    bool claimed;       // ...and the one that did holds the family's claim
    bool main_unwound;
    bool other_reread;  // the thread still waiting re-read its cond, then slept
    bool other_still;   // ...or slept on and never re-read it
    u8   targets;       // designations left on either thread
};

static void nt_repick_leg(u32 stale, struct nt_repick *o) {
    struct Thread *t[2];
    bool made = nt_setup(true, t);
    bool pp   = made && nt_run(t[1], 1, NT_UWAIT, true);
    bool mp   = pp && nt_run(t[0], 0, NT_UWAIT, true);
    u32  ev[2] = { g_nt[0].evals, g_nt[1].evals };
    if (mp) (void)caught_force_stale_for_test(g_nt_proc, stale);
    bool post = mp && nt_post(g_nt_proc);
    // A thread the walk woke is off THREAD_SLEEPING until it re-reads its cond.
    bool slept[2] = { post && t[0]->state == THREAD_SLEEPING,
                      post && t[1]->state == THREAD_SLEEPING };
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (post && test_limit_left(&dl)) {
        if (nt_done(0) && nt_done(1)) break;
        if (nt_done(0) && nt_blocked(t[1], 1)) break;
        if (nt_done(1) && nt_blocked(t[0], 0)) break;
        sched();
    }
    o->left = caught_force_stale_for_test(NULL, 0);
    o->unwound = 0; o->claimed = false; o->main_unwound = false;
    o->other_reread = false; o->other_still = false; o->targets = 0;
    if (post) {
        for (u32 i = 0; i < 2u; i++) {
            if (!nt_done(i) || g_nt[i].rc != SLEEP_NOTEINTR) continue;
            o->unwound++;
            if (nt_claim(t[i]) & NT_FAM) o->claimed = true;
        }
        o->main_unwound = nt_done(0) && g_nt[0].rc == SLEEP_NOTEINTR;
        u32 w = nt_done(0) ? 1u : 0u;
        bool waits = nt_blocked(t[w], w);
        o->other_reread = waits && g_nt[w].evals > ev[w];
        o->other_still  = waits && slept[w] && g_nt[w].evals == ev[w];
        o->targets = (u8)((nt_target(t[0]) | nt_target(t[1])) & NT_FAM);
    }
    o->ok   = made && pp && mp && post;
    o->down = nt_teardown(t);
}

void test_rendez_caught_note_repick_fallback(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    const u32 n = caught_repicks_for_test();
    struct nt_repick fb, ctl;
    nt_repick_leg(n, &fb);
    nt_repick_leg(n - 1u, &ctl);

    TEST_ASSERT(fb.ok && fb.down && ctl.ok && ctl.down,
                "both legs ran and every thread was reclaimed");
    TEST_EXPECT_EQ(fb.left, 0u, "the walk went through every forced stale pick");
    TEST_EXPECT_EQ(fb.unwound, 1u, "the fallback woke both sleepers and exactly one unwound");
    TEST_ASSERT(fb.claimed, "...holding the family's claim");
    TEST_ASSERT(fb.other_reread, "the other re-read its cond and sleeps on");
    TEST_EXPECT_EQ(fb.targets, 0u, "the fallback designated no one");
    TEST_EXPECT_EQ(ctl.left, 0u, "control: the walk went through every forced stale pick");
    TEST_ASSERT(ctl.main_unwound && ctl.unwound == 1u,
                "control: the last re-pick designated main, which unwound alone");
    TEST_ASSERT(ctl.claimed, "control: ...holding the family's claim");
    TEST_ASSERT(ctl.other_still, "control: the peer slept on and never re-read its cond");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// rendez.caught_note_ends_wait4 -- signal(7)'s list (ARCH 8.8.3). wait4 is a
// listed call. A caught note ends a Linux parent's wait for a live child with
// WAIT_PID_NOTEINTR, nothing reaped; a native parent's wait rides it out and
// ends when its last child is gone (-1, the ECHILD shape).
static struct Proc *g_cwt_par;
static struct Proc *g_cwt_kid;
static bool         g_cwt_unlinked;

static long cwt_wait(void *arg) {
    (void)arg;
    int status = 0;
    return (long)wait_pid_for(-1, 0, &status);
}

static void cwt_release(void *arg) {
    (void)arg;
    proc_test_unlink(g_cwt_kid);           // no child left: the re-scan answers -1
    g_cwt_unlinked = true;
    poll_waiter_list_wake(&g_cwt_par->child_waiters);
}

static bool cwt_kid_linked(void) {
    bool linked = false;
    irq_state_t s = proc_table_lock_acquire();
    for (struct Proc *c = g_cwt_par->children; c; c = c->sibling)
        if (c == g_cwt_kid) linked = true;
    proc_table_lock_release(s);
    return linked;
}

static struct test_caught_leg cwt_leg(bool linux_pheno, bool *kid_kept) {
    g_cwt_par      = test_caught_proc(linux_pheno);
    g_cwt_kid      = g_cwt_par ? proc_alloc() : NULL;
    g_cwt_unlinked = false;
    if (g_cwt_kid) {
        g_cwt_kid->state = PROC_STATE_ALIVE;   // alive, nothing to report: the wait blocks
        proc_test_link_child(g_cwt_par, g_cwt_kid);
    }
    struct test_caught_leg leg = test_caught_run(g_cwt_kid ? g_cwt_par : NULL, cwt_wait,
                                                 NULL, cwt_release, NULL, false);
    *kid_kept = g_cwt_kid && cwt_kid_linked();
    if (leg.stranded) return leg;
    if (g_cwt_kid) {
        if (!g_cwt_unlinked) proc_test_unlink(g_cwt_kid);
        test_proc_free_drained(g_cwt_kid);
    }
    test_caught_proc_free(g_cwt_par, &leg);
    return leg;
}

void test_rendez_caught_note_ends_wait4(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    bool kept = false, ctl_kept = false;
    struct test_caught_leg leg = cwt_leg(true, &kept);
    struct test_caught_leg ctl = cwt_leg(false, &ctl_kept);

    TEST_ASSERT(leg.parked && leg.posted && leg.joined,
        "the Linux parent waited on its live child, the note posted, the wait returned");
    TEST_ASSERT(leg.on_post, "a caught note ends a Linux parent's wait4 (ARCH 8.8.3)");
    TEST_EXPECT_EQ(leg.rc, (long)WAIT_PID_NOTEINTR,
        "WAIT_PID_NOTEINTR, not the no-child -1 that viv_wait4 reports as ECHILD");
    TEST_ASSERT(kept, "nothing reaped: the child is still the parent's");
    TEST_ASSERT(ctl.parked && ctl.posted && ctl.joined,
        "control: the native parent waited, the note posted, the wait returned");
    TEST_ASSERT(ctl.rode_out, "control: woken with the note pending, the native parent waited again");
    TEST_EXPECT_EQ(ctl.rc, -1L, "control: the native wait ends when its last child is gone");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// rendez.restart_undone_on_refused_frame (ARCH 8.8.3). A restarting handler rewinds
// the call before its frame is built, so that the frame names the svc. A frame the
// copy-out then refuses leaves the note queued and armed, and a rewind that stayed
// would re-issue into a wait that unwinds again, with no handler ever run and no
// return to the program. Mapped by nothing, the stack below passes every gate in
// front of the copy-out; the NOTE_NAME_MAX stack of c3_tail stops at the first, ahead
// of the rewind, and would prove nothing.
static volatile u32  g_ru_run;
static volatile int  g_ru_rc;
static volatile u64  g_ru_elr, g_ru_x0;
static volatile bool g_ru_marked, g_ru_mark_after;
static volatile u32  g_ru_left;
static volatile bool g_ru_release;
static volatile bool g_ru_exited;
static struct Rendez g_ru_rendez;

static int ru_cond(void *arg) { (void)arg; return g_ru_release ? 1 : 0; }

static void ru_entry(void) {
    struct Thread *t = current_thread();
    t->note_interruptible = true;
    t->note_restartable   = true;
    t->note_call_x0       = 0x77u;
    t->note_call_unwound  = false;
    g_ru_run++;
    g_ru_rc = sleep_noteintr(&g_ru_rendez, ru_cond, NULL);
    t->note_interruptible = false;
    g_ru_marked = t->note_call_unwound;

    struct exception_context ctx;
    for (size_t k = 0; k < sizeof(ctx); k++) ((u8 *)&ctx)[k] = 0;
    ctx.sp      = 0x10000000u;
    ctx.elr     = 0x8000u;
    ctx.regs[0] = (u64)-(s64)T_E_INTR;
    irq_state_t s = spin_lock_irqsave(NULL);   // the tail runs masked (#713)
    notes_deliver_at_el0_return(&ctx);
    spin_unlock_irqrestore(NULL, s);
    g_ru_elr = ctx.elr;
    g_ru_x0  = ctx.regs[0];
    g_ru_mark_after = t->note_call_unwound;
    spin_lock(&t->proc->notes->lock);
    g_ru_left = t->proc->notes->count;
    spin_unlock(&t->proc->notes->lock);
    g_ru_run++;
    test_thread_park_terminal(&g_ru_exited);
}

void test_rendez_restart_undone_on_refused_frame(void) {
    static const struct viv_ksigaction hand_restart = {
        .handler = 0x4000u, .flags = VIV_SA_RESTART, .restorer = 0, .mask = 0 };
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *par = cw_linux_proc();
    TEST_ASSERT(par != NULL, "parent alloc");
    bool set = viv_sigtab_set(par->sigtab, VIV_SIGNOTE_INTERRUPT, &hand_restart);
    g_ru_run = 0; g_ru_rc = 0x7fffffff; g_ru_left = 0xffffffffu;
    g_ru_marked = false; g_ru_mark_after = true; g_ru_elr = 0; g_ru_x0 = 0;
    g_ru_release = false; g_ru_exited = false;
    rendez_init(&g_ru_rendez);
    struct Thread *t = set ? thread_create(par, ru_entry) : NULL;

    bool parked = false;
    if (t) {
        int tid = t->tid;
        ready(t);
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (!(parked = g_ru_run == 1u && test_thread_sleeping(par, tid)) &&
               test_limit_left(&dl))
            sched();
    }
    bool posted = false;
    if (parked) {
        irq_state_t s = proc_table_lock_acquire();
        posted = notes_post(par, NOTE_NAME_INTERRUPT, 0u, NULL, true) == 0;
        proc_caught_note_wake(par);
        proc_table_lock_release(s);
    }
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (posted && g_ru_run < 2u && test_limit_left(&dl)) sched();
    int  rc = g_ru_rc;
    bool ran_tail = g_ru_run >= 2u;

    bool joined = (t == NULL);
    if (t) {
        if (g_ru_run < 2u) { g_ru_release = true; (void)wakeup(&g_ru_rendez); }
        dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (g_ru_run < 2u && test_limit_left(&dl)) sched();
        if (g_ru_run >= 2u) {
            test_thread_join_last(par, &g_ru_exited);
            joined = test_proc_threads_freed(par);
        }
    }
    TEST_ASSERT(joined, "the sleeper returned and was joined");
    test_proc_free_drained(par);

    TEST_ASSERT(set, "the restarting handler row was written");
    TEST_ASSERT(parked, "the sleeper parked in an interruptible wait");
    TEST_ASSERT(posted, "the interrupt was posted");
    TEST_ASSERT(ran_tail, "the note woke it and it ran its tail");
    TEST_EXPECT_EQ(rc, SLEEP_NOTEINTR, "the caught interrupt unwinds the wait");
    TEST_ASSERT(g_ru_marked, "the unwind marked the call");
    TEST_EXPECT_EQ(g_ru_left, 1u, "no frame was built, so the note stays queued");
    TEST_EXPECT_EQ(g_ru_elr, 0x8000ull, "the rewind was undone: the pc is past the svc");
    TEST_EXPECT_EQ(g_ru_x0, (u64)-(s64)T_E_INTR, "and x0 is what the call answered");
    TEST_ASSERT(!g_ru_mark_after, "the call is over, so its mark is gone");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// rendez.tail_discards_dead_note (ARCH 8.8.3): a thread runs its tail with a
// child_exit queued. With a table governing, the default reads as ignore and the note
// goes, whether the row says default, the table was never allocated (Pouch's
// constructor), or a caught row has nobody to take it. With no table and no handler
// the note stays for the fd path: nothing has said this Proc does not read one.
static volatile u32  g_dd_left;
static volatile bool g_dd_ran;
static volatile bool g_dd_exited;

static void dd_entry(void) {
    struct Thread *t = current_thread();
    c3_tail();
    spin_lock(&t->proc->notes->lock);
    g_dd_left = t->proc->notes->count;
    spin_unlock(&t->proc->notes->lock);
    g_dd_ran = true;
    test_thread_park_terminal(&g_dd_exited);
}

#define DD_NO_TABLE      0
#define DD_DEFAULT_ROW   1
#define DD_STALE_TOKEN   2

static void dd_leg(int shape, u32 want_left, const char *why) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at leg entry");
    struct Proc *par = proc_alloc();
    TEST_ASSERT(par != NULL, "parent alloc");
    par->state = PROC_STATE_ALIVE;
    s64 row = 0;
    if (shape == DD_DEFAULT_ROW)
        row = sys_note_dispose_for_proc(par, NOTE_NAME_CHILD_EXIT, NOTE_DISP_DEFAULT, 0);
    if (shape == DD_STALE_TOKEN) {
        notes_set_handler(par, 0x4000u);
        row = sys_note_dispose_for_proc(par, NOTE_NAME_CHILD_EXIT, NOTE_DISP_CAUGHT, 0);
        __atomic_store_n(&par->handler_va, 0ull, __ATOMIC_RELEASE);
    }
    int post = notes_post(par, NOTE_NAME_CHILD_EXIT, 0u, NULL, true);
    u32 queued = par->notes->count;
    g_dd_left = 0xffffffffu; g_dd_ran = false; g_dd_exited = false;
    struct Thread *t = thread_create(par, dd_entry);
    if (t) {
        ready(t);
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (!g_dd_ran && test_limit_left(&dl)) sched();
    }
    bool ran = g_dd_ran;
    u32 left = g_dd_left;
    bool joined = (t == NULL);
    if (ran) {
        test_thread_join_last(par, &g_dd_exited);
        joined = test_proc_threads_freed(par);
    }
    TEST_ASSERT(joined, "the thread was joined");
    test_proc_free_drained(par);

    TEST_EXPECT_EQ(row, (s64)0, "the leg's disposition");
    TEST_EXPECT_EQ(post, 0, "the note was posted");
    TEST_EXPECT_EQ(queued, 1u, "and queued: only the tail may discard it");
    TEST_ASSERT(ran, "the thread ran its tail");
    TEST_EXPECT_EQ(left, want_left, why);
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

void test_rendez_tail_discards_dead_note(void) {
    dd_leg(DD_NO_TABLE, 1u, "no table, no handler: it stays for the fd path");
    dd_leg(DD_DEFAULT_ROW, 0u, "a default row with no table allocated: discarded");
    dd_leg(DD_STALE_TOKEN, 0u, "a caught row with nobody to take the note: discarded");
}

// rendez.tail_settles_an_unwound_call (ARCH 8.8.3): the tail's own call of the settle. A
// wait unwound for a note that is gone by the tail, a peer's or a row's that changed, so
// no handler runs here and the call is re-issued. notes.restart_settle has the settle's
// arms; this is that the tail reaches it, one variable from the control.
static volatile u32  g_rs_run;
static volatile u64  g_rs_elr, g_rs_x0, g_rs_ctl_elr, g_rs_ctl_x0;
static volatile bool g_rs_mark_after;
static volatile bool g_rs_exited;

static void rs_ctx(struct exception_context *ctx) {
    for (size_t k = 0; k < sizeof(*ctx); k++) ((u8 *)ctx)[k] = 0;
    ctx->sp      = 0x10000000u;
    ctx->elr     = 0x8000u;
    ctx->regs[0] = (u64)-(s64)T_E_INTR;
}

static void rs_entry(void) {
    struct Thread *t = current_thread();
    struct exception_context ctx;

    t->note_restartable  = true;
    t->note_call_x0      = 0x77u;
    t->note_call_unwound = true;
    rs_ctx(&ctx);
    irq_state_t s = spin_lock_irqsave(NULL);   // the tail runs masked (#713)
    notes_deliver_at_el0_return(&ctx);
    spin_unlock_irqrestore(NULL, s);
    g_rs_elr = ctx.elr;
    g_rs_x0  = ctx.regs[0];
    g_rs_mark_after = t->note_call_unwound;

    t->note_restartable  = true;
    t->note_call_unwound = false;
    rs_ctx(&ctx);
    s = spin_lock_irqsave(NULL);
    notes_deliver_at_el0_return(&ctx);
    spin_unlock_irqrestore(NULL, s);
    g_rs_ctl_elr = ctx.elr;
    g_rs_ctl_x0  = ctx.regs[0];

    g_rs_run++;
    test_thread_park_terminal(&g_rs_exited);
}

void test_rendez_tail_settles_an_unwound_call(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *par = proc_alloc();
    TEST_ASSERT(par != NULL, "parent alloc");
    par->state = PROC_STATE_ALIVE;
    g_rs_run = 0; g_rs_exited = false; g_rs_mark_after = true;
    g_rs_elr = g_rs_x0 = g_rs_ctl_elr = g_rs_ctl_x0 = 0;

    struct Thread *t = thread_create(par, rs_entry);
    bool joined = (t == NULL);
    if (t) {
        ready(t);
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (g_rs_run < 1u && test_limit_left(&dl)) sched();
        if (g_rs_run >= 1u) {
            test_thread_join_last(par, &g_rs_exited);
            joined = test_proc_threads_freed(par);
        }
    }
    TEST_ASSERT(t != NULL, "thread_create");
    TEST_ASSERT(joined, "the thread ran its tails and was joined");
    test_proc_free_drained(par);

    TEST_EXPECT_EQ(g_rs_elr, 0x7ffcull, "no handler ran: the call is re-issued");
    TEST_EXPECT_EQ(g_rs_x0, 0x77ull, "with its first argument back");
    TEST_ASSERT(!g_rs_mark_after, "and the mark is gone with the call");
    TEST_EXPECT_EQ(g_rs_ctl_elr, 0x8000ull, "control: no mark, no re-issue");
    TEST_EXPECT_EQ(g_rs_ctl_x0, (u64)-(s64)T_E_INTR, "control: x0 stands");
}

// rendez.native_tail_past_sak (ARCH 8.8.3): sak has no row in a table, so nothing
// says to ignore it but its default. At the head of a governed native queue it held
// every note behind it, and the wait that unwound for the caught interrupt behind it
// would see that note neither delivered nor passed. Same chain as c3, on a native Proc.
void test_rendez_native_tail_past_sak(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *par = proc_alloc();
    TEST_ASSERT(par != NULL, "parent alloc");
    par->state = PROC_STATE_ALIVE;
    notes_set_handler(par, 0x4000u);
    s64 row = sys_note_dispose_for_proc(par, NOTE_NAME_INTERRUPT, NOTE_DISP_CAUGHT, 0);
    g_c3_run = 0; g_c3_rc1 = g_c3_rc2 = 0x7fffffff; g_c3_left = 0xffffffffu;
    g_c3_release = false; g_c3_exited = false;
    rendez_init(&g_c3_rendez);
    struct Thread *t = row == 0 ? thread_create(par, c3_entry) : NULL;

    bool parked = false;
    if (t) {
        int tid = t->tid;
        ready(t);
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (!(parked = g_c3_run == 1u && test_thread_sleeping(par, tid)) &&
               test_limit_left(&dl))
            sched();
    }
    bool posted = false;
    if (parked) {
        irq_state_t s = proc_table_lock_acquire();
        int p1 = notes_post(par, NOTE_NAME_SAK, 0u, NULL, true);
        int p2 = notes_post(par, NOTE_NAME_INTERRUPT, 0u, NULL, true);
        proc_caught_note_wake(par);
        proc_table_lock_release(s);
        posted = p1 == 0 && p2 == 0;
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (g_c3_run < 3u && test_limit_left(&dl)) sched();
    }
    int rc1 = g_c3_rc1, rc2 = g_c3_rc2;
    u32 left = g_c3_left;

    bool joined = (t == NULL);
    if (t) {
        if (g_c3_run < 3u) { g_c3_release = true; (void)wakeup(&g_c3_rendez); }
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (g_c3_run < 3u && test_limit_left(&dl)) sched();
        if (g_c3_run >= 3u) {
            test_thread_join_last(par, &g_c3_exited);
            joined = test_proc_threads_freed(par);
        }
    }
    TEST_ASSERT(joined, "the sleeper returned and was joined");
    test_proc_free_drained(par);

    TEST_EXPECT_EQ(row, (s64)0, "the caught row was written");
    TEST_ASSERT(parked, "the sleeper parked in an interruptible wait");
    TEST_ASSERT(posted, "sak and interrupt were posted");
    TEST_EXPECT_EQ(rc1, SLEEP_NOTEINTR, "the caught interrupt unwinds the wait");
    TEST_EXPECT_EQ(left, 1u,
        "the tail passed sak to the caught note, which stays queued (no frame on a "
        "kernel thread)");
    TEST_EXPECT_EQ(rc2, SLEEP_NOTEINTR,
        "the retried wait unwinds again: the tail released the claim");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

// rendez.reread_wakes_a_sleeper (ARCH 8.8.3). A wait rides out a note no table has
// judged, and then a row changes what that note means. A post wakes nobody for this,
// because the post is over: the re-read owes the wake, or the wait ends only if
// something else ends it. Queued fatal, queued caught and direct fatal: each has its
// own wake to forget. The last leg posts after the row: a wait entered before the
// Proc's first row is an unwinding wait from that row on.
enum { RR_FATAL, RR_CAUGHT, RR_DIRECT, RR_LATER };
static volatile u32  g_rr_run;
static volatile int  g_rr_rc;
static volatile bool g_rr_release;
static volatile bool g_rr_exited;
static struct Rendez g_rr_rendez;

static int rr_cond(void *arg) { (void)arg; return g_rr_release ? 1 : 0; }

static void rr_entry(void) {
    struct Thread *t = current_thread();
    t->note_interruptible = true;
    g_rr_run++;
    g_rr_rc = sleep_noteintr(&g_rr_rendez, rr_cond, NULL);
    t->note_interruptible = false;
    g_rr_run++;
    test_thread_park_terminal(&g_rr_exited);
}

static void rr_leg(int leg, int want) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *par = proc_alloc();
    TEST_ASSERT(par != NULL, "parent alloc");
    par->state = PROC_STATE_ALIVE;
    notes_set_handler(par, 0x4000u);
    g_rr_run = 0; g_rr_rc = 0x7fffffff;
    g_rr_release = false; g_rr_exited = false;
    rendez_init(&g_rr_rendez);
    struct Thread *t = thread_create(par, rr_entry);

    bool parked = false;
    int tid = 0;
    if (t) {
        tid = t->tid;
        ready(t);
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (!(parked = g_rr_run == 1u && test_thread_sleeping(par, tid)) &&
               test_limit_left(&dl))
            sched();
    }
    int posted = -1;
    if (parked) {
        if (leg == RR_DIRECT) {
            posted = proc_note_thread(par, tid, NOTE_NAME_USR1, NULL);
        } else if (leg == RR_LATER) {
            posted = 0;
        } else {
            irq_state_t s = proc_table_lock_acquire();
            posted = notes_post(par, NOTE_NAME_USR1, 0u, NULL, true);
            proc_caught_note_wake(par);
            proc_table_lock_release(s);
        }
    }
    struct test_limit settle = test_limit(20000000u);
    while (posted == 0 && test_limit_left(&settle)) sched();
    bool rode_out = posted == 0 && g_rr_run == 1u && test_thread_sleeping(par, tid);

    s64 row = -1;
    if (rode_out) {
        row = leg == RR_CAUGHT || leg == RR_LATER
            ? sys_note_dispose_for_proc(par, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0)
            : sys_note_dispose_for_proc(par, NOTE_NAME_USR2, NOTE_DISP_IGNORE, 0);
        if (leg == RR_LATER) {
            irq_state_t s = proc_table_lock_acquire();
            posted = notes_post(par, NOTE_NAME_USR1, 0u, NULL, true);
            proc_caught_note_wake(par);
            proc_table_lock_release(s);
        }
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (g_rr_run < 2u && test_limit_left(&dl)) sched();
    }
    bool woke = g_rr_run >= 2u;
    int  rc   = g_rr_rc;

    bool joined = (t == NULL);
    if (t) {
        if (g_rr_run < 2u) { g_rr_release = true; (void)wakeup(&g_rr_rendez); }
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (g_rr_run < 2u && test_limit_left(&dl)) sched();
        if (g_rr_run >= 2u) {
            __atomic_store_n(&t->note_direct, 0, __ATOMIC_RELEASE);
            test_thread_join_last(par, &g_rr_exited);
            joined = test_proc_threads_freed(par);
        }
    }
    TEST_ASSERT(joined, "the sleeper returned and was joined");
    test_proc_free_drained(par);

    TEST_ASSERT(parked, "the sleeper parked in an interruptible wait");
    TEST_EXPECT_EQ(posted, 0, "the note was posted");
    TEST_ASSERT(rode_out, "with no table the handler's note leaves the wait standing");
    TEST_EXPECT_EQ(row, (s64)0, "the row was written");
    TEST_ASSERT(woke, "the re-read woke it");
    TEST_EXPECT_EQ(rc, want, "and the wait ended as the row now says");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after cleanup");
}

void test_rendez_reread_wakes_a_sleeper(void) {
    rr_leg(RR_FATAL, SLEEP_INTR);
    rr_leg(RR_CAUGHT, SLEEP_NOTEINTR);
    rr_leg(RR_DIRECT, SLEEP_INTR);
    rr_leg(RR_LATER, SLEEP_NOTEINTR);
}

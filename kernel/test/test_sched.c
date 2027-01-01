// scheduler tests (P2-Ba dispatch + P2-Bc preemption).
//
// scheduler.dispatch_smoke
//   Boot kthread creates two threads, ready()s both, calls sched(). The
//   scheduler rotates through ta → tb → boot. Each rotation increments
//   a per-thread counter; on resume, boot verifies both counters reached
//   1 (i.e., each fresh thread ran exactly once before yielding back).
//
// scheduler.runnable_count
//   sched_runnable_count returns 0 with no ready'd threads; advances
//   correctly with ready() / sched_claim_for_test().
//
// scheduler.preemption_smoke (P2-Bc)
//   Two CPU-bound threads (busy loops, no cooperative sched()) each
//   ready'd; boot waits N timer ticks. Without preemption the threads
//   would be deadlocked (no thread voluntarily yields). With
//   preemption: the timer IRQ → sched_tick → need_resched → preempt_check_irq
//   → sched() chain rotates through ta / tb / boot, each consuming
//   their slice. All three mark their turns by the clock; after the wait
//   window boot signals exit and judges them: two turns each at least,
//   nobody passed over, no turn shorter or longer than its slice.
//
// scheduler.preemption_judge
//   The judge of it, over made-up turns that are fair and that are not.

#include "test.h"

#include "../../arch/arm64/gic.h"      // gic_cpu_irq_count -- the point's witness
#include "../../arch/arm64/timer.h"
#include "../../arch/arm64/uart.h"

#include <thylacine/dtb.h>
#include <thylacine/irqfwd.h>   // the software fire source: a DETERMINISTIC pending IRQ
#include <thylacine/poll.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/seat.h>
#include <thylacine/smp.h>
#include <thylacine/spinlock.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

static volatile u32 g_test_sched_state[2];
static volatile bool g_sched_yielder_exited;

// Each yields once, and its test frees it while it is queued. Run again, which
// only a test that failed or let it go allows, it parks for the sweep rather
// than falling into the trampoline's halt, still running.
static void sched_test_thread_a(void) {
    g_test_sched_state[0]++;
    sched();
    test_kthread_park_terminal(&g_sched_yielder_exited);
}

static void sched_test_thread_b(void) {
    g_test_sched_state[1]++;
    sched();
    test_kthread_park_terminal(&g_sched_yielder_exited);
}

static void kstack_probe_entry(void);

// A thread of this suite, pinned, is placed on the runner's CPU, 0: ready() sends a
// pinned thread to its last CPU, which is 0 until it first runs. Masking IRQs keeps
// that CPU from dispatching it early; only the pin keeps a peer's idle, which steals
// at its next sched() after any wake, from taking it.
static struct Thread *sched_test_kthread(void (*entry)(void)) {
    struct Thread *t = test_kthread_create(entry);
    if (t) t->cpu_pinned = true;
    return t;
}

void test_sched_dispatch_smoke(void) {
    g_test_sched_state[0] = 0;
    g_test_sched_state[1] = 0;

    // The boot kthread is the test's "boot." Other threads in the run
    // tree from prior tests would skew our ordering — assert the tree
    // is empty before we set up.
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");

    struct Thread *ta = sched_test_kthread(sched_test_thread_a);
    struct Thread *tb = sched_test_kthread(sched_test_thread_b);
    TEST_ASSERT(ta != NULL, "thread_create(ta) failed");
    TEST_ASSERT(tb != NULL, "thread_create(tb) failed");

    ready(ta);
    ready(tb);
    TEST_EXPECT_EQ(sched_runnable_count(), 2u,
        "two ready() calls must produce two runnable");

    // Yield. Boot is granted a slice now, behind ta and tb, whose first was granted
    // at their ready(). ta runs, increments counter[0] and yields, so it is granted
    // one behind boot; tb does the same. Boot's grant is the oldest: it resumes here.
    sched();

    // #92-audit F4: ta and tb are pinned, so ready() placed both here and the
    // sched() above runs them on this CPU; the wait stays as the guard against a
    // pick order other than the one above. Wait for the observable, then assert the
    // exact count. The wait is >= 1 and the assert is == 1, so "exactly once"
    // is still what is being tested: a thread that ran twice fails the assert,
    // and the wait cannot mask it (it exits at the first increment).
    TEST_YIELD_UNTIL(g_test_sched_state[0] >= 1u && g_test_sched_state[1] >= 1u);

    TEST_EXPECT_EQ(g_test_sched_state[0], 1u,
        "ta did not run exactly once");
    TEST_EXPECT_EQ(g_test_sched_state[1], 1u,
        "tb did not run exactly once");
    TEST_EXPECT_EQ(current_thread(), kthread(),
        "current_thread is not kthread after resume");

    // ta and tb are both RUNNABLE in the tree (each suspended inside
    // its own sched() call): each is claimed off it, then freed.
    (void)test_kthread_claim_free(ta);
    (void)test_kthread_claim_free(tb);
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "tree must be empty after thread_free");
}

// ---------------------------------------------------------------------------
// scheduler.preemption_smoke (P2-Bc), scheduler.preemption_judge
// ---------------------------------------------------------------------------
//
// Two CPU-bound threads and boot share one CPU under timer-IRQ-driven preemption. Each tick
// charges current for what it ran; once its slice is over, sched() switches to the next
// runnable thread. None of the three ever gives the CPU up by itself.
//
// What this proves:
//   - timer_irq_handler -> sched_tick is wired (slices are used up).
//   - preempt_check_irq fires from the IRQ-return path (vectors.S).
//   - sched() has them take turns: nobody is passed over, and no turn is cut short or goes on
//     past its slice. By the threads' own clock reads, not by the scheduler's books.
//   - The CPU's idle thread gets nothing meanwhile.
//
// How far a loop counts says nothing of it: an emulator runs one of two equal loops four times
// as fast as the other for as long as it lives (measured 2026-12-28, TCG, 509 of 15908 rounds,
// each with equal shares of the time). Nor does the sum of what each got: 40 ms are two rounds,
// and a turn of 4 ms beside one of 6 is within any bound that two honest rounds need.

static volatile bool g_preempt_test_running;
static volatile bool g_preempt_test_exited[2];

// The turns in the order in which they were taken. `ran` leaves out what lies between two reads
// that are a tick or more apart: a host that let the CPU stand, or another thread's turn. `ticks`
// is how many were handled from its first read, at `from`, to its last.
#define PREEMPT_TEST_BOOT  2u
#define PREEMPT_TEST_TURNS 64u
struct preempt_turn { u64 first, last, ran, from, ticks; u32 who; };
static struct preempt_turn g_preempt_test_turns[PREEMPT_TEST_TURNS];
static volatile u32 g_preempt_test_nturns;
static spin_lock_t g_preempt_test_lock = SPIN_LOCK_INIT;

// A turn begins where another had the CPU last. The lock is there for its masked interrupts:
// all three are on one CPU, and a mark that is broken off halfway would go to another's turn.
static void preempt_test_mark(u32 me) {
    irq_state_t s = spin_lock_irqsave(&g_preempt_test_lock);
    const u64 now = timer_now_ns();
    const u32 n = g_preempt_test_nturns;
    struct preempt_turn *t = &g_preempt_test_turns[n ? n - 1u : 0u];
    if (n && t->who == me) {
        if (now - t->last < SCHED_TICK_NS) t->ran += now - t->last;
        t->last = now;
        t->ticks = timer_get_ticks() - t->from;
    } else if (n < PREEMPT_TEST_TURNS) {
        g_preempt_test_turns[n] = (struct preempt_turn){ .first = now, .last = now, .from = timer_get_ticks(), .who = me };
        g_preempt_test_nturns = n + 1u;
    }
    spin_unlock_irqrestore(&g_preempt_test_lock, s);
}

// What is wrong with these turns of three that want one CPU all the time; NULL if nothing is.
//
// A turn lasts from the last read of the one before to the first of the one behind: a CPU that
// stands still on either side of a switch makes it longer and never shorter. It ends at a tick,
// with half a tick or less of its slice left. How long is too long is a matter of ticks and not of
// time: an emulator can raise one late while the CPU computes on, and until it comes no scheduler
// can end a turn. And each has its next turn only behind both others.
static const char *preempt_test_judge(const struct preempt_turn *t, u32 n) {
    // In the order that is asked below, six are two for each.
    if (n < 6u) return "one of the three had fewer than two turns (preempt_check_irq not firing?)";
    for (u32 i = 0; i < n; i++) {
        if (i >= 2u && t[i].who == t[i - 2u].who) return "one of the three was passed over";
        if (t[i].ticks * SCHED_TICK_NS >= THREAD_SLICE_NS + 2u * SCHED_TICK_NS) return "a turn went on past its slice";
        // The first has a slice that was begun before, and the last is not over.
        if (i == 0 || i + 1u == n) continue;
        if (t[i + 1u].first - t[i - 1u].last < THREAD_SLICE_NS - SCHED_TICK_NS) return "a turn ended before its slice";
    }
    return NULL;
}

static void preempt_test_say(const char *why, const struct preempt_turn *t, u32 n) {
    static const char *const names[] = { " a ", " b ", " boot " };
    uart_puts("PREEMPT(");
    uart_puts(why ? why : "fair");
    uart_puts("; us, and of them running:");
    for (u32 i = 0; i < n; i++) {
        uart_puts(names[t[i].who]);
        uart_putdec((t[i].last - t[i].first) / 1000u);
        uart_puts("/");
        uart_putdec(t[i].ran / 1000u);
    }
    uart_puts(") ");
}

static void preempt_test_thread_a(void) {
    while (g_preempt_test_running) preempt_test_mark(0);
    // Exit signaled: park TERMINALLY for the reap. A bare sched() here was a
    // yield -- still RUNNABLE, stealable by an idle peer, and thread_free raced
    // the thread it had started running.
    test_kthread_park_terminal(&g_preempt_test_exited[0]);
}

static void preempt_test_thread_b(void) {
    while (g_preempt_test_running) preempt_test_mark(1);
    test_kthread_park_terminal(&g_preempt_test_exited[1]);
}

void test_sched_preemption_smoke(void) {
    // Pre-conditions.
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");

    g_preempt_test_running   = true;
    g_preempt_test_exited[0] = false;
    g_preempt_test_exited[1] = false;
    g_preempt_test_nturns    = 0;
    preempt_test_mark(PREEMPT_TEST_BOOT);

    struct Thread *ta = sched_test_kthread(preempt_test_thread_a);
    struct Thread *tb = sched_test_kthread(preempt_test_thread_b);
    TEST_ASSERT(ta != NULL, "thread_create(ta) failed");
    TEST_ASSERT(tb != NULL, "thread_create(tb) failed");

    // Both at once: where a tick ends boot's slice between the two, ta has a turn before tb is there.
    const irq_state_t masked = spin_lock_irqsave(NULL);
    ready(ta);
    ready(tb);
    spin_unlock_irqrestore(NULL, masked);
    TEST_EXPECT_EQ(sched_runnable_count(), 2u,
        "two threads ready'd into the run tree");

    // Boot has what is left of its slice, then ta one, tb one and boot again: with slices of 6
    // ticks each of them has begun its second turn, and ended it but for boot, by the 36th.
    const struct Thread *idle = sched_idle_thread(0);
    const u64 idled = __atomic_load_n(&idle->nsched, __ATOMIC_RELAXED);
    const u64 until = timer_get_ticks() + 40u;
    while (timer_get_ticks() < until) preempt_test_mark(PREEMPT_TEST_BOOT);
    preempt_test_mark(PREEMPT_TEST_BOOT);
    const u32 n = g_preempt_test_nturns;
    const bool idle_ran = __atomic_load_n(&idle->nsched, __ATOMIC_RELAXED) != idled;

    // Signal exit. Threads check on their next iteration and break. 5 ticks is generous for
    // that: they find the flag at the beginning of their next turn.
    g_preempt_test_running = false;
    timer_busy_wait_ticks(5);

    const char *const why = preempt_test_judge(g_preempt_test_turns, n);
    if (why) preempt_test_say(why, g_preempt_test_turns, n);
    TEST_ASSERT(why == NULL, "the three did not take turns, each for a slice");
    TEST_ASSERT(!idle_ran, "the idle thread had the CPU while three others wanted it");

    // Cleanup. Both threads parked terminally after exiting their loops
    // (EXITING, off the tree); the joins reap them.
    TEST_KTHREAD_JOIN(ta, &g_preempt_test_exited[0]);
    TEST_KTHREAD_JOIN(tb, &g_preempt_test_exited[1]);
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree empty after thread_free");
}

// The judge by itself, over schedules that no kernel of ours makes. All in ticks: how long a turn
// was, how many ticks its thread saw handled, and how late it first read the clock.
struct made_turn { u8 who, length, ticks, late; };

static bool preempt_test_finds(const char *want, const struct made_turn *m, u32 n) {
    struct preempt_turn t[9];
    u64 at = 1000u * SCHED_TICK_NS;
    for (u32 i = 0; i < n; i++) {
        t[i] = (struct preempt_turn){ .who = m[i].who, .first = at + m[i].late * (u64)SCHED_TICK_NS,
                                      .last = at + m[i].length * (u64)SCHED_TICK_NS, .ticks = m[i].ticks };
        at = t[i].last;
    }
    const char *got = preempt_test_judge(t, n);
    if (!want || !got) return want == got;
    while (*want && *want == *got) { want++; got++; }
    return *want == '\0';
}

#define FINDS(want, ...) \
    preempt_test_finds(want, (const struct made_turn[]){ __VA_ARGS__ }, sizeof((const struct made_turn[]){ __VA_ARGS__ }) / sizeof(struct made_turn))

void test_sched_preemption_judge(void) {
    TEST_ASSERT(FINDS(NULL, {2,3,3,0}, {0,6,6,0}, {1,6,6,0}, {2,6,6,0}, {0,6,6,0}, {1,6,6,0}, {2,1,1,0}), "fair turns are refused");
    TEST_ASSERT(FINDS(NULL, {2,3,3,0}, {0,6,6,0}, {1,6,6,0}, {2,6,6,0}, {0,6,6,0}, {1,7,7,0}, {2,6,6,0}, {0,6,6,0}, {1,2,2,0}), "a third turn of two of them is refused");
    TEST_ASSERT(FINDS(NULL, {2,3,3,0}, {0,20,1,0}, {1,6,6,0}, {2,6,6,0}, {0,6,6,0}, {1,9,4,0}, {2,1,1,0}), "a CPU that stood still is taken for the scheduler's fault");
    TEST_ASSERT(FINDS(NULL, {2,3,3,0}, {0,6,6,0}, {1,8,2,6}, {2,6,6,0}, {0,6,6,0}, {1,6,6,0}, {2,1,1,0}), "so is one that stood still at a switch");
    TEST_ASSERT(FINDS(NULL, {2,3,3,0}, {0,6,6,0}, {1,9,6,0}, {2,6,6,0}, {0,6,6,0}, {1,6,6,0}, {2,1,1,0}), "ticks that came late are taken for the scheduler's fault");
    TEST_ASSERT(FINDS("one of the three had fewer", {2,33,8,0}, {0,6,6,0}, {1,1,1,0}), "boot kept the CPU, and it passes");
    TEST_ASSERT(FINDS("one of the three had fewer", {2,3,3,0}, {0,6,6,0}, {2,6,6,0}, {0,6,6,0}, {2,6,6,0}), "one never ran, and it passes");
    TEST_ASSERT(FINDS("a turn ended before", {2,3,3,0}, {0,6,6,0}, {1,4,4,0}, {2,6,6,0}, {0,6,6,0}, {1,4,4,0}, {2,6,6,0}), "slices of 6 and 4 pass");
    TEST_ASSERT(FINDS("a turn went on", {2,3,3,0}, {0,9,8,0}, {1,6,6,0}, {2,6,6,0}, {0,9,8,0}, {1,6,6,0}, {2,1,1,0}), "slices of 9 and 6 pass");
    TEST_ASSERT(FINDS("one of the three was passed", {2,6,6,0}, {0,6,6,0}, {2,6,6,0}, {1,6,6,0}, {2,6,6,0}, {0,6,6,0}, {2,6,6,0}, {1,6,6,0}), "two turns for one of the others' pass");
    TEST_ASSERT(FINDS("one of the three was passed", {2,3,3,0}, {0,6,6,0}, {1,6,6,0}, {0,6,6,0}, {1,6,6,0}, {0,6,6,0}, {2,6,6,0}), "two take turns while the third waits, and it passes");
}
#undef FINDS

void test_sched_runnable_count(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "tree must be empty at test entry");
    TEST_EXPECT_EQ(sched_runnable_count_band(SCHED_BAND_NORMAL), 0u,
        "NORMAL band must be empty at entry");

    struct Thread *t = sched_test_kthread(sched_test_thread_a);
    TEST_ASSERT(t != NULL, "thread_create failed");

    ready(t);
    TEST_EXPECT_EQ(sched_runnable_count(), 1u,
        "ready advanced count to 1");
    TEST_EXPECT_EQ(sched_runnable_count_band(SCHED_BAND_NORMAL), 1u,
        "NORMAL band has the new thread");
    TEST_EXPECT_EQ(sched_runnable_count_band(SCHED_BAND_INTERACTIVE), 0u,
        "INTERACTIVE band is empty");

    // The claim takes it off its tree.
    (void)test_kthread_claim_free(t);
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "claiming the queued thread restored count to 0");
}

// The runnable counts read per-band counts kept under each CPU's lock, not a
// walk of trees whose threads a peer may be freeing. Each count must equal its
// tree, compared under the lock, with a thread queued and after it leaves.
void test_sched_run_counts_match_trees(void) {
    bool entry = sched_run_counts_match_trees_for_test();
    struct Thread *t = sched_test_kthread(sched_test_thread_a);
    TEST_ASSERT(t != NULL, "thread_create failed");
    ready(t);
    bool queued = sched_run_counts_match_trees_for_test();
    unsigned n  = sched_runnable_count_band(SCHED_BAND_NORMAL);
    (void)test_kthread_claim_free(t);
    bool after  = sched_run_counts_match_trees_for_test();

    TEST_ASSERT(entry, "every band's count equals its tree at entry");
    TEST_ASSERT(queued, "and with a thread queued");
    TEST_EXPECT_EQ(n, 1u, "the queued thread is counted in its band");
    TEST_ASSERT(after, "and after it left the tree");
}

// scheduler.runnable_count_excludes_idle (#857 regression)
//   sched_runnable_count() reports runnable WORK and MUST exclude
//   SCHED_BAND_IDLE. The per-CPU idle threads live in run_tree[BAND_IDLE] on
//   secondaries ("participate in the run tree like any other thread"), so a
//   count that included them reported a phantom backlog and made the
//   sched_runnable_count()==0 quiescence assertions race a secondary idle
//   thread that, under host load, sat in-tree at the check instant -- the smp8
//   "cons.* flake" (which was never console_mgr, never a kernel fault). This
//   pins the fix deterministically at smp1: a band-IDLE thread in the tree is
//   invisible to the work count yet visible to the per-band query, and a
//   band-WORK thread is still counted (so a real strand is never masked).
void test_sched_runnable_count_excludes_idle(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "work count 0 at entry");

    // SMP redesign (ARCH 8.4.2): cpu0's bootcpu_idle is a permanent in-tree
    // BAND_IDLE thread, so the IDLE band is no longer empty at baseline. This
    // test runs on cpu0/kthread and pins its threads, so no peer's idle steals
    // one, which would queue that peer's idle in its own IDLE band: the IDLE-band
    // count is stable. Assert DELTAS against the captured baseline rather than
    // absolute counts.
    unsigned base_idle = sched_runnable_count_band(SCHED_BAND_IDLE);

    struct Thread *idle_band = sched_test_kthread(sched_test_thread_a);
    TEST_ASSERT(idle_band != NULL, "thread_create failed");
    idle_band->band = SCHED_BAND_IDLE;          // mimic a per-CPU idle thread
    ready(idle_band);

    // Pre-#857 this returned 1 (idle miscounted as work) -> the smp8 flake.
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "a band-IDLE thread is NOT counted as runnable work");
    TEST_EXPECT_EQ(sched_runnable_count_band(SCHED_BAND_IDLE), base_idle + 1u,
        "the band-IDLE thread IS present in the IDLE band (baseline + 1)");

    // A real WORK thread alongside it IS counted (no masking of real strands).
    struct Thread *work = sched_test_kthread(sched_test_thread_b);
    TEST_ASSERT(work != NULL, "thread_create(work) failed");   // default band NORMAL
    ready(work);
    TEST_EXPECT_EQ(sched_runnable_count(), 1u,
        "a band-NORMAL work thread IS counted (idle excluded, work included)");

    (void)test_kthread_claim_free(work);
    (void)test_kthread_claim_free(idle_band);
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "work count 0 after free");
    TEST_EXPECT_EQ(sched_runnable_count_band(SCHED_BAND_IDLE), base_idle,
        "IDLE band back to baseline after free");
}


// =============================================================================
// P3-G: WFI-aware work-stealing tests.
// =============================================================================

// scheduler.idle_in_wfi_observability — verify the per-CPU idle_in_wfi
// flag is observable from boot. Out-of-range queries return false (not
// extinction); boot CPU stays FALSE until the first deadlock-path
// fallback fires (R12-sched); after secondaries settle into per_cpu_main's
// wfi loop, at least one reports idle_in_wfi=true.
//
// Closes part of R5-H F78 verification — the "is this peer in WFI?"
// signal that ready/wakeup consult to choose a wake target.
void test_sched_idle_in_wfi_observability(void) {
    // Out-of-range — no extinction, returns false defensively.
    TEST_EXPECT_EQ(sched_idle_in_wfi(DTB_MAX_CPUS), false,
        "out-of-range cpu_idx returns false");
    TEST_EXPECT_EQ(sched_idle_in_wfi(DTB_MAX_CPUS + 100), false,
        "way-out-of-range cpu_idx returns false");

    // SMP redesign (ARCH 8.4.2/8.4.5): idle_in_wfi(0) means "cpu0's current is
    // its idle (bootcpu_idle)." This test runs ON kthread, so cpu0's current is
    // kthread -- the last switch into kthread set the flag = (kthread==idle) =
    // FALSE. cpu0's idle runs only when kthread (or any cpu0 thread) blocks with
    // no other runnable work (e.g. virtio_blk_probe), and switching back to
    // kthread re-clears the flag. So it is FALSE whenever a non-idle thread runs
    // here.
    TEST_EXPECT_EQ(sched_idle_in_wfi(0), false,
        "boot CPU idle_in_wfi=FALSE while kthread (a non-idle thread) is running");

    // If running multi-CPU, secondaries should be in WFI by now.
    // Allow brief settle window for any in-flight ipi handling.
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    timer_busy_wait_ticks(2);

    bool any_in_wfi = false;
    for (unsigned i = 1; i < smp_cpu_count(); i++) {
        if (sched_idle_in_wfi(i)) {
            any_in_wfi = true;
            break;
        }
    }
    TEST_ASSERT(any_in_wfi,
        "at least one secondary should be in WFI after settle window");
}

static volatile u32 g_notify_test_ran;

static void notify_test_thread(void) {
    g_notify_test_ran++;
    // Reach a stable, reapable terminal (EXITING) rather than falling off the
    // end into thread_trampoline's RUNNING wfe-halt loop. With TI-4b push
    // placement a notify-enabled ready() places this thread on an idle secondary
    // that RUNS it (under the old pull model the steal often did not complete in
    // the test window, leaving it RUNNABLE on cpu0 -- the latent assumption push
    // made deterministic). sched() with state EXITING does not re-insert us; the
    // CPU switches to its idle and we sit EXITING + off-cpu, which the cleanup's
    // thread_free accepts (its on_cpu-spin covers the EXITING-but-still-on_cpu
    // window). If notify is DISABLED (the no_ipi test) this thread is never run
    // -> it stays RUNNABLE on cpu0's tree and its test claims it off; both
    // terminals are safe.
    //
    // "Both TERMINALS are safe" is not "any moment is safe": between being
    // stolen and reaching EXITING this thread is RUNNING on the peer, and
    // thread_free treats a RUNNING victim as fatal. Reaching a terminal is the
    // caller's obligation -- see the cleanup wait in
    // test_sched_notify_idle_peer_smoke, which exists because that inference
    // was once made the other way.
    (void)spin_lock_irqsave(NULL);   // thread_kthread_retire's contract: masked to sched()
    thread_kthread_retire();   // the EXITING commit, under its Proc's threads_lock
    sched();
    // Unreachable -- EXITING is never re-dispatched.
}

// Work that is made ready here reaches a peer that is parked in WFI by a kick, IPI_RESCHED:
// the peer's wfi exits and its sched() takes the work. There are three:
//   - ready() places a thread on an idle peer and kicks that (sched_notify_cpu);
//   - ready_on() queues it on this CPU, and an idle peer may steal it
//     (sched_notify_idle_peer, R5-H F78);
//   - the tick of a CPU that has more than it runs looks for one again
//     (sched_notify_idle_peer, TI-4c).
// Each is asked with the others out of the way, for any of them would hide that one is lost.
//
// Observable: g_ipi_resched_count[secondary] goes up. The gate is off while the suite
// runs, and nothing else wakes a parked secondary then.
enum kick { KICK_PLACED, KICK_QUEUED, KICK_TICK };

static bool a_peer_was_kicked(const u64 *before) {
    for (unsigned c = 1; c < DTB_MAX_CPUS; c++)
        if (g_ipi_resched_count[c] > before[c]) return true;
    return false;
}

static void an_idle_peer_is_kicked(enum kick by, const char *lost) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;

    // Settle: WAIT UNTIL a secondary is observably parked, don't just hope.
    //
    // notify_idle_peer IPIs a peer only if it observes that peer ALREADY idle
    // (sched_idle_in_wfi). So if no secondary has reached WFI by the time
    // ready() runs, NO IPI is sent -- correctly -- and the old fixed
    // timer_busy_wait_ticks(2) settle turned that lost race into a test
    // failure that looks like a broken mechanism. Observed 1-in-10 on the
    // smp4 gate under host contention.
    //
    // Spin on the real precondition instead (the task-#20 / #28 spin-until
    // idiom), so a subsequent miss is a GENUINE defect rather than a lost
    // race. The budget is ~200 ms against a ~5 ms expectation: the test phase
    // is quiescent, so a secondary parks almost immediately, and expiry means
    // something is actually wrong -- reported with its OWN message so a
    // precondition failure is never mistaken for an IPI failure, and never
    // silently skipped.
    const int SETTLE_BUDGET_TICKS = 200;
    bool any_secondary_parked = false;
    for (int i = 0; i < SETTLE_BUDGET_TICKS && !any_secondary_parked; i++) {
        for (unsigned c = 1; c < DTB_MAX_CPUS; c++) {
            if (sched_idle_in_wfi(c)) { any_secondary_parked = true; break; }
        }
        if (!any_secondary_parked) timer_busy_wait_ticks(1);
    }
    TEST_ASSERT(any_secondary_parked,
        "no secondary reached idle WFI within the settle budget "
        "(the notify precondition, not the IPI itself)");

    // Snapshot per-secondary IPI counts before.
    u64 ipi_before[DTB_MAX_CPUS];
    for (unsigned i = 0; i < DTB_MAX_CPUS; i++) {
        ipi_before[i] = g_ipi_resched_count[i];
    }

    g_notify_test_ran = 0;
    struct Thread *t = test_kthread_create(notify_test_thread);
    TEST_ASSERT(t != NULL, "thread_create failed");

    if (by == KICK_PLACED) {
        sched_set_notify_enabled(true);
        ready(t);
    } else {
        // Without a tick here in between, which would look for a peer too.
        irq_state_t s = spin_lock_irqsave(NULL);
        sched_set_notify_enabled(by == KICK_QUEUED);
        ready_on(smp_cpu_idx_self(), t);
        u64 until = timer_now_ns() + 1000ull * 1000ull * 1000ull;   // spent only on a miss
        while (by == KICK_QUEUED && !a_peer_was_kicked(ipi_before) && timer_now_ns() < until) { }
        sched_set_notify_enabled(by == KICK_TICK);
        spin_unlock_irqrestore(NULL, s);
    }

    // Wait for delivery the same way: spin until a secondary's IPI count
    // moves, rather than sampling once after a fixed 5 ticks. Same budget,
    // same reasoning -- an IPI that needs > 200 ms to land is a real defect,
    // whereas one that needs > 5 ms is just a loaded host.
    const int DELIVER_BUDGET_TICKS = 200;
    bool any_secondary_received = a_peer_was_kicked(ipi_before);
    for (int i = 0; i < DELIVER_BUDGET_TICKS && !any_secondary_received && by != KICK_QUEUED; i++) {
        timer_busy_wait_ticks(1);
        any_secondary_received = a_peer_was_kicked(ipi_before);
    }

    // Restore notify state for subsequent tests (UP-like assumption).
    sched_set_notify_enabled(false);

    // Cleanup: wait for the thread's TERMINAL, not for the IPI.
    //
    // The IPI counter is the wrong event to free on. g_ipi_resched_count
    // increments inside the IPI HANDLER -- when the secondary RECEIVES the
    // interrupt, strictly BEFORE it runs sched(), steals t, and sets it
    // RUNNING. So the deliver-wait above lands in the MIDDLE of the window it
    // appears to close, and the free two statements later can catch t RUNNING
    // on the peer. thread_free treats that as fatal BY DESIGN (#788: a RUNNING
    // victim is a kstack UAF mid-cpu_switch_context), so it extincts --
    // "thread_free of RUNNING thread", observed 1-in-10 on default-smp4.
    //
    // Two things let that stand. The spin-until pass which fixed the PREVIOUS
    // 1-in-10 red in this same test (5af01124) hardened the settle wait and the
    // deliver wait and left this third one alone; and the comment that used to
    // sit here cited "g_notify_test_ran > 0" as proof of the EXITING terminal
    // while nothing ever READ g_notify_test_ran -- it was zeroed above and
    // otherwise appeared only in that sentence. The evidence was named in prose
    // and never collected. Collect it.
    //
    // The terminal is two facts: the thread RAN (its own increment) and it has
    // LEFT dispatch (state != RUNNING). Both are needed. state != RUNNING alone
    // is still racy in the never-ran case -- a RUNNABLE t can be stolen and set
    // RUNNING between our check and thread_free's -- whereas a thread that has
    // run to EXITING is never re-dispatched (see notify_test_thread), so no CPU
    // can put it back on-dispatch behind us. state is monotonic for this thread
    // (RUNNABLE -> RUNNING -> EXITING), so a cross-CPU read cannot go backward;
    // the load is atomic-relaxed to say "polled from another CPU" rather than
    // resting on the call in the loop body to force a reload. thread_free's
    // on_cpu spin then absorbs the residual EXITING-but-still-on_cpu window,
    // which is the part it IS designed to absorb.
    //
    // Budget expiry is a genuine signal, not a tolerated miss: the thread runs on
    // the peer that was kicked or, if none was, here when this one's slice ends, so
    // 200 ms without a terminal means something is actually wrong. It reports under
    // its OWN message so a cleanup-precondition failure is never mistaken for an IPI
    // failure -- and a failed assert is a far better outcome here than the
    // extinction it replaces.
    const int TERMINAL_BUDGET_TICKS = 200;
    // EXITING, not "not RUNNING": a preemption between the thread's count and
    // its masked retire puts it back in a run tree, readied and not exited,
    // which thread_free refuses.
    bool ran = false, exited = false;
    for (int i = 0; i < TERMINAL_BUDGET_TICKS; i++) {
        ran    = (g_notify_test_ran > 0);
        exited = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_EXITING;
        if (ran && exited) break;
        timer_busy_wait_ticks(1);
    }

    // Report WHICH fact is missing. "never ran" (no steal happened) and "ran
    // but never exited" are different defects, and a single combined
    // message would make the next reader guess which one they are looking at.
    //
    // On either failure path t is deliberately NOT freed: it may still be
    // RUNNING, and thread_free extincts on precisely the condition being
    // reported -- turning a diagnosable test failure back into the kstack-UAF
    // guard we are here to avoid. The cost is one leaked kthread on an already-
    // failing boot (a failed test fails the suite, which fails the boot).
    // One that was placed on a parked peer stays there if the kick was lost.
    TEST_ASSERT(ran, any_secondary_received
        ? "readied thread never ran on the peer that was kicked, so the free "
          "precondition cannot be established"
        : lost);
    TEST_ASSERT(exited,
        "readied thread ran but never exited within budget "
        "(the free precondition, not the IPI itself)");

    thread_free(t);

    // Said last: one that is queued here runs here at the end of a slice.
    TEST_ASSERT(any_secondary_received, lost);
}

void test_sched_notify_idle_peer_smoke(void) {
    an_idle_peer_is_kicked(KICK_PLACED, "ready() kicks the idle peer that it places a thread on");
}

void test_sched_ready_here_kicks_an_idle_peer(void) {
    an_idle_peer_is_kicked(KICK_QUEUED, "ready_on() kicks an idle peer for a thread it queues here");
}

void test_sched_tick_kicks_an_idle_peer(void) {
    an_idle_peer_is_kicked(KICK_TICK, "the tick of a CPU with more than it runs kicks an idle peer");
}

// scheduler.notify_disabled_no_ipi — when notify is disabled (default
// during in-kernel tests), ready() does NOT send IPI to peers. Tests
// that assume UP-like consumer-runs-on-readier semantics keep working.
void test_sched_notify_disabled_no_ipi(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;

    // Ensure disabled (the default state during tests).
    sched_set_notify_enabled(false);

    timer_busy_wait_ticks(2);

    u64 ipi_before[DTB_MAX_CPUS];
    for (unsigned i = 0; i < DTB_MAX_CPUS; i++) {
        ipi_before[i] = g_ipi_resched_count[i];
    }

    // ready a thread; with notify disabled, no IPI should fire.
    g_notify_test_ran = 0;
    struct Thread *t = sched_test_kthread(notify_test_thread);
    TEST_ASSERT(t != NULL, "thread_create failed");
    ready(t);

    // Settle. With notify off the placement sends no IPI.
    timer_busy_wait_ticks(3);

    // Aggregate IPI counts across all secondaries; none should have
    // changed (timer-driven IRQs don't trigger IPI; only explicit
    // gic_send_ipi does, which only happens via notify_idle_peer
    // when enabled, or in tests that explicitly send).
    u64 total_delta = 0;
    for (unsigned i = 1; i < DTB_MAX_CPUS; i++) {
        if (g_ipi_resched_count[i] > ipi_before[i]) {
            total_delta += g_ipi_resched_count[i] - ipi_before[i];
        }
    }
    TEST_EXPECT_EQ(total_delta, 0u,
        "no secondary IPIs fired with notify disabled");

    // Cleanup. Pinned, the thread is still on this CPU's tree, or ran here to its
    // exit: no peer's idle, whose WFI may end with no IPI, can have taken it.
    // The claim takes it off the tree, or it has exited.
    (void)test_kthread_claim_free(t);
}

static volatile u32 g_np_b_ran;
static volatile u32 g_np_b_cpu;
static volatile u32 g_np_go;
static volatile u32 g_np_t_ran;
static volatile u32 g_np_t_cpu;

static void np_blocker_thread(void) {
    // Pushed here, this thread was dispatched by the IPI's IRQ-return
    // preemption, so at its exit the idle would resume OUTSIDE the park and its
    // next park's sched() would steal anyway. One yield: the idle runs, comes
    // round, and its next park's own sched() picks this thread back up from the
    // local tree -- so the exit below lands the idle inside the park, past that
    // sched(), the one path with no steal of its own.
    sched();
    g_np_b_cpu = smp_cpu_idx_self();
    __atomic_store_n(&g_np_b_ran, 1u, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&g_np_go, __ATOMIC_ACQUIRE)) { }
    (void)spin_lock_irqsave(NULL);
    thread_kthread_retire();   // wakes nothing: no other CPU is woken by this exit
    sched();
}

static void np_victim_thread(void) {
    g_np_t_cpu = smp_cpu_idx_self();
    __atomic_store_n(&g_np_t_ran, 1u, __ATOMIC_RELEASE);
    (void)spin_lock_irqsave(NULL);
    thread_kthread_retire();
    sched();
}

// A thread this test started has committed EXITING, so thread_free takes it. "Not
// RUNNING" would not do: a preemption between the thread's ran store and its
// masked retire puts it back in a run tree, readied and not exited (the
// notify_idle_peer_smoke cleanup rule).
static bool np_wait_terminal(struct Thread *t, volatile u32 *ran) {
    for (int i = 0; i < 200; i++) {
        if (__atomic_load_n(ran, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_EXITING)
            return true;
        timer_busy_wait_ticks(1);
    }
    return false;
}

// Every online secondary in WFI. idle_in_wfi is also true from a switch to the
// idle until its next WFI, across an unmasked stretch, so no secondary may take
// an IRQ across two cpu0 ticks either.
static bool np_secondaries_in_wfi(void) {
    unsigned n = smp_cpu_count();
    u64 irqs[DTB_MAX_CPUS];
    for (unsigned c = 1; c < n && c < DTB_MAX_CPUS; c++) {
        if (!sched_idle_in_wfi(c)) return false;
        irqs[c] = gic_cpu_irq_count(c);
    }
    timer_busy_wait_ticks(2);
    for (unsigned c = 1; c < n && c < DTB_MAX_CPUS; c++)
        if (!sched_idle_in_wfi(c) || gic_cpu_irq_count(c) != irqs[c]) return false;
    return true;
}

// scheduler.idle_park_steals_before_parking -- a CPU whose real thread blocks
// reaches its idle through pick_next's in-tree idle, and must try to steal a
// peer's queued thread before it parks (the newidle pull in sched_idle_park).
// The blocker is first made a thread the park's own sched() dispatched (its
// yield), since only then does its exit resume the idle inside the park.
// Nothing else may move the victim: secondaries have no timer in the test
// phase (only an IPI wakes them), the victim is queued on cpu0 with notify OFF
// (no push, no kick IPI), the blocker's exit wakes no one, and cpu0 holds IRQs
// masked through the window (no tick: neither its overload kick nor a
// preemption can run the victim). Without the pull the secondary parks over it
// and it does not run at all in the window.
// The victim has run before, as far as the scheduler can tell, and is in the middle
// of a slice: the move must cost it neither the key nor what is left, nor give it
// any back. What is left is more than a slice, so no stall of the CPU uses it up.
void test_sched_idle_park_steals_before_parking(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    bool parked = false;
    for (int i = 0; i < 100 && !parked; i++)
        parked = np_secondaries_in_wfi();
    TEST_ASSERT(parked, "the secondaries did not all settle in WFI within the budget (precondition)");

    g_np_b_ran = 0; g_np_b_cpu = DTB_MAX_CPUS; g_np_go = 0; g_np_t_ran = 0; g_np_t_cpu = DTB_MAX_CPUS;
    struct Thread *b = test_kthread_create(np_blocker_thread);
    TEST_ASSERT(b != NULL, "thread_create(blocker) failed");
    struct Thread *t = test_kthread_create(np_victim_thread);
    if (t == NULL) thread_free(b);   // never readied: nothing can be running it
    TEST_ASSERT(t != NULL, "thread_create(victim) failed");
    const s64 t_key = (s64)timer_now_ns(), t_left = 10ll * 1000 * 1000 * 1000;
    t->nsched = 1;
    t->vd_t = t_key;
    t->slice_remaining = t_left;

    // The blocker goes to an idle secondary by push placement and holds it.
    sched_set_notify_enabled(true);
    ready(b);
    for (int i = 0; i < 200 && !__atomic_load_n(&g_np_b_ran, __ATOMIC_ACQUIRE); i++)
        timer_busy_wait_ticks(1);
    sched_set_notify_enabled(false);
    u32 bcpu = g_np_b_cpu;

    bool window = false;
    if (g_np_b_ran && bcpu != 0 && bcpu < DTB_MAX_CPUS) {
        irq_state_t s = spin_lock_irqsave(NULL);
        ready(t);                        // notify off: cpu0's own tree, no IPI
        sched_set_notify_enabled(true);  // the pull is production-gated
        __atomic_store_n(&g_np_go, 1u, __ATOMIC_RELEASE);
        u64 c0 = timer_get_counter(), budget = timer_freq_hz();   // 1 s, spent only on a miss
        while (!__atomic_load_n(&g_np_t_ran, __ATOMIC_ACQUIRE) &&
               timer_get_counter() - c0 < budget) { }
        sched_set_notify_enabled(false);
        spin_unlock_irqrestore(NULL, s);
        window = true;
    } else {
        __atomic_store_n(&g_np_go, 1u, __ATOMIC_RELEASE);   // let a misplaced blocker exit
        ready(t);
    }
    u32 ran_in_window = window ? __atomic_load_n(&g_np_t_ran, __ATOMIC_ACQUIRE) : 0u;
    u32 tcpu = g_np_t_cpu;

    // Cleanup before the verdict, so a red leaves no thread RUNNING behind. In
    // the red case the victim still sits in cpu0's tree; cpu0's tick, live
    // again, runs it there and it exits.
    bool b_done = np_wait_terminal(b, &g_np_b_ran);
    bool t_done = np_wait_terminal(t, &g_np_t_ran);
    if (b_done) thread_free(b);
    s64 key = 0, left = 0, ran = 0;
    if (t_done) {
        // EXITING is set before the switch that charges it.
        while (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) { }
        key = t->vd_t;
        left = t->slice_remaining;
        ran = (s64)t->run_ns;
        thread_free(t);
    }

    TEST_ASSERT(window, "the blocker did not land on a secondary (push placement precondition)");
    TEST_ASSERT(ran_in_window,
        "an idle CPU parked over a peer's stealable thread: the victim queued on cpu0 never ran "
        "while the secondary went idle (no steal before the park)");
    TEST_EXPECT_EQ(tcpu, bcpu, "the victim ran on the secondary whose blocker exited (stolen at its park)");
    TEST_ASSERT(b_done && t_done, "a test thread did not reach EXITING within budget (cleanup precondition)");
    TEST_EXPECT_EQ(key, t_key, "the stolen thread kept its place");
    TEST_ASSERT(ran > 0, "premise: it was charged for its run");
    TEST_EXPECT_EQ(left, t_left - ran, "and its slice: only what it ran came off");
}

// A CPU that its host does not run takes no interrupt, and stays marked idle if it was. Here
// a thread holds each such CPU with its interrupts masked, and may say that it is idle, until
// it is let go.
static volatile u32 g_deaf_on, g_deaf_go;     // the first: a bit for each CPU that is deaf
static volatile u32 g_deaf_placed;            // every holder was placed, and its CPU told
static u32 g_deaf_idle;                       // the ones that say that they are idle
static struct Thread *g_deaf[DTB_MAX_CPUS];
static volatile u32 g_df_ran, g_df_cpu, g_df_while_deaf;

static void deaf_thread(void) {
    unsigned cpu = smp_cpu_idx_self();
    while (!__atomic_load_n(&g_deaf_placed, __ATOMIC_ACQUIRE)) { }
    (void)spin_lock_irqsave(NULL);
    u32 me = 1u << cpu;
    if (g_deaf_idle & me) sched_say_idle_for_test(cpu, true);
    __atomic_fetch_or(&g_deaf_on, me, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&g_deaf_go, __ATOMIC_ACQUIRE)) { }
    thread_kthread_retire();
    sched();
}

static void deaf_waiter_thread(void) {
    g_df_cpu = smp_cpu_idx_self();
    g_df_while_deaf = !__atomic_load_n(&g_deaf_go, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_df_ran, 1u, __ATOMIC_RELEASE);
    (void)spin_lock_irqsave(NULL);
    thread_kthread_retire();
    sched();
}

static u32 deaf_all_peers(void) {
    return ((1u << smp_cpu_count()) - 1u) & ~1u;
}

// The CPUs in `which` deaf, and those in `idle` marked idle. Pinned, so that no other CPU
// takes the thread that is to hold one while that one is slow to come for it.
static bool deafen(u32 which, u32 idle) {
    bool all = true;
    for (int i = 0; i < 100; i++)
        if (np_secondaries_in_wfi()) break;
    g_deaf_on = g_deaf_go = g_deaf_placed = 0;
    g_deaf_idle = idle;
    for (unsigned c = 0; c < DTB_MAX_CPUS; c++) {
        g_deaf[c] = which >> c & 1u ? sched_test_kthread(deaf_thread) : NULL;
        if (g_deaf[c]) ready_on(c, g_deaf[c]);
    }
    __atomic_store_n(&g_deaf_placed, 1u, __ATOMIC_RELEASE);
    for (int i = 0; i < 200 && __atomic_load_n(&g_deaf_on, __ATOMIC_ACQUIRE) != which; i++) timer_busy_wait_ticks(1);
    if (__atomic_load_n(&g_deaf_on, __ATOMIC_ACQUIRE) != which) return false;
    for (unsigned c = 0; c < DTB_MAX_CPUS; c++)
        if (which >> c & 1u) all &= sched_idle_in_wfi(c) == (idle >> c & 1u);
    return all;
}

static bool undeafen(void) {
    bool all = true;
    __atomic_store_n(&g_deaf_go, 1u, __ATOMIC_RELEASE);
    for (unsigned c = 0; c < DTB_MAX_CPUS; c++) {
        if (!g_deaf[c]) continue;
        bool done = np_wait_terminal(g_deaf[c], &g_deaf_on);
        if (done) thread_free(g_deaf[c]);
        all &= done;
    }
    return all;
}

static u32 deaf_other_kicks(void) {
    u64 sum = 0;
    for (unsigned c = 2; c < DTB_MAX_CPUS; c++) sum += g_ipi_resched_count[c];
    return (u32)sum;
}

// CPU 1 deaf, the others parked, and a thread queued on `on`: does an idle CPU come for it
// while this one is busy? A `pinned` one it could not take, and must not be woken for. When
// the host stops the others too, this CPU takes the thread and cannot run it: that asks
// nothing, and there is another try, unless it was the `last`.
static bool g_df_again;
static void deaf_peer_try(bool says_idle, unsigned on, bool pinned, const char *lost, bool last) {
    g_df_ran = g_df_while_deaf = 0;
    g_df_cpu = DTB_MAX_CPUS;
    struct Thread *t = pinned ? sched_test_kthread(deaf_waiter_thread) : test_kthread_create(deaf_waiter_thread);
    TEST_ASSERT(t != NULL, "thread_create(waiter) failed");

    spin_preempt_inc();                 // the ticks go on here, and nothing else runs here
    bool deaf = deafen(1u << 1, says_idle ? 1u << 1 : 0u);

    // The gate is shut while the thread is queued, so that the tick alone has the word.
    irq_state_t s = spin_lock_irqsave(NULL);
    // By a clock of the test's own CPU 1 had its last tick at `now`, and is called by the
    // first look behind that if it counts as idle.
    const u64 ms = 1000ull * 1000ull, now = timer_now_ns();
    sched_seen_for_test(1, 0, now);
    bool before = sched_peer_is_late_for_test(now + 5u * ms);
    ready_on(on, t);
    bool first = sched_peer_is_late_for_test(now + ms), second = sched_peer_is_late_for_test(now + 3u * ms);
    u32 kicks = deaf_other_kicks();
    sched_set_notify_enabled(true);
    spin_unlock_irqrestore(NULL, s);
    int ticks = pinned ? 20 : 1000;     // the second is spent only on a miss
    bool here = false;
    for (int i = 0; i < ticks && !here && !__atomic_load_n(&g_df_ran, __ATOMIC_ACQUIRE); i++) {
        timer_busy_wait_ticks(1);
        here = on != 0u && sched_queued_on_for_test(0, t);
    }
    sched_set_notify_enabled(false);
    kicks = deaf_other_kicks() - kicks;
    bool ran = __atomic_load_n(&g_df_ran, __ATOMIC_ACQUIRE);
    bool d_done = undeafen();
    spin_preempt_dec();

    bool t_done = np_wait_terminal(t, &g_df_ran);
    if (t_done) thread_free(t);
    g_df_again = here && t_done && d_done && !last;
    if (g_df_again) return;
    TEST_ASSERT(deaf, "premise: CPU 1 was deaf, and counted as idle if it said so");
    TEST_ASSERT(d_done && t_done, "control: both threads ended once CPU 1 was let go");
    TEST_ASSERT(!before, "control: a deaf peer with nothing queued is not late");
    TEST_ASSERT(!first, "a peer that was seen just now, or is called only now, is late");
    TEST_EXPECT_EQ(second, on == 1u && !pinned, "a peer is late with a thread that another could run");
    if (pinned) {
        TEST_ASSERT(!ran, "premise: a pinned thread waited for its CPU");
        TEST_EXPECT_EQ(kicks, 0u, lost);
        return;
    }
    TEST_ASSERT(ran && g_df_while_deaf, lost);
    TEST_ASSERT(g_df_cpu >= 2u, "and it was an idle peer that came for it");
}

static void with_a_deaf_peer(bool says_idle, unsigned on, bool pinned, const char *lost) {
    if (!test_requires(smp_cpu_count() >= 3, "thylacine.smp", 0, true, "fewer than three CPUs are online"))
        return;
    int tries = 0;
    do {
        g_df_again = false;
        deaf_peer_try(says_idle, on, pinned, lost, ++tries == 3);
    } while (g_df_again);
}

// scheduler.a_deaf_peer_keeps_no_kick -- a thread queued behind the one that runs here.
void test_sched_a_deaf_peer_keeps_no_kick(void) {
    with_a_deaf_peer(true, 0, false, "a peer that does not come is told, and none of the others");
}

// scheduler.a_deaf_peers_thread_is_fetched -- a thread placed on the deaf CPU itself.
void test_sched_a_deaf_peers_thread_is_fetched(void) {
    with_a_deaf_peer(true, 1, false, "a thread placed on a CPU that does not come waits for that CPU");
}

// scheduler.a_deaf_peers_backlog_is_fetched -- one queued behind the thread that the deaf
// CPU runs, with no tick there to say so.
void test_sched_a_deaf_peers_backlog_is_fetched(void) {
    with_a_deaf_peer(false, 1, false, "a thread behind the one that a deaf CPU runs waits for that CPU");
}

// scheduler.nobody_comes_for_a_deaf_peers_own -- one that only the deaf CPU can run.
void test_sched_nobody_comes_for_a_deaf_peers_own(void) {
    with_a_deaf_peer(true, 1, true, "a peer is woken for a thread that it cannot take");
}

// No peer comes at all: a thread that waits on CPU 1, which counts as idle, is this CPU's
// to run, busy as it is. The others are busy, or idle and as deaf.
static void with_no_peer_that_comes(bool others_idle, const char *lost) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    g_df_ran = g_df_while_deaf = 0;
    g_df_cpu = DTB_MAX_CPUS;
    struct Thread *t = test_kthread_create(deaf_waiter_thread), *u = test_kthread_create(deaf_waiter_thread);
    if (t == NULL || u == NULL) {
        if (t) thread_free(t);
        if (u) thread_free(u);
    }
    TEST_ASSERT(t != NULL && u != NULL, "thread_create(waiters) failed");

    spin_preempt_inc();
    bool deaf = deafen(deaf_all_peers(), others_idle ? deaf_all_peers() : 1u << 1);
    irq_state_t s = spin_lock_irqsave(NULL);
    bool empty = !sched_cpu_has_queued_work_for_test(0);
    ready_on(1, t);
    sched_set_notify_enabled(true);
    bool here = false;
    if (!others_idle) {
        ready(u);
        here = sched_cpu_has_queued_work_for_test(0);
    }
    spin_unlock_irqrestore(NULL, s);
    for (int i = 0; i < 1000 && sched_cpu_has_queued_work_for_test(1); i++) timer_busy_wait_ticks(1);
    unsigned next = sched_target_for_test(u, false);
    sched_set_notify_enabled(false);
    bool taken = !sched_cpu_has_queued_work_for_test(1) && sched_cpu_has_queued_work_for_test(0);
    if (others_idle) ready_on(0, u);
    bool d_done = undeafen();
    spin_preempt_dec();

    bool t_done = np_wait_terminal(t, &g_df_ran), u_done = np_wait_terminal(u, &g_df_ran);
    if (t_done) thread_free(t);
    if (u_done) thread_free(u);
    TEST_ASSERT(deaf && empty, "premise: no peer came for anything, and nothing was queued here");
    TEST_ASSERT(d_done && t_done && u_done, "control: every thread ended once the peers were let go");
    if (!others_idle) TEST_ASSERT(here, "an idle CPU with a thread that it has not come for is given a second");
    TEST_ASSERT(taken, lost);
    TEST_EXPECT_EQ(next, 0u, "a CPU that was called and did not come is given another thread");
}

// scheduler.a_busy_cpu_takes_a_deaf_peers_thread
void test_sched_a_busy_cpu_takes_a_deaf_peers_thread(void) {
    with_no_peer_that_comes(false, "a thread waits for a CPU that does not come, and nobody is idle");
}

// scheduler.a_busy_cpu_takes_it_when_nobody_comes -- each idle peer was called.
void test_sched_a_busy_cpu_takes_it_when_nobody_comes(void) {
    with_no_peer_that_comes(true, "a thread waits for a CPU that does not come, and those that were told do not either");
}

// The looks of a busy CPU's tick at its peers, by a clock of the test's own, so that no host
// has a say in what they find. Every peer is deaf and marked idle, and a thread waits on
// CPU 1 that nobody was called for. How many looks until that queue has been taken, and how
// many more until the other one.
struct deaf_case {
    u64 apart;                  // from one look to the next, or 0 for a tick
    bool second;                // a thread waits on CPU 2 too
    unsigned held;              // the look at which another CPU holds the lock of CPU 1's queue
    unsigned away;              // at which CPU 2 is not marked idle: it has come, and rests again behind it
    unsigned again;             // right before which CPU 2 has come, rests, and is called by another CPU
};
struct deaf_looks {
    bool ok;
    unsigned first, more;
    bool called;                // CPU 1 got an interrupt, which nobody but the looks sent it
};

static struct deaf_looks deaf_count_looks(struct deaf_case c) {
    struct deaf_looks r = {0};
    struct Thread *t = test_kthread_create(deaf_waiter_thread);
    struct Thread *u = c.second ? test_kthread_create(deaf_waiter_thread) : NULL;
    if (t == NULL || (c.second && u == NULL)) {
        if (t) thread_free(t);
        if (u) thread_free(u);
        return r;
    }
    g_df_ran = 0;
    spin_preempt_inc();
    bool deaf = deafen(deaf_all_peers(), deaf_all_peers());
    u64 kicks = g_ipi_resched_count[1];
    irq_state_t s = spin_lock_irqsave(NULL);
    u64 at = timer_now_ns();
    ready_on(1, t);
    if (u) ready_on(2, u);
    sched_set_notify_enabled(true);
    unsigned looks = 0, last = 0;
    while (!last && looks < 40u) {
        looks++;
        at += c.apart ? c.apart : 1000ull * 1000ull;
        if (looks == c.away) sched_say_idle_for_test(2, false);
        if (c.away && looks == c.away + 1u) sched_say_idle_for_test(2, true);
        if (looks == c.again) sched_seen_for_test(2, at - 1u, at);
        sched_help_late_peers_for_test(at, looks == c.held ? 1u : DTB_MAX_CPUS);
        bool one = !sched_cpu_has_queued_work_for_test(1), two = !sched_cpu_has_queued_work_for_test(2);
        if (!r.first && (one || (u && two))) r.first = looks;
        if (one && two) last = looks;
    }
    r.more = last - r.first;
    sched_set_notify_enabled(false);
    spin_unlock_irqrestore(NULL, s);
    bool all = undeafen();
    for (int i = 0; i < 100 && g_ipi_resched_count[1] == kicks; i++) timer_busy_wait_ticks(1);
    r.called = g_ipi_resched_count[1] != kicks;
    spin_preempt_dec();
    bool t_done = np_wait_terminal(t, &g_df_ran), u_done = !u || np_wait_terminal(u, &g_df_ran);
    if (t_done) thread_free(t);
    if (u && u_done) thread_free(u);
    r.ok = deaf && all && t_done && u_done && last;
    return r;
}

// scheduler.the_idle_are_told_before_a_queue_is_taken -- one look calls the CPU that has the
// queue, one each of the other idle ones, and at the next this one takes it.
void test_sched_the_idle_are_told_before_a_queue_is_taken(void) {
    if (!test_requires(smp_cpu_count() >= 3, "thylacine.smp", 0, true, "fewer than three CPUs are online"))
        return;
    struct deaf_looks r = deaf_count_looks((struct deaf_case){0});
    TEST_ASSERT(r.ok, "control: every peer was deaf, the queue was taken, and every thread ended");
    TEST_EXPECT_EQ(r.first, smp_cpu_count(), "each other idle CPU is told once before the queue is taken");
    TEST_ASSERT(r.called, "an idle CPU with a thread that nobody called it for is not called");
}

// scheduler.a_second_late_queue_costs_one_look_more
void test_sched_a_second_late_queue_costs_one_look_more(void) {
    if (!test_requires(smp_cpu_count() >= 4, "thylacine.smp", 0, true, "fewer than four CPUs are online"))
        return;
    struct deaf_looks r = deaf_count_looks((struct deaf_case){ .second = true });
    TEST_ASSERT(r.ok, "control: every peer was deaf, both queues were taken, and every thread ended");
    TEST_EXPECT_EQ(r.first, smp_cpu_count() - 1u, "premise: the first waited until the others had been told");
    TEST_EXPECT_EQ(r.more, 1u, "for a second queue the others are told all over again");
}

// scheduler.one_that_has_been_by_is_told_again -- CPU 2 is told, comes, and rests again.
void test_sched_one_that_has_been_by_is_told_again(void) {
    if (!test_requires(smp_cpu_count() >= 4, "thylacine.smp", 0, true, "fewer than four CPUs are online"))
        return;
    struct deaf_looks r = deaf_count_looks((struct deaf_case){ .away = 3 });
    TEST_ASSERT(r.ok, "control: every peer was deaf, the queue was taken, and every thread ended");
    TEST_EXPECT_EQ(r.first, smp_cpu_count() + 1u, "a CPU that came and went counts as one that does not come");
}

// scheduler.a_held_lock_costs_a_look_alone -- a look that met one undoes none before it.
void test_sched_a_held_lock_costs_a_look_alone(void) {
    if (!test_requires(smp_cpu_count() >= 3, "thylacine.smp", 0, true, "fewer than three CPUs are online"))
        return;
    struct deaf_looks r = deaf_count_looks((struct deaf_case){ .held = 3 });
    TEST_ASSERT(r.ok, "control: every peer was deaf, the queue was taken, and every thread ended");
    TEST_EXPECT_EQ(r.first, smp_cpu_count() + 1u, "a look that met a held lock costs itself alone");
}

// scheduler.a_pause_costs_no_look -- the host stops this CPU behind each of its looks. What
// it needs is as many of them, not as many in a row.
void test_sched_a_pause_costs_no_look(void) {
    if (!test_requires(smp_cpu_count() >= 3, "thylacine.smp", 0, true, "fewer than three CPUs are online"))
        return;
    struct deaf_looks r = deaf_count_looks((struct deaf_case){ .apart = 10u * SCHED_LATE_NS });
    TEST_ASSERT(r.ok, "control: every peer was deaf, the queue was taken, and every thread ended");
    TEST_EXPECT_EQ(r.first, smp_cpu_count(), "a CPU that its host stops now and then begins anew each time");
}

// scheduler.one_that_was_called_just_now_is_waited_for -- it may be about to come.
void test_sched_one_that_was_called_just_now_is_waited_for(void) {
    if (!test_requires(smp_cpu_count() >= 3, "thylacine.smp", 0, true, "fewer than three CPUs are online"))
        return;
    struct deaf_looks r = deaf_count_looks((struct deaf_case){ .again = smp_cpu_count() });
    TEST_ASSERT(r.ok, "control: every peer was deaf, the queue was taken, and every thread ended");
    TEST_EXPECT_EQ(r.first, smp_cpu_count() + 1u, "a queue is taken while an idle CPU is on its way to it");
}

// Where this CPU would place a thread that it wakes, in time and late: `slept` says whether
// that thread's deadline passed. Every peer is deaf and marked idle, and was called when
// `called` says, or not at all if that is 0.
static struct { unsigned in_time, late; bool deaf; } g_df_place;
static void deaf_place(u64 called, bool slept, struct Thread *t) {
    for (unsigned c = 1; c < smp_cpu_count(); c++) sched_seen_for_test(c, called, 1);
    t->sleep_timedout = slept;
    g_df_place.in_time = sched_target_for_test(t, false);
    g_df_place.late = sched_target_for_test(t, true);
}

// scheduler.a_called_cpu_gets_nothing_more -- a thread placed on an idle CPU calls it. Behind
// that nothing more is placed there, but the overflow of a CPU that is late with its
// sleepers, and that only while the called one may still come.
void test_sched_a_called_cpu_gets_nothing_more(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    struct Thread *t = test_kthread_create(deaf_waiter_thread), *u = test_kthread_create(deaf_waiter_thread);
    if (t == NULL || u == NULL) {
        if (t) thread_free(t);
        if (u) thread_free(u);
    }
    TEST_ASSERT(t != NULL && u != NULL, "thread_create(waiters) failed");
    g_df_ran = 0;
    spin_preempt_inc();
    bool deaf = deafen(deaf_all_peers(), deaf_all_peers());
    irq_state_t s = spin_lock_irqsave(NULL);
    sched_set_notify_enabled(true);
    // Called in ten seconds is called just now, however long the host stops this CPU here.
    const u64 just_now = timer_now_ns() + 10ull * 1000 * 1000 * 1000, long_ago = 1;
    deaf_place(0, false, u);
    unsigned free_in_time = g_df_place.in_time, free_late = g_df_place.late;
    deaf_place(just_now, false, u);
    unsigned woken_in_time = g_df_place.in_time, woken_late = g_df_place.late;
    deaf_place(just_now, true, u);
    unsigned slept_in_time = g_df_place.in_time, slept_late = g_df_place.late;
    deaf_place(long_ago, true, u);
    unsigned away_in_time = g_df_place.in_time, away_late = g_df_place.late;
    u->sleep_timedout = false;
    sched_seen_for_test(1, 0, 1);
    ready_on(1, t);
    bool called = sched_called_for_test(1) != 0;
    sched_set_notify_enabled(false);
    ready_on(0, u);
    spin_unlock_irqrestore(NULL, s);
    bool d_done = undeafen();
    spin_preempt_dec();
    bool t_done = np_wait_terminal(t, &g_df_ran), u_done = np_wait_terminal(u, &g_df_ran);
    if (t_done) thread_free(t);
    if (u_done) thread_free(u);
    TEST_ASSERT(deaf && d_done && t_done && u_done, "control: every peer was deaf, and every thread ended");
    TEST_ASSERT(free_in_time != 0u && free_late != 0u, "premise: an idle CPU that nobody called gets the thread");
    TEST_ASSERT(called, "a thread is placed on an idle CPU, and that does not count as called");
    TEST_ASSERT(!woken_in_time && !slept_in_time, "a CPU that was called gets a second thread");
    TEST_ASSERT(slept_late != 0u, "a late CPU keeps the sleeper that no idle one is left for");
    TEST_EXPECT_EQ(woken_late, 0u, "a late CPU gives a thread away that it did not wake late");
    TEST_ASSERT(!away_in_time && !away_late, "a sleeper is put behind another on a CPU that stays away");
}

// What a CPU that came late takes from the peer that it gave its sleeper to. That was called just
// now: it may have come, counting as idle no more, and not looked yet. Then it stays away, or this
// CPU came late a while ago.
static void deaf_take_back(bool away, const char *lost) {
    struct Thread *t = test_kthread_create(deaf_waiter_thread);
    TEST_ASSERT(t != NULL, "thread_create(waiter) failed");
    g_df_ran = 0;
    spin_preempt_inc();
    bool deaf = deafen(1u << 1, 1u << 1);
    irq_state_t s = spin_lock_irqsave(NULL);
    sched_say_idle_for_test(1, false);
    sched_seen_for_test(1, 0, timer_now_ns());
    sched_set_notify_enabled(true);
    ready_on(1, t);
    sched_set_notify_enabled(false);
    bool noted = sched_called_for_test(1) != 0u;
    // In ten seconds is just now, however long the host stops this CPU here.
    const u64 just_now = timer_now_ns() + 10ull * 1000 * 1000 * 1000, long_ago = 1;
    sched_seen_for_test(1, just_now, timer_now_ns());
    const u64 was = sched_late_at_for_test(just_now);
    struct Thread *soon = sched_steal_for_test();
    if (away) sched_seen_for_test(1, long_ago, timer_now_ns());
    else (void)sched_late_at_for_test(long_ago);
    struct Thread *later = sched_steal_for_test();
    (void)sched_late_at_for_test(was);
    spin_unlock_irqrestore(NULL, s);
    bool d_done = undeafen();
    spin_preempt_dec();
    bool t_done = np_wait_terminal(t, &g_df_ran);
    if (t_done) thread_free(t);
    TEST_ASSERT(deaf && d_done && t_done, "control: CPU 1 was deaf, and both threads ended");
    TEST_ASSERT(noted, "a thread is placed on a CPU whose sleep has just ended, and no call is noted");
    TEST_ASSERT(soon == NULL, "a CPU that came late takes its sleeper back from one that is about to run it");
    TEST_ASSERT(later == t, lost);
}

// scheduler.a_late_cpu_takes_nothing_back
void test_sched_a_late_cpu_takes_nothing_back(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    deaf_take_back(true, "a CPU that came late leaves its sleeper with one that stays away");
    deaf_take_back(false, "a CPU that came late once takes nothing from a called one for good");
}

// scheduler.a_cpu_that_comes_is_seen_to -- a thread placed on an idle CPU ends its sleep, and
// it is seen to run before it runs that thread, which a tick would tell only later. When it
// rests again nobody has called it. This CPU is seen by its ticks. It has IRQs on when it
// readies the thread, and they are masked all the same from the note of the call to its IPI.
// A round in which the host stopped the others, and this CPU took the thread, does not count.
#define DS_ROUNDS 8u
static volatile u64 g_ds_ran;
static void ds_thread(void) {
    (void)spin_lock_irqsave(NULL);
    g_df_cpu = smp_cpu_idx_self();
    g_ds_ran = sched_ran_for_test(g_df_cpu);
    __atomic_store_n(&g_df_ran, 1u, __ATOMIC_RELEASE);
    thread_kthread_retire();
    sched();
}

void test_sched_a_cpu_that_comes_is_seen_to(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    unsigned came = 0, seen = 0, forgot = 0;
    bool ended = true, open = !irqs_masked();
    u32 calls = sched_calls_open_for_test();
    for (unsigned r = 0; r < DS_ROUNDS && ended; r++) {
        for (int i = 0; i < 100; i++)
            if (np_secondaries_in_wfi()) break;
        struct Thread *t = test_kthread_create(ds_thread);
        if (t == NULL) {
            ended = false;
            break;
        }
        g_df_ran = 0;
        sched_set_notify_enabled(true);
        u64 at = timer_now_ns();
        ready(t);
        ended = np_wait_terminal(t, &g_df_ran);
        unsigned c = g_df_cpu;
        bool comes = ended && c != 0u;
        for (int i = 0; comes && i < 200 && !(sched_idle_in_wfi(c) && !sched_called_for_test(c)); i++)
            timer_busy_wait_ticks(1);
        forgot += comes && sched_idle_in_wfi(c) && !sched_called_for_test(c);
        sched_set_notify_enabled(false);
        if (!ended) break;
        thread_free(t);
        came += comes;
        seen += comes && g_ds_ran >= at;
    }
    u64 before = timer_now_ns();
    timer_busy_wait_ticks(3);
    bool ticks = sched_ran_for_test(0) > before;
    TEST_ASSERT(ended, "control: every thread ran and ended");
    TEST_ASSERT(open && came != 0u, "premise: a CPU that was called with IRQs on ran a thread");
    TEST_EXPECT_EQ(sched_calls_open_for_test(), calls, "IRQs were on between the note of a call and its IPI");
    TEST_EXPECT_EQ(forgot, came, "a CPU that came and rests again still counts as called");
    TEST_ASSERT(seen > came / 2u, "a CPU whose sleep ended is not seen to run");
    TEST_ASSERT(ticks, "a CPU that has ticks is not seen to run");
}

// scheduler.a_late_cpu_takes_a_busy_peers_backlog -- cpu0 serves a deadline late, with no
// peer idle to give the sleeper to, and then has nothing to run. What waits behind the
// thread of a busy peer is nothing that it gave away: it takes that at once, and does not
// sleep over it first. The sleeper queues the other thread as its last act.
#define LB_ROUNDS 12u
static struct Rendez    g_lb_sleep, g_lb_end;
static struct Thread   *g_lb_waits;
static u64              g_lb_at, g_lb_queued, g_lb_ran_at;
static volatile u32     g_lb_slept, g_lb_ran, g_lb_cpus;
static volatile bool    g_lb_late;

static int lb_never(void *arg) { (void)arg; return 0; }
static int lb_has_run(void *arg) { (void)arg; return __atomic_load_n(&g_lb_ran, __ATOMIC_ACQUIRE) != 0; }

static void lb_sleeper(void) {
    (void)tsleep(&g_lb_sleep, lb_never, NULL, g_lb_at);
    (void)spin_lock_irqsave(NULL);
    g_lb_late = timer_now_ns() - g_lb_at > SCHED_LATE_NS;
    g_lb_cpus = smp_cpu_idx_self();
    ready_on(1, g_lb_waits);
    g_lb_queued = timer_now_ns();
    __atomic_store_n(&g_lb_slept, 1u, __ATOMIC_RELEASE);
    thread_kthread_retire();
    sched();
}

static void lb_waiter(void) {
    (void)spin_lock_irqsave(NULL);
    g_lb_ran_at = timer_now_ns();
    g_lb_cpus |= smp_cpu_idx_self();
    __atomic_store_n(&g_lb_ran, 1u, __ATOMIC_RELEASE);
    (void)wakeup(&g_lb_end);
    thread_kthread_retire();
    sched();
}

void test_sched_a_late_cpu_takes_a_busy_peers_backlog(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    unsigned counted = 0, at_once = 0;
    bool ended = true, deaf = deafen(deaf_all_peers(), 0u);
    for (unsigned r = 0; r < LB_ROUNDS && deaf && ended; r++) {
        rendez_init(&g_lb_sleep);
        rendez_init(&g_lb_end);
        g_lb_slept = g_lb_ran = 0;
        struct Thread *c = test_kthread_create(lb_sleeper);
        g_lb_waits = test_kthread_create(lb_waiter);
        if (c == NULL || g_lb_waits == NULL) {
            if (c) thread_free(c);
            if (g_lb_waits) thread_free(g_lb_waits);
            ended = false;
            break;
        }
        g_lb_at = timer_now_ns() + 10ull * 1000 * 1000;
        ready(c);
        while (__atomic_load_n(&c->state, __ATOMIC_ACQUIRE) != THREAD_SLEEPING && timer_now_ns() < g_lb_at) sched();
        sched_set_notify_enabled(true);
        irq_state_t s = spin_lock_irqsave(NULL);
        while (timer_now_ns() < g_lb_at + 2u * SCHED_LATE_NS) { }
        (void)tsleep(&g_lb_end, lb_has_run, NULL, timer_now_ns() + 1000ull * 1000 * 1000);
        spin_unlock_irqrestore(NULL, s);
        sched_set_notify_enabled(false);
        ended = np_wait_terminal(c, &g_lb_slept) && np_wait_terminal(g_lb_waits, &g_lb_ran);
        if (!ended) break;
        thread_free(c);
        thread_free(g_lb_waits);
        if (!g_lb_late || g_lb_cpus != 0u) continue;
        counted++;
        at_once += g_lb_ran_at - g_lb_queued < SCHED_LATE_NS;
    }
    bool d_done = undeafen();
    TEST_ASSERT(deaf, "premise: every peer was busy and kept its queue");
    TEST_ASSERT(ended && d_done, "control: every thread ended");
    TEST_ASSERT(counted > LB_ROUNDS / 2u, "premise: cpu0 served the deadline late and ran both threads");
    TEST_ASSERT(at_once > counted / 2u, "a CPU that came late sleeps over a busy peer's thread");
}

// A deadline that its sleeper's CPU lets pass. Where a test has CPU 1 or cpu0 look by a clock of
// its own, no host has a say in what that finds. A secondary has no tick in the test phase and
// serves nothing by itself: a sleeper on its base waits for another CPU.
#define LD_LOOKS 5u
static struct Rendez     g_ld_sleep[3], g_ld_end;
static u64               g_ld_at, g_ld_now, g_ld_served_at, g_ld_ran_at;
static unsigned          g_ld_ran_cpu;
static unsigned          g_ld_slot;
static volatile u32      g_ld_over[3], g_ld_ran[3], g_ld_up;
static volatile unsigned g_ld_asked, g_ld_looked;
static struct Thread    *g_ld_sleeper;
static bool              g_ld_here;

static int ld_is_set(void *arg) { return __atomic_load_n((u32 *)arg, __ATOMIC_ACQUIRE) != 0; }
static void *ld_flag(volatile u32 *f) { return (void *)(uintptr_t)f; }

static void ld_sleeper(void) {
    const unsigned k = g_ld_slot;
    (void)spin_lock_irqsave(NULL);
    if (k != 0u && smp_cpu_idx_self() == k) sched_mark_tick_armed();
    current_thread()->cpu_pinned = false;
    (void)tsleep(&g_ld_sleep[k], ld_is_set, ld_flag(&g_ld_over[k]), g_ld_at);
    g_ld_ran_at = timer_now_ns();
    g_ld_ran_cpu = smp_cpu_idx_self();
    __atomic_store_n(&g_ld_ran[k], 1u, __ATOMIC_RELEASE);
    (void)wakeup(&g_ld_end);
    thread_kthread_retire();
    sched();
}

static void ld_looker(void) {
    (void)spin_lock_irqsave(NULL);
    __atomic_store_n(&g_ld_up, 1u, __ATOMIC_RELEASE);
    for (unsigned n = 1; n <= LD_LOOKS + 1u; n++) {
        while (__atomic_load_n(&g_ld_asked, __ATOMIC_ACQUIRE) < n) { }
        if (n <= LD_LOOKS) sched_serve_late_for_test(g_ld_now);
        __atomic_store_n(&g_ld_looked, n, __ATOMIC_RELEASE);
    }
    thread_kthread_retire();
    sched();
}

// The CPU that CPU 1 gave the sleeper, looked up before anybody was told. cpu0 if CPU 1 did not
// find that one marked idle: its sleep had just ended, and it does not count as late then.
static unsigned g_ld_put;
static bool ld_where(u32 cpus, u32 sgi_intid) {
    if (smp_cpu_idx_self() == 1u && g_ld_put == DTB_MAX_CPUS) {
        if (!sched_called_for_test(0)) g_ld_put = 0;
        for (unsigned c = 0; c < DTB_MAX_CPUS && g_ld_put != 0u; c++)
            if (sched_queued_on_for_test(c, g_ld_sleeper)) g_ld_put = c;
    }
    return gic_send_ipis(cpus, sgi_intid);
}

// How many of these slept on when cpu0 called the first CPU.
static struct Thread *g_ld_all[3];
static unsigned       g_ld_calls, g_ld_unserved;
static bool ld_unserved(u32 cpus, u32 sgi_intid) {
    bool first = smp_cpu_idx_self() == 0u && !g_ld_calls++;
    for (unsigned k = 0; k < 3u && first; k++)
        g_ld_unserved += g_ld_all[k] && __atomic_load_n(&g_ld_all[k]->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING;
    return gic_send_ipis(cpus, sgi_intid);
}

// It stays until the sleeper has run: idle, its CPU would take that itself.
static void ld_server(void) {
    (void)spin_lock_irqsave(NULL);
    struct test_limit l = test_limit(2ull * 1000 * 1000 * 1000);
    while (!sched_parked_for_test(0) && test_limit_left(&l)) { }
    g_ld_served_at = timer_now_ns();
    sched_serve_late_for_test(g_ld_now);
    g_ld_here = sched_queued_on_for_test(1, g_ld_sleeper);
    l = test_limit(2ull * 1000 * 1000 * 1000);
    while (!__atomic_load_n(&g_ld_ran[0], __ATOMIC_ACQUIRE) && test_limit_left(&l)) { }
    __atomic_store_n(&g_ld_up, 1u, __ATOMIC_RELEASE);
    thread_kthread_retire();
    sched();
}

static void ld_disarm(void) {
    (void)spin_lock_irqsave(NULL);
    sched_test_clear_tick_armed();
    __atomic_store_n(&g_ld_up, 1u, __ATOMIC_RELEASE);
    thread_kthread_retire();
    sched();
}

// A thread that will sleep until `at` on the base of CPU k, which is 0, 1 or 2.
static struct Thread *ld_begin(unsigned k, u64 at) {
    rendez_init(&g_ld_sleep[k]);
    rendez_init(&g_ld_end);
    g_ld_over[k] = g_ld_ran[k] = g_ld_up = 0;
    g_ld_asked = g_ld_looked = 0;
    g_ld_slot = k;
    g_ld_at = at;
    return sched_test_kthread(ld_sleeper);
}

// It does, before `at`. Until it sleeps it is pinned: another CPU than k has no base of its
// own for it.
static bool ld_sleeps(struct Thread *t, unsigned k) {
    if (k) spin_preempt_inc();
    ready_on(k, t);
    if (k) (void)gic_send_ipi(k, IPI_RESCHED);
    struct test_limit l = test_limit(2ull * 1000 * 1000 * 1000);
    while (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != THREAD_SLEEPING && timer_now_ns() < g_ld_at &&
           test_limit_left(&l))
        if (!k) sched();
    if (k) spin_preempt_dec();
    return __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING && t->timer_base_cpu == k + 1u;
}

// One look from CPU 1 at that counter value. The second is false if it did not come back.
static void ld_ask(u64 now) {
    g_ld_now = now;
    __atomic_store_n(&g_ld_asked, g_ld_asked + 1u, __ATOMIC_RELEASE);
}

static bool ld_looked(void) {
    struct test_limit l = test_limit(2ull * 1000 * 1000 * 1000);
    while (__atomic_load_n(&g_ld_looked, __ATOMIC_ACQUIRE) < g_ld_asked && test_limit_left(&l)) { }
    return __atomic_load_n(&g_ld_looked, __ATOMIC_ACQUIRE) >= g_ld_asked;
}

static bool ld_look(u64 now) {
    ld_ask(now);
    return ld_looked();
}

// If nobody has woken it, it is woken now. Only then is its wait over: the runner reports a
// sleep that its deadline ends with the condition met.
static bool ld_ended(struct Thread *t, unsigned k) {
    if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING) {
        g_ld_over[k] = 1;
        (void)wakeup(&g_ld_sleep[k]);
    }
    bool ended = false;
    for (int i = 0; i < 10 && !ended; i++) ended = np_wait_terminal(t, &g_ld_ran[k]);
    if (ended) thread_free(t);
    return ended;
}

// The thread that helped on another CPU has gone, and is freed. A sleeper that it looks at may
// not go before it has.
static bool ld_helped(struct Thread *h) {
    bool ended = false;
    for (int i = 0; i < 10 && !ended; i++) ended = np_wait_terminal(h, &g_ld_up);
    if (ended) thread_free(h);
    return ended;
}

// CPU k has no base of its own again, as the test phase has it.
static bool ld_disarmed(unsigned k) {
    struct Thread *d = sched_test_kthread(ld_disarm);
    if (d == NULL) return false;
    g_ld_up = 0;
    ready_on(k, d);
    return ld_helped(d);
}

// scheduler.a_long_past_deadline_is_anybodys -- not before the sleeper's own CPU had its two
// ticks for it, and with no wait: for a lock, which that CPU may hold, or for the sleeper to be
// off it. Nor does that CPU wait for its base while the sleeper is being woken, nor the sleeper
// for the CPU that wakes it once it could run. Idle, its CPU has
// then been called, for so long that it stays away, and does not get the sleeper back; that
// somebody called it just now is no other word.
void test_sched_a_long_past_deadline_is_anybodys(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    struct Thread *h = sched_test_kthread(ld_looker), *t = ld_begin(0, timer_now_ns() + TEST_FAR_NS);
    if (h == NULL || t == NULL) {
        if (h) thread_free(h);
        if (t) thread_free(t);
    }
    TEST_ASSERT(h != NULL && t != NULL, "thread_create(looker, sleeper) failed");
    bool mine = ld_sleeps(t, 0);
    spin_preempt_inc();
    bool deaf = deafen(deaf_all_peers() & ~(1u << 1), 0u);
    ready_on(1, h);
    for (int i = 0; i < 200 && !__atomic_load_n(&g_ld_up, __ATOMIC_ACQUIRE); i++) timer_busy_wait_ticks(1);
    irq_state_t s = spin_lock_irqsave(NULL);
    const u64 due = t->sleep_deadline + timer_ns_to_counter(SCHED_LATE_NS);
    bool looked = ld_look(due);
    bool early = t->state != THREAD_SLEEPING;
    __atomic_store_n(&t->on_cpu, true, __ATOMIC_RELEASE);
    bool past_switch = ld_look(due + 1u);
    __atomic_store_n(&t->on_cpu, false, __ATOMIC_RELEASE);
    spin_lock(&g_ld_sleep[0].lock);
    bool past_rendez = ld_look(due + 1u);
    spin_unlock(&g_ld_sleep[0].lock);
    irq_state_t b = timer_base_lock_for_test();
    // Called in ten seconds is called just now, however long the host stops this CPU here.
    sched_seen_for_test(0, timer_now_ns() + 10ull * 1000 * 1000 * 1000, timer_now_ns());
    bool past_base = ld_look(due + 1u);
    bool dated = (s64)(timer_now_ns() - sched_called_for_test(0)) >= (s64)SCHED_CALL_NS;
    timer_base_unlock_for_test(b);
    sched_say_idle_for_test(0, true);
    u64 kicks = g_ipi_resched_count[0];
    sched_set_notify_enabled(true);
    // CPU 1 gets no further than its own queue with the sleeper.
    sched_hold_queue_for_test(1, true);
    ld_ask(due + 1u);
    bool open = false, leaves = false;
    struct test_limit l = test_limit(2ull * 1000 * 1000 * 1000);
    while (!open && test_limit_left(&l))
        open = __atomic_load_n(&t->timer_base_cpu, __ATOMIC_RELAXED) == 0u && timer_base_is_free_for_test();
    l = test_limit(2ull * 1000 * 1000 * 1000);
    while (!leaves && test_limit_left(&l)) {
        if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != THREAD_RUNNABLE) continue;
        leaves = spin_trylock(&g_ld_sleep[0].lock);
        if (leaves) spin_unlock(&g_ld_sleep[0].lock);
    }
    sched_hold_queue_for_test(1, false);
    looked &= ld_looked();
    sched_set_notify_enabled(false);
    bool served = t->state == THREAD_RUNNABLE && t->sleep_timedout && t->timer_base_cpu == 0u;
    u64 called = sched_called_for_test(0), now = timer_now_ns();
    bool back = sched_queued_on_for_test(0, t);
    sched_say_idle_for_test(0, false);
    __atomic_store_n(&g_ld_asked, LD_LOOKS + 1u, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(NULL, s);
    for (int i = 0; i < 100 && g_ipi_resched_count[0] == kicks; i++) timer_busy_wait_ticks(1);
    bool told = g_ipi_resched_count[0] != kicks;
    bool d_done = undeafen();
    spin_preempt_dec();
    bool h_done = ld_helped(h), t_done = ld_ended(t, 0);
    TEST_ASSERT(deaf && mine && looked, "premise: the sleeper lies on cpu0, and CPU 1 looked");
    TEST_ASSERT(d_done && h_done && t_done, "control: every thread ended");
    TEST_ASSERT(!early, "a deadline is served by another CPU before its own is late for it");
    TEST_ASSERT(past_switch, "a CPU waits for a sleeper that another one is still switching out");
    TEST_ASSERT(past_rendez, "a CPU waits for the lock of a sleeper that lies on another");
    TEST_ASSERT(past_base, "a CPU waits for the lock of another one's deadlines");
    TEST_ASSERT(served, "a deadline that its CPU lets pass is served by no other");
    TEST_ASSERT(open, "the deadlines of a CPU are held while another one wakes its sleeper");
    TEST_ASSERT(leaves, "a sleeper could run, and would wait for the CPU that is still waking it");
    TEST_ASSERT(called != 0 && told, "a CPU that lets a deadline pass is not called");
    TEST_ASSERT((s64)(now - called) >= (s64)SCHED_CALL_NS, "a CPU that lets a deadline pass counts as on its way");
    TEST_ASSERT(dated, "a CPU that lets a deadline pass counts as on its way when it was called again");
    TEST_ASSERT(!back, "a sleeper goes back to the CPU that let its deadline pass");
}

// Who is awake on cpu0 when a deadline of CPU 1's passes: this thread, or the idle.
static void ld_on_cpu1(bool rests, const char *lost) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    bool slept = false, served = false, ended = true;
    for (unsigned k = 0; k < 6u && !slept && ended; k++) {
        struct Thread *t = ld_begin(1, timer_now_ns() + (10ull * 1000 * 1000 << k));
        TEST_ASSERT(t != NULL, "thread_create(sleeper) failed");
        slept = ld_sleeps(t, 1);
        sched_set_notify_enabled(true);
        if (slept && rests) {
            (void)tsleep(&g_ld_end, ld_is_set, ld_flag(&g_ld_ran[1]), timer_now_ns() + 10ull * 1000 * 1000 * 1000);
        } else if (slept) {
            struct test_limit l = test_limit(10ull * 1000 * 1000 * 1000);
            spin_preempt_inc();
            while (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING && test_limit_left(&l)) { }
            spin_preempt_dec();
        }
        served = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != THREAD_SLEEPING;
        sched_set_notify_enabled(false);
        ended = ld_ended(t, 1) && ld_disarmed(1);
    }
    TEST_ASSERT(ended, "control: every thread ended, and CPU 1 has no deadlines of its own again");
    TEST_ASSERT(slept, "premise: the sleeper slept on CPU 1 before its deadline");
    TEST_ASSERT(served, lost);
}

// scheduler.a_busy_cpu_serves_a_long_past_deadline
void test_sched_a_busy_cpu_serves_a_long_past_deadline(void) {
    ld_on_cpu1(false, "the tick of a CPU that runs a thread leaves another one's sleeper to that CPU");
}

// scheduler.an_idle_cpu_serves_a_long_past_deadline
void test_sched_an_idle_cpu_serves_a_long_past_deadline(void) {
    ld_on_cpu1(true, "a CPU whose sleep has ended leaves another one's sleeper to that CPU");
}

// scheduler.a_called_idle_cpu_serves_a_long_past_deadline -- CPU 1 lets a deadline of its own pass,
// and calls cpu0 out of its sleep then. Where the one-shot ends a sleep a tick may follow at once,
// and serve in its stead; behind a call there is none. The one-shot is 4 ms away, so what is served
// within one was served at the end of this sleep. A host may stop cpu0, or its one-shot fall into
// the same moment: three such rounds are asked for, of forty at most. Where nobody serves it a
// round takes ten seconds, so they end after thirty.
static u64 g_ld_called_at, g_ld_gone_at;
static void ld_caller(void) {
    (void)spin_lock_irqsave(NULL);
    struct Thread *t = g_ld_sleeper;
    g_ld_called_at = g_ld_gone_at = 0;
    while (timer_get_counter() <= g_ld_now) { }
    struct test_limit l = test_limit(1ull * 1000 * 1000);
    while (!sched_parked_for_test(0) && test_limit_left(&l)) { }
    if (sched_parked_for_test(0) && __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING) {
        g_ld_called_at = timer_now_ns();
        (void)gic_send_ipi(0, IPI_RESCHED);
    }
    l = test_limit(2ull * 1000 * 1000 * 1000);
    while (!__atomic_load_n(&g_ld_ran[1], __ATOMIC_ACQUIRE) && test_limit_left(&l)) { }
    g_ld_gone_at = g_ld_ran_at;
    __atomic_store_n(&g_ld_up, 1u, __ATOMIC_RELEASE);
    thread_kthread_retire();
    sched();
}

void test_sched_a_called_idle_cpu_serves_a_long_past_deadline(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    unsigned called = 0, at_once = 0;
    bool ended = true;
    struct test_limit all = test_limit(30ull * 1000 * 1000 * 1000);
    for (unsigned k = 0; k < 40u && at_once < 3u && ended && test_limit_left(&all); k++) {
        struct Thread *t = ld_begin(1, timer_now_ns() + 5ull * 1000 * 1000), *h = sched_test_kthread(ld_caller);
        if (t == NULL || h == NULL) {
            if (t) thread_free(t);
            if (h) thread_free(h);
            ended = false;
            break;
        }
        bool slept = ld_sleeps(t, 1);
        g_ld_sleeper = t;
        g_ld_now = t->sleep_deadline + timer_ns_to_counter(SCHED_LATE_NS + 50u * 1000u);
        if (slept) {
            sched_set_notify_enabled(true);
            ready_on(1, h);
            (void)tsleep(&g_ld_end, ld_is_set, ld_flag(&g_ld_ran[1]), timer_now_ns() + 10ull * 1000 * 1000 * 1000);
            sched_set_notify_enabled(false);
            ended = ld_helped(h);
            called += g_ld_called_at != 0;
            at_once += g_ld_called_at != 0 && g_ld_gone_at - g_ld_called_at < 1000u * 1000u;
        } else {
            thread_free(h);
        }
        ended = ended && ld_ended(t, 1) && ld_disarmed(1);
    }
    TEST_ASSERT(ended, "control: every thread ended, and CPU 1 has no deadlines of its own again");
    TEST_ASSERT(called >= 3u, "premise: CPU 1 called cpu0 out of its sleep while the sleeper waited");
    TEST_ASSERT(at_once >= 3u, "a CPU that is called out of its sleep leaves another one's sleeper to that CPU");
}

// scheduler.no_sleeper_goes_to_a_cpu_that_is_late -- cpu0 comes late, and so would CPUs 1 and 2,
// which count as idle: each has a sleeper whose deadline is long past. All of them stay on cpu0,
// which is here at least, and are awake before it calls the first CPU, where a host may stop it.
void test_sched_no_sleeper_goes_to_a_cpu_that_is_late(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    const unsigned n = smp_cpu_count() < 3u ? 2u : 3u;
    struct Thread *t[3] = { NULL, NULL, NULL };
    bool slept = true, ended = true;
    g_ld_calls = g_ld_unserved = 0;
    for (int i = 0; i < 100; i++)
        if (np_secondaries_in_wfi()) break;
    for (unsigned k = 0; k < n; k++) {
        t[k] = ld_begin(k, timer_now_ns() + TEST_FAR_NS);
        slept = t[k] != NULL && ld_sleeps(t[k], k) && slept;
    }
    spin_preempt_inc();
    bool deaf = deafen(deaf_all_peers(), (1u << n) - 2u);
    unsigned here = 0, away = 0;
    irq_state_t s = spin_lock_irqsave(NULL);
    if (slept && deaf) {
        for (unsigned k = 0; k < 3u; k++) g_ld_all[k] = t[k];
        (void)sched_sender_for_test(ld_unserved);
        sched_set_notify_enabled(true);
        spin_preempt_dec();             // with a lock held it would call nobody before the end
        (void)sched_look_at_deadlines_for_test(t[n - 1u]->sleep_deadline + timer_ns_to_counter(SCHED_LATE_NS) + 1u, 0, false);
        spin_preempt_inc();
        sched_set_notify_enabled(false);
        (void)sched_sender_for_test(NULL);
        for (unsigned k = 0; k < n; k++) {
            here += sched_queued_on_for_test(0, t[k]);
            away += k != 0u && sched_called_for_test(k) != 0u &&
                    timer_now_ns() - sched_called_for_test(k) >= SCHED_CALL_NS;
        }
    }
    spin_unlock_irqrestore(NULL, s);
    bool d_done = undeafen();
    spin_preempt_dec();
    for (unsigned k = 0; k < n; k++) ended = t[k] != NULL && ld_ended(t[k], k) && (k == 0u || ld_disarmed(k)) && ended;
    TEST_ASSERT(slept && deaf, "premise: a sleeper lay on each CPU, and the peers were deaf");
    TEST_ASSERT(d_done && ended, "control: every thread ended, and no peer has deadlines of its own");
    TEST_EXPECT_EQ(away, n - 1u, "a CPU that lets a deadline pass counts as one that does not come");
    TEST_EXPECT_EQ(here, n, "a sleeper is given to a CPU that is as late as its own");
    TEST_ASSERT(g_ld_calls != 0u, "premise: cpu0 called the CPUs that are late");
    TEST_EXPECT_EQ(g_ld_unserved, 0u, "a CPU calls another one while a sleeper waits to be woken");
}

// scheduler.a_cpu_whose_deadline_was_served_came_late -- CPU 1 serves one of cpu0's while cpu0
// sleeps, and calls it. The sleeper went to an idle peer, which was called for it just now, and
// cpu0 leaves it there for as long as that may come. It never does here, and cpu0 takes it then.
// A round in which CPU 1 was stopped for so long that cpu0 had come and rested again counts for
// nothing: the sleeper goes to cpu0 then, and rightly. Nor does one that cpu0 has just come for.
#define LS_ROUNDS 4u
void test_sched_a_cpu_whose_deadline_was_served_came_late(void) {
    if (!test_requires(smp_cpu_count() >= 3, "thylacine.smp", 0, true, "fewer than three CPUs are online"))
        return;
    unsigned away = 0, soon = 0, rounds = 0;
    bool ended = true, deaf = true;
    for (unsigned tries = 0; rounds < LS_ROUNDS && tries < 8u * LS_ROUNDS && ended && deaf; tries++) {
        struct Thread *h = sched_test_kthread(ld_server);
        struct Thread *t = ld_begin(0, timer_now_ns() + 5ull * 1000 * 1000 * 1000);
        if (h == NULL || t == NULL) {
            if (h) thread_free(h);
            if (t) thread_free(t);
            ended = false;
            break;
        }
        bool slept = ld_sleeps(t, 0);
        g_ld_sleeper = t;
        g_ld_now = t->sleep_deadline + timer_ns_to_counter(SCHED_LATE_NS) + 1u;
        const u32 others = deaf_all_peers() & ~(1u << 1);
        deaf = deafen(others, others);
        g_ld_put = DTB_MAX_CPUS;
        (void)sched_sender_for_test(ld_where);
        sched_set_notify_enabled(true);
        ready_on(1, h);
        (void)tsleep(&g_ld_end, ld_is_set, ld_flag(&g_ld_ran[0]), timer_now_ns() + 10ull * 1000 * 1000 * 1000);
        sched_set_notify_enabled(false);
        ended = undeafen();
        ended = ld_helped(h) && ld_ended(t, 0) && ended;
        (void)sched_sender_for_test(NULL);
        if (g_ld_put == 0u) continue;
        rounds++;
        away += slept && !g_ld_here && g_ld_ran_cpu == 0u && g_ld_ran_at >= g_ld_served_at;
        soon += g_ld_ran_at - g_ld_served_at < SCHED_CALL_NS;
    }
    TEST_ASSERT(ended && deaf, "control: the peers were deaf, and every thread ended");
    TEST_EXPECT_EQ(rounds, LS_ROUNDS, "premise: CPU 1 gave the sleeper to another CPU than its own");
    TEST_EXPECT_EQ(away, rounds, "premise: CPU 1 gave the sleeper to an idle peer, and cpu0 took it in the end");
    TEST_EXPECT_EQ(soon, 0u, "a CPU takes a sleeper back that another one had to wake for it");
}

// scheduler.a_look_in_time_keeps_when_a_cpu_came_late -- at the end of a sleep this CPU finds that it
// was called long before. The tick that was pending meanwhile looks again right behind it, in time.
void test_sched_a_look_in_time_keeps_when_a_cpu_came_late(void) {
    irq_state_t s = spin_lock_irqsave(NULL);
    const u64 was = sched_late_at_for_test(1), now = timer_get_counter(), from = timer_now_ns();
    sched_look_at_deadlines_for_test(now, 0, false);
    const u64 in_time = sched_late_at_for_test(1);
    const bool still = sched_look_at_deadlines_for_test(now, 0, true);
    const u64 late = sched_late_at_for_test(from);
    sched_look_at_deadlines_for_test(now, 0, false);
    const u64 again = sched_late_at_for_test(was);
    spin_unlock_irqrestore(NULL, s);
    TEST_EXPECT_EQ(in_time, 1ull, "a look in time changes when a CPU last came late");
    TEST_ASSERT(late >= from, "a CPU that was called long ago does not know that it came late");
    TEST_ASSERT(!still, "a CPU that came late once gives away what it wakes behind that look");
    TEST_EXPECT_EQ(again, from, "a CPU that came late forgets it at the tick that was pending");
}

// scheduler.a_long_sleep_may_end_later -- cpu0 looks at a deadline that is past by as much as it may
// be, and by one count more: at a tick, behind a short sleep and behind a long one.
void test_sched_a_long_sleep_may_end_later(void) {
    const u64 late = timer_ns_to_counter(SCHED_LATE_NS), slept = timer_ns_to_counter(8ull * 1000 * 1000);
    const struct { u64 asked, may; } c[3] = { { 0, late }, { slept, late + slept / 2u },
        { timer_ns_to_counter(128ull * 1000 * 1000), late + timer_ns_to_counter(SCHED_SLACK_NS) } };
    unsigned in_time = 0, too_late = 0;
    bool slept_well = true, ended = true;
    for (unsigned k = 0; k < 6u && slept_well && ended; k++) {
        struct Thread *t = ld_begin(0, timer_now_ns() + TEST_FAR_NS);
        TEST_ASSERT(t != NULL, "thread_create(sleeper) failed");
        slept_well = ld_sleeps(t, 0);
        irq_state_t s = spin_lock_irqsave(NULL);
        const u64 was = sched_late_at_for_test(0);
        sched_look_at_deadlines_for_test(t->sleep_deadline + c[k / 2u].may + k % 2u, c[k / 2u].asked, false);
        const u64 at = sched_late_at_for_test(was);
        spin_unlock_irqrestore(NULL, s);
        if (k % 2u) too_late += at != 0;
        else in_time += at == 0;
        ended = ld_ended(t, 0);
    }
    TEST_ASSERT(slept_well && ended, "control: each sleeper slept on cpu0, and ended");
    TEST_EXPECT_EQ(in_time, 3u, "a CPU whose host ends its sleep late counts as one that is not run");
    TEST_EXPECT_EQ(too_late, 3u, "a CPU that comes later than any timer does counts as in time");
}

// scheduler.a_tick_has_no_timer_to_allow_for -- cpu0 takes no interrupt until its sleeper is 3 ms
// overdue. The tick that was pending finds it late, as no tick of a CPU that is run does.
void test_sched_a_tick_has_no_timer_to_allow_for(void) {
    bool held = false, ended = true;
    u64 late = 0;
    for (int k = 0; k < 5 && !held && ended; k++) {
        struct Thread *t = ld_begin(0, timer_now_ns() + 10ull * 1000 * 1000);
        TEST_ASSERT(t != NULL, "thread_create(sleeper) failed");
        const bool slept = ld_sleeps(t, 0);
        while (timer_now_ns() < g_ld_at - 1000000ull) { }
        irq_state_t s = spin_lock_irqsave(NULL);
        held = slept && timer_now_ns() < g_ld_at;
        const u64 was = sched_late_at_for_test(0);
        while (timer_now_ns() < g_ld_at + SCHED_LATE_NS + 1000000ull) { }
        spin_unlock_irqrestore(NULL, s);
        timer_busy_wait_ticks(1);
        late = sched_late_at_for_test(was);
        ended = ld_ended(t, 0);
    }
    TEST_ASSERT(held && ended, "control: cpu0 was held over its sleeper's deadline, and the sleeper ended");
    TEST_ASSERT(late != 0, "a tick that comes long behind a deadline counts as in time");
}

// What a CPU holds when it calls another. The waiter is pinned to CPU 1, which has no tick in the
// test phase and comes only when it is called.
enum sc_way { SC_SLEEP, SC_POLL, SC_LOCK, SC_TIMED, SC_LETS_GO, SC_SWITCHED };
static struct Rendez           g_sc_rendez, g_sc_turn;
static struct poll_waiter_list g_sc_list;
static spin_lock_t             g_sc_lock, g_sc_other;
static volatile u32            g_sc_go, g_sc_out, g_sc_turn_go, g_sc_turn_out;
static volatile u32            g_sc_kept, g_sc_called;
static struct Thread *volatile g_sc_switching;
static enum sc_way             g_sc_way;

static void sc_waiter(void) {
    const enum sc_way way = g_sc_way;
    if (way == SC_POLL) {
        spin_lock(&g_sc_lock);
        (void)poll_block_locked(&g_sc_list, &g_sc_lock);
    } else if (way == SC_TIMED) {
        (void)tsleep(&g_sc_rendez, ld_is_set, ld_flag(&g_sc_go), g_ld_at);
    } else {
        (void)sleep(&g_sc_rendez, ld_is_set, ld_flag(&g_sc_go));
    }
    if (way == SC_LOCK) {
        spin_lock(&g_sc_lock);
        spin_unlock(&g_sc_lock);
    }
    if (way == SC_LETS_GO) spin_unlock_raw(&g_sc_other);
    if (g_sc_switching) __atomic_store_n(&g_sc_switching->on_cpu, false, __ATOMIC_RELEASE);
    (void)spin_lock_irqsave(NULL);
    __atomic_store_n(&g_sc_out, 1u, __ATOMIC_RELEASE);
    thread_kthread_retire();
    sched();
}

static void sc_switches(void) {
    (void)sleep(&g_sc_turn, ld_is_set, ld_flag(&g_sc_turn_go));
    (void)spin_lock_irqsave(NULL);
    __atomic_store_n(&g_sc_turn_out, 1u, __ATOMIC_RELEASE);
    thread_kthread_retire();
    sched();
}

static bool sc_sleeps(struct Thread *t) {
    return __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING;
}

// The waiter, asleep on CPU 1. NULL if there is none.
static struct Thread *sc_begin(enum sc_way way) {
    rendez_init(&g_sc_rendez);
    poll_waiter_list_init(&g_sc_list);
    spin_lock_init(&g_sc_lock);
    spin_lock_init(&g_sc_other);
    g_sc_go = g_sc_out = 0;
    g_sc_switching = NULL;
    g_sc_way = way;
    struct Thread *t = sched_test_kthread(sc_waiter);
    if (t) ready_on(1, t);
    for (int i = 0; t && i < 2000 && !sc_sleeps(t) && !g_sc_out; i++) timer_busy_wait_ticks(1);
    return t;
}

static bool sc_ended(struct Thread *t) {
    bool ended = false;
    for (int i = 0; i < 10 && !ended; i++) ended = np_wait_terminal(t, &g_sc_out);
    if (ended) thread_free(t);
    return ended;
}

// scheduler.a_waker_stopped_at_its_call_holds_up_nobody -- the thread that it woke is out of its
// wait while the waker is still at the interrupt: it has let go of the lock of the sleep, of the
// poll list, and of one that the thread takes next.
void test_sched_a_waker_stopped_at_its_call_holds_up_nobody(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    bool slept = true, ended = true;
    u32 stops[SC_TIMED], vain[SC_TIMED];
    for (enum sc_way way = SC_SLEEP; way < SC_TIMED; way++) {
        stops[way] = vain[way] = 0;
        struct Thread *t = ended ? sc_begin(way) : NULL;
        if (t == NULL) { ended = false; continue; }
        slept = sc_sleeps(t) && slept;
        test_stop_at_calls(&g_sc_out);
        g_sc_go = 1;
        if (way == SC_LOCK) spin_lock(&g_sc_lock);
        if (way == SC_POLL) poll_waiter_list_wake(&g_sc_list);
        else (void)wakeup(&g_sc_rendez);
        if (way == SC_LOCK) spin_unlock(&g_sc_lock);
        test_stop_at_calls(NULL);
        stops[way] = test_stops(false);
        vain[way] = test_stops(true);
        ended = sc_ended(t);
    }
    TEST_ASSERT(slept && ended, "control: each waiter slept, and ended");
    TEST_ASSERT(stops[SC_SLEEP] && stops[SC_POLL] && stops[SC_LOCK], "premise: each wake called CPU 1");
    TEST_ASSERT(vain[SC_SLEEP] == 0u, "a sleeper waits for the CPU that woke it");
    TEST_ASSERT(vain[SC_POLL] == 0u, "a poller waits for the CPU that woke it");
    TEST_ASSERT(vain[SC_LOCK] == 0u, "a CPU calls another one with a lock held that is wanted there");
}

// scheduler.a_handler_calls_under_an_interrupted_lock -- the tick has a thread for CPU 1 while the
// code that it interrupted holds a lock, and will for long. CPU 1 is called all the same.
void test_sched_a_handler_calls_under_an_interrupted_lock(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    bool slept = false, came = false, ended = true;
    for (unsigned k = 0; k < 6u && !slept && ended; k++) {
        g_ld_at = timer_now_ns() + (10ull * 1000 * 1000 << k);
        struct Thread *t = sc_begin(SC_TIMED);
        TEST_ASSERT(t != NULL, "thread_create(waiter) failed");
        spin_lock(&g_sc_lock);
        slept = sc_sleeps(t);
        struct test_limit l = test_limit(3ull * 1000 * 1000 * 1000);
        while (!__atomic_load_n(&g_sc_out, __ATOMIC_ACQUIRE) && test_limit_left(&l)) { }
        came = __atomic_load_n(&g_sc_out, __ATOMIC_ACQUIRE);
        spin_unlock(&g_sc_lock);
        ended = sc_ended(t);
    }
    TEST_ASSERT(ended, "control: every waiter ended");
    TEST_ASSERT(slept, "premise: the waiter slept when the lock was taken");
    TEST_ASSERT(came, "a tick calls nobody while the code that it interrupted holds a lock");
}

// CPU 1 is this thread's until cpu0 calls it, or for two seconds.
static void sc_keeper(void) {
    (void)spin_lock_irqsave(NULL);
    __atomic_store_n(&g_sc_kept, 1u, __ATOMIC_RELEASE);
    struct test_limit l = test_limit(2ull * 1000 * 1000 * 1000);
    while (!__atomic_load_n(&g_sc_called, __ATOMIC_ACQUIRE) && test_limit_left(&l)) { }
    thread_kthread_retire();
    sched();
}

static bool sc_sees_a_call(u32 cpus, u32 sgi_intid) {
    bool sent = gic_send_ipis(cpus, sgi_intid);
    if (smp_cpu_idx_self() == 0u && (cpus & 2u)) __atomic_store_n(&g_sc_called, 1u, __ATOMIC_RELEASE);
    return sent;
}

// scheduler.who_waits_calls_first -- cpu0 holds a lock, has woken a thread for CPU 1, and waits:
// for another lock, which that thread lets go of, or, in a wake, for a sleeper's switch, whose end
// that thread stands for. It cannot run before cpu0 has called CPU 1. IRQs are masked here, for a
// tick would send what is owed.
struct sc_waits { bool made, slept, owed, called, ended; };
static struct sc_waits sc_calls_first(enum sc_way way) {
    rendez_init(&g_sc_turn);
    g_sc_turn_go = g_sc_turn_out = g_sc_called = g_sc_kept = 0;
    struct Thread *t = sc_begin(way), *turn = sched_test_kthread(sc_switches), *keeper = sched_test_kthread(sc_keeper);
    if (turn) {
        ready(turn);
        for (int i = 0; i < 1000 && !sc_sleeps(turn); i++) sched();
    }
    struct sc_waits w = { .made = t && turn && keeper, .ended = true };
    if (keeper) {
        ready_on(1, keeper);
        for (int i = 0; i < 1000 && !g_sc_kept; i++) timer_busy_wait_ticks(1);
    }
    w.slept = w.made && g_sc_kept && sc_sleeps(t) && sc_sleeps(turn);
    if (w.slept) {
        while (__atomic_load_n(&turn->on_cpu, __ATOMIC_ACQUIRE)) { }
        if (way == SC_SWITCHED) g_sc_switching = turn;
        spin_lock_raw(&g_sc_other);
        irq_state_t s = spin_lock_irqsave(&g_sc_lock);
        if (way == SC_SWITCHED) __atomic_store_n(&turn->on_cpu, true, __ATOMIC_RELEASE);
        (void)sched_sender_for_test(sc_sees_a_call);
        g_sc_go = 1;
        (void)wakeup(&g_sc_rendez);
        w.owed = !g_sc_called;
        g_sc_turn_go = 1;
        if (way == SC_SWITCHED) (void)wakeup(&g_sc_turn);
        else spin_lock(&g_sc_other);
        w.called = g_sc_called;
        if (way != SC_SWITCHED) spin_unlock(&g_sc_other);
        (void)sched_sender_for_test(NULL);
        spin_unlock_irqrestore(&g_sc_lock, s);
    }
    g_sc_called = 1;
    if (keeper) {
        bool over = false;
        for (int i = 0; i < 10 && !over; i++) over = np_wait_terminal(keeper, &g_sc_kept);
        if (over) thread_free(keeper);
        w.ended = over;
    }
    if (t) {
        g_sc_go = 1;
        (void)wakeup(&g_sc_rendez);
        w.ended = sc_ended(t) && w.ended;
    }
    if (turn) {
        g_sc_turn_go = 1;
        (void)wakeup(&g_sc_turn);
        bool over = false;              // it runs here
        for (int i = 0; i < 1000 && !over; i++) {
            sched();
            over = g_sc_turn_out && __atomic_load_n(&turn->state, __ATOMIC_ACQUIRE) == THREAD_EXITING;
        }
        if (over) thread_free(turn);
        w.ended = over && w.ended;
    }
    return w;
}

void test_sched_who_waits_calls_first(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    const struct sc_waits lock = sc_calls_first(SC_LETS_GO), wake = sc_calls_first(SC_SWITCHED);
    TEST_ASSERT(lock.made && lock.ended && wake.made && wake.ended, "control: all threads ended");
    TEST_ASSERT(lock.slept && wake.slept, "premise: both sleepers slept, and CPU 1 was kept");
    TEST_ASSERT(lock.owed && wake.owed, "premise: with a lock held cpu0 owes the call");
    TEST_ASSERT(lock.called, "a CPU waits for a lock and keeps a call to itself that it owes");
    TEST_ASSERT(wake.called, "a CPU waits for a sleeper's switch and keeps a call to itself that it owes");
}

// scheduler.calls_owed_together_are_one -- one interrupt for both CPUs: a host that stops the
// caller at the first of two would leave the other asleep, and passed over by everybody as called.
static u32 g_sc_writes, g_sc_cpus;
static bool sc_counts(u32 cpus, u32 sgi_intid) {
    if (smp_cpu_idx_self() == 0u) {
        g_sc_writes++;
        g_sc_cpus |= cpus;
    }
    return gic_send_ipis(cpus, sgi_intid);
}

void test_sched_calls_owed_together_are_one(void) {
    if (!test_requires(smp_cpu_count() >= 3, "thylacine.smp", 0, true, "fewer than three CPUs are online"))
        return;
    const u64 one = g_ipi_resched_count[1], two = g_ipi_resched_count[2];
    g_sc_writes = g_sc_cpus = 0;
    spin_lock_init(&g_sc_lock);
    irq_state_t s = spin_lock_irqsave(&g_sc_lock);
    (void)sched_sender_for_test(sc_counts);
    sched_call_cpus(1u << 1);
    sched_call_cpus(1u << 2);
    sched_call_cpus(1u << 1);
    const u32 early = g_sc_writes;
    spin_unlock(&g_sc_lock);
    (void)sched_sender_for_test(NULL);
    spin_unlock_irqrestore(NULL, s);
    struct test_limit l = test_limit(5ull * 1000 * 1000 * 1000);
    while ((g_ipi_resched_count[1] == one || g_ipi_resched_count[2] == two) && test_limit_left(&l)) { }
    TEST_EXPECT_EQ(early, 0u, "a CPU that holds a lock calls another");
    TEST_EXPECT_EQ(g_sc_cpus, 6u, "both CPUs are called");
    TEST_EXPECT_EQ(g_sc_writes, 1u, "calls that are owed together go out one by one");
    TEST_ASSERT(g_ipi_resched_count[1] != one && g_ipi_resched_count[2] != two, "one interrupt reaches both CPUs");
}

// =============================================================================
// HMP foundation (#864, ARCH §8.4.4): capacity + capacity-aware placement.
//
// The placement LOGIC is verified here against a SYNTHETIC asymmetric DTB --
// declared capacity-dmips-mhz asymmetry expressed directly as the normalized
// capacity arrays the DTB parse would produce. Deterministic; no real perf
// asymmetry needed (the "verification boundary", ARCH §8.4.4). The EMPIRICAL
// EAS tuning is deferred to real heterogeneous hardware. The SAFETY of any
// placement (under arbitrary target CPU) is the composition result proved by
// specs/sched_alpha.tla; these tests cover the heuristic the safety proof is
// agnostic to.
// =============================================================================

// scheduler.capacity_normalize_synthetic_dtb
//   sched_capacity_normalize maps raw capacity-dmips-mhz (0 == not declared)
//   to normalized [0, SCHED_CAPACITY_SCALE] capacities + the hetero verdict.
void test_sched_capacity_normalize_synthetic_dtb(void) {
    u32 out[DTB_MAX_CPUS];

    // All cores declare the same dmips -> homogeneous, all full scale.
    {
        u32 raw[4] = { 1024, 1024, 1024, 1024 };
        bool h = sched_capacity_normalize(raw, 4, out);
        TEST_EXPECT_EQ(h, false, "equal dmips -> not heterogeneous");
        for (unsigned i = 0; i < 4; i++)
            TEST_EXPECT_EQ(out[i], SCHED_CAPACITY_SCALE, "equal -> full scale");
    }

    // No core declares capacity-dmips-mhz (QEMU virt) -> homogeneous default.
    {
        u32 raw[4] = { 0, 0, 0, 0 };
        bool h = sched_capacity_normalize(raw, 4, out);
        TEST_EXPECT_EQ(h, false, "all-absent -> not heterogeneous");
        for (unsigned i = 0; i < 4; i++)
            TEST_EXPECT_EQ(out[i], SCHED_CAPACITY_SCALE, "absent -> full scale");
    }

    // big.LITTLE: two big cores (1024) + two little (512) -> normalized to
    // 1024 / 512 (max maps to SCALE); heterogeneous.
    {
        u32 raw[4] = { 1024, 1024, 512, 512 };
        bool h = sched_capacity_normalize(raw, 4, out);
        TEST_EXPECT_EQ(h, true, "big.LITTLE -> heterogeneous");
        TEST_EXPECT_EQ(out[0], 1024u, "big core -> 1024");
        TEST_EXPECT_EQ(out[1], 1024u, "big core -> 1024");
        TEST_EXPECT_EQ(out[2], 512u,  "little core -> 512");
        TEST_EXPECT_EQ(out[3], 512u,  "little core -> 512");
    }

    // Arbitrary magnitudes normalize against the max (2000 -> 1024, 1000 -> 512).
    {
        u32 raw[2] = { 2000, 1000 };
        bool h = sched_capacity_normalize(raw, 2, out);
        TEST_EXPECT_EQ(h, true, "2:1 dmips -> heterogeneous");
        TEST_EXPECT_EQ(out[0], 1024u, "max dmips -> SCALE");
        TEST_EXPECT_EQ(out[1], 512u,  "half dmips -> SCALE/2");
    }

    // A core that does not declare it, on a board where another does, is
    // assumed full capacity (never wrongly demoted).
    {
        u32 raw[2] = { 2000, 0 };
        bool h = sched_capacity_normalize(raw, 2, out);
        TEST_EXPECT_EQ(out[0], 1024u, "declared max -> SCALE");
        TEST_EXPECT_EQ(out[1], SCHED_CAPACITY_SCALE,
            "undeclared on a mixed board -> assumed full capacity");
        TEST_EXPECT_EQ(h, false, "1024 vs assumed-1024 -> not distinguishable");
    }
}

// scheduler.place_by_capacity_synthetic_dtb
//   The core question: "does the policy route a heavy task to the high-capacity
//   CPU, leave a light task put, and not migrate a heavy task already on the
//   biggest core?" util values are chosen far from the misfit boundary so the
//   test is robust to the v1.0 placeholder threshold value.
void test_sched_place_by_capacity_synthetic_dtb(void) {
    // cpu0 = big (1024), cpu1 = little (512).
    u32 caps2[2] = { 1024, 512 };

    // Homogeneous verdict -> identity placement regardless of util.
    TEST_EXPECT_EQ(sched_place_by_capacity(1000u, 1, caps2, 2, false), 1u,
        "homogeneous -> keep prev (heavy task)");
    TEST_EXPECT_EQ(sched_place_by_capacity(50u, 0, caps2, 2, false), 0u,
        "homogeneous -> keep prev (light task)");

    // Heterogeneous: a heavy task on the little core is a misfit -> big core.
    TEST_EXPECT_EQ(sched_place_by_capacity(1000u, 1, caps2, 2, true), 0u,
        "heavy task on little core -> routed to big core");

    // A light task on the little core fits -> stays (no needless migration).
    TEST_EXPECT_EQ(sched_place_by_capacity(50u, 1, caps2, 2, true), 1u,
        "light task on little core -> stays put");

    // A heavy task already on the biggest core stays (nothing bigger to find).
    TEST_EXPECT_EQ(sched_place_by_capacity(1000u, 0, caps2, 2, true), 0u,
        "heavy task on big core -> stays (already the highest capacity)");

    // 4-CPU big.LITTLE: heavy task on a little core -> the first big core.
    {
        u32 caps4[4] = { 1024, 1024, 512, 512 };
        TEST_EXPECT_EQ(sched_place_by_capacity(1000u, 2, caps4, 4, true), 0u,
            "heavy task on little core -> highest-capacity (first big) core");
        TEST_EXPECT_EQ(sched_place_by_capacity(50u, 3, caps4, 4, true), 3u,
            "light task on little core -> stays put");
    }

    // Defensive: prev_cpu out of range -> return prev unchanged.
    TEST_EXPECT_EQ(sched_place_by_capacity(1000u, 5, caps2, 2, true), 5u,
        "out-of-range prev -> returned unchanged");
}

// scheduler.select_target_cpu_homogeneous_is_prev
//   On the REAL (uniform) boot topology, the placement wrapper is the identity
//   for EVERY CPU and EVERY task -- this is the v1.0 behavior-preservation
//   guarantee that ready() == ready_on(self) == the pre-#864 placement. Also
//   pins that a CPU-pinned thread never migrates.
void test_sched_select_target_cpu_homogeneous_is_prev(void) {
    // QEMU virt / RPi declare no capacity-dmips-mhz -> homogeneous.
    TEST_EXPECT_EQ(sched_topology_hetero(), false,
        "boot topology is homogeneous (no capacity-dmips-mhz in the DTB)");
    TEST_EXPECT_EQ(sched_cpu_capacity(0), SCHED_CAPACITY_SCALE,
        "cpu0 capacity is the full scale on a uniform topology");

    struct Thread *t = test_kthread_create(sched_test_thread_a);
    TEST_ASSERT(t != NULL, "thread_create failed");
    t->util = 1000;                      // a "heavy" task...

    // ...still stays on its prev CPU on every CPU, because the topology is
    // homogeneous (the policy short-circuits to prev).
    unsigned n = smp_cpu_count();
    if (n > DTB_MAX_CPUS) n = DTB_MAX_CPUS;
    for (unsigned c = 0; c < n; c++) {
        TEST_EXPECT_EQ(select_target_cpu(t, c), c,
            "homogeneous topology -> select_target_cpu is the identity");
    }

    // A CPU-pinned thread never migrates regardless of topology/util.
    t->cpu_pinned = true;
    TEST_EXPECT_EQ(select_target_cpu(t, 0), 0u,
        "a cpu_pinned thread stays on its home CPU");
    if (n > 1) {
        TEST_EXPECT_EQ(select_target_cpu(t, n - 1u), 0u,
            "a waker's CPU is not a cpu_pinned thread's home");
    }

    thread_free(t);
}

// scheduler.test_phase_placement_stays_home
//   With the notify gate off (the in-kernel test phase), a heavy unpinned
//   thread woken on a LITTLE CPU of a big.LITTLE topology stays on the waking
//   CPU: a placement on another CPU would get no IPI, and a parked secondary
//   has no tick. The topology is faked through the capacity override and the
//   DTB's put back before any assertion can return.
void test_sched_test_phase_placement_stays_home(void) {
    TEST_EXPECT_EQ(sched_notify_enabled_for_test(), false,
        "the test phase runs with the notify gate off");
    unsigned n = smp_cpu_count();
    if (n > DTB_MAX_CPUS) n = DTB_MAX_CPUS;
    // The placement needs a second CPU to move to.
    if (!test_requires(n >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;

    // cpu0 LITTLE, every other CPU big.
    u32 caps[DTB_MAX_CPUS];
    for (unsigned i = 0; i < n; i++)
        caps[i] = i == 0 ? SCHED_CAPACITY_SCALE / 2u : SCHED_CAPACITY_SCALE;

    struct Thread *t = test_kthread_create(sched_test_thread_a);
    TEST_ASSERT(t != NULL, "thread_create failed");
    t->util = 1000;

    // The control, one variable away: the capacity policy itself moves this
    // thread off cpu0, so the faked topology is one that would place it.
    unsigned policy = sched_place_by_capacity(t->util, 0, caps, n, true);

    sched_capacity_override_for_test(caps, n);
    bool hetero = sched_topology_hetero();
    unsigned placed = select_target_cpu(t, 0);
    sched_capacity_init();
    bool restored = !sched_topology_hetero();
    thread_free(t);

    TEST_ASSERT(policy != 0u, "the capacity policy moves a heavy thread off the LITTLE cpu0");
    TEST_EXPECT_EQ(hetero, true, "the override declares the topology heterogeneous");
    TEST_EXPECT_EQ(placed, 0u, "with the notify gate off the thread stays on the waking CPU");
    TEST_EXPECT_EQ(restored, true, "the DTB's uniform topology is back");
}

// scheduler.claim_frees_only_a_dead_thread
//   thread_free takes a thread no run tree has held since it was made or claimed,
//   or one that has exited, and refuses one readied and not exited, which may be
//   on a CPU, a wait list or a tree. Asked through the free's own verdict, with
//   the thread pinned and IRQs masked, so it stays queued on this CPU throughout.
void test_sched_claim_frees_only_a_dead_thread(void) {
    struct Thread *t = sched_test_kthread(sched_test_thread_a);
    TEST_ASSERT(t != NULL, "thread_create failed");
    bool fresh = thread_free_allowed(t);
    irq_state_t s = spin_lock_irqsave(NULL);
    unsigned self = smp_cpu_idx_self();
    ready_on(self, t);
    bool queued = !thread_free_allowed(t);
    bool claimed = sched_claim_for_test(t);
    bool once = !sched_claim_for_test(t);
    bool after = thread_free_allowed(t);
    ready_on(self, t);
    bool again = !thread_free_allowed(t);
    bool reclaimed = sched_claim_for_test(t);
    spin_unlock_irqrestore(NULL, s);
    (void)test_kthread_claim_free(t);

    TEST_ASSERT(fresh, "a thread never readied may be freed");
    TEST_ASSERT(queued, "a readied thread that has not exited may not");
    TEST_ASSERT(claimed, "the claim took it off its run tree");
    TEST_ASSERT(once, "a second claim finds no tree holding it");
    TEST_ASSERT(after, "a claimed thread may be freed");
    TEST_ASSERT(again, "readied again, it may not");
    TEST_ASSERT(reclaimed, "control: the claim took it off again");
}

// scheduler.pinned_wake_goes_home
//
// The boot thread sleeps and a thread on a peer wakes it. It resumes where it lives.
// A secondary has no tick in this phase, so a boot thread placed there hangs the tick
// wait that ends the suite.
static struct Rendez g_pw_rendez;
static volatile bool g_pw_asleep;
static volatile bool g_pw_go;
static volatile u32  g_pw_waker_cpu;
static volatile bool g_pw_stop;

static int pw_cond(void *arg) {
    (void)arg;
    g_pw_asleep = true;
    return g_pw_go;
}

static void pw_waker(void) {
    while (!g_pw_asleep) __asm__ __volatile__("yield" ::: "memory");
    g_pw_waker_cpu = smp_cpu_idx_self();
    g_pw_go = true;
    (void)wakeup(&g_pw_rendez);
    // sched(), not a spin: a boot thread placed here has to run for the test to read it.
    while (!g_pw_stop) sched();
    (void)spin_lock_irqsave(NULL);   // thread_kthread_retire's contract: masked to sched()
    thread_kthread_retire();
    sched();
}

void test_scheduler_pinned_wake_goes_home(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    unsigned home = smp_cpu_idx_self();
    TEST_ASSERT(current_thread()->cpu_pinned, "the fixture is the pinned boot thread");
    rendez_init(&g_pw_rendez);
    g_pw_asleep = false; g_pw_go = false; g_pw_stop = false;
    g_pw_waker_cpu = home;
    struct Thread *w = test_kthread_create(pw_waker);
    TEST_ASSERT(w != NULL, "thread_create failed");
    unsigned peer = (home + 1u) % smp_cpu_count();
    w->cpu_pinned = true;
    ready_on(peer, w);
    (void)gic_send_ipi(peer, IPI_RESCHED);
    (void)sleep(&g_pw_rendez, pw_cond, NULL);
    unsigned here = smp_cpu_idx_self();
    g_pw_stop = true;
    TEST_YIELD_UNTIL(w->state == THREAD_EXITING);
    bool gone = w->state == THREAD_EXITING;
    if (gone) thread_free(w);
    TEST_EXPECT_EQ(g_pw_waker_cpu, (u32)peer, "CONTROL: the wake came from the peer");
    TEST_EXPECT_EQ((u32)here, (u32)home, "the boot thread resumes on its home CPU");
    TEST_ASSERT(gone, "the waker retired");
}

// scheduler.pinned_sleeper_on_a_peer_wakes
//
// A thread pinned to a peer sleeps there, and a wake from here reaches it. The peer is
// parked in this phase with no tick and the wake IPI is gated off, which is sound for a
// thread an idle CPU can steal, and strands one that can run nowhere else.
static struct Rendez g_pp_rendez;
static volatile bool g_pp_asleep;
static volatile bool g_pp_go;
static volatile bool g_pp_woke;
static volatile u32  g_pp_cpu;

static int pp_cond(void *arg) {
    (void)arg;
    g_pp_asleep = true;
    return g_pp_go;
}

static void pp_sleeper(void) {
    (void)sleep(&g_pp_rendez, pp_cond, NULL);
    g_pp_cpu = smp_cpu_idx_self();
    g_pp_woke = true;
    (void)spin_lock_irqsave(NULL);   // thread_kthread_retire's contract: masked to sched()
    thread_kthread_retire();
    sched();
}

void test_scheduler_pinned_sleeper_on_a_peer_wakes(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    unsigned peer = (smp_cpu_idx_self() + 1u) % smp_cpu_count();
    rendez_init(&g_pp_rendez);
    g_pp_asleep = false; g_pp_go = false; g_pp_woke = false;
    g_pp_cpu = smp_cpu_idx_self();
    struct Thread *s = test_kthread_create(pp_sleeper);
    TEST_ASSERT(s != NULL, "thread_create failed");
    s->cpu_pinned = true;
    ready_on(peer, s);
    (void)gic_send_ipi(peer, IPI_RESCHED);
    TEST_YIELD_UNTIL(g_pp_asleep && s->state == THREAD_SLEEPING);
    g_pp_go = true;
    (void)wakeup(&g_pp_rendez);
    TEST_YIELD_UNTIL(g_pp_woke);
    TEST_EXPECT_EQ(g_pp_cpu, (u32)peer, "it woke on the peer it is pinned to");
    TEST_YIELD_UNTIL(s->state == THREAD_EXITING);
    thread_free(s);
}

// scheduler.seat_client_takes_interactive
//
// The designation as a spawn thunk makes it, on the child's own first thread: that
// thread and the Proc's next one become INTERACTIVE, and no more than two live at once.
// Only a designation that took does it, and a fork of the compositor is not the compositor.
#define SCB_UNSEEN 0xffu
static struct {
    volatile u32 before, first, later, third, again, denied, grand;
    volatile int grand_pid;
} g_scb;

static void scb_grand(void *arg) {
    (void)arg;
    g_scb.grand = current_thread()->band;
    exits("ok");
}

static void scb_child(void *arg) {
    (void)arg;
    struct Thread *self = current_thread();
    g_scb.before = self->band;
    apply_spawn_perms(self->proc, SPAWN_PERM_SEAT_CLIENT);
    g_scb.first = self->band;
    struct Thread *later = thread_create(self->proc, sched_test_thread_a);
    struct Thread *third = thread_create(self->proc, sched_test_thread_a);
    if (later) { g_scb.later = later->band; thread_free(later); }
    if (third) { g_scb.third = third->band; thread_free(third); }
    struct Thread *again = thread_create(self->proc, sched_test_thread_a);
    if (again) { g_scb.again = again->band; thread_free(again); }
    int gpid = rfork(RFPROC, scb_grand, NULL);
    g_scb.grand_pid = gpid;
    if (gpid > 0) {
        int st = -1;
        (void)wait_pid_for(gpid, 0, &st);
    }
    exits("ok");
}

// One variable from scb_child's first: the same mark with the role already held.
static void scb_denied(void *arg) {
    (void)arg;
    apply_spawn_perms(current_thread()->proc, SPAWN_PERM_SEAT_CLIENT);
    g_scb.denied = current_thread()->band;
    exits("ok");
}

void test_scheduler_seat_client_takes_interactive(void) {
    u32 runner = SCB_UNSEEN, held = SCB_UNSEEN, refused = SCB_UNSEEN;
    bool bound = false, taken = false, rebound = false;
    int pid = -1, reaped = -2, st = -1, denied_pid = -1, denied_reaped = -2;
    g_scb.before = g_scb.first = g_scb.later = g_scb.third = SCB_UNSEEN;
    g_scb.again = g_scb.denied = g_scb.grand = SCB_UNSEEN;
    g_scb.grand_pid = 0;

    proc_test_seat_reset();
    struct Proc *service = proc_alloc();
    struct Proc *holder = proc_alloc();
    struct Proc *other = proc_alloc();
    if (service && holder && other) {
        service->state = PROC_STATE_ALIVE;
        holder->state = PROC_STATE_ALIVE;
        other->state = PROC_STATE_ALIVE;
        bound = proc_set_seat_service(service) == 0;
        apply_spawn_perms(holder, SPAWN_PERM_SEAT_CLIENT);
        taken = (holder->proc_flags & PROC_FLAG_SEAT_CLIENT) != 0;
        apply_spawn_perms(other, SPAWN_PERM_SEAT_CLIENT);
        runner = current_thread()->band;
        struct Thread *h = thread_create(holder, sched_test_thread_a);
        struct Thread *o = thread_create(other, sched_test_thread_a);
        if (h) { held = h->band; thread_free(h); }
        if (o) { refused = o->band; thread_free(o); }
        denied_pid = rfork_with_caps(RFPROC, scb_denied, NULL, CAP_NONE);
        denied_reaped = denied_pid > 0 ? wait_pid_for(denied_pid, 0, &st) : -1;

        proc_test_seat_reset();
        rebound = proc_set_seat_service(service) == 0;
        pid = rfork_with_caps(RFPROC, scb_child, NULL, CAP_NONE);
        reaped = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
    }
    proc_test_seat_reset();
    if (service) { service->state = PROC_STATE_ZOMBIE; proc_free(service); }
    if (holder)  { holder->state = PROC_STATE_ZOMBIE;  proc_free(holder); }
    if (other)   { other->state = PROC_STATE_ZOMBIE;   proc_free(other); }

    TEST_ASSERT(service && holder && other, "the fixture's Procs");
    TEST_ASSERT(bound && rebound, "the seat service is bound before each designation");
    TEST_ASSERT(taken, "the first designation took");
    TEST_EXPECT_EQ(runner, (u32)SCHED_BAND_NORMAL, "the kernel thread that spawned it stays NORMAL");
    TEST_EXPECT_EQ(held, (u32)SCHED_BAND_INTERACTIVE, "a designated Proc's new thread is INTERACTIVE");
    TEST_EXPECT_EQ(refused, (u32)SCHED_BAND_NORMAL, "a refused designation gives no band");
    TEST_ASSERT(denied_pid > 0 && denied_reaped == denied_pid, "the refused child spawned and was reaped");
    TEST_EXPECT_EQ(g_scb.denied, (u32)SCHED_BAND_NORMAL, "a refused designation leaves the child's own thread NORMAL");
    TEST_ASSERT(pid > 0 && reaped == pid, "the child spawned and was reaped");
    TEST_EXPECT_EQ(g_scb.before, (u32)SCHED_BAND_NORMAL, "CONTROL: the child starts NORMAL");
    TEST_EXPECT_EQ(g_scb.first, (u32)SCHED_BAND_INTERACTIVE, "the designated child's first thread is INTERACTIVE");
    TEST_EXPECT_EQ(g_scb.later, (u32)SCHED_BAND_INTERACTIVE, "and so is the thread it makes next");
    TEST_EXPECT_EQ(g_scb.third, (u32)SCHED_BAND_NORMAL, "a third live thread is NORMAL");
    TEST_EXPECT_EQ(g_scb.again, (u32)SCHED_BAND_INTERACTIVE, "the bound counts live threads, so room comes back");
    TEST_ASSERT(g_scb.grand_pid > 0, "the child's own rfork succeeded");
    TEST_EXPECT_EQ(g_scb.grand, (u32)SCHED_BAND_NORMAL, "a fork of the compositor is NORMAL");
}

// A peer held by a pinned kernel thread spinning with IRQs masked dispatches
// nothing until it is let go, so what a test queues there stays queued. A parked
// peer is not enough: its WFI may end with no IPI, and its idle loop then picks.
static volatile bool g_ph_held, g_ph_go, g_ph_exited;

static void ph_holds(void) {
    irq_state_t s = spin_lock_irqsave(NULL);
    __atomic_store_n(&g_ph_held, true, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&g_ph_go, __ATOMIC_ACQUIRE))
        __asm__ __volatile__("yield" ::: "memory");
    spin_unlock_irqrestore(NULL, s);
    test_kthread_park_terminal(&g_ph_exited);
}

// The holder, running on `peer`, or NULL; whether it holds is g_ph_held.
static struct Thread *ph_hold(unsigned peer) {
    __atomic_store_n(&g_ph_held, false, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ph_go, false, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ph_exited, false, __ATOMIC_RELAXED);
    struct Thread *h = test_kthread_create(ph_holds);
    if (!h) return NULL;
    h->cpu_pinned = true;
    ready_on(peer, h);
    (void)gic_send_ipi(peer, IPI_RESCHED);
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_ph_held, __ATOMIC_ACQUIRE));
    return h;
}

// Lets the peer go and joins the holder: true once it exited and was freed.
static bool ph_release(struct Thread *h) {
    __atomic_store_n(&g_ph_go, true, __ATOMIC_RELEASE);
    return h && test_kthread_join_free(h, &g_ph_exited);
}

// A thread a test names here: the ender records whether it is still on a run tree
// when the ender runs, which the runner's end must have taken it off first.
static struct Thread *volatile g_end_probe;
static volatile bool g_end_probe_queued;

// The runner's ender for this suite (test_kthreads_end): every wait a thread here
// parks in is let go, so one a test that failed left waiting runs to its exit. A
// Rendez no test has set up is zeroed, which is its initial state.
void sched_test_end_kthreads(void) {
    struct Thread *probe = g_end_probe;
    if (probe) {
        bool queued = false;
        for (unsigned c = 0; c < smp_cpu_count(); c++)
            queued = queued || sched_in_cpu_tree(c, probe);
        g_end_probe_queued = queued;
    }
    g_preempt_test_running = false;
    __atomic_store_n(&g_np_go, 1u, __ATOMIC_RELEASE);
    g_pw_asleep = true;
    g_pw_stop = true;
    g_pp_go = true;
    (void)wakeup(&g_pp_rendez);
    __atomic_store_n(&g_ph_go, true, __ATOMIC_RELEASE);
}

// scheduler.ender_lets_a_stranded_spinner_go
//   A spinner its test left spinning is let go by the suite's ender. On a peer,
//   which has no tick in this phase, nothing else would stop it.
void test_sched_ender_lets_a_stranded_spinner_go(void) {
    bool smp = smp_cpu_count() >= 2;
    unsigned peer = (smp_cpu_idx_self() + 1u) % smp_cpu_count();
    g_preempt_test_running = true;
    g_preempt_test_nturns = 0;
    __atomic_store_n(&g_preempt_test_exited[0], false, __ATOMIC_RELAXED);
    struct Thread *t = sched_test_kthread(preempt_test_thread_a);
    if (!t) g_preempt_test_running = false;
    TEST_ASSERT(t != NULL, "thread_create failed");
    if (smp) {
        ready_on(peer, t);
        (void)gic_send_ipi(peer, IPI_RESCHED);
    } else {
        ready(t);
    }
    TEST_YIELD_UNTIL_SOFT(g_preempt_test_nturns != 0);
    bool spun = g_preempt_test_nturns != 0;
    (void)test_kthreads_end();
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_preempt_test_exited[0], __ATOMIC_ACQUIRE));
    bool ended = __atomic_load_n(&g_preempt_test_exited[0], __ATOMIC_ACQUIRE);
    g_preempt_test_running = false;
    bool freed = test_kthread_join_free(t, &g_preempt_test_exited[0]);
    TEST_ASSERT(spun, "premise: the spinner ran");
    TEST_ASSERT(ended, "the ender let a stranded spinner run to its park");
    TEST_ASSERT(freed, "control: the spinner exited and was freed");
}

// scheduler.end_takes_an_unrun_thread_off_before_its_enders
//   The runner's end, on a peer held so it dispatches nothing until the suite's
//   ender lets it go: a thread queued there that never ran is off its tree before
//   the ender runs, and the ender then lets the holder go and wakes the sleeper
//   pinned there, which runs to its exit with no other help. All three are pinned,
//   so none can move.
static volatile bool g_ku_ran, g_ku_exited;

static void ku_never_runs(void) {
    __atomic_store_n(&g_ku_ran, true, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_ku_exited);
}

void test_sched_end_takes_an_unrun_thread_off_before_its_enders(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    unsigned peer = (smp_cpu_idx_self() + 1u) % smp_cpu_count();
    rendez_init(&g_pp_rendez);
    g_pp_asleep = false; g_pp_go = false; g_pp_woke = false;
    __atomic_store_n(&g_ku_ran, false, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ku_exited, false, __ATOMIC_RELAXED);
    struct Thread *s = test_kthread_create(pp_sleeper);
    TEST_ASSERT(s != NULL, "thread_create failed");
    struct Thread *u = test_kthread_create(ku_never_runs);
    if (!u) thread_free(s);
    TEST_ASSERT(u != NULL, "thread_create failed");
    s->cpu_pinned = true;
    u->cpu_pinned = true;
    ready_on(peer, s);
    (void)gic_send_ipi(peer, IPI_RESCHED);
    TEST_YIELD_UNTIL_SOFT(g_pp_asleep && s->state == THREAD_SLEEPING);
    bool asleep = g_pp_asleep && s->state == THREAD_SLEEPING;

    struct Thread *h = ph_hold(peer);
    bool held = __atomic_load_n(&g_ph_held, __ATOMIC_ACQUIRE);
    bool u_queued = false, u_kept = true, ended = false;
    u32 off = 0;
    if (asleep && held) {
        ready_on(peer, u);
        u_queued = sched_in_cpu_tree(peer, u);
        g_end_probe_queued = true;
        g_end_probe = u;
        off = test_kthreads_end();
        g_end_probe = NULL;
        u_kept = g_end_probe_queued;
        ended = true;
    }
    // Nothing here lets the holder go or wakes the sleeper before these reads.
    if (ended)
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_ph_exited, __ATOMIC_ACQUIRE) &&
                              s->state == THREAD_EXITING);
    bool h_let_go = ended && __atomic_load_n(&g_ph_exited, __ATOMIC_ACQUIRE);
    bool s_ran = ended && s->state == THREAD_EXITING;
    bool released = ph_release(h);
    if (!g_pp_go) {
        g_pp_go = true;
        (void)wakeup(&g_pp_rendez);
    }
    TEST_YIELD_UNTIL_SOFT(s->state == THREAD_EXITING);
    bool s_gone = s->state == THREAD_EXITING;
    if (s_gone) thread_free(s);
    // Off its tree, it can never run; taken by a pick first, it ran and is joined.
    (void)sched_claim_for_test(u);
    bool u_unrun = __atomic_load_n(&u->state, __ATOMIC_ACQUIRE) == THREAD_RUNNABLE &&
                   !__atomic_load_n(&u->on_cpu, __ATOMIC_ACQUIRE) &&
                   __atomic_load_n(&u->nsched, __ATOMIC_RELAXED) == 0;
    bool u_freed = true;
    if (u_unrun) thread_free(u);
    else u_freed = test_kthread_join_free(u, &g_ku_exited);
    bool ran = __atomic_load_n(&g_ku_ran, __ATOMIC_ACQUIRE);

    TEST_ASSERT(asleep, "premise: the thread to wake slept on the peer");
    TEST_ASSERT(held, "premise: the peer was held");
    TEST_ASSERT(u_queued, "premise: the thread that never ran was queued on the held peer");
    TEST_ASSERT(!u_kept, "the end took the thread that never ran off its tree before the ender ran");
    TEST_EXPECT_EQ(off, 1u, "and it took that one alone");
    TEST_ASSERT(h_let_go, "the ender let the held peer go");
    TEST_ASSERT(s_ran, "the ender woke the sleeper on the peer, which ran to its exit");
    TEST_ASSERT(!ran, "the thread that never ran never ran");
    TEST_ASSERT(u_freed, "control: the thread that never ran was freed");
    TEST_ASSERT(released, "control: the holder exited and was freed");
    TEST_ASSERT(s_gone, "control: the woken thread ran to its exit");
}

// scheduler.a_yielder_run_again_parks
//   Each of this suite's yielders, its test let go and run again, parks, so the
//   sweep finds it exited rather than running in the trampoline's halt. Queued
//   here with IRQs masked, and pinned, so the yield runs it here and nothing else
//   can (yield_dispatches_queued_work's shape).
void test_sched_a_yielder_run_again_parks(void) {
    static void (*const entry[])(void) = {
        sched_test_thread_a, sched_test_thread_b, kstack_probe_entry,
    };
    static const char *const parks[] = {
        "a yielder run again parks",
        "the second yielder run again parks",
        "the stack probe run again parks",
    };
    for (unsigned i = 0; i < sizeof entry / sizeof entry[0]; i++) {
        g_test_sched_state[0] = 0;
        g_test_sched_state[1] = 0;
        __atomic_store_n(&g_sched_yielder_exited, false, __ATOMIC_RELAXED);
        struct Thread *t = sched_test_kthread(entry[i]);
        TEST_ASSERT(t != NULL, "thread_create failed");
        irq_state_t s = spin_lock_irqsave(NULL);
        ready_on(smp_cpu_idx_self(), t);
        bool dispatched = sched_yield_hint();
        spin_unlock_irqrestore(NULL, s);
        u64 ran = __atomic_load_n(&t->nsched, __ATOMIC_RELAXED);
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_sched_yielder_exited, __ATOMIC_ACQUIRE));
        // One that did not park may still run: the sweep is left with it.
        bool parked = __atomic_load_n(&g_sched_yielder_exited, __ATOMIC_ACQUIRE);
        bool freed = parked && test_kthread_join_free(t, &g_sched_yielder_exited);
        TEST_ASSERT(dispatched && ran == 1u, "premise: it ran once and yielded");
        TEST_ASSERT(parked, parks[i]);
        TEST_ASSERT(freed, "control: it was freed");
    }
}

// scheduler.ready_on_cross_cpu_enqueue
//   The enqueue MECHANISM (ready_on) places a thread on an EXPLICIT target
//   CPU's run tree -- the load-bearing capability the placement policy + a
//   future misfit-push both consume. The target is held (ph_hold) and the thread
//   pinned, so it sits still (deterministic) until removed: no other CPU's idle
//   steals it. At -smp 1 the
//   self-target path is exercised instead, IRQs masked so this CPU cannot
//   dispatch it first.
void test_sched_ready_on_cross_cpu_enqueue(void) {
    struct Thread *t = sched_test_kthread(sched_test_thread_a);
    TEST_ASSERT(t != NULL, "thread_create failed");
    TEST_EXPECT_EQ(t->state, THREAD_RUNNABLE, "fresh thread is RUNNABLE");

    unsigned self = smp_cpu_idx_self();

    if (smp_cpu_count() >= 2) {
        unsigned peer = (self == 1) ? 0u : 1u;
        struct Thread *h = ph_hold(peer);
        bool held = h && __atomic_load_n(&g_ph_held, __ATOMIC_ACQUIRE);
        bool on_peer = false, not_self = false, resched = false;
        if (held) {
            ready_on(peer, t);
            on_peer  = sched_in_cpu_tree(peer, t);
            not_self = !sched_in_cpu_tree(self, t);
            // #866 F1: cross-CPU placement set the TARGET's need_resched so it
            // reschedules + considers the placed thread at its next preempt point
            // (not after a full slice). need_resched_set is NOT notify-gated, so the
            // held peer's flag is observably set here even with notify disabled.
            // The flag self-heals: the peer clears it at its next sched() entry
            // (the holder's own park), so it leaves no lasting state.
            resched  = sched_need_resched_pending(peer);
        }
        // Off its tree before the peer is let go, and freed before any judging.
        (void)sched_claim_for_test(t);
        bool removed = !sched_in_cpu_tree(self, t) && !sched_in_cpu_tree(peer, t);
        bool let_go = ph_release(h);
        thread_free(t);
        TEST_ASSERT(h != NULL, "premise: the holder was made");
        TEST_ASSERT(held, "premise: the holder holds the peer");
        TEST_ASSERT(on_peer, "ready_on placed the thread on the target peer's run tree");
        TEST_ASSERT(not_self, "the thread is NOT on the caller's own tree (placed cross-CPU)");
        TEST_ASSERT(resched, "cross-CPU placement requested a reschedule on the target");
        TEST_ASSERT(removed, "removed from the peer's tree, and on no other");
        TEST_ASSERT(let_go, "the holder let the peer go and was joined");
    } else {
        // -smp 1: only the self target exists; ready_on(self) == local enqueue.
        irq_state_t s = spin_lock_irqsave(NULL);
        ready_on(self, t);
        bool placed = sched_in_cpu_tree(self, t);
        (void)sched_claim_for_test(t);
        bool removed = !sched_in_cpu_tree(self, t);
        spin_unlock_irqrestore(NULL, s);
        thread_free(t);
        TEST_ASSERT(placed, "ready_on(self) placed the thread on the caller's run tree");
        TEST_ASSERT(removed, "removed from self tree");
    }
}

// scheduler.run_tree_match_is_exact
//   A run-tree match names the one CPU whose tree holds the thread. Two threads
//   queued on this CPU link each other: each matches this CPU's tree and no
//   other CPU's, and the removal walk takes the second off it alone. A match
//   read from the links would name every CPU. IRQs stay masked from the first
//   placement to the last removal, so this CPU dispatches neither, and both are
//   pinned, so no peer's idle steals either.
void test_sched_run_tree_match_is_exact(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    struct Thread *a = sched_test_kthread(sched_test_thread_a);
    struct Thread *b = a ? sched_test_kthread(sched_test_thread_a) : NULL;
    bool queued = false, exact = false, walked = false, off = true;
    if (b) {
        irq_state_t s = spin_lock_irqsave(NULL);
        unsigned self = smp_cpu_idx_self();
        ready_on(self, a);
        ready_on(self, b);
        queued = sched_in_cpu_tree(self, a) && sched_in_cpu_tree(self, b);
        exact = true;
        for (unsigned c = 0; c < smp_cpu_count(); c++)
            if (c != self && (sched_in_cpu_tree(c, a) || sched_in_cpu_tree(c, b)))
                exact = false;
        if (exact) {
            (void)sched_claim_for_test(b);
            walked = !sched_in_cpu_tree(self, b) && sched_in_cpu_tree(self, a);
        }
        // Off this CPU's tree by asking it alone: a walk on a match that is not
        // exact would unlink under another CPU's lock.
        (void)sched_remove_from_cpu_for_test(self, b);
        (void)sched_remove_from_cpu_for_test(self, a);
        off = !sched_in_cpu_tree(self, a) && !sched_in_cpu_tree(self, b);
        spin_unlock_irqrestore(NULL, s);
    }
    if (b) thread_free(b);
    if (a) thread_free(a);
    TEST_ASSERT(b != NULL, "premise: both threads made");
    TEST_ASSERT(queued, "premise: both queued on this CPU");
    TEST_ASSERT(exact, "a queued thread with a neighbour matches its own CPU's tree and no other");
    TEST_ASSERT(walked, "the removal walk took the second off its tree and left the first");
    TEST_ASSERT(off, "control: both are off the tree before their free");
}

// scheduler.a_waking_peer_steals_only_an_unpinned_thread
//   Masking IRQs keeps this CPU from dispatching a thread it queued, but not a
//   peer from stealing it: a peer whose own tree is empty steals at its next
//   sched(), which follows every wake. Pinned, the thread stays. Both are queued
//   here with IRQs masked and the peer is woken again and again, first until the
//   unpinned one has run, then for a while longer, which a pin the steal ignored
//   would not survive.
static volatile bool g_ws_ran[2], g_ws_exited[2];

static void ws_pinned(void) {
    __atomic_store_n(&g_ws_ran[0], true, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_ws_exited[0]);
}

static void ws_unpinned(void) {
    __atomic_store_n(&g_ws_ran[1], true, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_ws_exited[1]);
}

// Wakes `peer` every millisecond until `stop` reads true or `until_ns` passes.
static void ws_wake_until(unsigned peer, volatile bool *stop, u64 until_ns) {
    u64 next = 0;
    while (!(stop && __atomic_load_n(stop, __ATOMIC_ACQUIRE))) {
        u64 now = timer_now_ns();
        if (now >= until_ns) return;
        if (now >= next) {
            (void)gic_send_ipi(peer, IPI_RESCHED);
            next = now + 1000ull * 1000ull;
        }
        __asm__ __volatile__("yield" ::: "memory");
    }
}

// Claimed off its tree (here or by the caller), a thread can never run again and
// is freed; one no tree held has run, and is joined.
static bool ws_free(struct Thread *t, volatile bool *exited) {
    (void)sched_claim_for_test(t);
    if (__atomic_load_n(&t->queue_mark, __ATOMIC_RELAXED) == THREAD_QUEUE_CLAIMED) {
        thread_free(t);
        return true;
    }
    return test_kthread_join_free(t, exited);
}

void test_sched_a_waking_peer_steals_only_an_unpinned_thread(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    unsigned self = smp_cpu_idx_self();
    unsigned peer = (self + 1u) % smp_cpu_count();
    for (unsigned i = 0; i < 2; i++) {
        __atomic_store_n(&g_ws_ran[i], false, __ATOMIC_RELAXED);
        __atomic_store_n(&g_ws_exited[i], false, __ATOMIC_RELAXED);
    }
    struct Thread *p = test_kthread_create(ws_pinned);
    TEST_ASSERT(p != NULL, "thread_create failed");
    struct Thread *u = test_kthread_create(ws_unpinned);
    if (!u) thread_free(p);
    TEST_ASSERT(u != NULL, "thread_create failed");
    p->cpu_pinned = true;

    irq_state_t s = spin_lock_irqsave(NULL);
    ready_on(self, p);
    ready_on(self, u);
    // A peer whose WFI ended with no IPI may already have taken u.
    bool queued = sched_in_cpu_tree(self, p) &&
                  (sched_in_cpu_tree(self, u) ||
                   __atomic_load_n(&u->on_cpu, __ATOMIC_ACQUIRE) ||
                   __atomic_load_n(&u->nsched, __ATOMIC_RELAXED) != 0);
    u64 budget = timer_now_ns() + TEST_YIELD_BUDGET_NS;
    ws_wake_until(peer, &g_ws_exited[1], budget);
    while (__atomic_load_n(&u->on_cpu, __ATOMIC_ACQUIRE) && timer_now_ns() < budget)
        __asm__ __volatile__("yield" ::: "memory");
    bool stolen = __atomic_load_n(&g_ws_ran[1], __ATOMIC_ACQUIRE);
    ws_wake_until(peer, NULL, timer_now_ns() + 20ull * 1000ull * 1000ull);
    bool kept = sched_in_cpu_tree(self, p) && !__atomic_load_n(&g_ws_ran[0], __ATOMIC_ACQUIRE);
    (void)sched_claim_for_test(p);
    (void)sched_claim_for_test(u);
    spin_unlock_irqrestore(NULL, s);
    bool p_freed = ws_free(p, &g_ws_exited[0]);
    bool u_freed = ws_free(u, &g_ws_exited[1]);

    TEST_ASSERT(queued, "premise: both were queued on this CPU");
    TEST_ASSERT(stolen, "a woken peer stole the unpinned thread from a CPU with IRQs masked");
    TEST_ASSERT(kept, "the pinned thread stayed on the CPU that queued it, unrun");
    TEST_ASSERT(p_freed && u_freed, "control: both were freed");
}

// scheduler.cpu_surplus_for_kick  (TI-4c)
//   The busy-tick overload kick (sched_rebalance.tla::Overload) fires only when
//   THIS CPU holds work a parked peer could steal: a thread that is not
//   cpu_pinned in a non-IDLE band, which is what try_steal takes. The idle
//   park's re-check and sched_yield_hint ask whether anything is queued at all,
//   and must count a pinned thread. Assert: nothing queued -> neither; a pinned
//   NORMAL thread alone -> queued, not surplus; an unpinned thread readied behind
//   it (its slice is granted later, so it sorts behind) ->
//   surplus, so the look goes past the head; a band-IDLE thread -> neither (the
//   per-CPU idle + best-effort IDLE work are never a cross-CPU kick reason).
//   Each look runs with IRQs masked, so no tick on this CPU runs a queued
//   thread. A peer can still take the unpinned thread, or hold this tree's lock,
//   which makes the look answer "no" without looking: such a try is repeated,
//   and each leg must have one clean try. thread_may_run_on (the inert affinity-
//   ready gate) is exercised on the placement path by ready_on_cross_cpu_enqueue.
static volatile bool g_sk_exited;

static void sk_unpinned(void) {
    test_kthread_park_terminal(&g_sk_exited);
}

// Readies `pinned`, then `unpinned` if given, on `self`; asks both predicates;
// takes the threads off again -- all with IRQs masked. True if the look was
// clean: the lock was free, and `unpinned` was still queued after it (a thread
// a peer takes runs there and parks for good, so still queued after the look
// means queued throughout it).
static bool sk_look(unsigned self, struct Thread *pinned, struct Thread *unpinned,
                    bool *queued, bool *surplus) {
    bool contended = false;
    irq_state_t s = spin_lock_irqsave(NULL);
    ready_on(self, pinned);
    if (unpinned) ready_on(self, unpinned);
    *queued = sched_cpu_has_queued_work_for_test(self);
    *surplus = sched_cpu_has_surplus_for_test(self, &contended);
    bool stayed = !unpinned || sched_in_cpu_tree(self, unpinned);
    (void)sched_claim_for_test(pinned);
    if (unpinned) (void)sched_claim_for_test(unpinned);
    spin_unlock_irqrestore(NULL, s);
    return stayed && !contended;
}

void test_sched_cpu_surplus_for_kick(void) {
    static const unsigned tries = 8;
    unsigned self = smp_cpu_idx_self();
    bool contended = false;

    // Baseline: with no queued non-idle work on self, neither predicate holds.
    TEST_EXPECT_EQ(sched_cpu_has_queued_work_for_test(self), false,
        "nothing queued when self's non-idle bands are empty");
    TEST_EXPECT_EQ(sched_cpu_has_surplus_for_test(self, &contended), false,
        "no surplus when self's non-idle bands are empty");

    // A pinned NORMAL thread alone: queued work, but nothing a peer can take.
    bool clean = false, queued = false, surplus = true;
    for (unsigned i = 0; i < tries && !clean; i++) {
        struct Thread *pinned = sched_test_kthread(sched_test_thread_a);   // default NORMAL
        TEST_ASSERT(pinned != NULL, "thread_create(pinned) failed");
        clean = sk_look(self, pinned, NULL, &queued, &surplus);
        thread_free(pinned);
    }
    TEST_ASSERT(clean, "premise: a look at the pinned thread found the run-tree lock free");
    TEST_EXPECT_EQ(queued, true, "a queued pinned NORMAL thread is queued work");
    TEST_EXPECT_EQ(surplus, false, "a pinned NORMAL thread alone is NOT kick surplus");

    // An unpinned thread behind it: the look goes past the pinned head.
    clean = false;
    surplus = false;
    for (unsigned i = 0; i < tries && !clean; i++) {
        __atomic_store_n(&g_sk_exited, false, __ATOMIC_RELAXED);
        struct Thread *pinned = sched_test_kthread(sched_test_thread_a);
        TEST_ASSERT(pinned != NULL, "thread_create(pinned) failed");
        struct Thread *unpinned = test_kthread_create(sk_unpinned);
        if (!unpinned) thread_free(pinned);
        TEST_ASSERT(unpinned != NULL, "thread_create(unpinned) failed");
        clean = sk_look(self, pinned, unpinned, &queued, &surplus);
        thread_free(pinned);
        TEST_ASSERT(ws_free(unpinned, &g_sk_exited), "control: the unpinned thread was freed");
    }
    TEST_ASSERT(clean, "premise: a look saw the unpinned thread queued with the lock free");
    TEST_EXPECT_EQ(surplus, true,
        "an unpinned thread queued behind a pinned head IS kick surplus");

    // A band-IDLE thread is neither (both predicates exclude the IDLE band: it
    // holds the pinned idle + at most best-effort work, never worth a kick).
    struct Thread *idle_band = sched_test_kthread(sched_test_thread_b);
    TEST_ASSERT(idle_band != NULL, "thread_create(idle_band) failed");
    idle_band->band = SCHED_BAND_IDLE;
    ready(idle_band);
    bool idle_queued = sched_cpu_has_queued_work_for_test(self);
    bool idle_surplus = sched_cpu_has_surplus_for_test(self, &contended);
    (void)sched_claim_for_test(idle_band);
    thread_free(idle_band);
    TEST_EXPECT_EQ(idle_queued, false, "a band-IDLE thread is not queued work");
    TEST_EXPECT_EQ(idle_surplus, false, "a band-IDLE thread is NOT a cross-CPU kick reason");
}

// scheduler.yield_fast_path_no_work  (#33)
//   With no queued non-idle work on this CPU, sched_yield_hint returns false
//   WITHOUT dispatching -- the fast path that makes the yield syscall
//   affordable from spin loops (the pinned in-tree idle is NOT competition; an
//   unconditional sched() would bounce through it and back). A queued
//   band-IDLE thread is likewise not competition -- the predicate is
//   cpu_has_queued_work, and band IDLE holds the pinned idle + at most
//   best-effort work that the tick path serves at slice granularity.
void test_sched_yield_fast_path_no_work(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");

    TEST_EXPECT_EQ(sched_yield_hint(), false,
        "yield with an empty local queue takes the fast path (no dispatch)");
    TEST_EXPECT_EQ(current_thread(), kthread(),
        "fast-path yield returns on the calling thread");

    // A band-IDLE occupant is not competition either. Masked across the
    // place->peek->remove triplet so a slice-expiry preempt cannot dispatch
    // the queued thread mid-window (the peek itself never sched()s here).
    struct Thread *idle_band = sched_test_kthread(sched_test_thread_a);
    TEST_ASSERT(idle_band != NULL, "thread_create failed");
    idle_band->band = SCHED_BAND_IDLE;
    irq_state_t s = spin_lock_irqsave(NULL);
    ready(idle_band);
    bool dispatched = sched_yield_hint();
    (void)sched_claim_for_test(idle_band);
    spin_unlock_irqrestore(NULL, s);
    TEST_EXPECT_EQ(dispatched, false,
        "a queued band-IDLE thread does not trigger a yield dispatch");
    thread_free(idle_band);
}

// scheduler.yield_dispatches_queued_work  (#33)
//   The dispatch half: a queued NORMAL thread makes sched_yield_hint dispatch
//   -- the caller is requeued at the back of its band and the queued work
//   runs (the sched_alpha.tla StartSwitch kind="yield" transition, the same
//   one tick preemption drives). The rotation is the dispatch_smoke shape:
//   the queued thread runs (counter increments), yields away, the caller
//   resumes. Pre-#33 nothing but preemption drove this transition from EL0.
void test_sched_yield_dispatches_queued_work(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "run tree must be empty at test entry");
    g_test_sched_state[0] = 0;

    struct Thread *ta = sched_test_kthread(sched_test_thread_a);
    TEST_ASSERT(ta != NULL, "thread_create failed");

    // Mask across the ready -> yield window (the sibling test's RW-2 R2-F1
    // pattern; the #33-audit F3): a slice-expiry preempt landing between
    // ready(ta) and the hint would dispatch ta EARLY, and the hint's own
    // sched() would then re-dispatch it PAST its lone sched() call into the
    // trampoline's wfe halt -- the asserts still pass (ta increments exactly
    // once), but through an unintended ~2-slice detour. sched() runs masked
    // anyway (preempt_check_irq calls it masked), so the dispatch inside the
    // mask is the ordinary shape; ta itself runs unmasked (a fresh thread's
    // trampoline unmasks).
    irq_state_t s = spin_lock_irqsave(NULL);
    ready(ta);
    bool dispatched = sched_yield_hint();
    spin_unlock_irqrestore(NULL, s);

    TEST_EXPECT_EQ(dispatched, true,
        "yield with queued NORMAL work dispatches (returns true)");
    TEST_EXPECT_EQ(g_test_sched_state[0], 1u,
        "the queued thread ran across the yield");
    TEST_EXPECT_EQ(current_thread(), kthread(),
        "the yielding thread resumed after the rotation");

    // ta is RUNNABLE in the tree (suspended inside its own sched()): claimed, then freed.
    (void)test_kthread_claim_free(ta);
    TEST_EXPECT_EQ(sched_runnable_count(), 0u,
        "tree empty after thread_free");
}

// scheduler.ready_on_keeps_a_granted_key
//   Queueing decides no thread's place but a new one's. A thread that has never
//   run is granted its slice here, whole and keyed by the time, whatever its fields
//   held; one that has run keeps its key and what is left of its slice, or a sleep
//   would refill it. (A key used to be a count kept by each CPU, and one from a
//   fast CPU's put a thread behind every other here: RW-2 2A-F1.) IRQs stay masked
//   from each placement to its removal, so this CPU dispatches neither.
void test_sched_ready_on_keeps_a_granted_key(void) {
    unsigned self = smp_cpu_idx_self();
    struct Thread *t = sched_test_kthread(sched_test_thread_a);
    TEST_ASSERT(t != NULL, "thread_create failed");
    t->vd_t = (s64)1 << 62;
    t->slice_remaining = 1;
    irq_state_t s = spin_lock_irqsave(NULL);
    s64 before = (s64)timer_now_ns();
    ready_on(self, t);
    s64 after = (s64)timer_now_ns();
    s64 new_key = t->vd_t, new_slice = t->slice_remaining;
    (void)sched_claim_for_test(t);

    t->nsched = 1;               // as if it had run, here, and slept
    t->last_cpu = (u16)self;
    t->vd_t = 12345;
    t->slice_remaining = 777;
    ready_on(self, t);
    s64 old_key = t->vd_t, old_slice = t->slice_remaining;
    (void)sched_claim_for_test(t);
    spin_unlock_irqrestore(NULL, s);
    thread_free(t);
    TEST_ASSERT(new_key >= before && new_key <= after, "a new thread's key is the time it was queued");
    TEST_EXPECT_EQ(new_slice, (s64)THREAD_SLICE_NS, "and its slice is whole");
    TEST_EXPECT_EQ(old_key, (s64)12345, "one that has run keeps its key");
    TEST_EXPECT_EQ(old_slice, (s64)777, "and what is left of its slice");
}

// scheduler.wake_preempts_policy  (RW-11 SA-1b)
//   The PURE wake-preemption decision (sched_wake_preempts) against synthetic
//   bands -- the verification boundary, like sched_place_by_capacity. Fixed-
//   priority bands (ARCH 8.3): a CPU running its idle yields to ANY real wake; a
//   strictly-higher-priority (lower-number) band preempts; same band is EEVDF-
//   fair (no wake-preempt). This is what enforces 8.3's "always serves the
//   highest-priority band with runnable threads" ON THE WAKE PATH.
void test_sched_wake_preempts_policy(void) {
    // A CPU running its idle yields to ANY real wake (the idle->real case),
    // regardless of the woken band.
    TEST_EXPECT_EQ(sched_wake_preempts(SCHED_BAND_NORMAL,      SCHED_BAND_IDLE, true), true,
        "idle current yields to a NORMAL wake");
    TEST_EXPECT_EQ(sched_wake_preempts(SCHED_BAND_INTERACTIVE, SCHED_BAND_IDLE, true), true,
        "idle current yields to an INTERACTIVE wake");

    // Cross-band: a strictly-higher-priority band preempts (fixed priority).
    TEST_EXPECT_EQ(sched_wake_preempts(SCHED_BAND_INTERACTIVE, SCHED_BAND_NORMAL, false), true,
        "INTERACTIVE wake preempts a NORMAL current");
    TEST_EXPECT_EQ(sched_wake_preempts(SCHED_BAND_NORMAL,      SCHED_BAND_IDLE,   false), true,
        "NORMAL wake preempts an IDLE-band current");

    // Same band: EEVDF-fair, no wake-preempt (latency comes from the band).
    TEST_EXPECT_EQ(sched_wake_preempts(SCHED_BAND_NORMAL,      SCHED_BAND_NORMAL,      false), false,
        "NORMAL wake does NOT preempt a NORMAL current (same band)");
    TEST_EXPECT_EQ(sched_wake_preempts(SCHED_BAND_INTERACTIVE, SCHED_BAND_INTERACTIVE, false), false,
        "INTERACTIVE wake does NOT preempt an INTERACTIVE current (same band)");

    // A lower-priority band never preempts a higher one.
    TEST_EXPECT_EQ(sched_wake_preempts(SCHED_BAND_NORMAL, SCHED_BAND_INTERACTIVE, false), false,
        "NORMAL wake does NOT preempt an INTERACTIVE current");
    TEST_EXPECT_EQ(sched_wake_preempts(SCHED_BAND_IDLE,   SCHED_BAND_NORMAL,      false), false,
        "IDLE wake does NOT preempt a NORMAL current");
}

// scheduler.wake_preempt_same_cpu  (RW-11 SA-1b)
//   ready_on(self, t) sets THIS CPU's need_resched iff t outranks the current
//   (running test-runner) thread -- the same-CPU analog of the #866 F1 cross-CPU
//   need_resched, the half that was missing (the 6 ms slice cliff). The runner is
//   a NORMAL kproc thread: an INTERACTIVE wake preempts it (flag set); a NORMAL
//   wake does not (same band). Masked across the place->observe->remove window (a
//   slice-expiry preempt would dispatch the placed thread / race the flag, like
//   the clamp test above) + a clean baseline via the test-clear. Also pins the
//   sched_mark_interactive gate: it is a no-op on a kproc (kernel) thread.
void test_sched_wake_preempt_same_cpu(void) {
    unsigned self = smp_cpu_idx_self();

    // (a) A higher-band (INTERACTIVE) same-CPU wake sets need_resched.
    struct Thread *hi = sched_test_kthread(sched_test_thread_a);
    TEST_ASSERT(hi != NULL, "thread_create hi failed");
    hi->band = SCHED_BAND_INTERACTIVE;               // synthetic: drive the mechanism directly
    irq_state_t s = spin_lock_irqsave(NULL);
    sched_clear_need_resched_for_test(self);
    ready_on(self, hi);
    bool hi_pending = sched_need_resched_pending(self);
    (void)sched_claim_for_test(hi);
    sched_clear_need_resched_for_test(self);          // leave no dangling preempt
    spin_unlock_irqrestore(NULL, s);
    TEST_EXPECT_EQ(hi_pending, true,
        "an INTERACTIVE same-CPU wake set need_resched (preempts the NORMAL runner)");
    thread_free(hi);

    // (b) A same-band (NORMAL) same-CPU wake does NOT set need_resched.
    struct Thread *lo = sched_test_kthread(sched_test_thread_a);
    TEST_ASSERT(lo != NULL, "thread_create lo failed");
    TEST_EXPECT_EQ(lo->band, (u32)SCHED_BAND_NORMAL, "fresh thread is NORMAL (== runner band)");
    s = spin_lock_irqsave(NULL);
    sched_clear_need_resched_for_test(self);
    ready_on(self, lo);
    bool lo_pending = sched_need_resched_pending(self);
    (void)sched_claim_for_test(lo);
    sched_clear_need_resched_for_test(self);
    spin_unlock_irqrestore(NULL, s);
    TEST_EXPECT_EQ(lo_pending, false,
        "a NORMAL same-CPU wake did NOT set need_resched (same band is EEVDF-fair)");
    thread_free(lo);

    // (c) sched_mark_interactive is a no-op on a kproc (kernel) thread -- the
    //     gate that keeps the in-kernel test runner (and any kproc) NORMAL, so
    //     the IRQ-wait / console-read boost never pollutes kernel scheduling.
    struct Thread *k = test_kthread_create(sched_test_thread_a);
    TEST_ASSERT(k != NULL, "thread_create k failed");
    TEST_EXPECT_EQ(k->band, (u32)SCHED_BAND_NORMAL, "fresh kproc thread is NORMAL");
    sched_mark_interactive(k);
    TEST_EXPECT_EQ(k->band, (u32)SCHED_BAND_NORMAL,
        "sched_mark_interactive is a no-op on a kproc (kernel) thread");
    thread_free(k);
}

// ===========================================================================
// #360: the per-CPU plain-spinlock preempt count (spinlock.h).

// spinlock.preempt_count_balance -- bookkeeping: inc on lock / trylock-
// success, none on trylock-failure, dec on unlock; the irqsave-with-lock
// variants count too; the raw variants never count. Whole test under an IRQ
// mask so no tick perturbs the reads (the counted IRQ-handler locks are
// inc/dec-balanced within each handler, but masking makes the assertions
// exact). The count is per-thread (Thread.preempt_count, #360).
void test_spinlock_preempt_count_balance(void) {
    irq_state_t s0 = spin_lock_irqsave(NULL);
    struct Thread *me = current_thread();
    u32 base = me->preempt_count;

    spin_lock_t a = SPIN_LOCK_INIT;
    spin_lock_t b = SPIN_LOCK_INIT;

    // Read under the locks and judged behind them: an assertion returns.
    spin_lock(&a);
    u32  lock    = me->preempt_count;
    bool took    = spin_trylock(&b);
    u32  taken   = me->preempt_count;
    bool again   = spin_trylock(&b);
    u32  refused = me->preempt_count;
    if (took) spin_unlock(&b);
    u32  unlock  = me->preempt_count;

    irq_state_t s1 = spin_lock_irqsave(&b);
    u32  save    = me->preempt_count;
    spin_unlock_irqrestore(&b, s1);
    u32  restore = me->preempt_count;

    spin_lock_raw(&b);
    u32  raw     = me->preempt_count;
    spin_unlock_raw(&b);
    u32  unraw   = me->preempt_count;

    spin_unlock(&a);
    u32  end     = me->preempt_count;
    me->preempt_count = base;
    spin_unlock_irqrestore(NULL, s0);

    TEST_EXPECT_EQ(lock, base + 1u, "spin_lock increments");
    TEST_EXPECT_EQ(took, true, "trylock acquires a free lock");
    TEST_EXPECT_EQ(taken, base + 2u, "trylock-success increments");
    TEST_EXPECT_EQ(again, false, "trylock on a held lock fails");
    TEST_EXPECT_EQ(refused, base + 2u, "trylock-failure is balanced");
    TEST_EXPECT_EQ(unlock, base + 1u, "spin_unlock decrements");
    TEST_EXPECT_EQ(save, base + 2u, "irqsave-with-lock increments");
    TEST_EXPECT_EQ(restore, base + 1u, "irqrestore-with-lock decrements");
    TEST_EXPECT_EQ(raw, base + 1u, "raw lock does NOT count");
    TEST_EXPECT_EQ(unraw, base + 1u, "raw unlock does NOT count");
    TEST_EXPECT_EQ(end, base, "balanced at exit");
}

// scheduler.preempt_gate_defers_while_locked -- the #360 gate regression.
// While this CPU holds a plain spinlock, an armed need_resched is DEFERRED
// across tick returns (preempt_check_irq returns without consuming); after
// release it is consumed within a bounded number of ticks.
//
// RED pre-#360 deterministically: without the gate, EVERY tick's IRQ-return
// consumed a pending flag (preempting the holder mid-hold -- the #359
// deadlock ingredient), and the sample below runs strictly after a tick
// return, so it always read clear.
void test_sched_preempt_gate_defers_while_locked(void) {
    spin_lock_t l = SPIN_LOCK_INIT;

    spin_lock(&l);
    // Non-preemptible from here: no migration, so `self` is stable for the
    // whole hold (read it only now, under the count).
    unsigned self = smp_cpu_idx_self();
    sched_clear_need_resched_for_test(self);
    sched_set_need_resched_for_test(self);

    // Spin 3 tick boundaries with IRQs ENABLED: ticks fire, sched_tick runs,
    // preempt_check_irq runs at every return -- and must defer each time.
    u64 t0 = timer_get_ticks();
    while (timer_get_ticks() < t0 + 3) {
        __asm__ __volatile__("" ::: "memory");
    }
    bool held_pending = sched_need_resched_pending(self);
    spin_unlock(&l);

    TEST_EXPECT_EQ(held_pending, true,
        "the gate DEFERS (does not consume) need_resched while a plain lock is held");

    // Released: the deferred preempt is consumed at an IRQ-return within a
    // bounded number of ticks (self's next tick return passes the gate).
    u64 t1 = timer_get_ticks();
    bool saw_clear = false;
    while (timer_get_ticks() < t1 + 12) {
        if (!sched_need_resched_pending(self)) { saw_clear = true; break; }
        __asm__ __volatile__("" ::: "memory");
    }
    TEST_EXPECT_EQ(saw_clear, true, "released -> the deferred preempt is consumed");
    sched_clear_need_resched_for_test(smp_cpu_idx_self());  // leave no dangling preempt
}

// =============================================================================
// sched_preempt_point's witness is GONE with the point (ARCH 8.12).
// =============================================================================
//
// That test masked the way a syscall body was masked, raised a self-targeted
// SGI, and asserted the point took it. It existed because the point's unmask
// was the ONLY novel thing the point did, and no poll test could see it: poll's
// test pollers are kthreads, entered through thread_trampoline's
// `msr daifclr, #2`, so they already run IRQs-on and the window was
// architecturally INERT there (B-0 audit round 7 F3).
//
// The property it witnessed is now structural rather than sampled. A syscall
// body runs interrupts-on throughout, and syscall_dispatch_body carries
// ASSERT_IRQS_ENABLED -- so every syscall of every boot, in the suite, the
// fleet and the SMP gate, asserts what this one test asserted once per run.
// A bespoke witness for a window that no longer exists would be a test of
// nothing.

// ---------------------------------------------------------------------------
// ARCH 8.12: the kernel-stack watermark.
//
// The instrument exists because the 8.1 chunk puts an IRQ frame on a syscall
// stack that has never carried one, and because until it landed NOTHING in the
// tree could report stack depth -- the only figure was a static
// `-fstack-usage` bound with 797 unfollowed indirect edges under it.
//
// THE TEST MEASURES A THREAD IT CREATES, NOT ITSELF, and the first draft
// taught me why: it asserted on `current_thread()` and failed with "the test
// thread owns a kstack" -- because the in-kernel test phase runs on the boot
// kthread, which has kstack_base == NULL and lives on cpu0's _boot_stack. A
// premise about the environment, not about the thing under test.
//
// Written to FAIL on each way the instrument can be wrong:
//
//   poison never written -> a never-run thread reads the FULL usable region
//                           instead of 0, and the first assert fires. This is
//                           the strongest discrimination available: a fresh
//                           thread's stack is entirely poison by construction,
//                           so the expected value is exact, not a range.
//   scan runs the wrong  -> `used` collapses toward 0 and `used >= reached`
//   way / off the end       fires, because we PROVABLY touched that address.
//   watermark does not   -> same assert; `reached` is measured from a real
//   follow the frontier     address in the probe's own frame, never computed
//                           from the constant below.
#define KSW_PROBE_BYTES 6144u

static volatile u32 g_kstack_probe_reached;
static volatile u32 g_kstack_probe_done;

// Burns a frame of known size, then records the depth its own locals actually
// reached -- measured from `&pad[0]`, so the assertion rests on where the
// stack DID go rather than on where KSW_PROBE_BYTES says it should have.
__attribute__((noinline))
static void kstack_probe_entry(void) {
    volatile u8 pad[KSW_PROBE_BYTES];
    for (unsigned i = 0; i < KSW_PROBE_BYTES; i += 64)
        pad[i] = (u8)i;

    struct Thread *me = current_thread();
    u64 top = (u64)(uintptr_t)me->kstack_base + THREAD_KSTACK_TOTAL_SIZE;
    g_kstack_probe_reached = (u32)(top - (u64)(uintptr_t)&pad[0]);
    __atomic_store_n(&g_kstack_probe_done, 1u, __ATOMIC_RELEASE);
    sched();
    test_kthread_park_terminal(&g_sched_yielder_exited);
}

void test_thread_kstack_watermark_follows_the_frontier(void) {
    g_kstack_probe_reached = 0;
    __atomic_store_n(&g_kstack_probe_done, 0u, __ATOMIC_RELAXED);

    struct Thread *t = sched_test_kthread(kstack_probe_entry);
    TEST_ASSERT(t != NULL, "thread_create failed");
    TEST_ASSERT(t->kstack_base != NULL,
                "a thread_create'd thread owns a kstack of its own");

    // The exact assert. A thread that has never been dispatched has touched
    // none of its stack, so every word is still poison and the watermark is
    // precisely 0. Without the poison this reads THREAD_KSTACK_SIZE.
    TEST_EXPECT_EQ(thread_kstack_used(t, NULL), 0u,
        "a never-run thread's usable stack is entirely poison");

    ready(t);
    TEST_YIELD_UNTIL(__atomic_load_n(&g_kstack_probe_done, __ATOMIC_ACQUIRE) != 0u);

    u32 reached = g_kstack_probe_reached;
    u32 used    = thread_kstack_used(t, NULL);

    TEST_ASSERT(reached >= KSW_PROBE_BYTES,
                "the probe's frame really is as deep as it claims");
    TEST_ASSERT(used >= reached,
                "the watermark followed the frontier down to an address the "
                "probe provably touched");
    TEST_ASSERT(used < THREAD_KSTACK_SIZE,
                "and stayed inside the usable region");

    // The probe is suspended inside its own sched(), RUNNABLE in the tree --
    // the dispatch_smoke pattern. It is claimed off the tree and freed, so the
    // next test still finds an empty run tree.
    (void)test_kthread_claim_free(t);
}

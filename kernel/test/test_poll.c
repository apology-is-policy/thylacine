// poll mechanism + SYS_POLL tests (P5-poll-a).
//
// Exercises:
//   - The register-then-observe discipline at the first scan (any fd
//     ready → return without sleeping).
//   - The sleep + wake-on-readiness slow path (consumer thread sleeps in
//     tsleep; boot writes / closes → consumer wakes with the right
//     revents).
//   - Timeout 0 (non-blocking probe) / timeout > 0 (deadline fires) /
//     timeout < 0 (infinite, woken by an event).
//   - Multi-fd readiness (one of N ready returns 1 with the right
//     pollfd flagged).
//   - POLLHUP on the surviving end after the other endpoint closes.
//   - POLLNVAL for an invalid fd; POLLERR for a write-end whose read
//     end has closed.
//   - The NULL Dev.poll slot — always-ready POSIX-correct path.
//   - Bad-argument rejection (nfds == 0, nfds > HANDLE_TEST_LIMIT).
//
// Tests exercise `sys_poll_for_proc` (the testable core) directly; the
// SYS_POLL user-VA wrapper is exercised by the integration probe.

#include "test.h"

#include <thylacine/cons.h>
#include <thylacine/caps.h>
#include <thylacine/dev.h>
#include <thylacine/dev9p.h>        // dev9p_poll_test_under_lock
#include <thylacine/devsrv.h>
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/irqfwd.h>
#include <thylacine/notes.h>
#include <thylacine/pipe.h>
#include <thylacine/poll.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>         // smp_cpu_idx_self
#include <thylacine/spoor.h>
#include <thylacine/srvconn.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/image.h>

#include "../../mm/phys.h"

// V-5c-2: poll.sleep_for_waits MEASURES the sleep, so it needs the clock.
#include "../../arch/arm64/exception.h"
#include "../../arch/arm64/gic.h"          // gic_send_ipi
#include "../../arch/arm64/timer.h"
#include "../../arch/arm64/uaccess.h"
#include <thylacine/vivarium.h>
#include <thylacine/syscall.h>

// =============================================================================
// Helpers: test Proc + per-test Spoor → fd installation.
// =============================================================================

static struct Proc *make_test_proc(void) {
    struct Proc *p = proc_alloc();
    return p;
}

static void drop_test_proc(struct Proc *p) {
    if (!p) return;
    test_proc_free_drained(p);
}

// Install a Spoor into p's handle table by TRANSFERRING the caller's
// existing reference: handle_alloc does not bump, so after a successful
// install the handle owns the ref and `sp` becomes a borrowed pointer
// (valid only until the handle is closed). Mirrors the
// test_attach_probe install pattern. Returns the hidx or -1 on failure.
static hidx_t install_spoor(struct Proc *p, struct Spoor *sp, rights_t r) {
    if (!sp) return (hidx_t)-1;
    return handle_alloc(p, KOBJ_SPOOR, r, sp);
}

// =============================================================================
// Fast-path tests — no sleep.
// =============================================================================

void test_poll_ready_immediately_pollin(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "test proc");

    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "pipe_create");

    hidx_t hrd = install_spoor(p, rd, RIGHT_READ);
    hidx_t hwr = install_spoor(p, wr, RIGHT_WRITE);
    TEST_ASSERT(hrd >= 0 && hwr >= 0, "fds installed");

    // Pre-write a byte so POLLIN is ready at the first scan.
    static const u8 payload = 0x55;
    long n = wr->dev->write(wr, &payload, 1, 0);
    TEST_EXPECT_EQ(n, 1L, "wrote payload");

    struct pollfd pfds[1] = {
        { .fd = hrd, .events = POLLIN, .revents = 0 },
    };
    u64 before_slept = poll_total_slept();
    s64 ret = sys_poll_for_proc(p, pfds, 1, 0);
    TEST_EXPECT_EQ(ret, 1L, "poll returns 1 (immediate ready)");
    TEST_EXPECT_EQ((s64)pfds[0].revents, (s64)POLLIN, "revents = POLLIN");
    TEST_EXPECT_EQ(poll_total_slept(), before_slept,
        "fast path did NOT sleep");

    drop_test_proc(p);
}

void test_poll_ready_immediately_pollout(void) {
    struct Proc *p = make_test_proc();
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "pipe_create");

    hidx_t hrd = install_spoor(p, rd, RIGHT_READ);
    hidx_t hwr = install_spoor(p, wr, RIGHT_WRITE);
    TEST_ASSERT(hrd >= 0 && hwr >= 0, "fds installed");

    // Empty buffer → POLLOUT is ready on the write end immediately.
    struct pollfd pfds[1] = {
        { .fd = hwr, .events = POLLOUT, .revents = 0 },
    };
    s64 ret = sys_poll_for_proc(p, pfds, 1, 0);
    TEST_EXPECT_EQ(ret, 1L, "poll returns 1 (POLLOUT ready)");
    TEST_EXPECT_EQ((s64)pfds[0].revents, (s64)POLLOUT,
        "revents = POLLOUT");

    drop_test_proc(p);
}

void test_poll_timeout_zero_not_ready(void) {
    struct Proc *p = make_test_proc();
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "pipe_create");

    hidx_t hrd = install_spoor(p, rd, RIGHT_READ);
    hidx_t hwr = install_spoor(p, wr, RIGHT_WRITE);
    TEST_ASSERT(hrd >= 0 && hwr >= 0, "fds installed");

    // Empty pipe → POLLIN NOT ready. timeout=0 → return 0 immediately.
    struct pollfd pfds[1] = {
        { .fd = hrd, .events = POLLIN, .revents = 0 },
    };
    u64 before_slept = poll_total_slept();
    s64 ret = sys_poll_for_proc(p, pfds, 1, 0);
    TEST_EXPECT_EQ(ret, 0L, "poll returns 0 (timeout, no ready)");
    TEST_EXPECT_EQ((s64)pfds[0].revents, 0L, "revents = 0");
    TEST_EXPECT_EQ(poll_total_slept(), before_slept,
        "timeout=0 did NOT sleep");

    drop_test_proc(p);
}

void test_poll_timeout_positive_fires(void) {
    struct Proc *p = make_test_proc();
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "pipe_create");

    hidx_t hrd = install_spoor(p, rd, RIGHT_READ);
    hidx_t hwr = install_spoor(p, wr, RIGHT_WRITE);
    TEST_ASSERT(hrd >= 0 && hwr >= 0, "fds installed");

    // Empty pipe + timeout=10ms → tsleep fires; return 0.
    struct pollfd pfds[1] = {
        { .fd = hrd, .events = POLLIN, .revents = 0 },
    };
    u64 before_slept = poll_total_slept();
    s64 ret = sys_poll_for_proc(p, pfds, 1, 10);
    TEST_EXPECT_EQ(ret, 0L, "poll returns 0 after timeout");
    TEST_EXPECT_EQ((s64)pfds[0].revents, 0L, "revents = 0");
    TEST_ASSERT(poll_total_slept() > before_slept,
        "tsleep path was taken (positive timeout, no immediate ready)");

    drop_test_proc(p);
}

// =============================================================================
// Slow-path tests — consumer thread + a wake event from boot.
// =============================================================================

static volatile s64    g_poll_result;
static volatile s16    g_poll_revents;
static struct Proc    *g_pollee_proc;
static hidx_t          g_pollee_fd;

// The pollers run in a test_dying slot: a thread of a fresh Proc, so a kill ends
// one parked in poll (the park returns on the death of its own Proc, #811, not
// the polled one), and the runner's sweep kills and reaps one a failed test
// left. The Proc each polls is its test's, passed to sys_poll_for_proc.
static struct test_dying g_poll_slot;

// Waits for the poller's fn to return, then reaps it. False if it never
// returned -- the slot is the sweep's then, and the poller may still read its
// fixture, which must stay -- or if the reap failed (with its own message).
static bool poll_reap(void) {
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_poll_slot));
    if (!test_dying_done(&g_poll_slot)) return false;
    test_dying_reap(&g_poll_slot);
    return g_poll_slot.proc == NULL;
}

// Block on a single fd with timeout=-1 (forever). Record poll's return
// + the revents of pollfds[0], and return: the slot's entry parks the thread.
// Every poller entry here publishes its detail fields first and its result
// LAST, with a release store the waiters acquire-load: a waiter that sees the
// result then reads the rest.
static void consumer_poll_forever_entry(void *arg) {
    (void)arg;
    struct pollfd pfds[1] = {
        { .fd = g_pollee_fd, .events = POLLIN, .revents = 0 },
    };
    s64 r = sys_poll_for_proc(g_pollee_proc, pfds, 1, -1);
    g_poll_revents = pfds[0].revents;
    __atomic_store_n(&g_poll_result, r, __ATOMIC_RELEASE);
}

void test_poll_block_then_wake_pollin(void) {
    struct Proc *p = make_test_proc();
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "pipe_create");

    hidx_t hrd = install_spoor(p, rd, RIGHT_READ);
    hidx_t hwr = install_spoor(p, wr, RIGHT_WRITE);
    TEST_ASSERT(hrd >= 0 && hwr >= 0, "fds installed");

    g_pollee_proc  = p;
    g_pollee_fd    = hrd;
    g_poll_result  = -999;
    g_poll_revents = 0;

    TEST_ASSERT(test_dying_start(&g_poll_slot, consumer_poll_forever_entry, NULL,
                                 /*dead_now=*/false), "start the poller");
    // Yield. Consumer enters sys_poll_for_proc, scans (no data), tsleep
    // on its private rendez.
    TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));
    TEST_ASSERT(test_dying_parked(&g_poll_slot),
        "consumer SLEEPING in poll");

    // Boot side: write a byte to the pipe. devpipe_write calls
    // poll_waiter_list_wake; the consumer's poll_waiter fires, the
    // private rendez signals, consumer transitions to RUNNABLE.
    static const u8 payload = 0xAB;
    long n = wr->dev->write(wr, &payload, 1, 0);
    TEST_EXPECT_EQ(n, 1L, "boot writes 1 byte");
    TEST_ASSERT(!test_dying_parked(&g_poll_slot),
        "consumer left the rendez after poll-list signal");

    TEST_YIELD_UNTIL(__atomic_load_n(&g_poll_result, __ATOMIC_ACQUIRE) != -999);
    TEST_EXPECT_EQ(g_poll_result, 1L, "consumer's poll returns 1");
    TEST_EXPECT_EQ((s64)g_poll_revents, (s64)POLLIN,
        "consumer's revents = POLLIN");

    TEST_ASSERT(poll_reap(), "the poller returned and was reaped");
    drop_test_proc(p);
}

// A select for writing on a pipe's read end, whose writer has gone, hears a hang-up and
// nothing about writing. It goes on waiting: 0 is the timeout's answer, and a caller with no
// timeout that got it would ask again at once, for ever.
static hidx_t       g_sel_gone, g_sel_other;
static volatile s64 g_sel_rc;
static u32          g_sel_bits;
static u8           g_sel_rd[8], g_sel_wr[8];

static void sel_run(s64 timeout_ms) {
    struct pollfd q[2] = {
        { .fd = g_sel_gone,  .events = POLLOUT, .revents = 0 },
        { .fd = g_sel_other, .events = POLLIN,  .revents = 0 },
    };
    for (u32 i = 0; i < sizeof(g_sel_rd); i++) g_sel_rd[i] = g_sel_wr[i] = 0xFF;
    g_sel_bits = 99;
    s64 rc = viv_select_wait(g_pollee_proc, q, 2, sizeof(g_sel_rd), g_sel_rd, g_sel_wr,
                             NULL, timeout_ms, &g_sel_bits);
    __atomic_store_n(&g_sel_rc, rc, __ATOMIC_RELEASE);
}

static void sel_forever_entry(void *arg) {
    (void)arg;
    sel_run(-1);
}

void test_poll_select_waits_past_a_hangup(void) {
    struct Proc *p = make_test_proc();
    struct Spoor *rd = NULL, *wr = NULL, *rd2 = NULL, *wr2 = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "the pipe that hangs up");
    TEST_EXPECT_EQ(pipe_create(&rd2, &wr2), 0, "the other pipe");
    g_pollee_proc = p;
    g_sel_gone    = install_spoor(p, rd, RIGHT_READ);
    hidx_t hwr    = install_spoor(p, wr, RIGHT_WRITE);
    g_sel_other   = install_spoor(p, rd2, RIGHT_READ);
    hidx_t hwr2   = install_spoor(p, wr2, RIGHT_WRITE);
    TEST_ASSERT(g_sel_gone >= 0 && hwr >= 0 && g_sel_other >= 0 && hwr2 >= 0, "installed");
    TEST_ASSERT(g_sel_gone < 64 && g_sel_other < 64, "both fit the sets");
    TEST_EXPECT_EQ(handle_close(p, hwr), 0, "the writer goes");

    u64 t0 = timer_now_ns();
    sel_run(40);
    TEST_ASSERT(timer_now_ns() - t0 >= 20000000ull, "the wait lasts, though one of the two answers");
    TEST_EXPECT_EQ(g_sel_rc, 0L, "and ends without an error");
    TEST_EXPECT_EQ((long)g_sel_bits, 0L, "with no bit");
    TEST_ASSERT(g_sel_rd[0] == 0 && g_sel_wr[0] == 0, "and clear sets");

    g_sel_rc = -999;
    TEST_ASSERT(test_dying_start(&g_poll_slot, sel_forever_entry, NULL, /*dead_now=*/false),
                "start one with no timeout");
    TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));
    TEST_ASSERT(test_dying_parked(&g_poll_slot), "it sleeps");
    static const u8 byte = 0x5A;
    TEST_EXPECT_EQ(wr2->dev->write(wr2, &byte, 1, 0), 1L, "a byte for the other");
    TEST_YIELD_UNTIL(__atomic_load_n(&g_sel_rc, __ATOMIC_ACQUIRE) != -999);
    TEST_EXPECT_EQ(g_sel_rc, 0L, "it wakes");
    TEST_EXPECT_EQ((long)g_sel_bits, 1L, "with one bit");
    TEST_ASSERT(g_sel_rd[g_sel_other / 8] == (u8)(1u << (g_sel_other % 8)), "the other's, to read");
    TEST_ASSERT(g_sel_wr[g_sel_gone / 8] == 0, "and the hung-up one is not writable");
    TEST_ASSERT(poll_reap(), "the poller returned and was reaped");

    drop_test_proc(p);
}

// 49 days and a bit. Cut to an int, the first is no wait at all and the second one of 5 ms:
// a deadline of 0 is none, so a wait whose deadline alone was cut to 0 would still sleep.
static const s64 g_long_ms[] = { 1ll << 32, (1ll << 32) + 5 };
#define POLL_LONG_LOOK_NS 20000000ull   // longer than 5 ms
static s64 g_long_now;

static void sel_long_entry(void *arg) {
    (void)arg;
    sel_run(g_long_now);
}

static void sleep_long_entry(void *arg) {
    (void)arg;
    s64 rc = sys_poll_sleep_for(g_long_now);
    __atomic_store_n(&g_poll_result, rc, __ATOMIC_RELEASE);
}

void test_poll_long_timeout(void) {
    const u64 day = 86400ull * 1000ull;
    TEST_EXPECT_EQ(poll_deadline_at(7, 0), 0ull, "no wait has no deadline");
    TEST_EXPECT_EQ(poll_deadline_at(7, -1), 0ull, "nor has a wait for ever");
    TEST_EXPECT_EQ(poll_deadline_at(7, 1), 1000007ull, "a millisecond from now");
    TEST_EXPECT_EQ(poll_deadline_at(7, (s64)(30 * day)), 30 * day * 1000000ull + 7, "thirty days");
    TEST_EXPECT_EQ(poll_deadline_at(7, 0x7FFFFFFFFFFFFFFFll), ~0ull, "the longest: the clock's end");
    TEST_EXPECT_EQ(poll_deadline_at(~0ull - 1000005ull, 1), ~0ull - 5, "a time that just fits");
    TEST_EXPECT_EQ(poll_deadline_at(~0ull - 999999ull, 1), ~0ull, "and one that does not");

    for (u32 i = 0; i < sizeof(g_long_ms) / sizeof(g_long_ms[0]); i++) {
        g_long_now = g_long_ms[i];
        struct Proc *p = make_test_proc();
        struct Spoor *rd = NULL, *wr = NULL, *rd2 = NULL, *wr2 = NULL;
        TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "the pipe that hangs up");
        TEST_EXPECT_EQ(pipe_create(&rd2, &wr2), 0, "the other pipe");
        g_pollee_proc = p;
        g_sel_gone    = install_spoor(p, rd, RIGHT_READ);
        hidx_t hwr    = install_spoor(p, wr, RIGHT_WRITE);
        g_sel_other   = install_spoor(p, rd2, RIGHT_READ);
        hidx_t hwr2   = install_spoor(p, wr2, RIGHT_WRITE);
        TEST_ASSERT(g_sel_gone >= 0 && hwr >= 0 && g_sel_other >= 0 && hwr2 >= 0, "installed");
        TEST_ASSERT(g_sel_gone < 64 && g_sel_other < 64, "both fit the sets");
        TEST_EXPECT_EQ(handle_close(p, hwr), 0, "the writer goes: the select has a second round");

        g_sel_rc = -999;
        TEST_ASSERT(test_dying_start(&g_poll_slot, sel_long_entry, NULL, /*dead_now=*/false),
                    "start a select with a long timeout");
        u64 t0 = timer_now_ns();
        TEST_YIELD_UNTIL(timer_now_ns() - t0 > POLL_LONG_LOOK_NS && test_dying_parked(&g_poll_slot));
        TEST_EXPECT_EQ(g_sel_rc, -999L, "it still sleeps");
        static const u8 byte = 0x5A;
        TEST_EXPECT_EQ(wr2->dev->write(wr2, &byte, 1, 0), 1L, "a byte");
        TEST_YIELD_UNTIL(__atomic_load_n(&g_sel_rc, __ATOMIC_ACQUIRE) != -999);
        TEST_EXPECT_EQ(g_sel_rc, 0L, "it wakes");
        TEST_EXPECT_EQ((long)g_sel_bits, 1L, "with the bit");
        TEST_ASSERT(poll_reap(), "the poller returned and was reaped");

        g_poll_result = -999;
        TEST_ASSERT(test_dying_start(&g_poll_slot, sleep_long_entry, NULL, /*dead_now=*/false),
                    "start a sleep as long");
        t0 = timer_now_ns();
        TEST_YIELD_UNTIL(timer_now_ns() - t0 > POLL_LONG_LOOK_NS && test_dying_parked(&g_poll_slot));
        TEST_EXPECT_EQ(g_poll_result, -999L, "it still sleeps too");
        test_dying_kill(&g_poll_slot);
        TEST_ASSERT(poll_reap(), "death ends it");

        drop_test_proc(p);
    }
}

void test_poll_pollhup_on_close_write_end(void) {
    struct Proc *p = make_test_proc();
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "pipe_create");

    hidx_t hrd = install_spoor(p, rd, RIGHT_READ);
    hidx_t hwr = install_spoor(p, wr, RIGHT_WRITE);
    TEST_ASSERT(hrd >= 0 && hwr >= 0, "fds installed");

    g_pollee_proc  = p;
    g_pollee_fd    = hrd;
    g_poll_result  = -999;
    g_poll_revents = 0;

    TEST_ASSERT(test_dying_start(&g_poll_slot, consumer_poll_forever_entry, NULL,
                                 /*dead_now=*/false), "start the poller");
    TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));
    TEST_ASSERT(test_dying_parked(&g_poll_slot),
        "consumer SLEEPING in poll");

    // Boot side: close the write end via the handle table — drops the
    // ring's ref, marks write_eof, walks poll list, wakes consumer.
    TEST_EXPECT_EQ(handle_close(p, hwr), 0, "close write end");
    TEST_ASSERT(!test_dying_parked(&g_poll_slot),
        "consumer wakes after write-end close");

    TEST_YIELD_UNTIL(__atomic_load_n(&g_poll_result, __ATOMIC_ACQUIRE) != -999);
    TEST_EXPECT_EQ(g_poll_result, 1L, "consumer's poll returns 1");
    TEST_ASSERT((g_poll_revents & POLLHUP) != 0,
        "consumer's revents includes POLLHUP (POSIX hang-up)");

    TEST_ASSERT(poll_reap(), "the poller returned and was reaped");
    drop_test_proc(p);
}

// #103 regression: a REAL sys_poll_for_proc-blocked thread woken through the
// cons DEFERRED relay -- nora's exact path (a non-owner child blocking in poll
// on an INHERITED /dev/cons fd, woken when a key arrives). This composes the
// two halves the existing tests cover only SEPARATELY:
//   - test_cons_poll_deferred_wake exercises the relay (cons_rx_input ->
//     poll_wake_pending -> cons_service_deferred -> poll_waiter_list_wake) but
//     against a SYNTHETIC waiter whose rendez has no sleeper (the wakeup is a
//     no-op -- it never proves a real thread resumes);
//   - test_poll_block_then_wake exercises a real sys_poll_for_proc-blocked
//     thread but woken by a pipe's SYNCHRONOUS poll_waiter_list_wake.
// Neither tests the relay reaching a genuinely-tsleep'd poller. A lost relay
// (the #103 symptom) leaves the poller SLEEPING forever.
void test_poll_cons_deferred_block_then_wake(void) {
    cons_test_reset();
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);   // #92-audit F4: settle console_mgr, verified

    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "test proc");

    // A devcons Spoor handle -- the same object nora inherits as fd 0 (the
    // inherit copies the handle; it does not re-open/re-gate). poll dispatches
    // sp->dev->poll == devcons_poll == cons_poll, no console-attach gate.
    struct Spoor *cs = devcons.attach(NULL);
    TEST_ASSERT(cs != NULL, "devcons attach");
    hidx_t hc = install_spoor(p, cs, RIGHT_READ);
    TEST_ASSERT(hc >= 0, "cons fd installed");

    g_pollee_proc  = p;
    g_pollee_fd    = hc;
    g_poll_result  = -999;
    g_poll_revents = 0;

    TEST_ASSERT(test_dying_start(&g_poll_slot, consumer_poll_forever_entry, NULL,
                                 /*dead_now=*/false), "start the poller");

    // Consumer enters sys_poll_for_proc on the cons fd: cons_poll registers a
    // waiter on g_cons.poll_list; the empty ring is not POLLIN-ready; tsleep.
    TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));
    TEST_ASSERT(test_dying_parked(&g_poll_slot),
        "consumer SLEEPING in poll on /dev/cons");

    // Producer (the IRQ side): a data byte arms poll_wake_pending + wakes
    // console_mgr -- but does NOT walk the hook list (deferred, not IRQ-safe).
    //
    // Both facts below are asserted as IMPLICATIONS with a deliberate read
    // order, because neither holds on its own under SMP: cons_rx_input wakes
    // console_mgr, and a peer CPU may dispatch it inside this window, where it
    // runs the relay for an entirely good reason -- clearing the flag AND waking
    // the poller. A bare "flag is armed" or "poller is still SLEEPING" read
    // therefore fails spuriously on a healthy kernel. cons_service_deferred is
    // the flag's ONLY consumer and always walks the hook list, so "cleared"
    // implies "relay ran" implies "poller woken", which is what makes the two
    // one-directional forms exact.
    cons_rx_input((u8)'k', false);

    // Armed: flag read FIRST. Still set -> armed. Cleared -> the relay already
    // ran, which itself proves it was armed, and the later state read sees the
    // wake. Only "never armed" leaves both false.
    // #92-audit F2: "cleared" does NOT imply "the wake landed". The relay
    // clears the flag under g_cons.lock, releases it, and only then calls
    // poll_waiter_list_wake (the walk is kept out of g_cons.lock's hold). A
    // concurrent console_mgr on a peer CPU
    // can therefore be observed post-clear, pre-wake -- both reads false, and
    // the implication misfires on a healthy kernel. If the flag reads cleared,
    // the wake is in flight, so waiting for it is sound and bounded.
    bool pending_first = cons_test_pollwake_pending();
    if (!pending_first)
        TEST_YIELD_UNTIL(!test_dying_parked(&g_poll_slot));
    TEST_ASSERT(pending_first || !test_dying_parked(&g_poll_slot),
        "data byte armed poll_wake_pending");

    // Deferred: state read FIRST. If the poller is awake, re-read the flag; a
    // flag still armed at the LATER read was armed at the earlier one too, so
    // the wake cannot have come from the relay -- it came from IRQ context,
    // which is the defect under test.
    bool woken_first = !test_dying_parked(&g_poll_slot);
    TEST_ASSERT(!woken_first || !cons_test_pollwake_pending(),
        "the IRQ producer did NOT wake the real poller (deferred)");

    // The deferred relay (what console_mgr runs in process context), driven
    // synchronously so the wake is independent of scheduler order. THIS is the
    // #103 crux: the relay must reach the sys_poll_for_proc-blocked thread, not
    // merely flip a synthetic flag.
    // #92-audit F2: this call NO-OPS if a concurrent console_mgr already
    // drained the flags -- and that mgr may still be pre-wake (it acts with
    // g_cons.lock released). Waiting for the wake is sound either way: the
    // relay has run, synchronously here or on the peer, so the wake is in
    // flight and the deadline still fails loudly if the #103 defect returns.
    cons_test_service_deferred();
    TEST_YIELD_UNTIL(!test_dying_parked(&g_poll_slot));
    TEST_ASSERT(!test_dying_parked(&g_poll_slot),
        "the deferred relay woke the real /dev/cons poller (the #103 assertion)");
    TEST_ASSERT(!cons_test_pollwake_pending(), "relay consumed poll_wake_pending");

    // Let the consumer resume + record. console_mgr is also RUNNABLE (the
    // cons_rx_input wake) but re-sleeps on the now-drained cond; a bounded yield
    // loop runs both regardless of order.
    TEST_YIELD_UNTIL(__atomic_load_n(&g_poll_result, __ATOMIC_ACQUIRE) != -999);
    TEST_EXPECT_EQ(g_poll_result, 1L, "consumer's poll returns 1");
    TEST_EXPECT_EQ((s64)g_poll_revents, (s64)POLLIN, "consumer's revents = POLLIN");

    bool joined = poll_reap();
    cons_test_reset();
    if (!joined) return;
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);   // #92-audit F4: re-settle, verified
    drop_test_proc(p);
}

// =============================================================================
// Multi-fd + corner-case tests.
// =============================================================================

void test_poll_multi_fd_one_ready(void) {
    struct Proc *p = make_test_proc();

    // Three pipes; only the middle one has data.
    struct Spoor *rds[3] = {0}, *wrs[3] = {0};
    hidx_t hrds[3], hwrs[3];
    for (int i = 0; i < 3; i++) {
        TEST_EXPECT_EQ(pipe_create(&rds[i], &wrs[i]), 0, "pipe_create");
        hrds[i] = install_spoor(p, rds[i], RIGHT_READ);
        hwrs[i] = install_spoor(p, wrs[i], RIGHT_WRITE);
        TEST_ASSERT(hrds[i] >= 0 && hwrs[i] >= 0, "fds installed");
    }
    static const u8 payload = 0x11;
    long n = wrs[1]->dev->write(wrs[1], &payload, 1, 0);
    TEST_EXPECT_EQ(n, 1L, "wrote to pipe 1");

    struct pollfd pfds[3] = {
        { .fd = hrds[0], .events = POLLIN, .revents = 0 },
        { .fd = hrds[1], .events = POLLIN, .revents = 0 },
        { .fd = hrds[2], .events = POLLIN, .revents = 0 },
    };
    s64 ret = sys_poll_for_proc(p, pfds, 3, 0);
    TEST_EXPECT_EQ(ret, 1L, "poll returns 1 (only one ready)");
    TEST_EXPECT_EQ((s64)pfds[0].revents, 0L, "pfd 0 not ready");
    TEST_EXPECT_EQ((s64)pfds[1].revents, (s64)POLLIN, "pfd 1 ready");
    TEST_EXPECT_EQ((s64)pfds[2].revents, 0L, "pfd 2 not ready");

    drop_test_proc(p);
}

void test_poll_bad_fd_revents_pollnval(void) {
    struct Proc *p = make_test_proc();

    // hidx 0 has not been allocated — handle_get returns NULL → POLLNVAL.
    struct pollfd pfds[2] = {
        { .fd = 0,                          .events = POLLIN, .revents = 0 },
        { .fd = (s32)HANDLE_TEST_LIMIT + 100, .events = POLLIN, .revents = 0 },
    };
    s64 ret = sys_poll_for_proc(p, pfds, 2, 0);
    TEST_EXPECT_EQ(ret, 2L, "two POLLNVAL fds count as ready");
    TEST_EXPECT_EQ((s64)pfds[0].revents, (s64)POLLNVAL,
        "unallocated hidx → POLLNVAL");
    TEST_EXPECT_EQ((s64)pfds[1].revents, (s64)POLLNVAL,
        "out-of-range hidx → POLLNVAL");

    drop_test_proc(p);
}

void test_poll_bad_args_rejected(void) {
    struct Proc *p = make_test_proc();
    struct pollfd pfds[1] = {{ .fd = 0, .events = POLLIN, .revents = 0 }};

    TEST_EXPECT_EQ(sys_poll_for_proc(p, pfds, 0, 0), -1L,
        "nfds == 0 → -1");
    TEST_EXPECT_EQ(sys_poll_for_proc(p, pfds, POLL_MAX_NFDS + 1, 0), -1L,
        "nfds > POLL_MAX_NFDS → -1");
    TEST_EXPECT_EQ(sys_poll_for_proc(NULL, pfds, 1, 0), -1L,
        "p == NULL → -1");
    TEST_EXPECT_EQ(sys_poll_for_proc(p, NULL, 1, 0), -1L,
        "kfds == NULL → -1");

    drop_test_proc(p);
}

void test_poll_always_ready_null_dev_poll(void) {
    struct Proc *p = make_test_proc();

    // /dev/null has no readiness state — its Dev.poll slot is NULL.
    // poll on a devnull Spoor must report POLLIN | POLLOUT immediately
    // (POSIX-correct "always ready" for a regular file).
    struct Spoor *nul = devnull.attach("");
    TEST_ASSERT(nul != NULL, "devnull attach");
    hidx_t h = install_spoor(p, nul, RIGHT_READ | RIGHT_WRITE);
    TEST_ASSERT(h >= 0, "devnull fd installed");

    struct pollfd pfds[1] = {
        { .fd = h, .events = POLLIN | POLLOUT, .revents = 0 },
    };
    u64 before_slept = poll_total_slept();
    s64 ret = sys_poll_for_proc(p, pfds, 1, 0);
    TEST_EXPECT_EQ(ret, 1L, "always-ready fd returns 1");
    TEST_EXPECT_EQ((s64)pfds[0].revents, (s64)(POLLIN | POLLOUT),
        "NULL .poll → revents = requested POLLIN|POLLOUT");
    TEST_EXPECT_EQ(poll_total_slept(), before_slept,
        "always-ready fd did NOT sleep");

    drop_test_proc(p);
}

void test_poll_pollerr_on_write_after_read_close(void) {
    struct Proc *p = make_test_proc();
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "pipe_create");

    hidx_t hrd = install_spoor(p, rd, RIGHT_READ);
    hidx_t hwr = install_spoor(p, wr, RIGHT_WRITE);
    TEST_ASSERT(hrd >= 0 && hwr >= 0, "fds installed");

    // Close the read end. The write end now polls POLLERR (no reader
    // — a write would EPIPE).
    TEST_EXPECT_EQ(handle_close(p, hrd), 0, "close read end");

    struct pollfd pfds[1] = {
        { .fd = hwr, .events = POLLOUT, .revents = 0 },
    };
    s64 ret = sys_poll_for_proc(p, pfds, 1, 0);
    TEST_EXPECT_EQ(ret, 1L, "poll returns 1");
    TEST_ASSERT((pfds[0].revents & POLLERR) != 0,
        "write end's revents includes POLLERR after read close");

    drop_test_proc(p);
}

void test_poll_unregister_after_fast_path(void) {
    // Regression: a fast-path return must unregister every hook so a
    // subsequent poll on the same fd works AND no stale hook fires.
    // We poll twice in a row; the second call must succeed identically.
    struct Proc *p = make_test_proc();
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "pipe_create");
    hidx_t hrd = install_spoor(p, rd, RIGHT_READ);
    hidx_t hwr = install_spoor(p, wr, RIGHT_WRITE);
    TEST_ASSERT(hrd >= 0 && hwr >= 0, "fds installed");

    static const u8 payload = 0x99;
    long n = wr->dev->write(wr, &payload, 1, 0);
    TEST_EXPECT_EQ(n, 1L, "wrote payload");

    struct pollfd pfds[1] = {
        { .fd = hrd, .events = POLLIN, .revents = 0 },
    };
    TEST_EXPECT_EQ(sys_poll_for_proc(p, pfds, 1, 0), 1L, "first poll");
    pfds[0].revents = 0;
    TEST_EXPECT_EQ(sys_poll_for_proc(p, pfds, 1, 0), 1L, "second poll");
    TEST_EXPECT_EQ((s64)pfds[0].revents, (s64)POLLIN,
        "second poll's revents = POLLIN");

    drop_test_proc(p);
}

// =============================================================================
// devsrv .poll — the second .poll implementor (P5-poll-b).
//
// Two surfaces:
//   - The listener: a KObj_Srv handle whose obj is a SrvService (the
//     handle SYS_POST_SERVICE returned). POLLIN ↔ backlog non-empty,
//     POLLHUP ↔ service tombstoned. The poll routes through
//     srv_handle_poll (which discriminates by the obj's magic).
//   - The connection Spoor: corvus's KObj_Spoor server endpoint, with
//     POLLIN/POLLOUT/POLLHUP/POLLERR. Routes through devsrv_poll →
//     srvconn_poll.
// =============================================================================

// Helper: a Proc joey-marked so it can post a /srv service.
static struct Proc *make_marked_test_proc(void) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    proc_mark_may_post_service(p);
    return p;
}

// post_svc_byte — post a byte-mode service into the boot registry via the
// production create=post path (devsrv_post_listener on a transient boot /srv
// root). Replaces the retired SYS_POST_SERVICE name-only entry (stalk-3c).
// Byte mode so the per-test connect (connect_byte) returns without a server
// handshake; the listener-poll readiness is mode-independent. Returns the
// listener handle (>= 0) or -1.
static int post_svc_byte(struct Proc *p, const char *name, size_t name_len) {
    struct Spoor *root = devsrv_attach_registry(srv_boot_registry());
    if (!root) return -1;
    int h = devsrv_post_listener(p, root, name, name_len, SRV_MODE_BYTE, false, false, false);
    spoor_clunk(root);
    return h;
}

// connect_byte — open=connect to a byte-mode /srv service: walk /srv/<name>
// to a service-ref Spoor, then devsrv_open_connect -> a CLIENT-direction
// byte-conn endpoint Spoor (CSRVCLIENT). Returns the conn Spoor or NULL; the
// caller owns it (wrap in a KOBJ_SPOOR handle or spoor_clunk). The connect
// pushes the conn onto the poster's accept backlog (waking the listener-poll
// list), the side effect these tests rely on. `name` must be NUL-terminated.
static struct Spoor *connect_byte(struct Proc *p, const char *name) {
    // (U) the connect gate (STALK-DESIGN 5.2 / D8) refuses a capless Proc on a
    // TCB-posted byte service. These tests model a LEGITIMATE dialer -- in
    // production joey, login, or the per-user home proxy, each of which holds
    // CAP_TCB_DIAL -- so the capability is stamped for the duration of the
    // connect and every test goes on exercising its own subject. The gate's own
    // arms are asserted in devsrv.srv_connect_gate{,_decides}.
    //
    // SAVED AND RESTORED, not simply OR-ed in: a fixture that silently widens
    // its argument's authority and leaves it widened corrupts any later
    // assertion ABOUT that authority. It did exactly that -- srv_peer_identity
    // sets client->caps and then asserts SYS_SRV_PEER reads it back, and an
    // un-restored stamp made the live read return the extra bit (audit F2).
    // The gate only consults caps AT the connect, so the narrow scope is
    // sufficient as well as safer.
    caps_t lc_saved_caps = p->caps;
    p->caps |= CAP_TCB_DIAL;
    struct Spoor *root = devsrv_attach_registry(srv_boot_registry());
    if (!root) return NULL;
    struct Spoor *sref = spoor_clone(root);
    if (!sref) { spoor_clunk(root); return NULL; }
    const char *names[1] = { name };
    struct Walkqid *w = devsrv.walk(root, sref, names, 1);
    if (!w) { spoor_clunk(sref); spoor_clunk(root); return NULL; }
    walkqid_free(w);
    struct Spoor *cs = devsrv_open_connect(p, sref, /*omode ORDWR*/ 2);
    spoor_clunk(sref);                 // the spent quarry (open-returns-new)
    spoor_clunk(root);
    p->caps = lc_saved_caps;
    return cs;
}

void test_poll_devsrv_listener_immediate_pollin(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    // A client opens — one entry on the listener's accept backlog.
    struct Proc *client = make_test_proc();
    TEST_ASSERT(client != NULL, "client proc");
    struct Spoor *cs = connect_byte(client, "corvus");
    TEST_ASSERT(cs != NULL, "client open=connect to /srv/corvus");
    int client_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(client_h >= 0, "client connects");

    // corvus polls its listener handle (the KObj_Srv from SYS_POST_SERVICE).
    // Backlog non-empty → POLLIN ready immediately, no sleep.
    struct pollfd pfds[1] = {
        { .fd = svc_h, .events = POLLIN, .revents = 0 },
    };
    u64 before_slept = poll_total_slept();
    s64 ret = sys_poll_for_proc(corvus, pfds, 1, 0);
    TEST_EXPECT_EQ(ret, 1L, "listener-poll returns 1 (POLLIN ready)");
    TEST_EXPECT_EQ((s64)pfds[0].revents, (s64)POLLIN,
        "listener revents = POLLIN");
    TEST_EXPECT_EQ(poll_total_slept(), before_slept,
        "fast path — no tsleep");

    srv_registry_reset();
    drop_test_proc(client);
    drop_test_proc(corvus);
}

void test_poll_devsrv_listener_empty_not_ready(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    // Empty backlog + timeout=0 → return 0, no sleep.
    struct pollfd pfds[1] = {
        { .fd = svc_h, .events = POLLIN, .revents = 0 },
    };
    u64 before_slept = poll_total_slept();
    s64 ret = sys_poll_for_proc(corvus, pfds, 1, 0);
    TEST_EXPECT_EQ(ret, 0L, "empty listener not ready");
    TEST_EXPECT_EQ((s64)pfds[0].revents, 0L, "revents = 0");
    TEST_EXPECT_EQ(poll_total_slept(), before_slept,
        "timeout=0 did not sleep");

    srv_registry_reset();
    drop_test_proc(corvus);
}

// Block-then-wake harness state for the listener-poll thread.
static volatile s64 g_listener_poll_result;
static volatile s16 g_listener_poll_revents;
static struct Proc *g_listener_proc;
static hidx_t       g_listener_fd;

static void listener_poll_forever_entry(void *arg) {
    (void)arg;
    struct pollfd pfds[1] = {
        { .fd = g_listener_fd, .events = POLLIN, .revents = 0 },
    };
    s64 r = sys_poll_for_proc(g_listener_proc, pfds, 1, -1);
    g_listener_poll_revents = pfds[0].revents;
    __atomic_store_n(&g_listener_poll_result, r, __ATOMIC_RELEASE);
}

void test_poll_devsrv_listener_block_then_wake(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    g_listener_proc         = corvus;
    g_listener_fd           = (hidx_t)svc_h;
    g_listener_poll_result  = -999;
    g_listener_poll_revents = 0;

    TEST_ASSERT(test_dying_start(&g_poll_slot, listener_poll_forever_entry, NULL,
                                 /*dead_now=*/false), "start the poller");
    TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));
    TEST_ASSERT(test_dying_parked(&g_poll_slot),
        "listener-poll is SLEEPING on its private rendez");

    // Boot side: a client open=connects -> devsrv_open_connect enqueues +
    // wakes the listener poll list.
    struct Proc *client = make_test_proc();
    TEST_ASSERT(client != NULL, "client proc");
    struct Spoor *cs = connect_byte(client, "corvus");
    TEST_ASSERT(cs != NULL, "client open=connect to /srv/corvus");
    int client_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(client_h >= 0, "client connects → wakes the poll list");
    TEST_ASSERT(!test_dying_parked(&g_poll_slot),
        "listener-poll wakes after the connect");

    TEST_YIELD_UNTIL(__atomic_load_n(&g_listener_poll_result, __ATOMIC_ACQUIRE) != -999);
    TEST_EXPECT_EQ(g_listener_poll_result, 1L, "listener-poll returns 1");
    TEST_EXPECT_EQ((s64)g_listener_poll_revents, (s64)POLLIN,
        "wakeup revents = POLLIN");

    TEST_ASSERT(poll_reap(), "the poller returned and was reaped");
    srv_registry_reset();
    drop_test_proc(client);
    drop_test_proc(corvus);
}

void test_poll_devsrv_listener_pollhup_on_tombstone(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    g_listener_proc         = corvus;
    g_listener_fd           = (hidx_t)svc_h;
    g_listener_poll_result  = -999;
    g_listener_poll_revents = 0;

    TEST_ASSERT(test_dying_start(&g_poll_slot, listener_poll_forever_entry, NULL,
                                 /*dead_now=*/false), "start the poller");
    TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));
    TEST_ASSERT(test_dying_parked(&g_poll_slot),
        "listener-poll is SLEEPING");

    // Boot side: reset the registry, which tombstones every service and
    // wakes every listener poll list (the regression that proves
    // tombstone-as-readiness-edge — corvus's listener-poll should not
    // hang past its service's death).
    srv_registry_reset();
    TEST_ASSERT(!test_dying_parked(&g_poll_slot),
        "listener-poll wakes on the tombstone");

    TEST_YIELD_UNTIL(__atomic_load_n(&g_listener_poll_result, __ATOMIC_ACQUIRE) != -999);
    TEST_EXPECT_EQ(g_listener_poll_result, 1L, "listener-poll returns 1");
    TEST_ASSERT((g_listener_poll_revents & POLLHUP) != 0,
        "tombstone revents includes POLLHUP");

    TEST_ASSERT(poll_reap(), "the poller returned and was reaped");
    drop_test_proc(corvus);
}

// A full server leaves its listener in the poll set and asks nothing of it. The
// waiting connect must not make that poll return: unasked, a backlog is not an
// event, a later connect's wake finds nothing asked about and sleeps again, and
// only the service's death -- reported whether asked or not -- ends the wait.
static void listener_poll_unasked_entry(void *arg) {
    (void)arg;
    struct pollfd pfds[1] = {
        { .fd = g_listener_fd, .events = 0, .revents = 0 },
    };
    s64 r = sys_poll_for_proc(g_listener_proc, pfds, 1, -1);
    g_listener_poll_revents = pfds[0].revents;
    __atomic_store_n(&g_listener_poll_result, r, __ATOMIC_RELEASE);
}

void test_poll_devsrv_listener_unasked_parks(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    struct Proc *client = make_test_proc();
    TEST_ASSERT(client != NULL, "client proc");
    struct Spoor *cs = connect_byte(client, "corvus");
    TEST_ASSERT(cs != NULL, "a connect waits on the backlog");
    int client_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(client_h >= 0, "client handle");

    // The control one variable away: asked, the same backlog is an event.
    struct pollfd asked[1] = { { .fd = svc_h, .events = POLLIN, .revents = 0 } };
    TEST_EXPECT_EQ(sys_poll_for_proc(corvus, asked, 1, 0), 1L,
        "asked about POLLIN, the waiting connect is reported");
    struct pollfd unasked[1] = { { .fd = svc_h, .events = 0, .revents = 0 } };
    TEST_EXPECT_EQ(sys_poll_for_proc(corvus, unasked, 1, 0), 0L,
        "unasked, the waiting connect is not an event");
    TEST_EXPECT_EQ((s64)unasked[0].revents, 0L, "unasked listener revents = 0");

    g_listener_proc         = corvus;
    g_listener_fd           = (hidx_t)svc_h;
    g_listener_poll_result  = -999;
    g_listener_poll_revents = 0;

    TEST_ASSERT(test_dying_start(&g_poll_slot, listener_poll_unasked_entry, NULL,
                                 /*dead_now=*/false), "start the poller");
    TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));
    TEST_ASSERT(test_dying_parked(&g_poll_slot),
        "the unasked poll parks with a connect waiting");

    // A second connect wakes the listener's poll list. Nothing asked about is
    // ready, so the poller goes back to sleep without returning.
    u64 resleeps = poll_total_resleeps();
    struct Proc *client2 = make_test_proc();
    TEST_ASSERT(client2 != NULL, "second client proc");
    struct Spoor *cs2 = connect_byte(client2, "corvus");
    TEST_ASSERT(cs2 != NULL, "a second connect waits");
    int client2_h = handle_alloc(client2, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs2);
    TEST_ASSERT(client2_h >= 0, "second client handle");
    TEST_YIELD_UNTIL(poll_total_resleeps() > resleeps);
    TEST_ASSERT(poll_total_resleeps() > resleeps,
        "the second connect's wake found nothing asked about and slept again");
    TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));
    TEST_EXPECT_EQ(__atomic_load_n(&g_listener_poll_result, __ATOMIC_ACQUIRE), -999L,
        "the unasked poll has not returned");

    srv_registry_reset();
    TEST_YIELD_UNTIL(__atomic_load_n(&g_listener_poll_result, __ATOMIC_ACQUIRE) != -999);
    TEST_EXPECT_EQ(g_listener_poll_result, 1L, "the service's death ends the wait");
    TEST_ASSERT((g_listener_poll_revents & POLLHUP) != 0,
        "POLLHUP is reported to a poller that asked for nothing");

    TEST_ASSERT(poll_reap(), "the poller returned and was reaped");
    drop_test_proc(client2);
    drop_test_proc(client);
    drop_test_proc(corvus);
}

void test_poll_devsrv_conn_pollin_on_send(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    struct Proc *client = make_test_proc();
    TEST_ASSERT(client != NULL, "client proc");
    struct Spoor *cs = connect_byte(client, "corvus");
    TEST_ASSERT(cs != NULL, "client open=connect to /srv/corvus");
    int client_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(client_h >= 0, "client connects");
    struct SrvConn *cn = devsrv_conn_of(cs);
    int conn_h = sys_srv_accept_for_proc(corvus, (hidx_t)svc_h);
    TEST_ASSERT(conn_h >= 0, "corvus accepts");

    // The kernel-client side queues bytes on c2s → corvus's endpoint
    // becomes POLLIN-ready.
    static const u8 frame[4] = { 0x05, 0x00, 0x00, 0x00 };
    TEST_EXPECT_EQ(srvconn_client_send(cn, frame, 4), 4L,
        "client-side queues 4 bytes on c2s");

    struct pollfd pfds[1] = {
        { .fd = conn_h, .events = POLLIN, .revents = 0 },
    };
    u64 before_slept = poll_total_slept();
    s64 ret = sys_poll_for_proc(corvus, pfds, 1, 0);
    TEST_EXPECT_EQ(ret, 1L, "connection poll returns 1");
    TEST_EXPECT_EQ((s64)pfds[0].revents, (s64)POLLIN,
        "revents = POLLIN");
    TEST_EXPECT_EQ(poll_total_slept(), before_slept,
        "fast path — no tsleep");

    srv_registry_reset();
    drop_test_proc(client);
    drop_test_proc(corvus);
}

void test_poll_devsrv_conn_pollout_immediate(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    struct Proc *client = make_test_proc();
    TEST_ASSERT(client != NULL, "client proc");
    struct Spoor *cs = connect_byte(client, "corvus");
    TEST_ASSERT(cs != NULL, "client open=connect to /srv/corvus");
    int client_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(client_h >= 0, "client connects");
    int conn_h = sys_srv_accept_for_proc(corvus, (hidx_t)svc_h);
    TEST_ASSERT(conn_h >= 0, "corvus accepts");

    // An empty s2c ring → POLLOUT immediately. corvus can write.
    struct pollfd pfds[1] = {
        { .fd = conn_h, .events = POLLOUT, .revents = 0 },
    };
    s64 ret = sys_poll_for_proc(corvus, pfds, 1, 0);
    TEST_EXPECT_EQ(ret, 1L, "empty-s2c POLLOUT returns 1");
    TEST_EXPECT_EQ((s64)pfds[0].revents, (s64)POLLOUT,
        "revents = POLLOUT");

    handle_close(corvus, (hidx_t)conn_h);
    srv_registry_reset();
    drop_test_proc(client);
    drop_test_proc(corvus);
}

void test_poll_devsrv_conn_pollhup_on_teardown(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    struct Proc *client = make_test_proc();
    TEST_ASSERT(client != NULL, "client proc");
    struct Spoor *cs = connect_byte(client, "corvus");
    TEST_ASSERT(cs != NULL, "client open=connect to /srv/corvus");
    int client_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(client_h >= 0, "client connects");
    struct SrvConn *cn = devsrv_conn_of(cs);
    int conn_h = sys_srv_accept_for_proc(corvus, (hidx_t)svc_h);
    TEST_ASSERT(conn_h >= 0, "corvus accepts");

    // The client closes its handle → connection torn down → POLLHUP and
    // POLLERR latch on both directions.
    TEST_EXPECT_EQ(handle_close(client, (hidx_t)client_h), 0,
        "client closes — teardown latches EOF on both rings");
    TEST_ASSERT(srvconn_is_live(cn) == false, "connection torn down");

    struct pollfd pfds[1] = {
        { .fd = conn_h, .events = POLLIN | POLLOUT, .revents = 0 },
    };
    s64 ret = sys_poll_for_proc(corvus, pfds, 1, 0);
    TEST_EXPECT_EQ(ret, 1L, "torn-connection poll returns 1");
    TEST_ASSERT((pfds[0].revents & POLLHUP) != 0,
        "torn-connection revents includes POLLHUP");
    TEST_ASSERT((pfds[0].revents & POLLERR) != 0,
        "torn-connection revents includes POLLERR (s2c.eof)");

    handle_close(corvus, (hidx_t)conn_h);
    srv_registry_reset();
    drop_test_proc(corvus);
}

// Block-then-wake harness state for the connection-poll thread.
static volatile s64 g_conn_poll_result;
static volatile s16 g_conn_poll_revents;
static struct Proc *g_conn_poll_proc;
static hidx_t       g_conn_poll_fd;

static void conn_poll_forever_entry(void *arg) {
    (void)arg;
    struct pollfd pfds[1] = {
        { .fd = g_conn_poll_fd, .events = POLLIN, .revents = 0 },
    };
    s64 r = sys_poll_for_proc(g_conn_poll_proc, pfds, 1, -1);
    g_conn_poll_revents = pfds[0].revents;
    __atomic_store_n(&g_conn_poll_result, r, __ATOMIC_RELEASE);
}

void test_poll_devsrv_conn_block_then_wake_pollin(void) {
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    struct Proc *client = make_test_proc();
    TEST_ASSERT(client != NULL, "client proc");
    struct Spoor *cs = connect_byte(client, "corvus");
    TEST_ASSERT(cs != NULL, "client open=connect to /srv/corvus");
    int client_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(client_h >= 0, "client connects");
    struct SrvConn *cn = devsrv_conn_of(cs);
    int conn_h = sys_srv_accept_for_proc(corvus, (hidx_t)svc_h);
    TEST_ASSERT(conn_h >= 0, "corvus accepts");

    g_conn_poll_proc    = corvus;
    g_conn_poll_fd      = (hidx_t)conn_h;
    g_conn_poll_result  = -999;
    g_conn_poll_revents = 0;

    TEST_ASSERT(test_dying_start(&g_poll_slot, conn_poll_forever_entry, NULL,
                                 /*dead_now=*/false), "start the poller");
    TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));
    TEST_ASSERT(test_dying_parked(&g_poll_slot),
        "connection-poll is SLEEPING — c2s empty");

    // Boot side: the kernel-client side queues bytes → POLLIN edge wakes
    // the poller.
    static const u8 frame[3] = { 0xDE, 0xAD, 0xBE };
    TEST_EXPECT_EQ(srvconn_client_send(cn, frame, 3), 3L,
        "client-side queues 3 bytes");
    TEST_ASSERT(!test_dying_parked(&g_poll_slot),
        "connection-poll wakes on the send");

    TEST_YIELD_UNTIL(__atomic_load_n(&g_conn_poll_result, __ATOMIC_ACQUIRE) != -999);
    TEST_EXPECT_EQ(g_conn_poll_result, 1L, "connection-poll returns 1");
    TEST_EXPECT_EQ((s64)g_conn_poll_revents, (s64)POLLIN,
        "wakeup revents = POLLIN");

    TEST_ASSERT(poll_reap(), "the poller returned and was reaped");
    srv_registry_reset();
    drop_test_proc(client);
    drop_test_proc(corvus);
}

// =============================================================================
// The CLIENT endpoint + the re-arm (2026-09-21; ARCH 23.3).
//
// Until this date devsrv_poll sent a CSRVCLIENT Spoor to the SERVER-endpoint
// sample: a client was told POLLIN while its OWN unread request sat in c2s, was
// never woken by its reply, and -- sys_poll_for_proc's half -- any wake whose
// re-sample found nothing returned 0. Each test below names the half it pins.
// =============================================================================

// A generalized poller: fd / events / timeout from globals.
static struct Proc  *g_cp_proc;
static hidx_t        g_cp_fd;
static s16           g_cp_events;
static s32           g_cp_timeout;
static volatile s64  g_cp_result;
static volatile s16  g_cp_revents;

static void cp_poll_entry(void *arg) {
    (void)arg;
    struct pollfd pfds[1] = {
        { .fd = g_cp_fd, .events = g_cp_events, .revents = 0 },
    };
    s64 r = sys_poll_for_proc(g_cp_proc, pfds, 1, g_cp_timeout);
    // revents BEFORE the result: the tests wait on g_cp_result and then read
    // g_cp_revents, possibly from another CPU.
    g_cp_revents = pfds[0].revents;
    __atomic_store_n(&g_cp_result, r, __ATOMIC_RELEASE);
}

struct cp_fixture {
    struct Proc    *corvus, *client;
    struct SrvConn *cn;
    int             svc_h, client_h, conn_h;
};

static bool cp_setup(struct cp_fixture *f) {
    srv_registry_reset();
    f->corvus = make_marked_test_proc();
    if (!f->corvus) return false;
    f->svc_h = post_svc_byte(f->corvus, "corvus", 6);
    if (f->svc_h < 0) return false;
    f->client = make_test_proc();
    if (!f->client) return false;
    struct Spoor *cs = connect_byte(f->client, "corvus");
    if (!cs) return false;
    f->client_h = handle_alloc(f->client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    if (f->client_h < 0) return false;
    f->cn = devsrv_conn_of(cs);
    f->conn_h = sys_srv_accept_for_proc(f->corvus, (hidx_t)f->svc_h);
    return f->conn_h >= 0 && f->cn != NULL;
}

static void cp_teardown(struct cp_fixture *f) {
    srv_registry_reset();
    drop_test_proc(f->client);
    drop_test_proc(f->corvus);
}

static s16 cp_sample(struct Proc *p, int h, s16 events) {
    struct pollfd pfds[1] = { { .fd = (hidx_t)h, .events = events, .revents = 0 } };
    (void)sys_poll_for_proc(p, pfds, 1, 0);
    return pfds[0].revents;
}

// The client row, bit by bit, against the server row on the SAME connection.
void test_poll_devsrv_client_row(void) {
    struct cp_fixture f;
    TEST_ASSERT(cp_setup(&f), "fixture");
    const s16 io = POLLIN | POLLOUT;

    TEST_EXPECT_EQ((s64)cp_sample(f.client, f.client_h, io), (s64)POLLOUT,
        "fresh client: room to write, nothing to read");

    // THE defect: the client's own unread request is the SERVER's POLLIN.
    static const u8 req[7] = { 'r','e','q','u','e','s','t' };
    TEST_EXPECT_EQ(srvconn_client_send(f.cn, req, 7), 7L, "client queues a request");
    TEST_EXPECT_EQ((s64)cp_sample(f.client, f.client_h, io), (s64)POLLOUT,
        "a client is NOT readable because its own request is unread");
    TEST_EXPECT_EQ((s64)cp_sample(f.corvus, f.conn_h, io), (s64)(POLLIN | POLLOUT),
        "the server is");

    static const u8 rep[5] = { 'r','e','p','l','y' };
    TEST_EXPECT_EQ(srvconn_server_send(f.cn, rep, 5), 5L, "server queues a reply");
    TEST_EXPECT_EQ((s64)cp_sample(f.client, f.client_h, io), (s64)(POLLIN | POLLOUT),
        "the reply makes the client readable");

    // Teardown with the reply still buffered: bytes first, then the latches.
    srvconn_teardown(f.cn);
    TEST_EXPECT_EQ((s64)cp_sample(f.client, f.client_h, io),
        (s64)(POLLIN | POLLHUP | POLLERR), "buffered bytes + both EOFs");
    u8 in[8];
    TEST_EXPECT_EQ(srvconn_io_nonblock(f.cn, false, false, in, sizeof in), 5L, "drain the reply");
    TEST_EXPECT_EQ((s64)cp_sample(f.client, f.client_h, io), (s64)(POLLHUP | POLLERR),
        "pipe-like: no POLLIN at a drained EOF");

    cp_teardown(&f);
}

// A parked client poller: walks for the OTHER endpoint's edges must not end its
// poll (NoSpuriousZero), and the reply must (the lost wake).
void test_poll_devsrv_client_wakes_on_reply_only(void) {
    struct cp_fixture f;
    TEST_ASSERT(cp_setup(&f), "fixture");

    g_cp_proc = f.client;  g_cp_fd = (hidx_t)f.client_h;
    g_cp_events = POLLIN;  g_cp_timeout = TEST_FAR_MS;
    g_cp_result = -999; g_cp_revents = 0;

    TEST_ASSERT(test_dying_start(&g_poll_slot, cp_poll_entry, NULL,
                                 /*dead_now=*/false), "start the poller");
    TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));

    // c2s FILL: the server's POLLIN edge, noise for this poller. Pre-fix the
    // server-endpoint sample called this POLLIN and the poll returned 1 with
    // nothing to read; with the right sample but no re-arm it returned 0 --
    // "timed out", 30 s early.
    u64 resleeps = poll_total_resleeps();
    static const u8 req[3] = { 1, 2, 3 };
    TEST_EXPECT_EQ(srvconn_client_send(f.cn, req, 3), 3L, "request queued");
    TEST_YIELD_UNTIL(poll_total_resleeps() > resleeps && test_dying_parked(&g_poll_slot));
    TEST_EXPECT_EQ(g_cp_result, -999L, "the client's own request does not end its poll");

    // c2s DRAIN: the client's POLLOUT edge, which it did not ask about.
    resleeps = poll_total_resleeps();
    u8 in[8];
    TEST_EXPECT_EQ(srvconn_server_recv(f.cn, in, sizeof in), 3L, "server consumes it");
    TEST_YIELD_UNTIL(poll_total_resleeps() > resleeps && test_dying_parked(&g_poll_slot));
    TEST_EXPECT_EQ(g_cp_result, -999L, "nor does the server reading it");

    // s2c FILL: the edge this poller asked about. Pre-fix nothing walked the
    // list here and the poller slept until its timeout.
    static const u8 rep[4] = { 9, 8, 7, 6 };
    TEST_EXPECT_EQ(srvconn_server_send(f.cn, rep, 4), 4L, "reply queued");
    TEST_YIELD_UNTIL(__atomic_load_n(&g_cp_result, __ATOMIC_ACQUIRE) != -999);
    TEST_EXPECT_EQ(g_cp_result, 1L, "the reply ends it");
    TEST_EXPECT_EQ((s64)g_cp_revents, (s64)POLLIN, "revents = POLLIN");

    TEST_ASSERT(poll_reap(), "the poller returned and was reaped");
    cp_teardown(&f);
}

// A server that polled POLLOUT on a full s2c is woken by a BLOCKING client
// drain (pre-fix only srvconn_io_nonblock's drain walked the list).
void test_poll_devsrv_server_pollout_wakes_on_client_drain(void) {
    struct cp_fixture f;
    TEST_ASSERT(cp_setup(&f), "fixture");

    static u8 chunk[1024];
    for (;;) {
        long put = srvconn_server_send(f.cn, chunk, sizeof chunk);
        if (put < (long)sizeof chunk) break;
    }
    TEST_EXPECT_EQ((s64)(cp_sample(f.corvus, f.conn_h, POLLOUT) & POLLOUT), 0L,
        "s2c is full: not writable");

    g_cp_proc = f.corvus;  g_cp_fd = (hidx_t)f.conn_h;
    g_cp_events = POLLOUT; g_cp_timeout = -1;
    g_cp_result = -999; g_cp_revents = 0;

    TEST_ASSERT(test_dying_start(&g_poll_slot, cp_poll_entry, NULL,
                                 /*dead_now=*/false), "start the poller");
    TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));

    TEST_ASSERT(srvconn_client_recv(f.cn, chunk, sizeof chunk) > 0, "the client drains");
    TEST_YIELD_UNTIL(__atomic_load_n(&g_cp_result, __ATOMIC_ACQUIRE) != -999);
    TEST_EXPECT_EQ(g_cp_result, 1L, "the drain ends the server's poll");
    TEST_EXPECT_EQ((s64)g_cp_revents, (s64)POLLOUT, "revents = POLLOUT");

    TEST_ASSERT(poll_reap(), "the poller returned and was reaped");
    cp_teardown(&f);
}

// The mirror: a client that polled POLLOUT on a full c2s is woken by the
// server's BLOCKING read -- the byte-mode POSIX-server read() path. That walk
// in srvconn_server_recv_blocking had no witness: deleting it passed every
// kernel test (B-0 audit round 4 F9). The assertion is WHEN the poll returns,
// not what it returns: without the walk the poll still reports POLLOUT -- its
// timeout pass re-samples and finds the room -- so the first form of this
// test, which asserted only the result, PASSED on the sabotaged kernel
// (measured). The timeout is bounded so that kernel still reaps cleanly.
#define CP_WAKE_LATE_NS TEST_YIELD_BUDGET_NS
void test_poll_devsrv_client_pollout_wakes_on_server_blocking_drain(void) {
    struct cp_fixture f;
    TEST_ASSERT(cp_setup(&f), "fixture");

    static u8 chunk[1024];
    for (;;) {
        long put = srvconn_client_send(f.cn, chunk, sizeof chunk);
        if (put < (long)sizeof chunk) break;
    }
    TEST_EXPECT_EQ((s64)(cp_sample(f.client, f.client_h, POLLOUT) & POLLOUT), 0L,
        "c2s is full: the client is not writable");

    g_cp_proc = f.client;  g_cp_fd = (hidx_t)f.client_h;
    g_cp_events = POLLOUT; g_cp_timeout = TEST_FAR_MS;
    g_cp_result = -999; g_cp_revents = 0;

    TEST_ASSERT(test_dying_start(&g_poll_slot, cp_poll_entry, NULL,
                                 /*dead_now=*/false), "start the poller");
    TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));

    const char *err = NULL;
    u64 drained = timer_now_ns();
    if (srvconn_server_recv_blocking(f.cn, chunk, sizeof chunk) <= 0)
        err = "the server drains through the blocking read";
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_cp_result, __ATOMIC_ACQUIRE) != -999);
    u64 woke = timer_now_ns();
    if (!err && __atomic_load_n(&g_cp_result, __ATOMIC_ACQUIRE) == -999)
        err = "the drain woke the client's poll (it was still parked)";
    else if (!err && woke - drained >= CP_WAKE_LATE_NS)
        err = "the poll ended at the drain, not at its timeout pass";
    else if (!err && g_cp_result != 1)
        err = "it returns 1";
    else if (!err && g_cp_revents != POLLOUT)
        err = "revents = POLLOUT";
    // A kernel without the walk returns at its timeout: wait it out, then
    // reap the poller and free its fixture. A poll that outlasts even that keeps
    // its fixture (its timeout pass still reads it), and the sweep ends it.
    if (poll_reap()) cp_teardown(&f);
    else if (!err) err = "the poller returned and was reaped";
    TEST_ASSERT(err == NULL, err ? err : "client POLLOUT on the blocking drain");
}

// The teardown edge, from the CLIENT's side: a client parked in poll(POLLIN) on
// its own connection is woken by srvconn_teardown's walk and sees the hang-up
// at once. Nothing witnessed that walk (B-0 audit round 5 F4): without it the
// poll still reports POLLHUP -- its timeout pass re-samples the latched eof --
// so the on-device prover that should have caught it passed ten seconds late.
// As with the drain above, the assertion is WHEN it returns.
void test_poll_devsrv_client_wakes_on_teardown(void) {
    struct cp_fixture f;
    TEST_ASSERT(cp_setup(&f), "fixture");
    TEST_EXPECT_EQ((s64)(cp_sample(f.client, f.client_h, POLLIN) & (POLLIN | POLLHUP)), 0L,
        "nothing to read and no hang-up yet");

    g_cp_proc = f.client;  g_cp_fd = (hidx_t)f.client_h;
    g_cp_events = POLLIN;  g_cp_timeout = TEST_FAR_MS;
    g_cp_result = -999; g_cp_revents = 0;

    TEST_ASSERT(test_dying_start(&g_poll_slot, cp_poll_entry, NULL,
                                 /*dead_now=*/false), "start the poller");
    TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));

    const char *err = NULL;
    u64 torn = timer_now_ns();
    srvconn_teardown(f.cn);
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_cp_result, __ATOMIC_ACQUIRE) != -999);
    u64 woke = timer_now_ns();
    if (__atomic_load_n(&g_cp_result, __ATOMIC_ACQUIRE) == -999)
        err = "the teardown woke the client's poll (it was still parked)";
    else if (woke - torn >= CP_WAKE_LATE_NS)
        err = "the poll ended at the teardown, not at its timeout pass";
    else if (g_cp_result != 1)
        err = "it returns 1";
    else if ((g_cp_revents & POLLHUP) == 0)
        err = "revents carries POLLHUP (s2c.eof, the direction the client reads)";
    // A kernel without the walk returns at its timeout: wait it out, then
    // reap the poller and free its fixture. A poll that outlasts even that keeps
    // its fixture (its timeout pass still reads it), and the sweep ends it.
    if (poll_reap()) cp_teardown(&f);
    else if (!err) err = "the poller returned and was reaped";
    TEST_ASSERT(err == NULL, err ? err : "client POLLIN woken by the teardown");
}

// A kernel-attached conn's rings are the kernel 9P client's.
void test_poll_devsrv_client_kernel_attached_pollnval(void) {
    struct cp_fixture f;
    TEST_ASSERT(cp_setup(&f), "fixture");
    srvconn_set_kernel_attached(f.cn);
    TEST_EXPECT_EQ((s64)cp_sample(f.client, f.client_h, POLLIN | POLLOUT), (s64)POLLNVAL,
        "client endpoint of a kernel-attached conn");
    TEST_ASSERT((cp_sample(f.corvus, f.conn_h, POLLOUT) & POLLNVAL) == 0,
        "the server endpoint is unaffected");
    cp_teardown(&f);
}

// A producer that never stops walking the list must not hold a timed poller
// past its deadline: tsleep prefers a set flag to a passed deadline, so the
// re-arm loop carries its own test (specs/poll.tla PollTerminates).
//
// The window is between the loop's re-register and tsleep's cond check, and a
// producer on another thread lands in it only by luck -- measured: with the
// loop's deadline test removed, a send/recv producer still let this pass. So
// the producer here is the polled object itself: a Dev whose .poll walks its
// own hook list on EVERY sample, never ready. Each re-sample then re-flags the
// hook inside the window, deterministically, and tsleep never sleeps.
//
// The walking stops on its own BUSY_WALK_NS after the FIRST sample so a kernel
// WITHOUT the deadline test still returns (0, at the first quiet tsleep)
// instead of spinning a CPU for the rest of the suite. What separates the two
// is WHEN the last sample happened: at the 50 ms deadline, or at the end of the
// walking. Every interval is measured from the first sample, never from before
// thread_create: a poller the scheduler starts late must not read as one that
// returned late (B-0 audit round 4 F9).
//
// Every poll here that pins one of the loop's OWN checks -- this deadline test,
// and the die-check and stop park below -- needs no special setup: the
// preemption point services interrupts but never ENDS a poll, so a kernel with
// the loop's own check removed does not pass on the point's account (unlike the
// round-5 backoff, whose own tsleep ended the noise poll and so had to be
// disabled -- the same simplification the spec's die/stop cfgs show). The point
// has tests of its own after these.
#define BUSY_WALK_NS   TEST_FAR_NS
#define BUSY_LATE_NS   TEST_YIELD_BUDGET_NS
static struct poll_waiter_list g_busy_list = POLL_WAITER_LIST_INIT;
static u64 g_busy_first_sample_ns;     // 0 until the first sample
static u64 g_busy_until_ns;            // first sample + BUSY_WALK_NS
static u64 g_busy_last_sample_ns;
static volatile u64  g_busy_samples;
static volatile bool g_busy_ready;     // report POLLIN (the way out of a poll(-1))

static short busy_poll(struct Spoor *c, short events, struct poll_waiter *pw) {
    (void)c;
    if (pw) poll_waiter_list_register(&g_busy_list, pw);
    u64 now = timer_now_ns();
    if (g_busy_first_sample_ns == 0) {
        g_busy_first_sample_ns = now;
        g_busy_until_ns        = now + BUSY_WALK_NS;
    }
    g_busy_last_sample_ns = now;
    g_busy_samples++;
    if (g_busy_ready) return (short)(events & POLLIN);
    if (now < g_busy_until_ns) poll_waiter_list_wake(&g_busy_list);
    return 0;
}

static struct Dev g_busy_dev = {
    .dc   = (int)'~',
    .name = "pollbusy",
    .poll = busy_poll,
};

static void busy_reset(void) {
    g_busy_first_sample_ns = 0;
    g_busy_until_ns        = 0;
    g_busy_last_sample_ns  = 0;
    g_busy_samples         = 0;
    g_busy_ready           = false;
}

// One timed poll of the busy Dev after another, each to its thread's end, until one
// took `want` samples: a CPU that stands still for a whole timeout leaves the noise
// no time, and that poll shows nothing. False when a poll did not end and was not
// reaped. A kernel that never loops takes too few samples in every one of them,
// which the caller's own check on g_busy_samples reports.
#define BUSY_POLL_TRIES 8
static bool busy_timed_poll(struct Proc *p, hidx_t h, int timeout_ms, u64 want) {
    for (int i = 0; i < BUSY_POLL_TRIES; i++) {
        g_cp_proc = p;         g_cp_fd = h;
        g_cp_events = POLLIN;  g_cp_timeout = timeout_ms;
        g_cp_result = -999; g_cp_revents = 0;
        busy_reset();
        if (!test_dying_start(&g_poll_slot, cp_poll_entry, NULL, /*dead_now=*/false))
            return false;
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_cp_result, __ATOMIC_ACQUIRE) != -999);
        if (!poll_reap()) return false;
        if (g_cp_result != 0 || g_busy_samples >= want) break;
    }
    return true;
}

void test_poll_timeout_survives_a_busy_list(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "test proc");
    hidx_t h = install_spoor(p, dev_simple_attach(&g_busy_dev, 0), RIGHT_READ);
    TEST_ASSERT(h >= 0, "busy fd installed");

    u64 resleeps0 = poll_total_resleeps();
    TEST_ASSERT(busy_timed_poll(p, h, 50, 3), "the poller returned and was reaped");

    TEST_EXPECT_EQ(g_cp_result, 0L, "timed out");
    TEST_ASSERT(poll_total_resleeps() > resleeps0,
        "non-vacuous: the loop re-slept on a flagged-but-empty wake");
    TEST_ASSERT(g_busy_samples >= 3, "non-vacuous: the object was re-sampled");
    TEST_ASSERT(g_busy_last_sample_ns - g_busy_first_sample_ns < BUSY_LATE_NS,
        "returned at ITS deadline, not when the producer went quiet");

    drop_test_proc(p);
}

// Objects that are ready by the clock alone, each at its own time (specs/poll_due.tla). A time
// counts from the asking that names it, so a CPU that stands still between two of them leaves
// none out. The second object moves its time once, when it is asked after the first one came.
#define DUE_MS          (1000ull * 1000ull)
#define DUE_OBJS        3
static u64 g_due_in[DUE_OBJS], g_due_at[DUE_OBJS], g_due_again;
static u32 g_due_asked[DUE_OBJS];

static short due_poll(struct Spoor *c, short events, struct poll_waiter *pw) {
    u64 i = c->qid.path, now = timer_now_ns();
    if (g_due_asked[i]++ == 0u) {
        g_due_at[i] = now + g_due_in[i];
    } else if (now >= g_due_at[i] && g_due_again) {
        g_due_at[i] = now + g_due_again;
        g_due_again = 0;
    }
    if (now >= g_due_at[i]) return (short)(events & POLLIN);
    poll_waiter_due(pw, g_due_at[i]);
    return 0;
}

static struct Dev g_due_dev = {
    .dc   = (int)'~',
    .name = "polldue",
    .poll = due_poll,
};

static hidx_t due_object(struct Proc *p, u32 i, u64 in_ms) {
    struct Spoor *sp = dev_simple_attach(&g_due_dev, 0);
    if (!sp) return -1;
    sp->qid.path   = i;
    g_due_in[i]    = in_ms * DUE_MS;
    g_due_asked[i] = 0;
    return install_spoor(p, sp, RIGHT_READ);
}

void test_poll_the_first_due_time_ends_the_park(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "test proc");
    // Neither the first asked nor the last, so neither the first time named nor the last is it.
    static const u64 in_ms[DUE_OBJS] = { 2 * TEST_FAR_MS, 10, 3 * TEST_FAR_MS };
    struct pollfd fds[DUE_OBJS];
    for (u32 i = 0; i < DUE_OBJS; i++) {
        fds[i] = (struct pollfd){ .fd = due_object(p, i, in_ms[i]), .events = POLLIN };
        TEST_ASSERT(fds[i].fd >= 0, "due fd installed");
    }
    g_due_again = 50 * DUE_MS;
    u64 t0 = timer_now_ns();
    s64 rc = sys_poll_for_proc(p, fds, DUE_OBJS, TEST_FAR_MS);
    u64 took = timer_now_ns() - t0;
    drop_test_proc(p);

    TEST_EXPECT_EQ(rc, 1L, "one object is ready");
    TEST_ASSERT(fds[1].revents == POLLIN && !fds[0].revents && !fds[2].revents, "the one that came first");
    TEST_ASSERT(took >= 60 * DUE_MS && took < TEST_FAR_NS, "at its later time, and not at another's");
    // Asked at the start, at the time it moved, and at the one it moved to. A park that ended at
    // the old time again and again would ask without a rest.
    TEST_ASSERT(g_due_asked[1] >= 3 && g_due_asked[1] <= 6, "a time that is past ends one park");
}

// The due time beside the call's own: the earlier of the two ends the park, and a call without a
// deadline has the due time alone.
void test_poll_a_due_time_beside_the_deadline(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "test proc");
    struct pollfd fd = { .fd = due_object(p, 0, TEST_FAR_MS), .events = POLLIN };
    TEST_ASSERT(fd.fd >= 0, "due fd installed");
    g_due_again = 0;
    u64 t0 = timer_now_ns();
    s64 rc = sys_poll_for_proc(p, &fd, 1, 20);
    u64 took = timer_now_ns() - t0;
    TEST_EXPECT_EQ(rc, 0L, "the deadline came before the object");
    TEST_ASSERT(took >= 20 * DUE_MS && took < TEST_FAR_NS, "and ended the call, not the later due time");

    // On a thread of its own, which a kernel that sleeps for ever keeps.
    g_cp_proc = p;         g_cp_fd = due_object(p, 0, 10);
    g_cp_events = POLLIN;  g_cp_timeout = -1;
    g_cp_result = -999;    g_cp_revents = 0;
    TEST_ASSERT(g_cp_fd >= 0, "due fd installed");
    TEST_ASSERT(test_dying_start(&g_poll_slot, cp_poll_entry, NULL, /*dead_now=*/false), "poller");
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_cp_result, __ATOMIC_ACQUIRE) != -999);
    TEST_ASSERT(poll_reap(), "a poll without a deadline ends at the due time");
    TEST_EXPECT_EQ(g_cp_result, 1L, "with the object ready");
    drop_test_proc(p);
}

// A dying poller is not held by a producer's noise, and a stopped one parks
// (specs/poll.tla DeathTerminates / StopHonoured; B-0 audit round 4 F2).
// tsleep's own die-check and stop detour sit BEHIND its cond test, so a
// producer that re-flags the hook in every pass -- the busy Dev, again --
// keeps every tsleep returning AWOKEN before either check. The loop's own
// checks end the poll (death) or park it (stop) on the next pass; a kernel
// without them reaches tsleep's checks only when the walking stops, BUSY_WALK_NS
// after the first sample. The poller is a thread of a real (non-kproc) Proc,
// the only kind whose death and stop flags the checks read; the flags are set
// the way the #811 cascade and the stop delivery set them, without the
// machine-wide IPI (test_rendez_death_interrupts_sleep's reasoning). A noise
// pass yields (sched_yield_hint), which is what lets this thread run at all.
static struct Proc  *g_pn_proc;
static hidx_t        g_pn_fd;
static volatile s64  g_pn_result;
static volatile s16  g_pn_revents;
static volatile u64  g_pn_return_ns;
static volatile bool g_pn_exited;

static void pn_poll_entry(void) {
    struct pollfd pfds[1] = {
        { .fd = g_pn_fd, .events = POLLIN, .revents = 0 },
    };
    s64 r = sys_poll_for_proc(g_pn_proc, pfds, 1, -1);
    g_pn_return_ns = timer_now_ns();
    g_pn_revents   = pfds[0].revents;
    __atomic_store_n(&g_pn_result, r, __ATOMIC_RELEASE);
    test_thread_park_terminal(&g_pn_exited);
}

// Start a poll(-1) on the busy Dev from a thread of a fresh Proc, and return its
// tid: the thread is freed at its last switch-out, so it is named, never kept.
// 0 on any failure (nothing started).
static int pn_start(void) {
    g_pn_proc = proc_alloc();
    if (!g_pn_proc) return 0;
    g_pn_fd = install_spoor(g_pn_proc, dev_simple_attach(&g_busy_dev, 0), RIGHT_READ);
    if (g_pn_fd < 0) return 0;
    busy_reset();
    g_pn_result = -999; g_pn_revents = 0; g_pn_return_ns = 0; g_pn_exited = false;
    struct Thread *poller = thread_create(g_pn_proc, pn_poll_entry);
    if (!poller) return 0;
    int tid = poller->tid;
    ready(poller);
    return tid;
}

// Ends a poll the test could not end (a kernel without the fix): stop the
// noise, report POLLIN, walk the list; then reap. Safe on every path.
static void pn_finish(int poller) {
    if (poller) {
        __atomic_store_n(&g_pn_proc->debug_stop_req, 0u, __ATOMIC_RELEASE);
        test_thread_wake(g_pn_proc, poller, true);
        g_busy_ready = true;
        poll_waiter_list_wake(&g_busy_list);
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_pn_result, __ATOMIC_ACQUIRE) != -999);
        test_thread_join_last(g_pn_proc, &g_pn_exited);
    }
    if (g_pn_proc) {
        test_proc_free_drained(g_pn_proc);
        g_pn_proc = NULL;
    }
    busy_reset();
}

// Parked for the stop: asleep on its own debug_rendez.
static bool pn_stop_parked(int tid) {
    struct test_thread_view v = test_thread_view(g_pn_proc, tid);
    return v.present && v.state == THREAD_SLEEPING && v.on_debug_rendez;
}

void test_poll_death_ends_a_noise_driven_poll(void) {
    int poller = pn_start();
    const char *err = poller ? NULL : "poller setup";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(g_busy_samples >= 3);
        if (g_busy_samples < 3) err = "non-vacuous: the poller is circling on the noise";
    }
    u64 died = 0;
    if (!err) {
        died = timer_now_ns();
        __atomic_store_n(&g_pn_proc->group_exit_msg, "killed", __ATOMIC_RELEASE);
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_pn_result, __ATOMIC_ACQUIRE) != -999);
        if (__atomic_load_n(&g_pn_result, __ATOMIC_ACQUIRE) == -999)                        err = "the dying poll returned";
        else if (g_pn_result != 0)                      err = "a dying poll returns 0";
        else if (g_pn_return_ns - died >= BUSY_LATE_NS) err = "the loop's own die-check ended it, not the producer going quiet";
        else if (!poll_waiter_list_empty(&g_busy_list)) err = "no hook left behind";
    }
    pn_finish(poller);
    TEST_ASSERT(err == NULL, err ? err : "death");
}

void test_poll_stop_parks_a_noise_driven_poll(void) {
    int poller = pn_start();
    const char *err = poller ? NULL : "poller setup";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(g_busy_samples >= 3);
        if (g_busy_samples < 3) err = "non-vacuous: the poller is circling on the noise";
    }
    if (!err) {
        u64 stopped = timer_now_ns();
        __atomic_store_n(&g_pn_proc->debug_stop_req, 1u, __ATOMIC_RELEASE);
        TEST_YIELD_UNTIL_SOFT(pn_stop_parked(poller) ||
                              timer_now_ns() - stopped >= BUSY_LATE_NS);
        if (!pn_stop_parked(poller))
            err = "the stop parked the poller on its debug_rendez before the producer went quiet";
        else if (!poll_waiter_list_empty(&g_busy_list))
            err = "the loop parks with its hook OFF the list";
        else if (__atomic_load_n(&g_pn_result, __ATOMIC_ACQUIRE) != -999)
            err = "a stop parks the poll, it does not end it";
    }
    if (!err) {
        u64 frozen = g_busy_samples;
        for (int i = 0; i < 1000; i++) sched();
        if (g_busy_samples != frozen) err = "a parked poller samples nothing";
    }
    if (!err) {
        // Resume the way proc_debug_resume does (flag cleared BEFORE the wake),
        // with readiness waiting: the resumed pass re-registers and returns it.
        g_busy_ready = true;
        __atomic_store_n(&g_pn_proc->debug_stop_req, 0u, __ATOMIC_RELEASE);
        test_thread_wake(g_pn_proc, poller, true);
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_pn_result, __ATOMIC_ACQUIRE) != -999);
        if (g_pn_result != 1)               err = "the resumed poll returns the readiness";
        else if (g_pn_revents != POLLIN)    err = "revents = POLLIN";
    }
    pn_finish(poller);
    TEST_ASSERT(err == NULL, err ? err : "stop");
}

// The preemption point (specs/poll.tla Point / IrqLatencyBounded; B-0 audit
// round 5 F1 + round-6 S1). A syscall runs IRQ-masked end to end, so a poll(-1)
// the busy Dev keeps awake would hold its CPU with interrupts masked for the
// producer's whole walking window -- the SAK included -- and any unprivileged
// program can be that producer. The first fix was a sleep (round 5's backoff,
// which bounded one thread but not one CPU: round-6 S1), the second a
// preemption point crossed on every re-loop. BOTH ARE GONE: ARCH 8.12 runs the
// whole syscall body interrupts-on, so the CPU is interruptible at every
// instruction of this loop rather than at one chosen spot in it, and the
// property is asserted on every syscall of every boot
// (ASSERT_IRQS_ENABLED in syscall_dispatch_body) rather than sampled here.
//
// What is left for this test is the half a kthread test could always see, and
// which the interrupt model does not supply: that a noise-driven poll keeps
// genuinely RE-LOOPING (g_busy_samples climbs) without returning, and that
// readiness still ends it.
void test_poll_noise_keeps_it_looping(void) {
    int poller = pn_start();
    const char *err = poller ? NULL : "poller setup";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(g_busy_samples >= 3);
        if (g_busy_samples < 3) err = "non-vacuous: the poller is circling on the noise";
    }
    if (!err) {
        // The baseline is taken here: one from before the poller started is past
        // 3 already. The producer goes quiet BUSY_WALK_NS after the first sample,
        // so a poll that no longer loops ends this wait short of three.
        u64 s0 = g_busy_samples;
        TEST_YIELD_UNTIL_SOFT(g_busy_samples - s0 >= 3);
        if (g_busy_samples - s0 < 3)
            err = "the noise-driven poll keeps re-looping (re-sampling)";
        else if (__atomic_load_n(&g_pn_result, __ATOMIC_ACQUIRE) != -999)
            err = "the point never ends the poll: poll(-1) returns only on readiness";
    }
    if (!err) {
        g_busy_ready = true;
        poll_waiter_list_wake(&g_busy_list);
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_pn_result, __ATOMIC_ACQUIRE) != -999);
        if (g_pn_result != 1)            err = "readiness still ends a noise-driven poll";
        else if (g_pn_revents != POLLIN) err = "revents = POLLIN";
    }
    pn_finish(poller);
    TEST_ASSERT(err == NULL, err ? err : "point");
}

// A continue of the job marks each of its threads (Thread.job_continued), and the mark ends
// the wait of a terminal's reader (poll_readable). Any other poll goes on: a 0 from one
// without a timeout would be the end of a wait that has no end.
static bool pn_mark_continued(int tid) {
    irq_state_t s = proc_threads_lock(g_pn_proc);
    struct Thread *t = g_pn_proc->threads;
    bool there = t && t->tid == tid;
    if (there) __atomic_store_n(&t->job_continued, true, __ATOMIC_RELEASE);
    proc_threads_unlock(g_pn_proc, s);
    return there;
}

void test_poll_a_continue_ends_no_plain_poll(void) {
    int poller = pn_start();
    const char *err = poller ? NULL : "poller setup";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(g_busy_samples >= 3);
        if (g_busy_samples < 3) err = "non-vacuous: the poller is circling on the noise";
    }
    if (!err && !pn_mark_continued(poller)) err = "the poller's thread is there to mark";
    if (!err) {
        u64 s0 = g_busy_samples;
        TEST_YIELD_UNTIL_SOFT(g_busy_samples - s0 >= 3);
        if (__atomic_load_n(&g_pn_result, __ATOMIC_ACQUIRE) != -999)
            err = "a continue ended a poll that has no timeout";
        else if (g_busy_samples - s0 < 3)
            err = "the marked poll goes on sampling";
    }
    if (!err) {
        g_busy_ready = true;
        poll_waiter_list_wake(&g_busy_list);
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_pn_result, __ATOMIC_ACQUIRE) != -999);
        if (g_pn_result != 1 || g_pn_revents != POLLIN) err = "readiness ends it";
    }
    pn_finish(poller);
    TEST_ASSERT(err == NULL, err ? err : "continue");
}

// A timed poll under the same noise returns 0 AT its deadline: the point does
// not sleep and does not end the poll, so the loop's own `now >= deadline_ns`
// break is what ends it -- not the point (which never returns 0) and not the
// producer going quiet. Timed from the first sample, as
// test_poll_timeout_survives_a_busy_list is.
#define POINT_TIMEOUT_MS 30

void test_poll_noise_keeps_the_deadline(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "test proc");
    hidx_t h = install_spoor(p, dev_simple_attach(&g_busy_dev, 0), RIGHT_READ);
    TEST_ASSERT(h >= 0, "busy fd installed");

    TEST_ASSERT(busy_timed_poll(p, h, POINT_TIMEOUT_MS, 3),
        "the poller returned and was reaped");

    TEST_EXPECT_EQ(g_cp_result, 0L, "timed out");
    // A quiet object is sampled twice too, at the start and at the deadline.
    TEST_ASSERT(g_busy_samples >= 3,
        "non-vacuous: the noise really drove the poller round its loop");
    TEST_ASSERT(g_busy_last_sample_ns - g_busy_first_sample_ns < BUSY_LATE_NS,
        "returned at its deadline, not when the producer went quiet");

    drop_test_proc(p);
}

// =============================================================================
// Regression + coverage (P5-poll audit close #538).
// =============================================================================

void test_poll_null_obj_spoor_pollnval(void) {
    // F4 regression: a KObj_Spoor handle with NULL obj must report POLLNVAL,
    // not "always-ready." Allocating a malformed handle exercises the
    // poll_scan_one NULL-Spoor branch.
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "test proc");

    hidx_t h = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, NULL);
    TEST_ASSERT(h >= 0, "NULL-obj spoor handle allocated");

    struct pollfd pfds[1] = {
        { .fd = h, .events = POLLIN | POLLOUT, .revents = 0 },
    };
    s64 ret = sys_poll_for_proc(p, pfds, 1, 0);
    TEST_EXPECT_EQ(ret, 1L, "POLLNVAL counts as ready");
    TEST_EXPECT_EQ((s64)pfds[0].revents, (s64)POLLNVAL,
        "NULL-obj KObj_Spoor → POLLNVAL (not always-ready)");

    drop_test_proc(p);
}

void test_poll_mixed_spoor_and_srv(void) {
    // Cross-kobj-kind coverage: poll one KObj_Spoor (a pipe read end) +
    // one KObj_Srv (corvus's listener) in a single call. Both unready
    // → returns 0 with no sleep; then make the listener ready via a
    // client connect → re-poll returns 1 with only the listener flagged.
    srv_registry_reset();

    struct Proc *corvus = make_marked_test_proc();
    TEST_ASSERT(corvus != NULL, "corvus proc");
    int svc_h = post_svc_byte(corvus, "corvus", 6);
    TEST_ASSERT(svc_h >= 0, "post \"corvus\"");

    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "pipe_create");
    hidx_t hrd = install_spoor(corvus, rd, RIGHT_READ);
    hidx_t hwr = install_spoor(corvus, wr, RIGHT_WRITE);
    TEST_ASSERT(hrd >= 0 && hwr >= 0, "pipe fds installed");
    (void)hwr;

    struct pollfd pfds[2] = {
        { .fd = hrd,   .events = POLLIN, .revents = 0 },
        { .fd = svc_h, .events = POLLIN, .revents = 0 },
    };
    s64 ret = sys_poll_for_proc(corvus, pfds, 2, 0);
    TEST_EXPECT_EQ(ret, 0L, "both unready → 0");
    TEST_EXPECT_EQ((s64)pfds[0].revents, 0L, "spoor not ready");
    TEST_EXPECT_EQ((s64)pfds[1].revents, 0L, "listener not ready");

    // Make the listener ready (client connects -> backlog non-empty).
    struct Proc *client = make_test_proc();
    TEST_ASSERT(client != NULL, "client proc");
    struct Spoor *cs = connect_byte(client, "corvus");
    TEST_ASSERT(cs != NULL, "client connects");
    int client_h = handle_alloc(client, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    TEST_ASSERT(client_h >= 0, "client conn endpoint installed");

    pfds[0].revents = 0;
    pfds[1].revents = 0;
    ret = sys_poll_for_proc(corvus, pfds, 2, 0);
    TEST_EXPECT_EQ(ret, 1L, "one ready → 1");
    TEST_EXPECT_EQ((s64)pfds[0].revents, 0L, "spoor still not ready");
    TEST_EXPECT_EQ((s64)pfds[1].revents, (s64)POLLIN,
        "listener POLLIN ready (backlog non-empty)");

    srv_registry_reset();
    drop_test_proc(client);
    drop_test_proc(corvus);
}

// The arrays of a call stand on its frame up to POLL_FEW_NFDS entries and in the
// heap above: the last of the one, the first of the other, and the longest call.
// Every entry must be scanned and answered, whichever holds it. All-POLLNVAL is the
// cheapest such setup.
#define LONG_PFDS_SIZE (POLL_MAX_NFDS * sizeof(struct pollfd))
static struct pollfd *long_pfds(void) {
    static void *slot;
    return test_fixture(&slot, LONG_PFDS_SIZE);
}
static u32 g_long_charged;

static void long_scan(u64 i) { if (i == 0) g_long_charged = capacity_pool_charged(); }

void test_poll_max_nfds(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "test proc");

    static const u32 lengths[3] = { POLL_FEW_NFDS, POLL_FEW_NFDS + 1, POLL_MAX_NFDS };
    for (u32 k = 0; k < 3; k++) {
        for (u32 i = 0; i < lengths[k]; i++)
            long_pfds()[i] = (struct pollfd){ .fd = (s32)i, .events = POLLIN, .revents = 0 };
        TEST_EXPECT_EQ(sys_poll_for_proc(p, long_pfds(), lengths[k], 0), (s64)lengths[k],
                       "every entry of a call of this length is counted");
        u32 answered = 0;
        for (u32 i = 0; i < lengths[k]; i++) answered += long_pfds()[i].revents == POLLNVAL;
        TEST_EXPECT_EQ(answered, lengths[k], "and every one of them reads POLLNVAL");
    }

    drop_test_proc(p);
}

// What a call keeps past its frame is the user pool's (K-F1): it can sleep for ever,
// and thousands of such calls would else hold memory that nobody answers for.
void test_poll_long_call_is_paid_for(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "test proc");
    (void)image_cache_evict_idle_for_test();
    const u32 pool0 = capacity_pool_charged();
    for (u32 i = 0; i < POLL_MAX_NFDS; i++)
        long_pfds()[i] = (struct pollfd){ .fd = -1, .events = POLLIN, .revents = 0 };

    static const u32 lengths[3] = { POLL_FEW_NFDS, POLL_FEW_NFDS + 1, POLL_MAX_NFDS };
    u32 held[3];
    s64 r[3];
    g_poll_scan_hook = long_scan;
    for (u32 k = 0; k < 3; k++) {
        r[k]    = sys_poll_for_proc(p, long_pfds(), lengths[k], 0);
        held[k] = g_long_charged - pool0;
    }
    g_poll_scan_hook = NULL;
    const u32 back = capacity_pool_charged();

    // One page short of the longest call's.
    const u32 room = capacity_pool_pages() - pool0 - (held[2] - 1u);
    capacity_pool_park_for_test(room);
    const u32 parked   = capacity_pool_charged();
    s64       refused  = sys_poll_for_proc(p, long_pfds(), POLL_MAX_NFDS, 0);
    const u32 after    = capacity_pool_charged();
    s64       few      = sys_poll_for_proc(p, long_pfds(), POLL_FEW_NFDS, 0);
    p->principal_id    = PRINCIPAL_SYSTEM;
    s64       tcb      = sys_poll_for_proc(p, long_pfds(), POLL_MAX_NFDS, 0);
    capacity_pool_unpark_for_test(room);
    drop_test_proc(p);

    for (u32 k = 0; k < 3; k++) TEST_EXPECT_EQ(r[k], (s64)lengths[k], "the call is served");
    TEST_EXPECT_EQ(held[0], 0u, "a short call stands on its frame");
    TEST_EXPECT_EQ(held[1], 2u, "one entry more is two pages: its own, and one that names it");
    TEST_ASSERT(held[2] >= 20u && held[2] <= 24u, "the longest call holds its 88 KiB in the pool");
    TEST_EXPECT_EQ(back, pool0, "and gives them back");
    TEST_EXPECT_EQ(refused, -(s64)T_E_NOMEM, "without room it is refused");
    TEST_EXPECT_EQ(after, parked, "holding nothing");
    TEST_EXPECT_EQ(few, (s64)POLL_FEW_NFDS, "a short one needs none");
    TEST_EXPECT_EQ(tcb, (s64)POLL_MAX_NFDS, "and the TCB is not refused");
}

// And they are counted on the Proc, each call's by its smallest sufficient budget: the
// slots by themselves, and with the copies that a native and a Linux call make first.
enum { PB_SLOTS, PB_POLL, PB_NOTE, PB_PPOLL, PB_PSELECT, PB_CALLS };
static struct { struct Proc *p; u64 va; u32 least[PB_CALLS], left, sound; s64 last[PB_CALLS], bad; bool in; } g_pb;

static s64 pb_call(u32 k) {
    const u64 u = g_pb.va, ts = u + 2u * PAGE_SIZE;
    struct exception_context x;
    for (int i = 0; i < 31; i++) x.regs[i] = 0;
    switch (k) {
    case PB_SLOTS:
        return sys_poll_for_proc(g_pb.p, long_pfds(), POLL_MAX_NFDS, 0);
    case PB_POLL:
        x.regs[8] = SYS_POLL;      x.regs[0] = u; x.regs[1] = POLL_MAX_NFDS;
        break;
    case PB_NOTE:
        x.regs[8] = SYS_NOTE_WAIT; x.regs[0] = NOTE_WAIT_POLL; x.regs[2] = u; x.regs[4] = POLL_MAX_NFDS;
        break;
    case PB_PPOLL:
        x.regs[8] = VIV_LINUX_PPOLL;    x.regs[0] = u; x.regs[1] = POLL_MAX_NFDS; x.regs[2] = ts;
        break;
    default:
        x.regs[8] = VIV_LINUX_PSELECT6; x.regs[0] = POLL_MAX_NFDS; x.regs[4] = ts;
        break;
    }
    g_pb.p->phenotype = k >= PB_PPOLL ? PHENO_LINUX : PHENO_NATIVE;
    TEST_SYSCALL_DISPATCH(&x);
    g_pb.p->phenotype = PHENO_NATIVE;
    return (s64)x.regs[0];
}

static long pb_legs(void *arg) {
    (void)arg;
    struct Proc *p = g_pb.p;
    const u64 none[2] = { 0, 0 };
    g_pb.in = uaccess_copy_out(g_pb.va, long_pfds(), LONG_PFDS_SIZE) == 0 &&
              uaccess_copy_out(g_pb.va + 2u * PAGE_SIZE, none, sizeof(none)) == 0;
    const u32 whole = p->page_budget;
    for (u32 k = 0; k < PB_CALLS; k++)
        for (u32 b = 1; b <= 40u; b++) {
            p->page_budget = b;
            s64 r = g_pb.last[k] = pb_call(k);
            g_pb.left  += p->call_pages;
            g_pb.sound += r == -(s64)T_E_NOMEM;
            if (r != -(s64)T_E_NOMEM) { g_pb.least[k] = b; break; }
        }
    p->page_budget = whole;
    const u64 there = g_pb.va;
    g_pb.va   += 1ull << 30;                 // an array that cannot be read
    g_pb.bad   = pb_call(PB_POLL);
    g_pb.left += p->call_pages;
    g_pb.va    = there;
    return 0;
}

void test_poll_arrays_are_counted_on_the_proc(void) {
    for (size_t i = 0; i < sizeof(g_pb); i++) ((u8 *)&g_pb)[i] = 0;
    struct Proc *p = g_pb.p = test_caught_proc(/*linux_pheno=*/false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    // A number that is not open: every poll reports it. Linux's passes over a negative
    // one, and a call of nothing else takes no slots.
    for (u32 i = 0; i < POLL_MAX_NFDS; i++)
        long_pfds()[i] = (struct pollfd){ .fd = 1000, .events = POLLIN, .revents = 0 };
    g_pb.va = test_user_pages(p, 3u * PAGE_SIZE);
    // A select asks for the numbers its table reaches: 1024 of them here.
    hidx_t rd = -1, wr = -1;
    bool reach = sys_pipe_for_proc(p, &rd, &wr) == 0 && handle_dup_to_checked(p, rd, 1023, false) == 1023;
    struct test_caught_leg leg = test_caught_run(g_pb.va && reach ? p : NULL, pb_legs, NULL, NULL, NULL, false);
    test_caught_proc_free(p, &leg);

    TEST_ASSERT(reach && leg.joined && g_pb.in, "a thread of the Proc's own, and the arrays in its memory");
    for (u32 k = 0; k < PB_CALLS; k++)
        TEST_EXPECT_EQ(g_pb.last[k], k < PB_PSELECT ? (s64)POLL_MAX_NFDS : 0ll,
                       "each call is served once the budget holds its arrays");
    TEST_ASSERT(g_pb.least[PB_SLOTS] >= 20u && g_pb.least[PB_SLOTS] <= 24u, "the slots' pages");
    _Static_assert(POLL_MAX_NFDS * sizeof(struct pollfd) == 2u * PAGE_SIZE &&
                   POLL_MAX_NFDS * sizeof(void *) == 2u * PAGE_SIZE &&
                   POLL_MAX_NFDS * sizeof(s32) == PAGE_SIZE, "2, 2 and 1 page");
    TEST_EXPECT_EQ(g_pb.least[PB_POLL], g_pb.least[PB_SLOTS] + 2u, "and the entries' for a poll");
    TEST_EXPECT_EQ(g_pb.least[PB_NOTE], g_pb.least[PB_SLOTS] + 2u, "for a wait for notes with one");
    TEST_EXPECT_EQ(g_pb.least[PB_PPOLL], g_pb.least[PB_SLOTS] + 5u,
                   "for Linux's, and three more: the readiness files and the caller's numbers");
    TEST_EXPECT_EQ(g_pb.least[PB_PSELECT], 2u, "a select of empty sets has room for its entries");
    TEST_EXPECT_EQ(g_pb.sound + PB_CALLS, g_pb.least[0] + g_pb.least[1] + g_pb.least[2] +
                                          g_pb.least[3] + g_pb.least[4], "and is refused below that");
    TEST_EXPECT_EQ(g_pb.bad, -1ll, "an array that cannot be read");
    TEST_EXPECT_EQ(g_pb.left, 0u, "served or refused, a call leaves nothing counted");
}

// A call longer than its frame holds sleeps on every one of its entries, is woken by
// the last, and leaves no hook and no reference behind.
#define LONG_POLL_PIPES (POLL_FEW_NFDS + 36)

static void consumer_poll_long_entry(void *arg) {
    (void)arg;
    s64 r = sys_poll_for_proc(g_pollee_proc, long_pfds(), LONG_POLL_PIPES, -1);
    __atomic_store_n(&g_poll_result, r, __ATOMIC_RELEASE);
}

void test_poll_long_call_sleeps_and_wakes(void) {
    static struct Spoor *ends[LONG_POLL_PIPES], *writers[LONG_POLL_PIPES];
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "test proc");
    u32 made = 0;
    for (; made < LONG_POLL_PIPES; made++) {
        if (pipe_create(&ends[made], &writers[made]) != 0) break;
        hidx_t h = install_spoor(p, ends[made], RIGHT_READ);
        (void)install_spoor(p, writers[made], RIGHT_WRITE);
        long_pfds()[made] = (struct pollfd){ .fd = h, .events = POLLIN, .revents = 0 };
    }
    if (made < LONG_POLL_PIPES) { drop_test_proc(p); TEST_ASSERT(false, "pipes"); }

    g_pollee_proc = p;
    g_poll_result = -999;
    TEST_ASSERT(test_dying_start(&g_poll_slot, consumer_poll_long_entry, NULL,
                                 /*dead_now=*/false), "start the poller");
    TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));
    TEST_ASSERT(test_dying_parked(&g_poll_slot), "asleep on all of them");
    u32 held = 0;
    for (u32 i = 0; i < LONG_POLL_PIPES; i++)
        held += __atomic_load_n(&ends[i]->ref, __ATOMIC_ACQUIRE) == 2;
    TEST_EXPECT_EQ(held, (u32)LONG_POLL_PIPES, "holding a reference to each");

    static const u8 payload = 0x5A;
    struct Spoor *last = writers[LONG_POLL_PIPES - 1];
    TEST_EXPECT_EQ(last->dev->write(last, &payload, 1, 0), 1L, "a byte into the last pipe");
    TEST_YIELD_UNTIL(__atomic_load_n(&g_poll_result, __ATOMIC_ACQUIRE) != -999);
    TEST_EXPECT_EQ(g_poll_result, 1L, "one entry is ready");
    TEST_ASSERT(poll_reap(), "the poller returned and was reaped");
    TEST_EXPECT_EQ((s64)long_pfds()[LONG_POLL_PIPES - 1].revents, (s64)POLLIN, "the last one");
    u32 quiet = 0, freed = 0;
    for (u32 i = 0; i < LONG_POLL_PIPES; i++) {
        quiet += long_pfds()[i].revents == 0;
        freed += __atomic_load_n(&ends[i]->ref, __ATOMIC_ACQUIRE) == 1;
    }
    TEST_EXPECT_EQ(quiet, (u32)LONG_POLL_PIPES - 1, "and no other");
    TEST_EXPECT_EQ(freed, (u32)LONG_POLL_PIPES, "every reference was given back");

    // A hook left on a list would be walked here, in memory that is gone.
    for (u32 i = 0; i < LONG_POLL_PIPES; i++)
        TEST_EXPECT_EQ(writers[i]->dev->write(writers[i], &payload, 1, 0), 1L, "each list is walked again");

    drop_test_proc(p);
}

// NP-5: entries the caller resolved itself (sys_poll_for_proc_spoors' pre[]).
// The vivarium polls a socket's readiness Spoor, held OUTSIDE the guest's fd
// table, while kfds[i].fd keeps naming the guest's own socket -- so a pre entry
// is polled through its Spoor and never looked up by number. Here the numbers
// name nothing in the table: a pre entry that fell back to the lookup would read
// POLLNVAL, exactly as the unresolved entry beside it must.
static struct Spoor *g_pre_spoor;

static void consumer_poll_pre_forever_entry(void *arg) {
    (void)arg;
    struct pollfd pfds[1] = {
        { .fd = 40, .events = POLLIN, .revents = 0 },
    };
    struct Spoor *pre[1] = { g_pre_spoor };
    s64 r = sys_poll_for_proc_spoors(g_pollee_proc, pfds, 1, -1, pre);
    g_poll_revents = pfds[0].revents;
    __atomic_store_n(&g_poll_result, r, __ATOMIC_RELEASE);
}

void test_poll_pre_resolved_spoor(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "test proc");
    struct Handle h;
    TEST_ASSERT(handle_get(p, 40, &h) < 0 && handle_get(p, 41, &h) < 0,
                "control: fds 40 and 41 name nothing in the table");

    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "pipe_create");
    int ref0 = __atomic_load_n(&rd->ref, __ATOMIC_ACQUIRE);

    struct pollfd pfds[2] = {
        { .fd = 40, .events = POLLIN, .revents = 0 },
        { .fd = 41, .events = POLLIN, .revents = 0 },
    };
    struct Spoor *pre[2] = { rd, NULL };
    s64 r0 = sys_poll_for_proc_spoors(p, pfds, 2, 0, pre);
    TEST_EXPECT_EQ(r0, 1L, "empty pipe: only the unresolved entry counts");
    TEST_EXPECT_EQ((s64)pfds[0].revents, 0L, "the pre entry is polled, not looked up");
    TEST_EXPECT_EQ((s64)pfds[1].revents, (s64)POLLNVAL, "the unresolved entry is looked up");

    static const u8 payload = 0x5A;
    TEST_EXPECT_EQ(wr->dev->write(wr, &payload, 1, 0), 1L, "write a byte");
    pfds[0].revents = pfds[1].revents = 0;
    s64 r1 = sys_poll_for_proc_spoors(p, pfds, 2, 0, pre);
    TEST_EXPECT_EQ(r1, 2L, "a byte in the pipe: both entries count");
    TEST_EXPECT_EQ((s64)pfds[0].revents, (s64)POLLIN, "the pre entry reads its Spoor's POLLIN");
    TEST_EXPECT_EQ((s64)pfds[1].revents, (s64)POLLNVAL, "...beside the lookup's POLLNVAL");
    TEST_ASSERT(pfds[0].fd == 40 && pfds[1].fd == 41, "the caller's numbers are untouched");
    TEST_EXPECT_EQ(__atomic_load_n(&rd->ref, __ATOMIC_ACQUIRE), ref0,
                   "every snapshot of the pre Spoor was released");

    // Blocking: the pre entry's snapshot is RETAINED across the sleep (its waiter
    // hangs off the Spoor) and released after the wake.
    struct Spoor *rd2 = NULL, *wr2 = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd2, &wr2), 0, "pipe_create (blocking leg)");
    int ref2 = __atomic_load_n(&rd2->ref, __ATOMIC_ACQUIRE);
    g_pollee_proc  = p;
    g_pre_spoor    = rd2;
    g_poll_result  = -999;
    g_poll_revents = 0;
    TEST_ASSERT(test_dying_start(&g_poll_slot, consumer_poll_pre_forever_entry, NULL,
                                 /*dead_now=*/false), "start the poller");
    TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));
    TEST_ASSERT(test_dying_parked(&g_poll_slot), "consumer SLEEPING on the pre Spoor");
    int ref_asleep = __atomic_load_n(&rd2->ref, __ATOMIC_ACQUIRE);

    static const u8 payload2 = 0xA5;
    TEST_EXPECT_EQ(wr2->dev->write(wr2, &payload2, 1, 0), 1L, "wake it with a byte");
    TEST_YIELD_UNTIL(__atomic_load_n(&g_poll_result, __ATOMIC_ACQUIRE) != -999);
    TEST_EXPECT_EQ(g_poll_result, 1L, "the woken poll returns 1");
    TEST_EXPECT_EQ((s64)g_poll_revents, (s64)POLLIN, "...with POLLIN");
    TEST_ASSERT(poll_reap(), "the poller returned and was reaped");
    TEST_EXPECT_EQ(ref_asleep, ref2 + 1, "the sleeping poll HELD one reference");
    TEST_EXPECT_EQ(__atomic_load_n(&rd2->ref, __ATOMIC_ACQUIRE), ref2,
                   "...and released it after the wake");

    spoor_clunk(rd);  spoor_clunk(wr);
    spoor_clunk(rd2); spoor_clunk(wr2);
    drop_test_proc(p);
}

// V-5c-2: the zero-fd sleep. `select(0, NULL, NULL, NULL, &tv)` is the classic
// portable sleep and `poll(NULL, 0, ms)` is its twin; both route here, because
// sys_poll_for_proc rejects nfds == 0 and that rejection is a native ABI worth
// leaving alone.
//
// THIS TEST MEASURES THE CLOCK ON PURPOSE. The in-guest leg (viv-pheno-probe
// L97) can only assert that the call returns 0, which a kernel that never
// waited at all would also satisfy -- the phenotype has no clock_gettime row,
// so the guest cannot tell the difference. Here timer_now_ns() is reachable, so
// this is the half that proves the sleep is a sleep.
void test_poll_sleep_for_waits(void) {
    // A zero timeout is a no-op, not a trip through the scheduler. The quickest
    // of eight: one that parks does so every time, and a CPU that stands still
    // for a moment lengthens only the call it falls in.
    u64 t0, zero_elapsed = ~0ull;
    for (int i = 0; i < 8; i++) {
        t0 = timer_now_ns();
        TEST_EXPECT_EQ(sys_poll_sleep_for(0), (s64)0, "a zero sleep returns 0");
        u64 took = timer_now_ns() - t0;
        if (took < zero_elapsed) zero_elapsed = took;
    }
    TEST_ASSERT(zero_elapsed < 5000000ull,
                "and returns promptly -- it must not park for a zero timeout");

    // A real timeout must actually consume wall time. The floor is deliberately
    // under the request (the deadline is a floor, and the tick granularity plus
    // scheduling can land slightly either side of an exact 40 ms), but it is far
    // enough above zero that a no-op implementation cannot pass.
    t0 = timer_now_ns();
    TEST_EXPECT_EQ(sys_poll_sleep_for(40), (s64)0, "a 40ms sleep returns 0");
    u64 elapsed = timer_now_ns() - t0;
    TEST_ASSERT(elapsed >= 20000000ull,
                "and actually waited -- a no-op return would land near zero");

    // Nothing signals the private Rendez, so the wait ends on its deadline
    // rather than on a wake. A sleep that returned early every time would fail
    // the floor above; one that never returned would hang the suite here.
    TEST_EXPECT_EQ(sys_poll_sleep_for(10), (s64)0, "a short sleep also returns 0");
}

// =============================================================================
// signal(7)'s list (ARCH 8.8.3). ppoll and pselect6 are listed calls: a caught
// note ends the park, every pass that finds nothing ready asks for it -- after
// the readiness and before the deadline, Linux's do_poll order -- and the
// timeout-only sleep behind musl's pause() answers it too. A native caller's
// waits ride the note out.
// =============================================================================

static struct Spoor *g_cpq_wr;
static hidx_t        g_cpq_fd;
static s32           g_cpq_timeout;

static long cpq_poll(void *arg) {
    (void)arg;
    struct pollfd pfds[1] = {
        { .fd = g_cpq_fd, .events = POLLIN, .revents = 0 },
    };
    return (long)sys_poll_for_proc(current_thread()->proc, pfds, 1, g_cpq_timeout);
}

static void cpq_feed(void *arg) {
    (void)arg;
    static const u8 byte = 0x5c;
    (void)g_cpq_wr->dev->write(g_cpq_wr, &byte, 1L, 0);
}

// One leg: a fresh Proc polling the read end of a fresh pipe whose two ends it
// holds, primed with a byte or not.
static struct test_caught_leg cpq_leg(bool linux_pheno, bool primed, s32 timeout,
                                      bool pre_post) {
    struct Proc  *p  = test_caught_proc(linux_pheno);
    struct Spoor *rd = NULL, *wr = NULL;
    bool ok = p != NULL && pipe_create(&rd, &wr) == 0;
    hidx_t hrd = ok ? install_spoor(p, rd, RIGHT_READ)  : (hidx_t)-1;
    hidx_t hwr = ok ? install_spoor(p, wr, RIGHT_WRITE) : (hidx_t)-1;
    ok = ok && hrd >= 0 && hwr >= 0;
    g_cpq_fd = hrd;  g_cpq_wr = wr;  g_cpq_timeout = timeout;
    if (ok && primed) cpq_feed(NULL);
    struct test_caught_leg leg = test_caught_run(ok ? p : NULL, cpq_poll, NULL,
                                                 cpq_feed, NULL, pre_post);
    test_caught_proc_free(p, &leg);
    return leg;
}

void test_poll_caught_note_ends_park(void) {
    struct test_caught_leg leg = cpq_leg(true, false, -1, false);
    struct test_caught_leg ctl = cpq_leg(false, false, -1, false);

    TEST_ASSERT(leg.parked && leg.posted && leg.joined,
        "the Linux poller parked, the note posted, the poll returned");
    TEST_ASSERT(leg.on_post, "a caught note ends a Linux poll's park (ARCH 8.8.3)");
    TEST_EXPECT_EQ(leg.rc, -(long)T_E_INTR, "EINTR, not the fd the release readied");
    TEST_ASSERT(ctl.parked && ctl.posted && ctl.joined,
        "control: the native poller parked, the note posted, the poll returned");
    TEST_ASSERT(ctl.rode_out, "control: woken with the note pending, the native poller parked again");
    TEST_EXPECT_EQ(ctl.rc, 1L, "control: the native poll ends on the readied fd");
}

// The order, with the note already pending as the call starts.
void test_poll_caught_note_after_readiness_before_deadline(void) {
    struct test_caught_leg rdy  = cpq_leg(true, true,  -1, true);
    struct test_caught_leg none  = cpq_leg(true, false, -1, true);
    struct test_caught_leg zero  = cpq_leg(true, false,  0, true);

    TEST_ASSERT(rdy.posted && rdy.on_post && rdy.joined,
        "ready: the poll returned with no release");
    TEST_EXPECT_EQ(rdy.rc, 1L, "readiness the pass found wins over a pending note");
    TEST_ASSERT(none.posted && none.on_post && none.joined,
        "nothing ready: the poll returned with no release, never parked");
    TEST_EXPECT_EQ(none.rc, -(long)T_E_INTR, "EINTR from the first pass");
    TEST_ASSERT(zero.posted && zero.on_post && zero.joined,
        "zero timeout: the poll returned");
    TEST_EXPECT_EQ(zero.rc, -(long)T_E_INTR,
        "EINTR, not 0: Linux's do_poll asks for the signal before the timeout");
}

// The noise twin of poll.death_ends_a_noise_driven_poll: the busy Dev re-flags
// the hook in every pass, so tsleep's own caught arm, behind its cond test, is
// never reached while the walking lasts. The loop's own check must end the
// poll well before the producer goes quiet.
static struct Proc  *g_pcn_proc;
static hidx_t        g_pcn_fd;
static volatile s64  g_pcn_result;
static volatile u64  g_pcn_return_ns;
static volatile bool g_pcn_exited;

static void pcn_poll_entry(void) {
    struct Thread *t = current_thread();
    t->note_interruptible = true;       // ppoll: on signal(7)'s list
    struct pollfd pfds[1] = {
        { .fd = g_pcn_fd, .events = POLLIN, .revents = 0 },
    };
    s64 r = sys_poll_for_proc(g_pcn_proc, pfds, 1, -1);
    t->note_interruptible = false;
    g_pcn_return_ns = timer_now_ns();
    __atomic_store_n(&g_pcn_result, r, __ATOMIC_RELEASE);
    test_thread_park_terminal(&g_pcn_exited);
}

void test_poll_caught_note_ends_a_noise_driven_poll(void) {
    busy_reset();
    g_pcn_result = -999; g_pcn_return_ns = 0; g_pcn_exited = false;
    g_pcn_proc = test_caught_proc(true);
    g_pcn_fd   = g_pcn_proc ? install_spoor(g_pcn_proc, dev_simple_attach(&g_busy_dev, 0),
                                            RIGHT_READ)
                            : (hidx_t)-1;
    struct Thread *poller = g_pcn_fd >= 0 ? thread_create(g_pcn_proc, pcn_poll_entry) : NULL;
    const char *err = poller ? NULL : "poller setup";
    if (poller) ready(poller);
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(g_busy_samples >= 3);
        if (g_busy_samples < 3) err = "non-vacuous: the poller is circling on the noise";
    }
    u64 posted = 0;
    if (!err) {
        posted = timer_now_ns();
        if (!test_caught_post(g_pcn_proc)) err = "the interrupt posted and armed the latch";
    }
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_pcn_result, __ATOMIC_ACQUIRE) != -999);
        s64 r = __atomic_load_n(&g_pcn_result, __ATOMIC_ACQUIRE);
        if (r == -999)                                err = "a caught note ends a noise-driven poll";
        else if (r != -(s64)T_E_INTR)                 err = "the poll returned EINTR";
        else if (g_pcn_return_ns - posted >= BUSY_LATE_NS)
            err = "the loop's own check ended it, not the producer going quiet";
        else if (!poll_waiter_list_empty(&g_busy_list)) err = "no hook left behind";
    }
    // End a poll the note did not: report POLLIN, walk the list, then reap.
    bool reaped = poller == NULL;
    if (poller) {
        g_busy_ready = true;
        poll_waiter_list_wake(&g_busy_list);
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_pcn_result, __ATOMIC_ACQUIRE) != -999);
        if (__atomic_load_n(&g_pcn_result, __ATOMIC_ACQUIRE) != -999) {
            test_thread_join_last(g_pcn_proc, &g_pcn_exited);
            reaped = test_proc_threads_freed(g_pcn_proc);
        }
    }
    if (reaped) test_caught_proc_free(g_pcn_proc, NULL);
    g_pcn_proc = NULL;
    busy_reset();
    TEST_ASSERT(reaped, "the poller returned and was reaped");
    TEST_ASSERT(err == NULL, err ? err : "caught note");
}

static s32 g_cps_timeout;

static long cps_sleep(void *arg) {
    (void)arg;
    return (long)sys_poll_sleep_for(g_cps_timeout);
}

// pause() on aarch64 is ppoll(NULL, 0, NULL, NULL): the timeout-only sleep,
// which only death ended before. A bounded sleep stands in for it first, so a
// kernel without the opt-in ends that leg at its timeout rather than never. The
// last leg is pause() itself: with no deadline tsleep takes sleep_common's
// caught arm, not tsleep_common's, and a kernel without the opt-in leaves it
// asleep for good (the fixture keeps its Proc).
void test_poll_caught_note_ends_pause(void) {
    g_cps_timeout = 300;
    struct Proc *lin = test_caught_proc(true);
    struct test_caught_leg leg = test_caught_run(lin, cps_sleep, NULL, NULL, NULL, false);
    test_caught_proc_free(lin, &leg);
    struct Proc *nat = test_caught_proc(false);
    struct test_caught_leg ctl = test_caught_run(nat, cps_sleep, NULL, NULL, NULL, false);
    test_caught_proc_free(nat, &ctl);
    g_cps_timeout = 0;
    struct Proc *now = test_caught_proc(true);
    struct test_caught_leg zero = test_caught_run(now, cps_sleep, NULL, NULL, NULL, true);
    test_caught_proc_free(now, &zero);
    g_cps_timeout = -1;
    struct Proc *inf = test_caught_proc(true);
    struct test_caught_leg forever = test_caught_run(inf, cps_sleep, NULL, NULL, NULL, false);
    test_caught_proc_free(inf, &forever);

    TEST_ASSERT(lin != NULL && nat != NULL && now != NULL && inf != NULL, "the Procs");
    TEST_ASSERT(leg.parked && leg.posted && leg.joined,
        "the Linux sleeper parked, the note posted, the sleep returned");
    TEST_ASSERT(leg.on_post, "a caught note ends the timeout-only sleep: pause() returns");
    TEST_EXPECT_EQ(leg.rc, -(long)T_E_INTR, "EINTR, not the timeout's 0");
    TEST_ASSERT(ctl.parked && ctl.posted && ctl.joined,
        "control: the native sleeper parked, the note posted, the sleep returned");
    TEST_ASSERT(ctl.rode_out, "control: woken with the note pending, the native sleeper slept again");
    TEST_EXPECT_EQ(ctl.rc, 0L, "control: the native sleep ends on its timeout");
    TEST_ASSERT(zero.posted && zero.on_post && zero.joined, "zero timeout: returned at once");
    TEST_EXPECT_EQ(zero.rc, -(long)T_E_INTR,
        "a zero timeout with a note pending is EINTR, as Linux's do_poll answers");
    TEST_ASSERT(forever.parked && forever.posted,
        "no timeout: the Linux sleeper parked, the note posted");
    TEST_ASSERT(forever.on_post && forever.joined,
        "a caught note ends pause() itself, which has no deadline to end it");
    TEST_EXPECT_EQ(forever.rc, -(long)T_E_INTR, "no timeout: EINTR");
}

// =============================================================================
// The walk in batches (vote 12; specs/poll_walk.tla). Hooks on a private list,
// each with its own Rendez nobody sleeps on, so a reach is only its flag.
// =============================================================================

#define TPW_N (3u * POLL_WAKE_BATCH + 5u)
static struct poll_waiter_list g_tpw_list;
static struct Rendez           g_tpw_r[TPW_N + 1];
// TPW_N hooks and a spare, [TPW_N], that is never listed at setup.
static struct poll_waiter *fx_tpw(void) {
    static void *slot;
    return test_fixture(&slot, (TPW_N + 1) * sizeof(struct poll_waiter));
}
static u32  g_tpw_batches;
static u32  g_tpw_hooks_seen;
static bool g_tpw_ok;

static void tpw_setup(u32 n) {
    poll_waiter_list_init(&g_tpw_list);
    for (u32 i = 0; i <= TPW_N; i++) {
        rendez_init(&g_tpw_r[i]);
        poll_waiter_init(&fx_tpw()[i], &g_tpw_r[i]);
    }
    for (u32 i = 0; i < n; i++) poll_waiter_list_register(&g_tpw_list, &fx_tpw()[i]);
    g_tpw_batches = 0;
    g_tpw_hooks_seen = 0;
    g_tpw_ok = true;
}

static void tpw_teardown(void) {
    g_poll_wake_batch_hook = NULL;
    for (u32 i = 0; i <= TPW_N; i++) poll_waiter_list_unregister(&fx_tpw()[i]);
}

static void tpw_count_batch(struct poll_waiter_list *l) {
    g_tpw_batches++;
    g_tpw_hooks_seen = poll_waiter_list_count_for_test(l);
    if (l != &g_tpw_list || poll_waiter_list_empty(l)) g_tpw_ok = false;
}

void test_poll_wake_reaches_every_hook_in_batches(void) {
    tpw_setup(TPW_N);
    g_poll_wake_batch_hook = tpw_count_batch;
    poll_waiter_list_wake(&g_tpw_list);
    g_poll_wake_batch_hook = NULL;

    u32 reached = 0;
    for (u32 i = 0; i < TPW_N; i++) reached += fx_tpw()[i].ready ? 1u : 0u;
    TEST_EXPECT_EQ(reached, TPW_N, "the walk reached every listed hook");
    TEST_EXPECT_EQ(g_tpw_batches, (TPW_N - 1u) / POLL_WAKE_BATCH,
        "it dropped the lock between every two batches of POLL_WAKE_BATCH");
    TEST_EXPECT_EQ(g_tpw_hooks_seen, TPW_N,
        "between batches every hook stays listed and the bookmark is not counted");
    TEST_ASSERT(g_tpw_ok, "between batches the list is the walked one and reads non-empty");
    TEST_EXPECT_EQ(poll_waiter_list_count_for_test(&g_tpw_list), TPW_N,
        "the bookmark left with the walk");
    tpw_teardown();
}

// Hooks are pushed at the head, so the first batch reaches fx_tpw()[n-1] down to
// fx_tpw()[n-POLL_WAKE_BATCH] and fx_tpw()[0] comes last.
#define TPW_M (2u * POLL_WAKE_BATCH + 3u)

static void tpw_churn_once(struct poll_waiter_list *l) {
    if (g_tpw_batches++ != 0) return;
    // A hook the walk owes leaves before it is reached: it is owed nothing.
    poll_waiter_list_unregister(&fx_tpw()[0]);
    // A hook registered after the walk began sampled for itself.
    poll_waiter_list_register(l, &fx_tpw()[TPW_N]);
    // A reached hook comes back (a re-arm): a new registration, owed nothing.
    poll_waiter_list_unregister(&fx_tpw()[TPW_M - 1]);
    fx_tpw()[TPW_M - 1].ready = false;
    poll_waiter_list_register(l, &fx_tpw()[TPW_M - 1]);
}

void test_poll_wake_batches_owe_only_older_hooks(void) {
    tpw_setup(TPW_M);
    g_poll_wake_batch_hook = tpw_churn_once;
    poll_waiter_list_wake(&g_tpw_list);
    g_poll_wake_batch_hook = NULL;

    TEST_EXPECT_EQ(g_tpw_batches, 2u, "the walk took three batches");
    TEST_ASSERT(!fx_tpw()[0].ready, "a hook that left before its reach was not reached");
    TEST_ASSERT(!fx_tpw()[TPW_N].ready, "a hook registered mid-walk was not reached (NoStray)");
    TEST_ASSERT(!fx_tpw()[TPW_M - 1].ready, "a re-registered hook was not reached twice");
    u32 reached = 0;
    for (u32 i = 1; i < TPW_M - 1; i++) reached += fx_tpw()[i].ready ? 1u : 0u;
    TEST_EXPECT_EQ(reached, TPW_M - 2u, "every other hook it owed was reached (Covered)");
    tpw_teardown();
}

static u32 g_tpw_depth;

static void tpw_nested_walk(struct poll_waiter_list *l) {
    if (g_tpw_depth != 0) return;
    if (g_tpw_batches++ != 0) return;
    for (u32 i = 0; i < TPW_M; i++) fx_tpw()[i].ready = false;
    g_tpw_depth = 1;
    poll_waiter_list_wake(l);       // steps over the outer walk's bookmark
    g_tpw_depth = 0;
    u32 reached = 0;
    for (u32 i = 0; i < TPW_M; i++) reached += fx_tpw()[i].ready ? 1u : 0u;
    if (reached != TPW_M) g_tpw_ok = false;
}

void test_poll_wake_steps_over_another_walks_bookmark(void) {
    tpw_setup(TPW_M);
    g_tpw_depth = 0;
    g_poll_wake_batch_hook = tpw_nested_walk;
    poll_waiter_list_wake(&g_tpw_list);
    g_poll_wake_batch_hook = NULL;

    TEST_ASSERT(g_tpw_batches >= 1u, "the outer walk parked at least once");
    TEST_ASSERT(g_tpw_ok, "a walk begun while another was parked reached every hook");
    TEST_EXPECT_EQ(poll_waiter_list_count_for_test(&g_tpw_list), TPW_M,
        "both bookmarks left with their walks");
    tpw_teardown();
}

static void tpw_drain_all(struct poll_waiter_list *l) {
    if (g_tpw_batches++ != 0) return;
    for (u32 i = 0; i < TPW_M; i++) poll_waiter_list_unregister(&fx_tpw()[i]);
    // Only the walk's own bookmark is left.
    if (!poll_waiter_list_empty(l)) g_tpw_ok = false;
    if (poll_waiter_list_count_for_test(l) != 0) g_tpw_ok = false;
}

void test_poll_wake_bookmark_alone_reads_empty(void) {
    tpw_setup(TPW_M);
    g_poll_wake_batch_hook = tpw_drain_all;
    poll_waiter_list_wake(&g_tpw_list);
    g_poll_wake_batch_hook = NULL;

    TEST_EXPECT_EQ(g_tpw_batches, 1u, "the walk parked once, then found the list drained");
    TEST_ASSERT(g_tpw_ok, "a list holding only a bookmark reads empty");
    TEST_ASSERT(poll_waiter_list_empty(&g_tpw_list), "and the bookmark left with the walk");
    tpw_teardown();
}

// One hook per list per call: the same fd twice parks with one hook on the
// ring's list, and both entries report the readiness.
static void consumer_poll_twice_entry(void *arg) {
    (void)arg;
    struct pollfd pfds[2] = {
        { .fd = g_pollee_fd, .events = POLLIN, .revents = 0 },
        { .fd = g_pollee_fd, .events = POLLIN, .revents = 0 },
    };
    s64 r = sys_poll_for_proc(g_pollee_proc, pfds, 2, -1);
    g_poll_revents = (s16)(pfds[0].revents & pfds[1].revents);
    __atomic_store_n(&g_poll_result, r, __ATOMIC_RELEASE);
}

void test_poll_one_hook_per_list_per_call(void) {
    struct Proc *p = make_test_proc();
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "pipe_create");
    hidx_t hrd = install_spoor(p, rd, RIGHT_READ);
    hidx_t hwr = install_spoor(p, wr, RIGHT_WRITE);
    TEST_ASSERT(hrd >= 0 && hwr >= 0, "fds installed");

    g_pollee_proc  = p;
    g_pollee_fd    = hrd;
    g_poll_result  = -999;
    g_poll_revents = 0;
    TEST_ASSERT(test_dying_start(&g_poll_slot, consumer_poll_twice_entry, NULL,
                                 /*dead_now=*/false), "start the poller");
    TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));
    TEST_ASSERT(test_dying_parked(&g_poll_slot), "consumer SLEEPING in poll");
    TEST_EXPECT_EQ(pipe_poll_hooks_for_test(rd), 1u,
        "one hook on the ring's list for two entries of one call");

    static const u8 payload = 0x5A;
    TEST_EXPECT_EQ(wr->dev->write(wr, &payload, 1, 0), 1L, "boot writes 1 byte");
    TEST_YIELD_UNTIL(__atomic_load_n(&g_poll_result, __ATOMIC_ACQUIRE) != -999);
    TEST_EXPECT_EQ(g_poll_result, 2L, "both entries report ready");
    TEST_EXPECT_EQ((s64)g_poll_revents, (s64)POLLIN, "each entry's revents = POLLIN");
    TEST_EXPECT_EQ(pipe_poll_hooks_for_test(rd), 0u, "the call left no hook");

    TEST_ASSERT(poll_reap(), "the poller returned and was reaped");
    drop_test_proc(p);
}

// Which hook the dedupe keeps, for two objects on one list (a pipe's read and
// write ends share the ring's list). A write after the read end's sample starts
// a walk that parks, past TDD_FILL hooks pushed ahead of the read end's, before
// the write end registers; the write end's hook goes on at the head, behind the
// walk. Only the EARLIER hook is still ahead of that walk, so dropping it
// instead of the later one leaves the poller asleep with the byte unread.
#define TDD_FILL POLL_WAKE_BATCH
static struct Rendez      g_tdd_fill_r[TDD_FILL];
static struct poll_waiter g_tdd_fill[TDD_FILL];
static struct Spoor      *g_tdd_rd;
static struct Spoor      *g_tdd_wr;
static hidx_t             g_tdd_fd_wr;
static struct Thread     *g_tdd_writer;
static volatile bool      g_tdd_go, g_tdd_parked, g_tdd_released, g_tdd_writer_exited;
static volatile u32       g_tdd_batches, g_tdd_hooks_at_release;
static volatile bool      g_tdd_staged;

static bool tdd_wait(volatile bool *flag) {
    struct test_limit deadline = test_limit(TEST_YIELD_BUDGET_NS);
    while (!__atomic_load_n(flag, __ATOMIC_ACQUIRE)) {
        if (!test_limit_left(&deadline)) return false;
        sched();
    }
    return true;
}

static void tdd_scan(u64 i) {
    struct Proc *poller = __atomic_load_n(&g_poll_slot.proc, __ATOMIC_ACQUIRE);
    if (!poller || current_thread()->proc != poller || g_tdd_staged) return;
    if (i == 0) {
        for (u32 k = 0; k < TDD_FILL; k++)
            (void)g_tdd_rd->dev->poll(g_tdd_rd, POLLIN, &g_tdd_fill[k]);
        __atomic_store_n(&g_tdd_go, true, __ATOMIC_RELEASE);
        (void)tdd_wait(&g_tdd_parked);
        return;
    }
    g_tdd_hooks_at_release = pipe_poll_hooks_for_test(g_tdd_rd);
    g_tdd_staged = true;
    __atomic_store_n(&g_tdd_released, true, __ATOMIC_RELEASE);
}

static void tdd_batch(struct poll_waiter_list *l) {
    (void)l;
    if (current_thread() != g_tdd_writer) return;
    g_tdd_batches++;
    __atomic_store_n(&g_tdd_parked, true, __ATOMIC_RELEASE);
    (void)tdd_wait(&g_tdd_released);
}

static void tdd_writer_entry(void) {
    if (tdd_wait(&g_tdd_go)) {
        static const u8 byte = 0x5A;
        (void)g_tdd_wr->dev->write(g_tdd_wr, &byte, 1, 0);
    }
    test_kthread_park_terminal(&g_tdd_writer_exited);
}

static void consumer_poll_both_ends_entry(void *arg) {
    (void)arg;
    struct pollfd pfds[2] = {
        { .fd = g_pollee_fd, .events = POLLIN, .revents = 0 },
        { .fd = g_tdd_fd_wr, .events = 0,      .revents = 0 },
    };
    s64 r = sys_poll_for_proc(g_pollee_proc, pfds, 2, -1);
    g_poll_revents = pfds[0].revents;
    __atomic_store_n(&g_poll_result, r, __ATOMIC_RELEASE);
}

void test_poll_dedupe_keeps_the_earlier_hook(void) {
    struct Proc *p = make_test_proc();
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "pipe_create");
    hidx_t hrd = install_spoor(p, rd, RIGHT_READ);
    hidx_t hwr = install_spoor(p, wr, RIGHT_WRITE);
    TEST_ASSERT(hrd >= 0 && hwr >= 0, "fds installed");
    for (u32 k = 0; k < TDD_FILL; k++) {
        rendez_init(&g_tdd_fill_r[k]);
        poll_waiter_init(&g_tdd_fill[k], &g_tdd_fill_r[k]);
    }

    g_tdd_rd = rd; g_tdd_wr = wr; g_tdd_fd_wr = hwr;
    g_pollee_proc = p; g_pollee_fd = hrd;
    g_poll_result = -999; g_poll_revents = 0;
    g_tdd_go = g_tdd_parked = g_tdd_released = g_tdd_writer_exited = false;
    g_tdd_staged = false; g_tdd_batches = 0; g_tdd_hooks_at_release = 0;
    g_tdd_writer = test_kthread_create(tdd_writer_entry);
    TEST_ASSERT(g_tdd_writer != NULL, "thread_create");
    // The hooks go in before the poller starts: its first scan is tdd_scan's.
    g_poll_scan_hook = tdd_scan;
    g_poll_wake_batch_hook = tdd_batch;
    if (!test_dying_start(&g_poll_slot, consumer_poll_both_ends_entry, NULL,
                          /*dead_now=*/false)) {
        g_poll_scan_hook = NULL;
        g_poll_wake_batch_hook = NULL;
        thread_free(g_tdd_writer);      // never readied: nothing else holds it
        g_tdd_writer = NULL;
        TEST_ASSERT(false, "start the poller");
    }
    ready(g_tdd_writer);

    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_poll_result, __ATOMIC_ACQUIRE) != -999);
    bool woke = __atomic_load_n(&g_poll_result, __ATOMIC_ACQUIRE) != -999;
    g_poll_scan_hook = NULL;
    g_poll_wake_batch_hook = NULL;
    __atomic_store_n(&g_tdd_released, true, __ATOMIC_RELEASE);
    if (!woke) {
        static const u8 again = 0x5B;   // a fresh walk from the head frees it
        (void)wr->dev->write(wr, &again, 1, 0);
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_poll_result, __ATOMIC_ACQUIRE) != -999);
    }
    bool joined = test_kthread_join_free(g_tdd_writer, &g_tdd_writer_exited);
    if (!poll_reap()) joined = false;
    for (u32 k = 0; k < TDD_FILL; k++) poll_waiter_list_unregister(&g_tdd_fill[k]);
    if (!joined) return;

    TEST_ASSERT(g_tdd_parked && g_tdd_batches == 1u,
        "the write's walk parked once, behind the hooks ahead of the read end's");
    TEST_EXPECT_EQ(g_tdd_hooks_at_release, TDD_FILL + 1u,
        "the write end's hook was dropped: one of this call's hooks is listed");
    TEST_ASSERT(woke, "the walk begun before the second registration woke the poller");
    TEST_EXPECT_EQ(g_poll_result, 1L, "the read end reports ready");
    TEST_EXPECT_EQ((s64)g_poll_revents, (s64)POLLIN, "with POLLIN");
    TEST_EXPECT_EQ(pipe_poll_hooks_for_test(rd), 0u, "nothing is left on the ring's list");
    drop_test_proc(p);
}

// =============================================================================
// Walks owed under the table lock (vote 13; specs/poll_owed.tla).
// =============================================================================


static struct poll_owed g_tpo;
static bool g_tpo_irqs_were_on;

// Between two batches of the owed walk: the table lock is not held (IRQs are
// as they were before it was taken), and the walk's bookmark is listed -- the
// pin proc_free waits out.
static void tpo_check_batch(struct poll_waiter_list *l) {
    g_tpw_batches++;
    if (proc_table_held_for_test()) g_tpw_ok = false;
    if (g_tpo_irqs_were_on && irqs_masked()) g_tpw_ok = false;
    if (poll_waiter_list_marks_for_test(l) != 1u) g_tpw_ok = false;
}

void test_poll_owed_walk_runs_at_the_table_release(void) {
    tpw_setup(TPW_N);
    poll_owed_init(&g_tpo, &g_tpw_list);
    g_tpo_irqs_were_on = !irqs_masked();
    TEST_ASSERT(g_tpo_irqs_were_on, "the test runs with IRQs on (else the IRQ check is empty)");
    g_poll_wake_batch_hook = tpo_check_batch;

    irq_state_t s = proc_table_lock_acquire();
    proc_wake_or_owe(&g_tpo);
    proc_wake_or_owe(&g_tpo);
    bool owed = g_tpo.chain == &current_thread()->table_owed;
    bool once = current_thread()->table_owed.head == &g_tpo && g_tpo.next == NULL;
    u32 reached_held = 0;
    for (u32 i = 0; i < TPW_N; i++) reached_held += fx_tpw()[i].ready ? 1u : 0u;
    proc_table_lock_release(s);
    g_poll_wake_batch_hook = NULL;

    TEST_ASSERT(owed, "an event under the table lock owes the walk to the holder");
    TEST_ASSERT(once, "a second event owes nothing more (the record is chained once)");
    TEST_EXPECT_EQ(reached_held, 0u, "nothing was walked under the lock");
    u32 reached = 0;
    for (u32 i = 0; i < TPW_N; i++) reached += fx_tpw()[i].ready ? 1u : 0u;
    TEST_EXPECT_EQ(reached, TPW_N, "the release walked every hook");
    TEST_EXPECT_EQ(g_tpw_batches, (TPW_N - 1u) / POLL_WAKE_BATCH,
        "one walk, in batches");
    TEST_ASSERT(g_tpw_ok, "between batches: unlocked, IRQs on, the bookmark listed");
    TEST_ASSERT(g_tpo.chain == NULL && current_thread()->table_owed.head == NULL,
        "nothing is owed after the release (ChainDrained)");
    TEST_EXPECT_EQ(poll_waiter_list_marks_for_test(&g_tpw_list), 0u,
        "the bookmark left with the walk");

    // Without the lock the same call walks at once.
    for (u32 i = 0; i < TPW_N; i++) fx_tpw()[i].ready = false;
    proc_wake_or_owe(&g_tpo);
    reached = 0;
    for (u32 i = 0; i < TPW_N; i++) reached += fx_tpw()[i].ready ? 1u : 0u;
    TEST_EXPECT_EQ(reached, TPW_N, "unlocked, the walk runs in the call");
    TEST_ASSERT(g_tpo.chain == NULL, "and owes nothing");
    tpw_teardown();
}

void test_poll_owed_records_chain_once_and_cancel(void) {
    poll_waiter_list_init(&g_tpw_list);
    struct poll_owed_chain c = { NULL }, c2 = { NULL };
    struct poll_owed a, b, d;
    poll_owed_init(&a, &g_tpw_list);
    poll_owed_init(&b, &g_tpw_list);
    poll_owed_init(&d, &g_tpw_list);

    poll_owe(&c, &a);
    poll_owe(&c, &b);
    poll_owe(&c, &a);           // owed already: stays where it is
    poll_owe(&c2, &a);          // even on another chain
    TEST_ASSERT(c.head == &b && b.next == &a && a.prev == &b && a.next == NULL,
        "a record is chained once");
    TEST_ASSERT(a.chain == &c && c2.head == NULL, "a record owed elsewhere is not re-chained");

    poll_owe(&c, &d);           // d, b, a
    poll_owed_cancel(&b);       // the middle
    TEST_ASSERT(c.head == &d && d.next == &a && a.prev == &d && b.chain == NULL,
        "a cancel unlinks from the middle");
    poll_owed_cancel(&b);       // idempotent
    poll_owed_cancel(&d);       // the head
    TEST_ASSERT(c.head == &a && a.prev == NULL, "a cancel unlinks the head");

    struct poll_waiter mark;
    struct poll_waiter_list *l = poll_owed_begin(&c, &mark);
    bool popped = l == &g_tpw_list && a.chain == NULL && c.head == NULL;
    u32  during = popped ? poll_waiter_list_marks_for_test(l) : 0u;
    if (l) poll_waiter_list_wake_from(l, &mark);
    TEST_ASSERT(popped, "begin pops the record and returns its list");
    TEST_EXPECT_EQ(during, 1u, "with the bookmark listed");
    TEST_EXPECT_EQ(poll_waiter_list_marks_for_test(l), 0u, "the finished walk unlisted it");
    TEST_ASSERT(poll_owed_begin(&c, &mark) == NULL, "nothing owed: begin returns NULL");
}

void test_poll_owed_walk_owes_only_hooks_behind_the_bookmark(void) {
    tpw_setup(TPW_M);
    struct poll_owed_chain c = { NULL };
    poll_owed_init(&g_tpo, &g_tpw_list);
    poll_owe(&c, &g_tpo);
    struct poll_waiter mark;
    struct poll_waiter_list *l = poll_owed_begin(&c, &mark);
    // Registered after the walk began: in front of the bookmark.
    poll_waiter_list_register(&g_tpw_list, &fx_tpw()[TPW_N]);
    poll_waiter_list_wake_from(l, &mark);

    u32 reached = 0;
    for (u32 i = 0; i < TPW_M; i++) reached += fx_tpw()[i].ready ? 1u : 0u;
    TEST_EXPECT_EQ(reached, TPW_M, "every hook listed at the begin was reached");
    TEST_ASSERT(!fx_tpw()[TPW_N].ready, "a hook registered after the begin was not (NoStray)");
    TEST_EXPECT_EQ(poll_waiter_list_count_for_test(&g_tpw_list), TPW_M + 1u,
        "every hook stays listed");
    TEST_EXPECT_EQ(poll_waiter_list_marks_for_test(&g_tpw_list), 0u, "the bookmark left");
    tpw_teardown();
}

void test_poll_notes_post_under_the_table_lock_owes_its_walk(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL && p->notes != NULL, "proc_alloc with a notes queue");
    struct Rendez r;
    struct poll_waiter pw;
    rendez_init(&r);
    poll_waiter_init(&pw, &r);
    poll_waiter_list_register(&p->notes->poll_list, &pw);

    irq_state_t s = proc_table_lock_acquire();
    int rc = notes_post(p, "pipe", 1u, NULL, true);
    bool owed = p->notes->owed.chain != NULL;
    bool early = pw.ready;
    proc_table_lock_release(s);
    bool walked = pw.ready, none = p->notes->owed.chain == NULL;

    pw.ready = false;
    int  rc2    = notes_post(p, "pipe", 2u, NULL, true);
    bool direct = pw.ready && p->notes->owed.chain == NULL;

    poll_waiter_list_unregister(&pw);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_EXPECT_EQ(rc, 0, "the post landed");
    TEST_ASSERT(owed, "a post under the table lock owes the queue's walk");
    TEST_ASSERT(!early, "and walks nothing under it");
    TEST_ASSERT(walked, "the release walked it");
    TEST_ASSERT(none, "nothing is owed after");
    TEST_EXPECT_EQ(rc2, 0, "an unlocked post");
    TEST_ASSERT(direct, "walks in the call");
}

// The child chains its own records on a chain no thread drains, then exits:
// only the reap's cancel takes them off, and proc_free extincts on a record
// still chained.
static struct poll_owed_chain g_tpo_stray;
static volatile u32 g_tpo_child_ran;

static void tpo_child_owes_then_exits(void *arg) {
    (void)arg;
    struct Proc *self = current_thread()->proc;
    irq_state_t s = proc_table_lock_acquire();
    poll_owe(&g_tpo_stray, &self->child_owed);
    poll_owe(&g_tpo_stray, &self->notes->owed);
    proc_table_lock_release(s);
    g_tpo_child_ran = 1;
    exits("ok");
}

void test_poll_reap_cancels_the_walks_owed_to_a_proc(void) {
    g_tpo_stray.head = NULL;
    g_tpo_child_ran = 0;
    int pid = rfork(RFPROC, tpo_child_owes_then_exits, NULL);
    TEST_ASSERT(pid > 0, "rfork");
    int status = -1;
    TEST_EXPECT_EQ(wait_pid(&status), pid, "the child was reaped and freed");
    TEST_EXPECT_EQ(g_tpo_child_ran, 1u, "the child chained its records");
    TEST_ASSERT(g_tpo_stray.head == NULL, "the reap took both off their chain");
}

// The console episode's wake (P-d): its four list walks are owed when the
// transition runs under the table lock, as every production transition does.
void test_poll_cons_episode_walks_owed_under_the_table_lock(void) {
    struct Rendez r;
    struct poll_waiter pw;
    rendez_init(&r);
    poll_waiter_init(&pw, &r);
    poll_waiter_list_register(cons_test_episode_waiters(), &pw);

    irq_state_t s = proc_table_lock_acquire();
    cons_test_episode_wake_all();
    u32 owed = 0;
    for (struct poll_owed *o = current_thread()->table_owed.head; o; o = o->next) owed++;
    bool early = pw.ready;
    proc_table_lock_release(s);
    bool walked = pw.ready, none = current_thread()->table_owed.head == NULL;
    poll_waiter_list_unregister(&pw);

    TEST_EXPECT_EQ(owed, 4u, "a transition under the table lock owes all four console walks");
    TEST_ASSERT(!early, "and walks none of them under it");
    TEST_ASSERT(walked, "the release walked them");
    TEST_ASSERT(none, "nothing is owed after");
}

// =============================================================================
// Walks deferred past a deferring lock (vote 13; specs/poll_defer.tla). The
// tests count the deferring locks with poll_defer_enter/exit directly, as
// client_lock and dpl_lock do around their spinlocks.
// =============================================================================

static struct poll_deferred g_tpd;

// Between two batches of the drained walk: no deferring lock is counted, IRQs
// are as before, and the walk's bookmark is listed (what poll_deferred_await
// waits out).
static void tpd_check_batch(struct poll_waiter_list *l) {
    g_tpw_batches++;
    if (current_thread()->defer_depth != 0) g_tpw_ok = false;
    if (irqs_masked()) g_tpw_ok = false;
    if (poll_waiter_list_marks_for_test(l) != 1u) g_tpw_ok = false;
}

static u32 tpd_reached(u32 n) {
    u32 reached = 0;
    for (u32 i = 0; i < n; i++) reached += fx_tpw()[i].ready ? 1u : 0u;
    return reached;
}

void test_poll_deferred_walk_runs_at_the_outermost_release(void) {
    tpw_setup(TPW_N);
    poll_deferred_init(&g_tpd, &g_tpw_list, NULL, NULL);
    struct Thread *t = current_thread();
    TEST_ASSERT(!irqs_masked(), "the test runs with IRQs on (else the IRQ check is empty)");
    g_poll_wake_batch_hook = tpd_check_batch;

    poll_defer_enter();                 // the poll lock
    poll_defer_enter();                 // a client's lock inside it
    poll_wake_deferred(&g_tpd);
    poll_wake_deferred(&g_tpd);
    bool owed = g_tpd.chain == &t->lock_owed;
    bool once = t->lock_owed.head == &g_tpd && g_tpd.next == NULL;
    u32 reached_held = tpd_reached(TPW_N);
    poll_defer_exit();                  // the inner release
    bool still_owed = g_tpd.chain == &t->lock_owed;
    u32 reached_inner = tpd_reached(TPW_N);
    poll_defer_exit();                  // the outermost
    g_poll_wake_batch_hook = NULL;

    TEST_ASSERT(owed, "an event inside a deferring lock owes the walk to the thread");
    TEST_ASSERT(once, "a second event owes nothing more (the record is chained once)");
    TEST_EXPECT_EQ(reached_held, 0u, "nothing was walked inside the locks");
    TEST_ASSERT(still_owed, "the inner release does not drain (NoWalkUnderLock)");
    TEST_EXPECT_EQ(reached_inner, 0u, "and walks nothing");
    TEST_EXPECT_EQ(tpd_reached(TPW_N), TPW_N, "the outermost release walked every hook");
    TEST_EXPECT_EQ(g_tpw_batches, (TPW_N - 1u) / POLL_WAKE_BATCH, "one walk, in batches");
    TEST_ASSERT(g_tpw_ok, "between batches: no lock counted, IRQs on, the bookmark listed");
    TEST_ASSERT(g_tpd.chain == NULL && t->lock_owed.head == NULL && t->defer_depth == 0,
        "nothing is owed after the release (ChainDrained)");
    TEST_EXPECT_EQ(poll_waiter_list_marks_for_test(&g_tpw_list), 0u,
        "the bookmark left with the walk");

    // Outside every deferring lock the same call walks at once.
    for (u32 i = 0; i < TPW_N; i++) fx_tpw()[i].ready = false;
    poll_wake_deferred(&g_tpd);
    TEST_EXPECT_EQ(tpd_reached(TPW_N), TPW_N, "unlocked, the walk runs in the call");
    TEST_ASSERT(g_tpd.chain == NULL, "and owes nothing");
    tpw_teardown();
}

// The dev9p poll lock defers through its own wrappers: an event under it owes
// the walk, and the walk runs at its release with no lock counted on this
// thread -- the spin lock dropped before the drain, not after.
static bool g_tdl_owed;
static u32  g_tdl_reached_held;
static bool g_tdl_counted;

static void tdl_owe(void *arg) {
    struct poll_deferred *d = (struct poll_deferred *)arg;
    poll_wake_deferred(d);
    g_tdl_owed = d->chain == &current_thread()->lock_owed;
    g_tdl_reached_held = tpd_reached(TPW_N);
}

static void tdl_check_batch(struct poll_waiter_list *l) {
    tpd_check_batch(l);
    if (current_thread()->preempt_count != 0u) g_tdl_counted = true;
}

void test_poll_dev9p_poll_lock_defers_its_walks(void) {
    tpw_setup(TPW_N);
    poll_deferred_init(&g_tpd, &g_tpw_list, NULL, NULL);
    TEST_ASSERT(!irqs_masked(), "the test runs with IRQs on (else the IRQ check is empty)");
    g_tdl_owed = false; g_tdl_reached_held = 0; g_tdl_counted = false;
    g_poll_wake_batch_hook = tdl_check_batch;
    dev9p_poll_test_under_lock(tdl_owe, &g_tpd);
    g_poll_wake_batch_hook = NULL;

    TEST_ASSERT(g_tdl_owed, "an event under the poll lock owes its walk to the thread");
    TEST_EXPECT_EQ(g_tdl_reached_held, 0u, "nothing was walked under the lock");
    TEST_EXPECT_EQ(tpd_reached(TPW_N), TPW_N, "the release walked every hook");
    TEST_EXPECT_EQ(g_tpw_batches, (TPW_N - 1u) / POLL_WAKE_BATCH, "one walk, in batches");
    TEST_ASSERT(!g_tdl_counted, "between batches this thread counts no lock (unlocked first)");
    TEST_ASSERT(g_tpw_ok, "between batches: depth 0, IRQs on, the bookmark listed");
    TEST_ASSERT(g_tpd.chain == NULL && current_thread()->lock_owed.head == NULL &&
                current_thread()->defer_depth == 0, "nothing is owed after the release");
    tpw_teardown();
}

// A REF owner's test double: a count, and a put that checks the walk it ends
// is over.
static int  g_tpd_ref;
static u32  g_tpd_puts;
static bool g_tpd_put_after_walk;

static bool tpd_tryget(void *owner) {
    if (owner != &g_tpd_ref || g_tpd_ref <= 0) return false;
    g_tpd_ref++;
    return true;
}

static void tpd_put(void *owner) {
    if (owner != &g_tpd_ref) return;
    g_tpd_ref--;
    g_tpd_puts++;
    g_tpd_put_after_walk = tpd_reached(TPW_M) == TPW_M &&
                           poll_waiter_list_marks_for_test(&g_tpw_list) == 0u;
}

static const struct poll_defer_ops g_tpd_ops = { .tryget = tpd_tryget, .put = tpd_put };

void test_poll_deferred_ref_owner_holds_a_ref_across_the_walk(void) {
    tpw_setup(TPW_M);
    poll_deferred_init(&g_tpd, &g_tpw_list, &g_tpd_ops, &g_tpd_ref);
    g_tpd_ref = 1;                      // the transport's
    g_tpd_puts = 0;
    g_tpd_put_after_walk = false;

    poll_defer_enter();
    poll_wake_deferred(&g_tpd);
    poll_wake_deferred(&g_tpd);
    int held = g_tpd_ref;
    g_tpd_ref--;                        // the transport's close drops its own
    poll_defer_exit();
    TEST_EXPECT_EQ(held, 2, "the owe took one reference, once");
    TEST_EXPECT_EQ(g_tpd_puts, 1u, "the walk's end dropped it");
    TEST_ASSERT(g_tpd_put_after_walk, "after the walk was over, its bookmark gone");
    TEST_EXPECT_EQ(g_tpd_ref, 0, "no reference leaked (RefExact)");
    tpw_teardown();
}

// An owner already in its free has no poller: the owe that cannot take a
// reference walks at once instead of chaining a record nothing pins.
void test_poll_deferred_walks_a_dying_owner_at_once(void) {
    tpw_setup(TPW_M);
    poll_deferred_init(&g_tpd, &g_tpw_list, &g_tpd_ops, &g_tpd_ref);
    g_tpd_ref = 0;
    g_tpd_puts = 0;
    poll_defer_enter();
    poll_wake_deferred(&g_tpd);
    bool chained = g_tpd.chain != NULL;
    u32 reached = tpd_reached(TPW_M);
    poll_defer_exit();
    TEST_ASSERT(!chained, "nothing was chained");
    TEST_EXPECT_EQ(reached, TPW_M, "the walk ran in the call");
    TEST_EXPECT_EQ(g_tpd_puts, 0u, "and dropped nothing it never took");
    TEST_EXPECT_EQ(g_tpd_ref, 0, "the count was left alone");
    tpw_teardown();
}

// A WAIT owner's free waits out a walk another thread owes it. The child owes
// the walk and then holds its deferring lock for TPD_HOLD_NS before draining:
// an await that returned before the drain would find the hooks unreached.
#define TPD_HOLD_NS (20ull * 1000ull * 1000ull)
static volatile u32 g_tpd_owed;
static volatile u32 g_tpd_go;

static void tpd_child_owes_then_drains(void *arg) {
    (void)arg;
    poll_defer_enter();
    poll_wake_deferred(&g_tpd);
    __atomic_store_n(&g_tpd_owed, 1u, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&g_tpd_go, __ATOMIC_ACQUIRE)) sched();
    u64 t0 = timer_now_ns();
    while (timer_now_ns() - t0 < TPD_HOLD_NS) sched();
    poll_defer_exit();
    exits("ok");
}

void test_poll_deferred_await_waits_out_an_owed_walk(void) {
    tpw_setup(TPW_M);
    poll_deferred_init(&g_tpd, &g_tpw_list, NULL, NULL);
    g_tpd_owed = 0;
    g_tpd_go = 0;
    int pid = rfork(RFPROC, tpd_child_owes_then_drains, NULL);
    TEST_ASSERT(pid > 0, "rfork");
    while (!__atomic_load_n(&g_tpd_owed, __ATOMIC_ACQUIRE)) sched();
    bool owed = g_tpd.chain != NULL;
    __atomic_store_n(&g_tpd_go, 1u, __ATOMIC_RELEASE);
    poll_deferred_await(&g_tpd);
    u32 reached = tpd_reached(TPW_M);
    bool clear = g_tpd.chain == NULL && poll_waiter_list_marks_for_test(&g_tpw_list) == 0u;
    int status = -1;
    TEST_EXPECT_EQ(wait_pid(&status), pid, "the child was reaped");
    TEST_ASSERT(owed, "the child owed the walk before the await began");
    TEST_EXPECT_EQ(reached, TPW_M, "the await returned only after the owed walk was over");
    TEST_ASSERT(clear, "with the record off every chain and no bookmark listed");
    tpw_teardown();
}

// A srvconn send under a client's lock (the client holds c->lock across its
// transport's send) owes the poll_list walk and holds the conn across it.
void test_poll_srvconn_send_under_a_client_lock_owes_its_walk(void) {
    struct SrvConn *cn = srvconn_create(0, 1, PRINCIPAL_INVALID, false, 0,
                                        PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");
    struct Rendez r;
    struct poll_waiter pw;
    rendez_init(&r);
    poll_waiter_init(&pw, &r);
    poll_waiter_list_register(&cn->poll_list, &pw);

    u8 frame[16] = { 16, 0, 0, 0 };
    poll_defer_enter();
    long put = srvconn_client_send_frame(cn, frame, (long)sizeof(frame));
    bool owed = cn->poll_owed.chain != NULL;
    bool early = pw.ready;
    int held = __atomic_load_n(&cn->ref, __ATOMIC_RELAXED);
    poll_defer_exit();
    bool walked = pw.ready;
    int  left   = __atomic_load_n(&cn->ref, __ATOMIC_RELAXED);
    poll_waiter_list_unregister(&pw);
    srvconn_unref(cn);
    TEST_EXPECT_EQ(put, (long)sizeof(frame), "the frame went in");
    TEST_ASSERT(owed, "the send under the lock owed the conn's walk");
    TEST_ASSERT(!early, "and walked nothing under it");
    TEST_EXPECT_EQ(held, 2, "the owed walk holds a conn reference");
    TEST_ASSERT(walked, "the release walked it");
    TEST_EXPECT_EQ(left, 1, "and dropped the reference");
}

// p9_client_close: the transport's close tears the conn down and drops its
// reference under c->lock. The walks the teardown owes keep the conn alive,
// and the drain's last put frees it, after the lock.
void test_poll_srvconn_close_under_a_client_lock_outlives_its_walks(void) {
    struct SrvConn *cn = srvconn_create(0, 1, PRINCIPAL_INVALID, false, 0,
                                        PRINCIPAL_INVALID, SRVCONN_MSIZE);
    TEST_ASSERT(cn != NULL, "srvconn_create");
    struct Rendez r[4];
    struct poll_waiter pw[4];
    struct poll_waiter_list *lists[4] = {
        &cn->c2s.role_waiters, &cn->s2c.role_waiters, &cn->poll_list, &cn->room_list };
    for (u32 i = 0; i < 4u; i++) {
        rendez_init(&r[i]);
        poll_waiter_init(&pw[i], &r[i]);
        poll_waiter_list_register(lists[i], &pw[i]);
    }
    u64 freed0 = srvconn_total_freed();
    poll_defer_enter();
    srvconn_teardown(cn);
    u32 owed = 0;
    for (struct poll_deferred *d = current_thread()->lock_owed.head; d; d = d->next) owed++;
    int held = __atomic_load_n(&cn->ref, __ATOMIC_RELAXED);
    bool early = pw[0].ready || pw[1].ready || pw[2].ready || pw[3].ready;
    // The pollers see the hangup and leave; then the transport's reference
    // goes, which is not the last.
    for (u32 i = 0; i < 4u; i++) poll_waiter_list_unregister(&pw[i]);
    srvconn_unref(cn);
    u64 freed_held = srvconn_total_freed();
    poll_defer_exit();
    TEST_ASSERT(!early, "the teardown under the lock walked nothing");
    TEST_EXPECT_EQ(owed, 4u, "the teardown owed all four conn walks");
    TEST_EXPECT_EQ(held, 5, "each owed walk holds a conn reference");
    TEST_EXPECT_EQ(freed_held, freed0, "the owed walks kept the conn alive past its close");
    TEST_EXPECT_EQ(srvconn_total_freed(), freed0 + 1u, "the drain's last put freed it");
    TEST_ASSERT(current_thread()->lock_owed.head == NULL, "nothing is owed after");
}

// The pipe a 9P transport writes and hangs up under c->lock: the ring's walk
// is owed, and the ring outlives both ends' closes until it is walked.
void test_poll_pipe_hangup_under_a_client_lock_owes_its_walk(void) {
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "pipe_create");
    struct Rendez r;
    struct poll_waiter pw;
    rendez_init(&r);
    poll_waiter_init(&pw, &r);
    short rev = rd->dev->poll(rd, POLLIN, &pw);

    poll_defer_enter();
    bool hung  = pipe_hangup_write(wr);
    bool early = pw.ready;
    poll_defer_exit();
    bool walked = pw.ready;
    poll_waiter_list_unregister(&pw);

    pw.ready = false;
    (void)rd->dev->poll(rd, POLLIN, &pw);
    u64 freed0 = pipe_total_freed();
    poll_defer_enter();
    spoor_clunk(wr);                    // owes the ring's walk: a poller is listed
    poll_waiter_list_unregister(&pw);   // which leaves before its end closes
    spoor_clunk(rd);
    u64 freed_held = pipe_total_freed();
    poll_defer_exit();
    TEST_EXPECT_EQ(rev & (POLLIN | POLLHUP), 0, "an empty pipe is not ready; the hook is listed");
    TEST_ASSERT(hung, "the hangup");
    TEST_ASSERT(!early, "the hangup under the lock walked nothing");
    TEST_ASSERT(walked, "the release walked the ring");
    TEST_EXPECT_EQ(freed_held, freed0, "the owed walk kept the ring past both closes");
    TEST_EXPECT_EQ(pipe_total_freed(), freed0 + 1u, "the drain's put freed it");
}

// The room hook a 9P transport files on its tx pipe: the hangup and the write
// end's close under c->lock owe the room list's walk, and the owed walk holds
// the ring until it ends. An empty wait list owes nothing.
void test_poll_pipe_room_walk_under_a_client_lock_is_owed(void) {
    struct Spoor *rd = NULL, *wr = NULL;
    TEST_EXPECT_EQ(pipe_create(&rd, &wr), 0, "premise: pipe_create");
    struct Rendez r;
    struct poll_waiter pw;
    rendez_init(&r);
    poll_waiter_init(&pw, &r);
    bool fits = pipe_frame_fits(wr, 1, &pw);
    bool listed = pipe_room_hooks_for_test(wr) == 1u && pipe_poll_hooks_for_test(wr) == 0u;
    int refs0 = pipe_ring_refs_for_test(rd);

    poll_defer_enter();
    bool hung = pipe_hangup_write(wr);
    u32 owed = 0;
    for (struct poll_deferred *d = current_thread()->lock_owed.head; d; d = d->next) owed++;
    bool early = pw.ready;
    int refs_owed = pipe_ring_refs_for_test(rd);
    poll_defer_exit();
    bool walked = pw.ready;
    int refs_walked = pipe_ring_refs_for_test(rd);

    pw.ready = false;
    poll_defer_enter();
    spoor_clunk(wr);                    // owes the room walk again: the hook is listed
    u32 owed2 = 0;
    for (struct poll_deferred *d = current_thread()->lock_owed.head; d; d = d->next) owed2++;
    int refs_closed = pipe_ring_refs_for_test(rd);
    poll_waiter_list_unregister(&pw);   // which leaves before the walk
    poll_defer_exit();
    int refs_after = pipe_ring_refs_for_test(rd);
    u64 freed0 = pipe_total_freed();
    spoor_clunk(rd);
    u64 freed1 = pipe_total_freed();

    TEST_ASSERT(fits && listed, "premise: one hook, on the tx ring's room list alone");
    TEST_EXPECT_EQ(refs0, 2, "premise: one ring reference per end");
    TEST_ASSERT(hung, "premise: the hangup");
    TEST_ASSERT(!early, "the hangup under the lock walked nothing");
    TEST_EXPECT_EQ(owed, 1u, "it owed the room walk, and nothing for the empty wait list");
    TEST_EXPECT_EQ(refs_owed, 3, "the owed walk holds a ring reference");
    TEST_ASSERT(walked, "the release walked the room hook");
    TEST_EXPECT_EQ(refs_walked, 2, "and dropped the reference");
    TEST_EXPECT_EQ(owed2, 1u, "the write end's close under the lock owed the room walk");
    TEST_EXPECT_EQ(refs_closed, 2, "the owed walk held the ring past that end's close");
    TEST_EXPECT_EQ(refs_after, 1, "the release dropped it");
    TEST_EXPECT_EQ(freed1, freed0 + 1u, "the read end's close freed the ring");
}

// Audit r1 F1: a free in a syscall body (never preempted) awaits a walk whose
// drainer is a kthread preempted between two batches on the SAME CPU. An await
// that only spins never lets the drainer back on -- the thread waited on
// cannot run -- so it hangs; it must yield the CPU. Both threads are pinned to
// one CPU so a peer cannot rescue the drainer.
static struct Thread *volatile g_tpd_drainer;
static volatile u32  g_tpd_parked;
static volatile bool g_tpd_drainer_done;

static void tpd_park_between_batches(struct poll_waiter_list *l) {
    (void)l;
    if (current_thread() != g_tpd_drainer) return;
    if (__atomic_fetch_add(&g_tpd_parked, 1u, __ATOMIC_ACQ_REL) != 0) return;
    sched();                            // runnable, its bookmark listed, off the CPU
}

static void tpd_drainer_entry(void) {
    poll_defer_enter();
    poll_wake_deferred(&g_tpd);
    poll_defer_exit();                  // the drain parks once between batches
    test_kthread_park_terminal(&g_tpd_drainer_done);
}

void test_poll_await_yields_to_a_drainer_on_its_cpu(void) {
    tpw_setup(TPW_N);
    poll_deferred_init(&g_tpd, &g_tpw_list, NULL, NULL);
    struct Thread *me = current_thread();
    bool was_pinned = me->cpu_pinned;
    me->cpu_pinned = true;
    g_tpd_parked = 0;
    g_tpd_drainer_done = false;
    struct Thread *k = test_kthread_create(tpd_drainer_entry);
    TEST_ASSERT(k != NULL, "thread_create");
    k->cpu_pinned = true;
    g_tpd_drainer = k;
    g_poll_wake_batch_hook = tpd_park_between_batches;
    me->in_syscall = 1u;                // no timer preemption from here on
    ready_on(smp_cpu_idx_self(), k);
    while (!__atomic_load_n(&g_tpd_parked, __ATOMIC_ACQUIRE)) sched();
    bool marked = poll_waiter_list_marks_for_test(&g_tpw_list) == 1u;
    poll_deferred_await(&g_tpd);
    u32 reached = tpd_reached(TPW_N);
    me->in_syscall = 0u;
    g_poll_wake_batch_hook = NULL;
    me->cpu_pinned = was_pinned;
    TEST_KTHREAD_JOIN(k, &g_tpd_drainer_done);
    TEST_ASSERT(marked, "the drainer parked with its bookmark listed");
    TEST_EXPECT_EQ(reached, TPW_N, "the await let the drainer finish its walk");
    TEST_EXPECT_EQ(poll_waiter_list_marks_for_test(&g_tpw_list), 0u, "the bookmark left");
    tpw_teardown();
}

// The runner's claim on this suite's slot: a poller a failed test left is killed
// and reaped by its sweep. A reaped poller leaves nothing listed (poll's sweep
// unhooks on every exit), and what it polled is its test's own, never a later
// test's, so there is no release: a failed test's Procs and objects are leaked,
// not freed -- the srv registry or the console may still name them.
bool test_poll_owns_thread(const struct test_dying *d) {
    return d == &g_poll_slot;
}

// =============================================================================
// Interrupt handles (ARCHITECTURE 23.3). A PCI endpoint's own states are
// test_pci_irq.c's.
// =============================================================================

// What poll says of an interrupt handle, and that it takes nothing.
void test_poll_irq_handle(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "test proc");
    struct KObj_IRQ *k = kobj_irq_create(IPI_IRQFWD_TEST, NULL);
    TEST_ASSERT(k != NULL, "an interrupt object");
    kobj_irq_ref(k);
    hidx_t waits = handle_alloc(p, KOBJ_IRQ, RIGHT_READ | RIGHT_SIGNAL, k);
    hidx_t looks = handle_alloc(p, KOBJ_IRQ, RIGHT_READ, k);
    TEST_ASSERT(waits >= 0 && looks >= 0, "two handles on it");

    struct pollfd one[1] = { { .fd = waits, .events = POLLIN } };
    TEST_EXPECT_EQ(sys_poll_for_proc(p, one, 1, 0), 0L, "nothing has fired");
    TEST_EXPECT_EQ((s64)one[0].revents, 0L, "and it says nothing");

    irqfwd_test_dispatch(IPI_IRQFWD_TEST, NULL);
    for (int i = 0; i < 2; i++) {
        TEST_EXPECT_EQ(sys_poll_for_proc(p, one, 1, 0), 1L, "a fire is ready");
        TEST_EXPECT_EQ((s64)one[0].revents, (s64)POLLIN, "as POLLIN, and it stays");
    }
    one[0].events = POLLOUT;
    TEST_EXPECT_EQ(sys_poll_for_proc(p, one, 1, 0), 0L, "a caller that did not ask is not told");

    struct pollfd right[1] = { { .fd = looks, .events = POLLIN } };
    TEST_EXPECT_EQ(sys_poll_for_proc(p, right, 1, 0), 1L, "without WAIT's right");
    TEST_EXPECT_EQ((s64)right[0].revents, (s64)POLLNVAL, "the handle cannot be polled");

    TEST_EXPECT_EQ(kobj_irq_wait_timed(k, 1), 1u, "WAIT still has the count");
    one[0].events = POLLIN;
    TEST_EXPECT_EQ(sys_poll_for_proc(p, one, 1, 0), 0L, "and took it");
    drop_test_proc(p);
}

// One poll call at a time, however often it names the handle.
void test_poll_irq_one_call(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "test proc");
    struct KObj_IRQ *k = kobj_irq_create(IPI_IRQFWD_TEST, NULL);
    TEST_ASSERT(k != NULL, "an interrupt object");
    hidx_t h = handle_alloc(p, KOBJ_IRQ, RIGHT_SIGNAL, k);
    TEST_ASSERT(h >= 0, "its handle");

    struct pollfd twice[2] = { { .fd = h, .events = POLLIN }, { .fd = h, .events = POLLIN } };
    TEST_EXPECT_EQ(sys_poll_for_proc(p, twice, 2, 10), 0L, "a handle named twice waits its time");
    TEST_ASSERT(twice[0].revents == 0 && twice[1].revents == 0, "and is refused in neither place");
    TEST_ASSERT(poll_waiter_list_empty(&k->poll_list), "and leaves no hook");

    struct Rendez r;
    struct poll_waiter other;
    rendez_init(&r);
    poll_waiter_init(&other, &r);
    TEST_EXPECT_EQ((s64)kobj_irq_poll(k, POLLIN, &other), 0L, "another call's hook goes on");
    TEST_ASSERT(other.list == &k->poll_list, "the handle's list has it");
    s64 rc = sys_poll_for_proc(p, twice, 2, 1000);
    s16 r0 = twice[0].revents, r1 = twice[1].revents;
    irqfwd_test_dispatch(IPI_IRQFWD_TEST, NULL);
    bool flagged = other.ready;
    poll_waiter_list_unregister(&other);
    TEST_EXPECT_EQ(rc, 2L, "a second call is answered at once");
    TEST_ASSERT(r0 == POLLERR && r1 == POLLERR, "with POLLERR");
    TEST_ASSERT(flagged, "and the first keeps its wake");
    TEST_EXPECT_EQ(sys_poll_for_proc(p, twice, 1, 1000), 1L, "with that hook gone the handle polls again");
    TEST_EXPECT_EQ((s64)twice[0].revents, (s64)POLLIN, "and has the fire");
    drop_test_proc(p);
}

// The wake runs in the interrupt handler: a real SGI ends a poll that has no end.
// The handle is closed under it as well: the poll's own reference keeps the object.
void test_poll_irq_wakes_from_handler(void) {
    struct Proc *p = make_test_proc();
    TEST_ASSERT(p != NULL, "test proc");
    u64 live = kobj_irq_live_count();
    struct KObj_IRQ *k = kobj_irq_create(IPI_IRQFWD_TEST, NULL);
    TEST_ASSERT(k != NULL, "an interrupt object");
    hidx_t h = handle_alloc(p, KOBJ_IRQ, RIGHT_SIGNAL, k);
    TEST_ASSERT(h >= 0, "its handle");

    for (int closed = 0; closed < 2; closed++) {
        g_pollee_proc  = p;
        g_pollee_fd    = h;
        g_poll_revents = 0;
        __atomic_store_n(&g_poll_result, -999, __ATOMIC_RELEASE);
        TEST_ASSERT(test_dying_start(&g_poll_slot, consumer_poll_forever_entry, NULL,
                                     /*dead_now=*/false), "start the poller");
        TEST_YIELD_UNTIL(test_dying_parked(&g_poll_slot));
        TEST_ASSERT(!poll_waiter_list_empty(&k->poll_list), "its hook is on the handle");
        if (closed) {
            TEST_EXPECT_EQ(handle_close(p, h), 0, "the handle is closed under the poll");
            TEST_EXPECT_EQ(kobj_irq_live_count(), live + 1, "which keeps the object");
        }
        TEST_ASSERT(gic_send_ipi(smp_cpu_idx_self(), IPI_IRQFWD_TEST), "fire");
        TEST_YIELD_UNTIL(__atomic_load_n(&g_poll_result, __ATOMIC_ACQUIRE) != -999);
        TEST_EXPECT_EQ(g_poll_result, 1L, "the poll ended");
        TEST_EXPECT_EQ((s64)g_poll_revents, (s64)(closed ? POLLNVAL : POLLIN),
                       "with the fire, or with the handle gone");
        TEST_ASSERT(poll_reap(), "the poller returned and was reaped");
        if (!closed) TEST_ASSERT(kobj_irq_wait_timed(k, 1) >= 1, "WAIT takes the count");
    }
    TEST_EXPECT_EQ(kobj_irq_live_count(), live, "the poll's reference was the last");
    drop_test_proc(p);
}

// The calls themselves with 2^32 ms, which is 49.7 days. Cut to 32 bits anywhere on its way it
// is no wait at all, and the call would answer 0 at once; held to what 32 bits with a sign can
// say it is 24.8 days, and only the deadline of the sleep shows that.
enum { LC_NOTE, LC_PPOLL, LC_PSELECT, LC_CALLS };
static struct { struct Proc *p; u64 va; hidx_t rd; bool in; } g_lc;

static long lc_call(void *arg) {
    const u32 k = (u32)(uintptr_t)arg;
    const u64 fds = g_lc.va, ts = fds + 64u, set = fds + 128u;
    const struct pollfd q = { .fd = g_lc.rd, .events = POLLIN, .revents = 0 };
    const u64 rd = 1ull << g_lc.rd;
    const s64 time[2] = { 4294967, 296000000 };
    struct exception_context x;
    for (int i = 0; i < 31; i++) x.regs[i] = 0;
    g_lc.in = uaccess_copy_out(fds, &q, sizeof(q)) == 0 && uaccess_copy_out(ts, time, sizeof(time)) == 0 &&
              uaccess_copy_out(set, &rd, sizeof(rd)) == 0;
    switch (k) {
    case LC_NOTE:
        x.regs[8] = SYS_NOTE_WAIT; x.regs[0] = NOTE_WAIT_POLL; x.regs[2] = fds;
        x.regs[3] = (1ull << 32) * 1000000ull; x.regs[4] = 1;
        break;
    case LC_PPOLL:
        x.regs[8] = VIV_LINUX_PPOLL; x.regs[0] = fds; x.regs[1] = 1; x.regs[2] = ts;
        break;
    default:
        x.regs[8] = VIV_LINUX_PSELECT6; x.regs[0] = 64; x.regs[1] = set; x.regs[4] = ts;
        break;
    }
    TEST_SYSCALL_DISPATCH(&x);
    return (long)x.regs[0];
}

void test_poll_long_calls(void) {
    for (u32 k = 0; k < LC_CALLS; k++) {
        struct Proc *p = g_lc.p = test_caught_proc(/*linux_pheno=*/k != LC_NOTE);
        TEST_ASSERT(p != NULL, "proc_alloc");
        // A native wait rides out a caught note but where the Proc's own table has it.
        const s64 row = k == LC_NOTE ? sys_note_dispose_for_proc(p, NOTE_NAME_INTERRUPT, NOTE_DISP_CAUGHT, 0) : 0;
        hidx_t wr = -1;
        g_lc.rd = -1;
        g_lc.in = false;
        g_lc.va = test_user_pages(p, PAGE_SIZE);
        bool ok = row == 0 && g_lc.va != 0 && sys_pipe_for_proc(p, &g_lc.rd, &wr) == 0 && g_lc.rd >= 0 && g_lc.rd < 64;
        const u64 day    = 86400ull * 1000000000ull;
        const u64 before = timer_ns_to_counter(timer_now_ns() + 49u * day);
        struct test_caught_leg leg = test_caught_run(ok ? p : NULL, lc_call, NULL, NULL, (void *)(uintptr_t)k, false);
        const u64 after  = timer_ns_to_counter(timer_now_ns() + 50u * day);
        test_caught_proc_free(p, &leg);
        TEST_ASSERT(ok && g_lc.in, "a pipe that says nothing, and the arguments in the caller's memory");
        TEST_ASSERT(leg.parked, "the call sleeps");
        TEST_ASSERT(leg.until > before && leg.until < after, "for as long as it was asked to");
        TEST_ASSERT(leg.posted && leg.on_post && leg.joined, "until a note comes");
        TEST_EXPECT_EQ(leg.rc, -(long)T_E_INTR, "which ends it");
    }
}

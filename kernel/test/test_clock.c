// LS-K clock + identity surface (ARCH §22.6).
//
// Covers the new mechanism (the wall-clock anchor + the monotonic/realtime
// derivation) and the 4 syscall handlers. The RTC HARDWARE read
// (rtc_read_epoch_seconds) is exercised at boot (main.c anchors from it) and
// covered TRANSITIVELY here by the realtime-plausibility assertion -- a 0/garbage
// epoch would make the wall clock implausible. We do NOT re-map the PL031 MMIO
// from the test (mmu_map_mmio has no unmap, and re-mapping the same device is an
// unneeded risk); the boot read + this plausibility check are the coverage.

#include "test.h"

#include "../../arch/arm64/gic.h"
#include "../../arch/arm64/rtc.h"
#include "../../arch/arm64/timer.h"
#include "../../arch/arm64/uart.h"
#include <thylacine/burrow.h>
#include <thylacine/caps.h>
#include <thylacine/clockwatch.h>
#include <thylacine/dtb.h>
#include <thylacine/errno.h>
#include <thylacine/irqfwd.h>
#include <thylacine/page.h>
#include <thylacine/poll.h>
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/vdso.h>
#include <thylacine/types.h>
#include <thylacine/vivarium.h>

void test_clock_monotonic_advances(void) {
    u64 a = timer_now_ns();
    timer_busy_wait_ticks(2);
    u64 b = timer_now_ns();
    TEST_ASSERT(b > a, "CLOCK_MONOTONIC (timer_now_ns) did not advance");
}

void test_clock_realtime_anchored(void) {
    // CLOCK_REALTIME = CLOCK_MONOTONIC + a non-negative offset (the boot anchor;
    // the RTC epoch dominates the boot-early monotonic, so the offset >= 0). This
    // holds with an RTC (offset > 0) AND without one (fail-soft offset == 0).
    u64 mono = timer_now_ns();
    u64 real = timer_realtime_ns();
    TEST_ASSERT(real >= mono,
        "CLOCK_REALTIME < CLOCK_MONOTONIC (wall-clock offset underflow?)");

    // With a clock chip the boot read + anchor must have produced a plausible wall
    // clock: a 0 epoch is then an RTC-read regression, not the fail-soft path. The
    // window, [~2017, ~2096] in seconds, is loose enough to never falsely fail on a
    // real host clock and tight enough to catch a 0/garbage epoch (1970 + uptime is
    // << 1.5e9 s).
    if (!test_board_has(rtc_present(), "a clock chip")) return;
    u64 real_sec = real / 1000000000ull;
    TEST_ASSERT(real_sec > 1500000000ull,
        "CLOCK_REALTIME is not a plausible wall clock (RTC read returned 0?)");
    TEST_ASSERT(real_sec < 4000000000ull,
        "CLOCK_REALTIME implausibly far in the future (anchor math overflow?)");
}

void test_clock_wallclock_offset_math(void) {
    // Fail-soft: a 0 epoch yields a 0 offset (realtime == monotonic).
    TEST_ASSERT(timer_wallclock_offset_ns(0, 12345) == 0,
        "offset(epoch=0) must be 0 (fail-soft)");
    // offset = epoch_ns - mono_now, no underflow for a plausible epoch.
    TEST_ASSERT(
        timer_wallclock_offset_ns(1600000000ull, 0) == 1600000000ull * 1000000000ull,
        "offset(E, 0) must be E*1e9");
    TEST_ASSERT(
        timer_wallclock_offset_ns(1600000000ull, 1000)
            == 1600000000ull * 1000000000ull - 1000ull,
        "offset(E, M) must be E*1e9 - M");
    // LS-K audit F4: a small nonzero epoch whose epoch_ns < mono_now must
    // fail-soft to 0 (the public helper must be total). Pre-fix the subtraction
    // wrapped to ~UINT64_MAX; the guard returns 0.
    TEST_ASSERT(timer_wallclock_offset_ns(1ull, 2000000000ull) == 0,
        "offset(epoch_ns < mono) must be 0 (no u64 underflow)");
}

void test_clock_identity_syscalls(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t != (void *)0 && t->proc != (void *)0,
        "no current Proc in the test context");
    struct Proc *p = t->proc;

    // The identity reads return the calling Proc's OWN fields, and the right
    // field each (a swap -- getuid returning gid -- is caught when the seeded
    // values differ; even when equal this pins the field each reads).
    TEST_ASSERT(sys_getpid_handler(0, 0, 0, 0) == (s64)p->pid,
        "SYS_GETPID must return the Proc pid");
    TEST_ASSERT(sys_getuid_handler(0, 0, 0, 0) == (s64)(u64)p->principal_id,
        "SYS_GETUID must return principal_id");
    TEST_ASSERT(sys_getgid_handler(0, 0, 0, 0) == (s64)(u64)p->primary_gid,
        "SYS_GETGID must return primary_gid");

    // SYS_GETPPID (vote 2026-10-14 #6) reads the parent through
    // proc_parent_pid. The test thread runs as kproc, whose pid and parent pid
    // are both 0, so a handler answering the Proc's own pid would pass here;
    // the handler's arm and the accessor are also asked of a linked pair,
    // where reading the wrong Proc shows.
    s64 here = sys_getppid_handler(0, 0, 0, 0);
    int want_here = proc_parent_pid(p);
    struct Proc *par = proc_alloc();
    struct Proc *kid = proc_alloc();
    TEST_ASSERT(par && kid, "proc_alloc x2");
    proc_test_link(par);
    proc_test_link_child(par, kid);
    int kid_ppid = proc_parent_pid(kid), kid_pid = kid->pid, par_pid = par->pid;
    s64 kid_sys = sys_getppid_for_test(kid);
    proc_test_unlink(kid);
    kid->threads = NULL;
    kid->state   = PROC_STATE_ZOMBIE;
    proc_free(kid);
    proc_test_unlink(par);
    par->threads = NULL;
    par->state   = PROC_STATE_ZOMBIE;
    proc_free(par);
    TEST_ASSERT(here == (s64)want_here, "SYS_GETPPID must return the parent's pid");
    TEST_ASSERT(kid_ppid == par_pid && kid_ppid != kid_pid,
        "proc_parent_pid reads the parent, not the Proc itself");
    TEST_ASSERT(kid_sys == (s64)par_pid,
        "SYS_GETPPID's arm answers a child its parent's pid, not its own");
}

void test_clock_gettime_errors(void) {
    // A bad clk_id is rejected BEFORE the buffer is touched, so a NULL va is safe.
    TEST_ASSERT(sys_clock_gettime_handler(999, 0, 0, 0) == -T_E_INVAL,
        "SYS_CLOCK_GETTIME with a bad clk_id must return -EINVAL");
    // A valid clk_id with a NULL/invalid user buffer must fault to -EFAULT,
    // never write through the bad VA.
    TEST_ASSERT(sys_clock_gettime_handler(T_CLOCK_MONOTONIC, 0, 0, 0) == -T_E_FAULT,
        "SYS_CLOCK_GETTIME MONOTONIC with a NULL buffer must return -EFAULT");
    TEST_ASSERT(sys_clock_gettime_handler(T_CLOCK_REALTIME, 0, 0, 0) == -T_E_FAULT,
        "SYS_CLOCK_GETTIME REALTIME with a NULL buffer must return -EFAULT");
}

// net-7a: the runtime re-anchor (timer level -- no syscall/uaccess/cap). Steps
// CLOCK_REALTIME to a known epoch + verifies it lands there, then restores the
// boot anchor (projected forward by the elapsed monotonic so the original offset
// is preserved within ns, not frozen) so the later realtime-plausibility checks
// hold regardless of test order. MONOTONIC must not move.
void test_clock_settime_reanchors(void) {
    u64 mono0 = timer_now_ns();
    u64 real0 = timer_realtime_ns();

    // Step to ~2033 (distinct from the boot anchor) and read it back.
    u64 target_sec = 2000000000ull;
    timer_reset_wallclock_anchor_ns(target_sec * 1000000000ull);
    u64 r_sec = timer_realtime_ns() / 1000000000ull;
    TEST_ASSERT(r_sec >= target_sec && r_sec < target_sec + 5,
        "SYS_CLOCK_SETTIME re-anchor did not step CLOCK_REALTIME to the target");

    // A re-anchor must not perturb CLOCK_MONOTONIC.
    u64 m1 = timer_now_ns();
    timer_reset_wallclock_anchor_ns(1ull * 1000000000ull);   // step to ~1970
    u64 m2 = timer_now_ns();
    TEST_ASSERT(m2 >= m1, "re-anchor must not move CLOCK_MONOTONIC");

    // Restore the original wall clock (preserve the offset, do not freeze it).
    timer_reset_wallclock_anchor_ns(real0 + (timer_now_ns() - mono0));
    u64 m3 = timer_now_ns();                // first: without a clock chip the two are one clock
    TEST_ASSERT(timer_realtime_ns() >= m3,
        "restored CLOCK_REALTIME underflowed below MONOTONIC");
}

// net-7a: the SYS_CLOCK_SETTIME cap + clk_id gate, ordered cap-then-buffer. With
// CAP_HOSTOWNER cleared, REALTIME is rejected at the cap gate (-EACCES) BEFORE
// any buffer read (a NULL va never faults first); with it set, the same NULL va
// now faults (-EFAULT) -- proving the cap actually gates and is checked first.
// clk_id is validated before the cap, so MONOTONIC stays EINVAL either way.
void test_clock_settime_cap_gate(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t != (void *)0 && t->proc != (void *)0,
        "no current Proc in the test context");
    struct Proc *p = t->proc;
    caps_t saved = __atomic_load_n(&p->caps, __ATOMIC_ACQUIRE);

    // Capture every handler result while the cap is flipped, then restore the
    // cap BEFORE any assert -- so an early assert-abort (TEST_ASSERT returns
    // from the test fn) cannot leak a flipped CAP_HOSTOWNER on this (the test)
    // Proc into a later serially-run test (net-7d audit F3).
    __atomic_store_n(&p->caps, saved & ~(caps_t)CAP_HOSTOWNER, __ATOMIC_RELEASE);
    s64 noown_realtime = sys_clock_settime_handler(T_CLOCK_REALTIME, 0, 0, 0);
    s64 noown_mono     = sys_clock_settime_handler(T_CLOCK_MONOTONIC, 0, 0, 0);
    __atomic_store_n(&p->caps, saved | CAP_HOSTOWNER, __ATOMIC_RELEASE);
    s64 own_realtime = sys_clock_settime_handler(T_CLOCK_REALTIME, 0, 0, 0);
    s64 own_mono     = sys_clock_settime_handler(T_CLOCK_MONOTONIC, 0, 0, 0);
    __atomic_store_n(&p->caps, saved, __ATOMIC_RELEASE);

    TEST_ASSERT(noown_realtime == -T_E_ACCES,
        "SYS_CLOCK_SETTIME without CAP_HOSTOWNER must return -EACCES");
    TEST_ASSERT(noown_mono == -T_E_INVAL,
        "SYS_CLOCK_SETTIME MONOTONIC must be EINVAL (checked before the cap)");
    TEST_ASSERT(own_realtime == -T_E_FAULT,
        "SYS_CLOCK_SETTIME with CAP_HOSTOWNER + NULL buffer must return -EFAULT");
    TEST_ASSERT(own_mono == -T_E_INVAL,
        "SYS_CLOCK_SETTIME MONOTONIC must be EINVAL even with CAP_HOSTOWNER");
}

// ---------------------------------------------------------------------------
// VIVARIUM 6.29: vivarium_clock_sleep, the sleep under the vivarium's
// nanosleep and clock_nanosleep rows. Each leg runs it in a thread of a fresh
// Proc through test_caught_run.
// ---------------------------------------------------------------------------

#define CNS_MS  1000000ull
#define CNS_SEC 1000000000ull

// A Linux leg's request is long enough that no stall between the park and the
// post lets its deadline win, and short enough that a sleeper the note missed
// still returns inside the fixture's 2 s release wait rather than stranding.
// The native control rides its request out, so it is shorter.
#define CNS_LONG (1500 * CNS_MS)
#define CNS_CTL  (1000 * CNS_MS)

static bool g_cns_wall;
static bool g_cns_abs;
static u64  g_cns_req;
static u64  g_cns_rem;

static void cns_set(bool wall, bool abstime, u64 req_ns) {
    g_cns_wall = wall;
    g_cns_abs  = abstime;
    g_cns_req  = req_ns;
    g_cns_rem  = 0;
}

// SIG_DFL: an interrupt posted to a Proc with this disposition arms the
// terminate latch rather than a caught note.
static const struct viv_ksigaction g_cns_sig_dfl = {
    .handler = 0, .flags = 0, .restorer = 0, .mask = 0 };

static long cns_sleep(void *arg) {
    (void)arg;
    return (long)vivarium_clock_sleep(g_cns_wall, g_cns_abs, g_cns_req, &g_cns_rem);
}

// A caught note ends a Linux sleeper before its deadline with EINTR and the time
// left, and a native sleeper rides the note out to its deadline. A deadline
// already past returns 0 at once even with a note pending -- the opposite of
// pause()'s zero timeout -- and an absolute deadline of 0, tsleep's no-deadline
// sentinel, is a past deadline, never a sleep without one.
void test_clock_nanosleep_caught_note(void) {
    cns_set(false, false, CNS_LONG);
    struct Proc *lin = test_caught_proc(true);
    u64 l0 = timer_now_ns();
    struct test_caught_leg leg = test_caught_run(lin, cns_sleep, NULL, NULL, NULL, false);
    u64 leg_ns = timer_now_ns() - l0;
    u64 leg_rem = g_cns_rem;
    test_caught_proc_free(lin, &leg);

    cns_set(false, false, CNS_CTL);
    struct Proc *nat = test_caught_proc(false);
    u64 t0 = timer_now_ns();
    struct test_caught_leg ctl = test_caught_run(nat, cns_sleep, NULL, NULL, NULL, false);
    u64 ctl_ns = timer_now_ns() - t0;
    test_caught_proc_free(nat, &ctl);

    cns_set(false, false, CNS_LONG);
    struct Proc *pend = test_caught_proc(true);
    u64 e0 = timer_now_ns();
    struct test_caught_leg early = test_caught_run(pend, cns_sleep, NULL, NULL, NULL, true);
    u64 early_ns = timer_now_ns() - e0;
    u64 early_rem = g_cns_rem;
    test_caught_proc_free(pend, &early);

    cns_set(false, false, 0);
    struct Proc *now = test_caught_proc(true);
    struct test_caught_leg zero = test_caught_run(now, cns_sleep, NULL, NULL, NULL, true);
    test_caught_proc_free(now, &zero);

    cns_set(false, true, 0);
    struct Proc *sen = test_caught_proc(false);
    struct test_caught_leg sentinel = test_caught_run(sen, cns_sleep, NULL, NULL, NULL, false);
    test_caught_proc_free(sen, &sentinel);

    // The interrupt has no handler, so its post arms the terminate latch and
    // the sleep unwinds as a death. A peer could still revoke the latch before
    // the thread's tail, so the sleep must not return 0 short of its deadline.
    cns_set(false, false, CNS_LONG);
    struct Proc *dfl = test_caught_proc(true);
    bool dfl_set = dfl && viv_sigtab_set(dfl->sigtab, VIV_SIGNOTE_INTERRUPT, &g_cns_sig_dfl);
    u64 d0 = timer_now_ns();
    struct test_caught_leg death = test_caught_run(dfl_set ? dfl : NULL, cns_sleep, NULL, NULL,
                                                   NULL, true);
    u64 death_ns = timer_now_ns() - d0;
    u64 death_rem = g_cns_rem;
    test_caught_proc_free(dfl, &death);

    TEST_ASSERT(lin != NULL && nat != NULL && pend != NULL && now != NULL && sen != NULL &&
                dfl_set, "the Procs");
    TEST_ASSERT(leg.parked && leg.posted && leg.joined,
                "the Linux sleeper parked, the note posted, the sleep returned");
    TEST_ASSERT(leg.on_post, "a caught note ends the sleep before its deadline");
    TEST_EXPECT_EQ(leg.rc, -(long)T_E_INTR, "EINTR");
    // rem is the deadline less the clock at the note, and both ends of the
    // sleep lie inside the leg, so it is the request less at most the leg's
    // length: exact bounds, however slow the host.
    TEST_ASSERT(leg_rem > 0 && leg_rem < CNS_LONG,
                "with the time left, which is less than the request");
    TEST_ASSERT(leg_rem + leg_ns >= CNS_LONG,
                "and is the request less at most the time the leg took");
    TEST_ASSERT(ctl.parked && ctl.posted && ctl.joined,
                "control: the native sleeper parked, the note posted, the sleep returned");
    TEST_ASSERT(ctl.rode_out, "control: woken with the note pending, the native sleeper slept again");
    TEST_EXPECT_EQ(ctl.rc, 0L, "control: the native sleep ends on its deadline");
    TEST_ASSERT(ctl_ns >= CNS_CTL, "control: and not before it");
    TEST_ASSERT(early.posted && early.on_post && early.joined,
                "a note pending at entry ends the sleep at once");
    TEST_EXPECT_EQ(early.rc, -(long)T_E_INTR, "EINTR, the deadline still ahead");
    TEST_ASSERT(early_rem > 0 && early_rem <= CNS_LONG &&
                early_rem + early_ns >= CNS_LONG,
                "with all of the request left but the time the leg took");
    TEST_ASSERT(zero.posted && zero.on_post && zero.joined, "a zero sleep returned at once");
    TEST_EXPECT_EQ(zero.rc, 0L,
                   "a zero sleep with a note pending is 0: the expiry wins (pause's is EINTR)");
    TEST_ASSERT(!sentinel.parked && sentinel.on_post && sentinel.joined,
                "an absolute deadline of 0 has passed: no sleep without a deadline");
    TEST_EXPECT_EQ(sentinel.rc, 0L, "and it returns 0");
    TEST_ASSERT(!death.parked && death.on_post && death.joined,
                "a pending terminate note unwinds the sleep at once");
    TEST_EXPECT_EQ(death.rc, -(long)T_E_INTR,
                   "as EINTR, never a short 0 a surviving thread would read as a full sleep");
    TEST_ASSERT(death_rem > 0 && death_rem <= CNS_LONG && death_rem + death_ns >= CNS_LONG,
                "with the time left");
}

// The wall clock's offset while the step test runs; each leg restores it.
static u64 g_cnw_off0;
static u64 g_cnw_old_dl;

static void cnw_restore(void) {
    timer_reset_wallclock_anchor_ns(timer_now_ns() + g_cnw_off0);
}

static bool cnw_step_forward(void *arg) {
    (void)arg;
    timer_reset_wallclock_anchor_ns(timer_realtime_ns() + 60ull * CNS_SEC);
    return true;
}

// Step back, then outlast the monotonic deadline the instant had before the
// step: a sleeper the step did not reach returns at it.
static bool cnw_step_back(void *arg) {
    (void)arg;
    timer_reset_wallclock_anchor_ns(timer_realtime_ns() - 60ull * CNS_SEC);
    u64 dl = g_cnw_old_dl + 200 * CNS_MS;
    while (timer_now_ns() < dl) sched();
    return true;
}

static void cnw_release(void *arg) {
    (void)arg;
    cnw_restore();
}

// TIMER_ABSTIME on CLOCK_REALTIME follows the wall clock (POSIX): a step past
// the instant ends the sleep at once, and a step back sleeps on toward the
// instant's new place. A relative sleep never consults the wall clock, so a step
// leaves it alone. Native Procs: the note the fixture posts is ridden out.
void test_clock_nanosleep_wall_step(void) {
    // Without a clock chip the wall clock begins at 1970, and has no 60 s to step back.
    const u64 found = timer_wallclock_offset_ns_now();
    if (!rtc_present()) timer_reset_wallclock_anchor_ns(2000000000ull * CNS_SEC);
    g_cnw_off0 = timer_wallclock_offset_ns_now();

    // The instant is 1.5 s ahead, inside the fixture's 2 s release wait, so a
    // sleeper the step missed returns there late rather than stranded.
    cns_set(true, true, timer_realtime_ns() + 1500 * CNS_MS);
    struct Proc *fp = test_caught_proc(false);
    struct test_caught_leg fwd = test_caught_run(fp, cns_sleep, cnw_step_forward, NULL,
                                                 NULL, false);
    cnw_restore();
    test_caught_proc_free(fp, &fwd);

    cns_set(true, true, timer_realtime_ns() + 1 * CNS_SEC);
    g_cnw_old_dl = timer_now_ns() + 1 * CNS_SEC;
    struct Proc *bp = test_caught_proc(false);
    struct test_caught_leg back = test_caught_run(bp, cns_sleep, cnw_step_back, cnw_release,
                                                  NULL, false);
    cnw_restore();
    test_caught_proc_free(bp, &back);

    cns_set(true, false, 300 * CNS_MS);
    struct Proc *rp = test_caught_proc(false);
    u64 t0 = timer_now_ns();
    struct test_caught_leg rel = test_caught_run(rp, cns_sleep, cnw_step_forward, NULL,
                                                 NULL, false);
    u64 rel_ns = timer_now_ns() - t0;
    g_cnw_off0 = found;
    cnw_restore();
    test_caught_proc_free(rp, &rel);

    TEST_ASSERT(fp != NULL && bp != NULL && rp != NULL, "the Procs");
    TEST_ASSERT(fwd.parked && fwd.joined, "the absolute sleeper parked, then returned");
    TEST_ASSERT(!fwd.prepped && !fwd.posted && fwd.on_post,
                "a step past the instant ended the sleep at once");
    TEST_EXPECT_EQ(fwd.rc, 0L, "with 0: the instant has passed");
    TEST_ASSERT(back.parked && back.prepped,
                "after a step back the sleeper still slept, past its old deadline");
    TEST_ASSERT(back.posted && back.rode_out && !back.on_post,
                "control: the note was ridden out");
    TEST_ASSERT(back.joined, "the step forward to the true time ended it");
    TEST_EXPECT_EQ(back.rc, 0L, "with 0");
    TEST_ASSERT(rel.parked && rel.prepped, "a relative sleep slept on through the step");
    TEST_ASSERT(rel.joined, "and returned");
    TEST_EXPECT_EQ(rel.rc, 0L, "with 0 on its deadline");
    TEST_ASSERT(rel_ns >= 300 * CNS_MS, "which the step did not bring forward");
}

// ---------------------------------------------------------------------------
// The wall clock follows the clock chip (ARCH 22.6). The chip is the machine's own, and
// rtc_skew_for_test adds to what is read from it, as if it had run on alone.
// ---------------------------------------------------------------------------

static bool near_ns(u64 got, u64 want, u64 by) {
    return got + by >= want && got <= want + by;
}

// A machine may have no clock chip, or one whose interrupt its tree does not name.
static bool have_chip(void) {
    return test_board_has(rtc_present(), "a clock chip");
}
static bool have_chip_irq(u32 *intid, bool *level) {
    return have_chip() && test_board_has(rtc_alarm_line(intid, level), "a clock chip with an interrupt");
}

// What the chip's whole seconds, and the time between two reads, can make of a step.
#define CHIP_NEAR_NS (1500 * CNS_MS)

// The device tree names the chip's interrupt, and nobody can take it from the kernel. The
// CPU's timers have no shared line, so the same question gives none for them.
void test_clock_chip_interrupt(void) {
    u32 timers = 0, intid = 7;
    bool level = false;
    TEST_ASSERT(dtb_first_enabled("arm,armv8-timer", &timers), "premise: the tree has the CPU's timers");
    TEST_ASSERT(!dtb_node_spi(timers, gic_node(), &intid, &level), "a PPI is no answer");
    TEST_EXPECT_EQ(intid, 7u, "and what is refused writes nothing");
    if (!have_chip_irq(&intid, &level)) return;
    TEST_ASSERT(level, "a level, as the chip's line is");
    TEST_ASSERT(kobj_irq_intid_claimed(intid), "it is the kernel's");
    TEST_ASSERT(!irqfwd_reserve(intid), "and cannot be reserved twice");
}

// What a look does. The thread that looks once a minute starts after the suite.
void test_clock_look_steps_by_the_jump(void) {
    if (!have_chip()) return;
    u64 off0 = timer_wallclock_offset_ns_now();
    (void)timer_wallclock_look();
    TEST_EXPECT_EQ(timer_wallclock_offset_ns_now(), off0, "nothing happened: nothing changes");

    // Less than two seconds is the chip's whole seconds and no jump, both ways.
    rtc_skew_for_test(1);
    (void)timer_wallclock_look();
    u64 off1 = timer_wallclock_offset_ns_now();
    rtc_skew_for_test(0);
    (void)timer_wallclock_look();
    u64 off2 = timer_wallclock_offset_ns_now();

    // A sleeper to an instant on the wall clock hears of a step.
    struct Rendez r = RENDEZ_INIT;
    struct poll_waiter pw;
    poll_waiter_init(&pw, &r);
    timer_wallclock_step_register(&pw);
    rtc_skew_for_test(1000);
    (void)timer_wallclock_look();
    u64 off3 = timer_wallclock_offset_ns_now();
    bool told = pw.ready;
    poll_waiter_list_unregister(&pw);
    const struct vdso_clock *pg = pa_to_kva(page_to_pa(vdso_clock_burrow()->pages));
    u64 page = pg->wall_offset_ns;
    (void)timer_wallclock_look();
    u64 off4 = timer_wallclock_offset_ns_now();

    // The host's clock was set back.
    rtc_skew_for_test(0);
    (void)timer_wallclock_look();
    u64 off5 = timer_wallclock_offset_ns_now();

    // A chip that gives no time is no jump, and nor is its return.
    rtc_skew_for_test(-4000000000ll);
    bool none = rtc_now_seconds() == 0;
    (void)timer_wallclock_look();
    u64 off6 = timer_wallclock_offset_ns_now();
    rtc_skew_for_test(0);
    (void)timer_wallclock_look();
    u64 off7 = timer_wallclock_offset_ns_now();
    timer_reset_wallclock_anchor_ns(timer_now_ns() + off0);

    TEST_EXPECT_EQ(off1, off0, "one second ahead is no jump");
    TEST_EXPECT_EQ(off2, off0, "nor is one second back");
    TEST_ASSERT(near_ns(off3, off0 + 1000 * CNS_SEC, CHIP_NEAR_NS), "a jump steps the clock by as much");
    TEST_ASSERT(told, "and wakes who sleeps to an instant on it");
    TEST_EXPECT_EQ(page, off3, "and the page that programs read has it");
    TEST_EXPECT_EQ(off4, off3, "and a second look adds nothing");
    TEST_ASSERT(near_ns(off5, off0, CHIP_NEAR_NS), "a jump back steps it back");
    TEST_ASSERT(none, "the chip gives no time");
    TEST_EXPECT_EQ(off6, off5, "then nothing changes");
    TEST_EXPECT_EQ(off7, off5, "and nothing when it gives one again");
}

// Stops that are each too short for a step add up until they make one. What is left at the end
// is less than a step, and the chip's whole seconds.
void test_clock_look_adds_up_short_stops(void) {
    if (!have_chip()) return;
    u64 off0 = timer_wallclock_offset_ns_now();
    for (s64 s = 1; s <= 10; s++) {
        rtc_skew_for_test(s);
        (void)timer_wallclock_look();
    }
    u64 off1 = timer_wallclock_offset_ns_now();
    rtc_skew_for_test(0);
    timer_reset_wallclock_anchor_ns(timer_now_ns() + off0);
    TEST_ASSERT(near_ns(off1, off0 + 10 * CNS_SEC, 2 * CNS_SEC + CHIP_NEAR_NS),
                "ten stops of a second are ten seconds");
}

// A clock that somebody has set keeps its own difference to the chip, and one that is set after
// the machine stood still, before the look, is not stepped a second time.
void test_clock_look_leaves_a_set_clock(void) {
    if (!have_chip()) return;
    u64 off0 = timer_wallclock_offset_ns_now();
    timer_reset_wallclock_anchor_ns(timer_realtime_ns() + 3600 * CNS_SEC);
    u64 set = timer_wallclock_offset_ns_now();
    (void)timer_wallclock_look();
    u64 kept = timer_wallclock_offset_ns_now();
    rtc_skew_for_test(1000);
    (void)timer_wallclock_look();
    u64 both = timer_wallclock_offset_ns_now();

    rtc_skew_for_test(2000);
    timer_reset_wallclock_anchor_ns(timer_now_ns() + off0);
    u64 late = timer_wallclock_offset_ns_now();
    (void)timer_wallclock_look();
    u64 once = timer_wallclock_offset_ns_now();

    // Set while the chip gives no time: what it says when it is back is no jump either.
    rtc_skew_for_test(-4000000000ll);
    timer_reset_wallclock_anchor_ns(timer_now_ns() + off0);
    u64 blind = timer_wallclock_offset_ns_now();
    rtc_skew_for_test(3000);
    (void)timer_wallclock_look();
    u64 back = timer_wallclock_offset_ns_now();
    rtc_skew_for_test(4000);
    (void)timer_wallclock_look();
    u64 then = timer_wallclock_offset_ns_now();

    rtc_skew_for_test(0);
    timer_reset_wallclock_anchor_ns(timer_now_ns() + off0);
    TEST_ASSERT(near_ns(set, off0 + 3600 * CNS_SEC, CHIP_NEAR_NS), "an hour ahead");
    TEST_EXPECT_EQ(kept, set, "a look leaves the difference that somebody made");
    TEST_ASSERT(near_ns(both, set + 1000 * CNS_SEC, CHIP_NEAR_NS), "and a jump comes on top of it");
    TEST_EXPECT_EQ(once, late, "a clock that was set after the jump has it already");
    TEST_EXPECT_EQ(back, blind, "nor does a chip that was away bring one");
    TEST_ASSERT(near_ns(then, blind + 1000 * CNS_SEC, CHIP_NEAR_NS), "the next jump counts from there");
}

// The boot's anchor marks the chip as a setting does, so a stop in the machine's first minute
// is found by its first look.
void test_clock_anchor_marks_the_chip(void) {
    if (!have_chip()) return;
    u64 off0 = timer_wallclock_offset_ns_now();
    rtc_skew_for_test(-4000000000ll);
    timer_reset_wallclock_anchor_ns(timer_now_ns() + off0);   // no chip, no mark
    rtc_skew_for_test(0);
    timer_set_wallclock_anchor(rtc_now_seconds());
    u64 set = timer_wallclock_offset_ns_now();
    rtc_skew_for_test(1000);
    bool step = timer_wallclock_look();
    u64 then = timer_wallclock_offset_ns_now();
    rtc_skew_for_test(0);
    timer_reset_wallclock_anchor_ns(timer_now_ns() + off0);
    TEST_ASSERT(step, "the first look after the anchor finds the jump");
    TEST_ASSERT(near_ns(then, set + 1000 * CNS_SEC, CHIP_NEAR_NS), "and steps by it");
}

// A clock that has no time gets none from a jump, and a jump back never leads to a time before
// the epoch.
void test_clock_look_invents_no_time(void) {
    if (!have_chip()) return;
    u64 off0 = timer_wallclock_offset_ns_now();
    timer_reset_wallclock_anchor_ns(0);
    rtc_skew_for_test(1000);
    (void)timer_wallclock_look();
    u64 unknown = timer_wallclock_offset_ns_now();
    timer_reset_wallclock_anchor_ns(timer_now_ns() + 5 * CNS_SEC);
    u64 small = timer_wallclock_offset_ns_now();
    rtc_skew_for_test(0);
    (void)timer_wallclock_look();
    u64 kept = timer_wallclock_offset_ns_now();
    timer_reset_wallclock_anchor_ns(timer_now_ns() + off0);

    TEST_EXPECT_EQ(unknown, 0u, "a clock that nobody has set stays so");
    TEST_ASSERT(near_ns(small, 5 * CNS_SEC, CHIP_NEAR_NS), "five seconds after the epoch");
    TEST_EXPECT_EQ(kept, small, "a thousand seconds back from there is no time");
}

// The whole way: the chip's alarm, its interrupt, the wake, the look. And without the
// interrupt, as on a chip whose alarm does not come: the deadline, the look. A ring before
// that turn does not count for it.
void test_clock_alarm_rings_the_look(void) {
    u32 intid = 0;
    bool level = false;
    if (!have_chip_irq(&intid, &level)) return;
    u64 off0 = timer_wallclock_offset_ns_now();

    rtc_skew_for_test(1000);
    u64 t0 = timer_now_ns();
    bool one = clockwatch_turn(1);
    u64 took = timer_now_ns() - t0;
    u64 off1 = timer_wallclock_offset_ns_now();

    rtc_skew_for_test(0);
    bool held = gic_disable_irq(intid);
    t0 = timer_now_ns();
    bool two = clockwatch_turn(0);
    u64 late = timer_now_ns() - t0;
    u64 off2 = timer_wallclock_offset_ns_now();
    rtc_alarm_clear();
    bool back = gic_enable_irq(intid);

    rtc_skew_for_test(1000);
    bool three = clockwatch_turn(1);
    u64 off3 = timer_wallclock_offset_ns_now();
    rtc_skew_for_test(0);
    timer_reset_wallclock_anchor_ns(timer_now_ns() + off0);

    TEST_ASSERT(held && back, "premise: the interrupt was withheld for one turn");
    TEST_ASSERT(one, "the alarm rang");
    TEST_ASSERT(took < 2 * CNS_SEC, "and ended the sleep before its deadline");
    TEST_ASSERT(near_ns(off1, off0 + 1000 * CNS_SEC, CHIP_NEAR_NS), "the clock has the jump");
    TEST_ASSERT(!two, "no interrupt: the deadline ends the sleep");
    TEST_ASSERT(late >= CNS_SEC, "a second after the alarm's time");
    TEST_ASSERT(near_ns(off2, off0, CHIP_NEAR_NS), "and the look is the same");
    TEST_ASSERT(three, "the next alarm rings");
    TEST_ASSERT(near_ns(off3, off0 + 1000 * CNS_SEC, CHIP_NEAR_NS), "and has the next jump");
}

// A chip whose interrupt somebody else has, or nobody: the deadline alone ends the sleep, and
// the chip's alarm is not set, for its line would be raised and never lowered.
void test_clock_polling_leaves_the_alarm_alone(void) {
    if (!have_chip()) return;
    const u64 off0 = timer_wallclock_offset_ns_now();
    const struct rtc_alarm before = rtc_alarm_for_test(), off = { .at = 1, .on = 0 };
    const bool ours = clockwatch_alarm_ours_for_test(false);
    rtc_alarm_put_for_test(off);
    rtc_skew_for_test(1000);
    const bool rang = clockwatch_turn(0);
    const u64 off1 = timer_wallclock_offset_ns_now();
    const struct rtc_alarm after = rtc_alarm_for_test();
    rtc_skew_for_test(0);
    rtc_alarm_put_for_test(before);
    clockwatch_alarm_ours_for_test(ours);
    timer_reset_wallclock_anchor_ns(timer_now_ns() + off0);

    TEST_ASSERT(!rang, "the deadline ends the sleep");
    TEST_ASSERT(near_ns(off1, off0 + 1000 * CNS_SEC, CHIP_NEAR_NS), "and the look is the same");
    TEST_EXPECT_EQ(after.on, 0u, "the chip's interrupt is let out");
    TEST_EXPECT_EQ(after.at, 1u, "the chip's alarm is set");
}

// The runner's: the wall clock's offset as the suite found it, and after every test the
// chip's own time and that offset again. The clock follows the chip by whole seconds, so
// less than two are no step.
static u64 g_clock_off0;

void clock_test_note(void) { g_clock_off0 = timer_wallclock_offset_ns_now(); }

bool clock_test_release(void) {
    bool left = rtc_skew_for_test(0) != 0;
    if (left) (void)timer_wallclock_look();
    if (!near_ns(timer_wallclock_offset_ns_now(), g_clock_off0, CHIP_NEAR_NS)) {
        timer_reset_wallclock_anchor_ns(timer_now_ns() + g_clock_off0);
        left = true;
    }
    return left;
}

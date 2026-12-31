// ARM Generic Timer — EL1 virtual timer at fixed Hz (Lazarus W2; physical
// at P1-G -- see timer.h for why virtual: the physical timer is hypervisor-
// reserved under HVF on Apple Silicon).
//
// Driven by:
//   CNTFRQ_EL0   — counter frequency (Hz; shared by both timers)
//   CNTVCT_EL0   — virtual counter (always running)
//   CNTV_TVAL_EL0 — 32-bit signed decrementer; IRQ fires when it goes <= 0
//   CNTV_CTL_EL0  — bit 0 ENABLE, bit 1 IMASK, bit 2 ISTATUS (RO)
//
// The IRQ does not auto-clear — writing CNTV_TVAL_EL0 with a fresh
// reload value re-arms it; the GIC EOI handles the priority drop.
// IMASK stays clear; ENABLE stays set. ISTATUS reads as 1 while
// the timer is firing (we don't poll it because the GIC ack/EOI
// chain is the canonical path).
//
// The reload is computed at init time as `freq / hz` and cached. A
// freq of 62.5 MHz on QEMU virt + hz=1000 gives reload = 62500
// (well below the 32-bit range, no wraparound risk per fire).

#include "timer.h"
#include "rtc.h"

#include "gic.h"

#include <stdint.h>
#include <thylacine/dtb.h>
#include <thylacine/extinction.h>
#include <thylacine/poll.h>     // the wall-clock step list
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/types.h>
#include <thylacine/vdso.h>     // vdso_publish_wall (mirror the wall offset)
#include <thylacine/visibility.h>

// ---------------------------------------------------------------------------
// CNT* system-register accessors.
// ---------------------------------------------------------------------------

static inline u64 read_cntfrq_el0(void) {
    u64 v;
    __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}

static inline u64 read_cntvct_el0(void) {
    u64 v;
    // isb before the read so any prior store has retired before we
    // take the timestamp (per ARMv8 generic-timer access ordering).
    __asm__ __volatile__("isb\nmrs %0, cntvct_el0\n" : "=r"(v));
    return v;
}

static inline void write_cntv_tval_el0(u64 v) {
    __asm__ __volatile__("msr cntv_tval_el0, %0" :: "r"(v));
}

static inline void write_cntv_ctl_el0(u64 v) {
    __asm__ __volatile__("msr cntv_ctl_el0, %0\nisb\n" :: "r"(v));
}

#define CNTV_CTL_ENABLE     (1u << 0)
#define CNTV_CTL_IMASK      (1u << 1)
#define CNTV_CTL_ISTATUS    (1u << 2)

// ---------------------------------------------------------------------------
// State.
//
// `g_ticks` is `volatile` so a reader outside an IRQ-handler frame
// (e.g., a future scheduler tick deadline check that doesn't WFI)
// re-loads the value on each access instead of having it hoisted out
// of a loop. The IRQ handler is the sole writer; readers see a
// monotonic sequence (load of an aligned u64 is atomic on aarch64).
// `timer_busy_wait_ticks`'s WFI loop didn't need this strictly because
// the `"memory"` clobber on the wfi asm forces re-load, but the
// API-surface guarantee is what callers should be able to rely on.
// ---------------------------------------------------------------------------

static u32 g_intid;           // write-once before SMP, as the next
static u64 g_freq;            // CNTFRQ_EL0 in Hz, cached at init (write-once before SMP)
// freq / hz reload count. Write-once on the boot CPU in timer_init, BEFORE any
// secondary arms its timer -- the smp_init bring-up barrier + the release/acquire
// on g_secondary_preempt_enabled (smp.c) order it -- so every CPU's
// timer_arm_this_cpu() + per-tick re-arm reads it unsynchronized yet always sees
// the final value. A future dynamic-reprogram writer would need to add ordering.
static u64 g_reload;
// Monotonic tick counter -- BOOT CPU ONLY (#810). Post-#810 every CPU takes timer
// IRQs, but only cpu0 increments g_ticks: a single-writer timebase for
// timer_busy_wait_ticks + diagnostics that preserves the pre-#810 1 kHz rate with
// no multi-writer race. volatile so non-IRQ readers re-load each access.
static volatile u64 g_ticks;

// ---------------------------------------------------------------------------
// timer_init.
// ---------------------------------------------------------------------------

// TIMER_MIN_RELOAD / TIMER_MAX_RELOAD bound every reload (the periodic
// g_reload below AND the tickless one-shot delta); they moved to timer.h as
// the public clamp contract for timer_arm_oneshot_cnt -- see the rationale
// there.

u32 timer_intid(void) { return g_intid; }

bool timer_init(u32 hz) {
    if (hz == 0) return false;
    if (!dtb_timer_ppi(gic_node(), &g_intid))
        extinction("timer_init: the device tree does not name the virtual timer's interrupt");

    g_freq = read_cntfrq_el0();
    if (g_freq == 0) {
        // No counter frequency advertised — firmware should have set
        // CNTFRQ_EL0 (QEMU virt does; bare metal sometimes needs the
        // bootloader to). Fail loudly rather than divide by zero.
        extinction("timer_init: CNTFRQ_EL0 = 0");
    }
    if ((u64)hz > g_freq) return false;

    u64 reload = g_freq / (u64)hz;
    if (reload < TIMER_MIN_RELOAD)  return false;
    if (reload > TIMER_MAX_RELOAD)  return false;
    g_reload = reload;
    g_ticks  = 0;

    // Arm the boot CPU's timer. Each secondary arms its own (per-CPU
    // banked) timer once the production flag is up, from
    // smp_secondary_arm_tick_once (its idle loop's top or its first IPI).
    timer_arm_this_cpu();

    return true;
}

// Arm THIS CPU's banked physical timer using the reload computed by
// timer_init. CNTV_TVAL_EL0 / CNTV_CTL_EL0 are per-CPU banked, so the boot
// CPU's timer_init does NOT arm secondaries -- each CPU must call this to
// receive the preemptive scheduler tick. A secondary with no armed timer
// never preempts: a CPU-bound EL0 thread there monopolizes the CPU and
// starves co-runnable peers (I-8 / I-17 violation; #810). MUST run after
// timer_init has set g_reload (boot CPU); the EL1-phys-NS timer PPI must
// also be enabled on this CPU's redistributor (gic_enable_irq, per-CPU).
void timer_arm_this_cpu(void) {
    if (g_reload == 0)
        extinction("timer_arm_this_cpu before timer_init (g_reload unset)");
    write_cntv_tval_el0(g_reload);
    write_cntv_ctl_el0(CNTV_CTL_ENABLE);
}

#ifdef KERNEL_TESTS
void timer_disarm_this_cpu(void) {
    write_cntv_ctl_el0(0);
}

bool timer_enabled_this_cpu(void) {
    u64 v;
    __asm__ __volatile__("mrs %0, cntv_ctl_el0" : "=r"(v));
    return (v & CNTV_CTL_ENABLE) != 0;
}
#endif // KERNEL_TESTS

// ---------------------------------------------------------------------------
// Tickless idle one-shot (NO_HZ_IDLE; docs/TICKLESS-IDLE.md, #299).
//
// An idle CPU does not need the 1 kHz periodic re-arm: it arms a SINGLE shot
// to the nearest pending deadline (min'd with a backstop at TI-2) and parks,
// so a genuinely-idle CPU takes zero timer IRQs until there is real work --
// closing the HVF per-tick vmexit storm (idle 332% -> ~0). The periodic tick
// stays byte-unchanged for any RUNNING thread (the slice model, I-17, the
// tick-coupled tests). TI-1 lands the primitive; the idle loop wires it at
// TI-2, so nothing here changes behavior yet.
// ---------------------------------------------------------------------------

VISIBLE_IF_KERNEL_TESTS
u32 timer_oneshot_tval(u64 target_cnt, u64 now_cnt) {
    u64 delta = (target_cnt > now_cnt) ? (target_cnt - now_cnt) : 0;
    if (delta < TIMER_MIN_RELOAD) delta = TIMER_MIN_RELOAD;
    if (delta > TIMER_MAX_RELOAD) delta = TIMER_MAX_RELOAD;
    return (u32)delta;
}

void timer_arm_oneshot_cnt(u64 target_cnt) {
    if (g_reload == 0)
        extinction("timer_arm_oneshot_cnt before timer_init (g_reload unset)");
    u64 now = read_cntvct_el0();
    write_cntv_tval_el0(timer_oneshot_tval(target_cnt, now));
    write_cntv_ctl_el0(CNTV_CTL_ENABLE);
}

// ---------------------------------------------------------------------------
// IRQ handler.
// ---------------------------------------------------------------------------

#ifdef KERNEL_TESTS
// The counter at CPU 0's last tick, and the longest it has gone without one since it was asked.
static u64 g_tick_at_for_test, g_tick_gap_for_test;
// The tick first and then the counter: a tick that comes between the two reads would otherwise lie
// ahead of the time it is taken from.
static u64 tick_gap_now(void) {
    const u64 was = __atomic_load_n(&g_tick_at_for_test, __ATOMIC_ACQUIRE);
    const u64 now = read_cntvct_el0();
    const u64 most = __atomic_load_n(&g_tick_gap_for_test, __ATOMIC_RELAXED);
    const u64 gap = was && now > was ? now - was : 0;
    return gap > most ? gap : most;
}
u64 timer_longest_gap_ms_for_test(void) {
    const u64 gap = tick_gap_now();
    __atomic_store_n(&g_tick_gap_for_test, 0u, __ATOMIC_RELAXED);
    return g_freq ? gap * 1000ull / g_freq : 0;
}
#endif

void timer_irq_handler(u32 intid, void *arg) {
    (void)intid;
    (void)arg;
    // Re-arm THIS CPU's timer (CNTV_TVAL_EL0 is per-CPU banked; every CPU
    // with an armed timer re-arms its own). CNTV_CTL stays at ENABLE.
    write_cntv_tval_el0(g_reload);

    // g_ticks is the boot CPU's single-writer monotonic counter (the
    // timer_busy_wait_ticks timebase + diagnostics). Secondaries now also
    // tick (#810: per-CPU preemption), but they must NOT race g_ticks --
    // only the boot CPU increments it, preserving the pre-#810 timebase
    // and avoiding a multi-writer read-modify-write data race.
    if (smp_cpu_idx_self() == 0) g_ticks++;
#ifdef KERNEL_TESTS
    if (smp_cpu_idx_self() == 0) {
        __atomic_store_n(&g_tick_gap_for_test, tick_gap_now(), __ATOMIC_RELAXED);
        __atomic_store_n(&g_tick_at_for_test, read_cntvct_el0(), __ATOMIC_RELEASE);
    }
#endif

    // P2-Bc: scheduler tick. Charges current for what it ran; sets
    // need_resched if its slice is over so preempt_check_irq triggers a
    // context switch on IRQ-return. No-op before sched_init. Runs on
    // EVERY CPU's tick (per-CPU state); secondaries get it now too.
    sched_tick();
}

// ---------------------------------------------------------------------------
// Diagnostics + busy-wait.
// ---------------------------------------------------------------------------

u64 timer_get_ticks(void)   { return g_ticks; }
u64 timer_get_counter(void) { return read_cntvct_el0(); }
u64 timer_read_hz(void)     { return read_cntfrq_el0(); }
u32 timer_get_freq(void)    { return (u32)g_freq; }
// The FULL CNTVCT frequency -- the same u64 divisor timer_now_ns() uses. The
// vDSO page must seed this (NOT the u32-truncating timer_get_freq) so a reader's
// cnt/freq is bit-identical to SYS_CLOCK_GETTIME on any counter (vDSO audit F1).
u64 timer_freq_hz(void)     { return g_freq; }

// P5-tsleep: counter <-> nanosecond conversion. Both use the split
// (quotient, remainder) form: a flat `value * 1e9` would overflow u64
// within ~5 minutes at a 62.5 MHz counter, but the whole-units term
// stays small for centuries and the remainder term is bounded well
// below 2^63 (the remainder is < g_freq or < 1e9, times the other
// factor). g_freq == 0 only before timer_init — fail soft to 0.
u64 timer_now_ns(void) {
    if (g_freq == 0) return 0;
    u64 cnt = read_cntvct_el0();
    return (cnt / g_freq) * 1000000000ull
         + (cnt % g_freq) * 1000000000ull / g_freq;
}

VISIBLE_IF_KERNEL_TESTS
u64 timer_ns_to_counter_at(u64 ns, u64 freq_hz) {
    if (freq_hz == 0) return 0;
    u64 sec = ns / 1000000000ull;
    // CNTFRQ is 32 bits, so the product stays below 1e9 * 2^32 and fits.
    u64 sub = (ns % 1000000000ull) * freq_hz / 1000000000ull;
    if (sec > (~0ull - sub) / freq_hz) return ~0ull;
    return sec * freq_hz + sub;
}

u64 timer_ns_to_counter(u64 ns) {
    return timer_ns_to_counter_at(ns, g_freq);
}

// ---------------------------------------------------------------------------
// LS-K: wall clock (CLOCK_REALTIME).
//
// A single offset (epoch_ns - mono_ns_at_anchor) added to the monotonic clock
// yields the wall clock. One aligned u64: its load and its store are atomic on
// aarch64, so clock_gettime on any CPU reads a coherent value with no lock. The
// boot's write comes before smp_init, whose barrier orders it before any
// secondary's read; the later writers are the setter and the look, one at a time
// under g_wall_lock. 0 (no RTC) keeps realtime == monotonic (1970 + uptime, the
// honest "no wall clock" signal). See ARCH §22.6.
// ---------------------------------------------------------------------------
static u64 g_wallclock_offset_ns;   // CLOCK_REALTIME = timer_now_ns() + this

#ifdef KERNEL_TESTS
u64 timer_wallclock_offset_ns(u64 epoch_seconds, u64 mono_now_ns) {
    u64 epoch_ns = epoch_seconds * 1000000000ull;
    // Fail-soft on a 0 epoch (no RTC), AND on the implausible case epoch_ns <
    // mono_now (which would underflow the u64 subtraction). Production never
    // hits the latter -- rtc_read_epoch_seconds returns 0 or >= the 2020 floor,
    // whose epoch_ns (>= 1.5e18) dominates a boot-early mono -- but this public
    // helper must be total against any caller/test input (LS-K audit F4).
    if (epoch_seconds == 0 || epoch_ns < mono_now_ns)
        return 0;
    return epoch_ns - mono_now_ns;
}
#endif // KERNEL_TESTS

// Publish a fresh wall-clock offset. The boot anchor, the runtime re-anchor
// (SYS_CLOCK_SETTIME) and the look at the chip all land here, the first two from
// a full-nanosecond epoch (wallclock_publish_ns); what has to happen at every
// change belongs into wallclock_publish_offset. It is a single aligned u64, so the
// store is atomic on aarch64: a concurrent timer_realtime_ns on another CPU
// reads either the old or the new offset, each internally consistent. A clock
// step is a deliberate discontinuity, so the sub-microsecond skew between a
// reader's timer_now_ns() and a racing publish is semantically irrelevant --
// there is no second field to tear against, so no seqlock is needed (the LS-K
// single-u64 design is what makes the runtime setter SMP-safe by construction).
// Fail-soft (offset 0 -> realtime == monotonic) on a 0 epoch or the implausible
// epoch_ns < mono (which would underflow), mirroring timer_wallclock_offset_ns.
static void wallclock_publish_offset(u64 off) {
    __atomic_store_n(&g_wallclock_offset_ns, off, __ATOMIC_RELAXED);
    // Mirror into the vDSO clock page so userspace's syscall-free CLOCK_REALTIME
    // tracks the same offset. Null-safe before vdso_init (the boot anchor runs
    // first, then vdso_init seeds the page from timer_wallclock_offset_ns_now).
    vdso_publish_wall(off);
}

static void wallclock_publish_ns(u64 epoch_ns) {
    u64 mono = timer_now_ns();
    wallclock_publish_offset((epoch_ns == 0 || epoch_ns < mono) ? 0 : (epoch_ns - mono));
}

// How far the chip's time was ahead of the counter when the wall clock was last right: at
// its last setting, or at the last step. The two run at one rate, so the distance keeps,
// but for the chip's whole seconds -- until the machine stands still and only the chip runs
// on. A change too small for a step leaves the mark where it is: short stops add up, and the
// chip's rounding does not. All writers of the wall clock hold g_wall_lock, a leaf: a look
// adds to the offset that it has read.
static spin_lock_t g_wall_lock = SPIN_LOCK_INIT;
static s64  g_chip_ahead_ns;
static bool g_chip_marked;

// More than the chip's whole seconds and a late read can make of nothing.
#define WALL_JUMP_NS (2ll * 1000000000ll)

// False, and nothing written, if the chip gives no time.
static bool chip_ahead_ns(s64 *out) {
    u64 mono = timer_now_ns();
    u64 secs = rtc_now_seconds();
    if (secs == 0) return false;
    *out = (s64)(secs * 1000000000ull) - (s64)mono;
    return true;
}

// The wall clock is being set. Without the chip's time there is no mark, and the next look
// that finds the chip makes one and steps nothing. g_wall_lock HELD.
static void chip_mark_locked(void) {
    g_chip_marked = chip_ahead_ns(&g_chip_ahead_ns);
}

void timer_set_wallclock_anchor(u64 epoch_seconds) {
    // Byte-equivalent to the prior timer_wallclock_offset_ns(epoch_seconds, now)
    // path: the helper computed epoch_seconds*1e9 - now with the same fail-soft.
    // epoch_seconds comes from the RTC (0 or >= the 2020 floor), so the multiply
    // stays well inside u64.
    irq_state_t s = spin_lock_irqsave(&g_wall_lock);
    chip_mark_locked();
    wallclock_publish_ns(epoch_seconds * 1000000000ull);
    spin_unlock_irqrestore(&g_wall_lock, s);
}

// The sleepers whose deadline is an instant on the wall clock (VIVARIUM 6.29:
// clock_nanosleep with TIMER_ABSTIME on CLOCK_REALTIME). Each counts toward a
// monotonic deadline derived through the offset, so a re-anchor must wake it
// to derive again.
static struct poll_waiter_list g_wallclock_step_waiters = POLL_WAITER_LIST_INIT;

void timer_wallclock_step_register(struct poll_waiter *pw) {
    poll_waiter_list_register(&g_wallclock_step_waiters, pw);
}

// Runtime re-anchor (SYS_CLOCK_SETTIME, net-7a) at full-nanosecond granularity.
// A distinct name from the boot anchor gives the audit-trigger surface a clean
// hook; the publish is the same single atomic store. CLOCK_MONOTONIC
// (timer_now_ns) is untouched. The caller (sys_clock_settime_handler) bounds
// epoch_ns so the seconds*1e9 + nsec composition cannot overflow.
//
// The step list is woken AFTER the publish. A sleeper hooks itself on before it
// reads the offset, so it either reads the new offset or is on the list this
// walk wakes (register-then-observe, I-9). Every runtime step comes through
// here or through timer_wallclock_look. The boot anchor does not: it runs before
// any process can sleep on the wall clock.
//
// The chip is marked anew: who sets the clock knows the time, so a jump of the chip
// that no look has seen yet is in it already, and must not be added a minute later.
// One case breaks this: a time that was measured before the machine stood still and is
// set after it, as a time server's answer can be. The clock is then behind by the stop
// until somebody sets it again, since nothing tells the kernel when a time was measured.
void timer_reset_wallclock_anchor_ns(u64 epoch_ns) {
    irq_state_t s = spin_lock_irqsave(&g_wall_lock);
    chip_mark_locked();
    wallclock_publish_ns(epoch_ns);
    spin_unlock_irqrestore(&g_wall_lock, s);
    poll_waiter_list_wake(&g_wallclock_step_waiters);
}

// The step is the jump and not the chip's time: a clock that somebody has set keeps its
// own difference to the chip. A clock that nobody knows (offset 0) stays so.
bool timer_wallclock_look(void) {
    irq_state_t s = spin_lock_irqsave(&g_wall_lock);
    u64 off   = __atomic_load_n(&g_wallclock_offset_ns, __ATOMIC_RELAXED);
    s64 ahead = 0;
    bool step = false;
    if (!g_chip_marked) {
        chip_mark_locked();
    } else if (off != 0 && chip_ahead_ns(&ahead)) {
        s64 jump = ahead - g_chip_ahead_ns;
        step = jump > WALL_JUMP_NS || (jump < -WALL_JUMP_NS && off > (u64)-jump);
        if (step) {
            g_chip_ahead_ns = ahead;
            wallclock_publish_offset(off + (u64)jump);
        }
    }
    spin_unlock_irqrestore(&g_wall_lock, s);
    if (step) poll_waiter_list_wake(&g_wallclock_step_waiters);
    return step;
}

u64 timer_realtime_ns(void) {
    return timer_now_ns()
         + __atomic_load_n(&g_wallclock_offset_ns, __ATOMIC_RELAXED);
}

u64 timer_wallclock_offset_ns_now(void) {
    return __atomic_load_n(&g_wallclock_offset_ns, __ATOMIC_RELAXED);
}

void timer_busy_wait_ticks(u64 n) {
    // g_ticks is cpu0's, and before smp_enable_secondary_preemption a secondary has
    // no tick of its own to end its WFI, so off cpu0 this waits for ever.
    if (smp_cpu_idx_self() != 0)
        extinction("timer_busy_wait_ticks off the boot CPU");
    spin_waits();
    u64 target = g_ticks + n;
    while (g_ticks < target) {
        __asm__ __volatile__("wfi" ::: "memory");
    }
}

// CNTKCTL_EL1: EL0PCTEN (bit 0) gates EL0 reads of CNTPCT_EL0; EL0VCTEN
// (bit 1) gates CNTVCT_EL0. Reset value undefined, so the whole register is
// written: of its other bits, EL0VTEN would give every program the timer that
// is this kernel's tick, to stop it.
// We enable BOTH: the kernel timebase is now the virtual counter (the
// virtual timer is hypervisor-safe -- see the file header), so userspace
// should read CNTVCT_EL0 (EL0VCTEN); EL0PCTEN stays set too since the
// physical counter is readable at EL1/EL0 where available and costs
// nothing. Under HVF the virtual counter may carry a non-zero CNTVOFF, so
// EL0 + kernel must agree on the same (virtual) timebase -- they do.
#define CNTKCTL_EL0PCTEN  (1ull << 0)
#define CNTKCTL_EL0VCTEN  (1ull << 1)

void timer_enable_el0_counter_access(void) {
    __asm__ __volatile__("msr cntkctl_el1, %0\nisb\n" :: "r"(CNTKCTL_EL0PCTEN | CNTKCTL_EL0VCTEN));
}

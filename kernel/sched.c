// Scheduler dispatch and the Plan 9 sleep/wakeup layer over Rendez (ARCH 8.4,
// 8.12).
//
// State model:
//   - Each CPU owns a struct CpuSched: one run tree per band (INTERACTIVE /
//     NORMAL / IDLE), each a list sorted ascending by vd_t; a pinned idle
//     thread, so the CPU always has a current thread; and the lock that guards
//     them.
//   - The highest band with a runnable thread wins; within a band, the
//     minimum vd_t, which is the time the thread's slice was granted.
//   - On yield (sched() with prev->state == RUNNING): prev is granted a new
//     slice, which puts it behind every runnable thread of its band, and goes
//     back into the tree.
//   - On block (sched() with prev->state set to SLEEPING by the caller first):
//     prev stays out of every tree until wakeup() or ready() puts it back. It
//     keeps its key and what is left of its slice, or, with nothing left, is
//     granted a new one here.
//
// The key is not yet EEVDF's weighted virtual deadline (vd_t = ve_t + slice x
// W_total / w_self); with one weight and one slice length the two sort alike.
// The weighted math and the latency bound I-17 names are a design target, not
// built.
//
// SMP (ARCH 8.4.1-8.4.5): ready() places a thread through select_target_cpu
// and kicks the target with an IPI; a CPU whose trees are empty pulls from a
// peer (balance_pull, which is try_steal). The on_cpu protocol carries the
// switch: set under the CPU's lock before cpu_switch_context, cleared with a
// RELEASE store by the resuming thread's finish_task_switch, and spun on by
// wakeup() and thread_free before they touch a thread mid-switch. The run-tree
// lock is held across the whole switch.
//
// Preemption: each CPU's tick, and a cross-CPU placement, set that CPU's
// need_resched; preempt_check_irq switches on the way out of an IRQ unless the
// thread holds a spinlock (#360), is inside a syscall body (ARCH 8.12: deferred
// to the EL0-return tail), or is not RUNNING. Kernel threads stay preemptible.

#include <thylacine/dtb.h>
#include <thylacine/extinction.h>
#include <thylacine/notes.h>    // LS-5c: thread_die_pending (the widened #811 predicate)
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/spinlock.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/visibility.h>
#include <atomic_lse.h>   // t_atomic_fetch_add_relaxed_u32 (W1.5 LSE-patchable)

#include "../arch/arm64/mmu.h"      // sched_leave_addrspace: the root that maps nothing
#include "../arch/arm64/asid.h"     // RW-1 B-F1: asid_resolve (context-switch ASID pre-hook).
#include "../arch/arm64/exception.h" // #214 F1: exception_sync_depth_reset_this_cpu at the switch
#include "../arch/arm64/hwdebug.h"  // 8a-2b: hwdebug_switch_in (context-switch HW-breakpoint install).
#include "../arch/arm64/gic.h"      // P3-G: gic_send_ipi for ready/wakeup wake-idle-peer.
#include "../arch/arm64/timer.h"    // P5-tsleep: counter read + ns->counter conversion.
#include "../arch/arm64/uart.h"     // DEBUG (#857): sched_dump_runnable diagnostic.

// P2-Cd: per-CPU sched state. Each CPU owns its own band-indexed run
// tree, init flag, and idle-thread pointer. This
// replaces the global singletons used at P2-Ba..Cc — each CPU now
// dispatches independently against its own queue, and ready() inserts
// into THIS CPU's tree (cross-CPU placement and work-stealing land at
// P2-Ce).
//
// All accesses index by `smp_cpu_idx_self()` (which reads MPIDR_EL1.
// Aff0). Writes to a foreign CPU's slot are not yet supported and
// would require coordinated IPIs (P2-Cdc).
struct CpuSched {
    // P2-Ce: per-CPU run-tree lock. Acquired by ready()/sched()/
    // the test claim on THIS CPU; acquired via try_lock by
    // peer CPUs during work-stealing. Cross-CPU lock acquisition uses
    // try_lock only — if a peer is already in its critical section
    // (insert/remove/pick), the stealer moves on rather than block.
    spin_lock_t    lock;
    struct Thread *run_tree[SCHED_BAND_COUNT];
    // How many threads each band's tree holds, written under `lock` by
    // insert_sorted and unlink. The diagnostic counts read these without the
    // lock rather than walk a tree whose threads a peer may be freeing.
    u32            nr_queued[SCHED_BAND_COUNT];
    bool           initialized;
    bool           tick_armed;       // this secondary's tick runs (timer_base_here)
    struct Thread *idle;             // Per-CPU idle thread. CPU 0 = kthread.

    // P2-Ce: finish_task_switch handoff. Set by prev's sched right
    // before cpu_switch_context: "this is the lock the resuming
    // thread should release." Read by the resuming thread (in its
    // own frame's post-cpu_switch_context resume path, OR in
    // thread_trampoline for fresh threads). The destination CPU's
    // cs.pending_release_lock is what gets read — which is exactly
    // the lock prev held on this CPU when it switched away. Cross-
    // CPU thread migration (work-stealing) doesn't break this:
    // whoever switched TO us on the current CPU set the field
    // correctly for our resume.
    spin_lock_t   *pending_release_lock;

    // P2-Cf: clear-on_cpu handoff. Set by prev's sched right before
    // cpu_switch_context to point at prev (the thread being switched
    // away from on this CPU). Read by the destination CPU's resume
    // path (the thread that's coming on-CPU here) to clear prev's
    // on_cpu flag — signaling to a wakeup() spinner that prev is
    // fully switched out and safe to transition.
    struct Thread *prev_to_clear_on_cpu;

    // P3-G: WFI signaling for cross-CPU wake. Means "this CPU's current thread
    // is its idle" (ARCH 8.4.5): set TRUE by THIS CPU's idle loop before its
    // `wfi`, cleared after WFI exits, AND maintained by sched() = (next==idle) at
    // every switch (the F7 accuracy fix -- a CPU running stolen work no longer
    // looks idle). Read by PEER CPUs in `sched_notify_idle_peer()` to identify a
    // wake target.
    //
    // Race semantics: peer's read can stall behind this CPU's wfi-exit clear,
    // causing a spurious IPI to a CPU that just woke up. The IPI handler is a
    // no-op + count, so the spurious IPI is harmless. It is set by a release behind
    // the clearing of `called` (mark_idle), and read by an acquire where that is
    // read too; elsewhere a single load with no derived data.
    //
    // SMP redesign: cpu0 now has a real in-tree idle (bootcpu_idle) running the
    // same idle loop as the secondaries, so cpu0's flag toggles like any other
    // CPU's (the old "boot CPU stays FALSE forever" no longer holds). And since
    // #868 cpu0 ATTACHES IPI_RESCHED (smp_boot_cpu_ipi_init), so a peer's notify
    // wakes cpu0's idle immediately like any secondary -- cpu0 is a full SGI peer
    // (TI-2: cpu0's idle arms a ONE-SHOT, not the 1 kHz periodic; #868's reliable
    // IPI is the wake, and the one-shot's re-poll would heal a dropped one within
    // 4 to 128 ms, struct idle_sleep). Modeled in `scheduler.tla` by `EnterWFI` +
    // `IPI_Deliver`-clears-`wfi[dst]`.
    volatile bool  idle_in_wfi;

    // HMP foundation (#864, ARCH §8.4.4): this CPU's normalized capacity class
    // in [0, SCHED_CAPACITY_SCALE], parsed from the DTB's capacity-dmips-mhz by
    // sched_capacity_init (boot CPU, once). SCHED_CAPACITY_SCALE on a uniform
    // topology (QEMU virt / RPi) -- where the placement policy is inert. Set
    // once at boot, never mutated thereafter (read-only data after init), so a
    // plain field with the boot-time publish barrier suffices.
    u32            capacity;

    // prowl-3a (docs/PROWL-DESIGN.md section 3.4; I-8/I-17 untouched): cumulative
    // ns THIS CPU spent parked in the idle loop -- the per-CPU meter denominator
    // for /ctl/cpu (utilization = 1 - d(idle_ns)/d(wall) across polls). One word, so
    // that a reader on another CPU sees a park that is under way and never one that
    // counts twice or not at all as it ends: twice the ns, and while the CPU is parked
    // twice (the ns less the clock at the park's start), plus 1 (idle_clock_at). Only
    // this CPU's idle writes it, and never migrates.
    u64            idle_clock;

    // V-4c-2b (docs/VIVARIUM.md section 6.17): context switches performed ON
    // this CPU -- the kernel source for the diorama's /proc/stat `ctxt`. Stamped
    // at the SAME single switch chokepoint as prowl's per-thread nsched, from
    // the `cs` already in hand, so it costs one store to a line this CPU is
    // already writing. Single-writer per CPU (the switching CPU owns its own
    // slot); a cross-CPU reader (devctl) __atomic_loads it, RELAXED, exactly as
    // for idle_clock. READ-ONLY telemetry: no scheduling decision reads it, so
    // I-8 / I-17 / the EEVDF math are untouched (the prowl-3a discipline).
    u64            nctxt;

    // Only this CPU's idle reads or writes it, with IRQs masked.
    struct idle_sleep sleep;

    // When another CPU first called this one to come for work since it last marked itself
    // idle, or 0. Whoever calls it writes this before the interrupt; only the marking clears
    // it. So one that is marked and called has an interrupt on its way, and one that was
    // called a while ago does not come. It is not called again, and nothing more is placed on
    // it (specs/sched_call.tla). One that lets a deadline of its own pass was called before
    // any of them, by its timer, and whoever finds that writes a time as long ago as that
    // (note_late_peers).
    u64            called;

    // When this CPU last ran as far as another can tell: its last tick, or the end of its
    // last sleep.
    u64            ran;

    // This CPU is looking at the deadlines and has come late for that: one of its own is long
    // past, or it was called a while before it came (timerwait_tick). What it wakes by this look
    // it gives away. `late_at`: when it had last done so. For SCHED_CALL_NS from then on it takes
    // nothing from a CPU that was called just now, for that may be on its way. Both are this
    // CPU's alone, with IRQs masked.
    bool           came_late;
    u64            late_at;
};

static struct CpuSched g_cpu_sched[DTB_MAX_CPUS];

// HMP foundation (#864, ARCH §8.4.4): true iff the DTB declared a
// heterogeneous topology (some CPU's capacity-dmips-mhz differs). Set once by
// sched_capacity_init on the boot CPU; read by select_target_cpu. FALSE on
// QEMU virt / RPi (uniform), so the capacity-aware placement is inert and
// ready() preserves the pre-#864 "enqueue on the waking CPU" behavior exactly.
//
// #866 F3: this flag is the RELEASE/ACQUIRE publish point for the per-CPU
// `capacity` stamps. sched_capacity_init writes every capacity (plain) then
// RELEASE-stores this flag; select_target_cpu ACQUIRE-loads it FIRST and only
// touches `capacity` when it reads true -- so a cross-CPU reader that sees a
// heterogeneous topology is guaranteed to see the finished capacity stores
// (never a torn/stale capacity). Dormant on the uniform v1.0 targets (the
// acquire short-circuits to prev before any capacity read), but correct for
// the day a real heterogeneous DTB activates it.
static bool g_sched_hetero;

// Placement misfit threshold (percent of a CPU's capacity). A task whose util
// exceeds this fraction of its prev CPU's capacity is a "misfit" and is biased
// toward a higher-capacity CPU. A v1.0 placeholder -- the empirical misfit
// tuning is deferred to real heterogeneous hardware (ARCH §8.4.4). Only
// consulted on a declared-heterogeneous topology (g_sched_hetero), so inert at
// v1.0 on the uniform targets.
#define SCHED_MISFIT_PCT  80u

// HMP foundation (#864): util EWMA shift. util ramps toward SCHED_CAPACITY_-
// SCALE while a thread runs (accrue, sched_tick) and decays toward 0 while it
// is blocked (sched() SLEEPING path), each step moving 1/2^SHIFT of the gap.
// A simple, cheap estimator; the tuned PELT geometric series (y^32 window) is
// the deferred EAS work (ARCH §8.4.4). Read by placement only when hetero.
#define SCHED_UTIL_SHIFT  3u

// Forward declarations: sched_in_cpu_tree and sched_remove_from_cpu_for_test
// (HMP section) read in_run_tree and unlink, which are defined further down
// with the run-tree helpers.
#ifdef KERNEL_TESTS
static bool in_run_tree(struct CpuSched *cs, struct Thread *t);
#endif
static void unlink(struct CpuSched *cs, struct Thread *t);
static bool cpu_has_queued_work(struct CpuSched *cs);

// P2-Cd: per-CPU preemption signal. Each CPU's timer IRQ sets its own slot
// (sched_tick); preempt_check_irq on the same CPU reads + clears it. #866 F1
// adds ONE cross-CPU producer: ready_on's cross-CPU placement sets the TARGET
// CPU's slot so a busy target reschedules and considers the just-placed thread
// at its next preempt_check_irq (otherwise the placed misfit thread waits up to
// a full slice -- the I-17/I-8 leak the audit found). The target is the sole
// consumer. Accesses are RELAXED atomics: the flag is a hint, and the actual
// reschedule is driven by an IRQ (timer or the paired IPI), which carries its
// own barriers; a late/lost observation only defers to the next tick, never a
// correctness loss. Volatile alone would be a data race now that a peer writes.
static u8 g_need_resched[DTB_MAX_CPUS];

// #360: the per-THREAD plain-spinlock hold count bodies (spinlock.h has the
// discipline + declarations; thread.h has the per-thread-over-per-CPU
// rationale). Out-of-line because spinlock.h cannot see struct Thread
// (thread.h includes spinlock.h for wait_lock). Pre-thread boot (TPIDR_EL1
// not yet parked) skips counting -- that code runs single-CPU with IRQs
// masked, so it needs no gate. The __builtin_return_address(0) here is the
// caller of the inlined spin_lock/spin_unlock -- the lock site.
//
// PERMANENT #360 diagnostics (audit F4: both caught real bugs during
// bring-up -- the first-cut per-CPU tear AND a counted release of the raw
// acquire -- and the underflow check is the ONLY detector of the counted/raw
// mismatch class): a per-CPU outer-acquire breadcrumb (recorded on this
// thread's 0->1 transition; racy only in windows that don't matter for a
// diagnostic) printed by sched()'s assert, and an underflow extinction
// naming an unbalanced release at its own site. Cost: one predictable
// branch per unlock + one store per OUTERMOST acquire.
static volatile u64 g_spin_outer_acquire[DTB_MAX_CPUS];

#ifdef KERNEL_TESTS
static bool (*volatile g_send_ipis)(u32 cpus, u32 sgi_intid) = gic_send_ipis;
bool sched_sender_for_test(bool (*send)(u32 cpus, u32 sgi_intid)) {
    bool had = g_send_ipis != gic_send_ipis;
    g_send_ipis = send ? send : gic_send_ipis;
    return had;
}
#endif

// Out of line, with the sending as its last act: whoever may have to send, in every wait for a
// lock too, keeps nothing on the stack for it. The end of a wake is in the deepest chain of a
// kernel stack, and once more in the interrupt on top (tools/check-kernel-stack.py).
static __attribute__((noinline)) void interrupt_cpus(u32 cpus) {
#ifdef KERNEL_TESTS
    (void)g_send_ipis(cpus, IPI_RESCHED);
#else
    (void)gic_send_ipis(cpus, IPI_RESCHED);
#endif
}

// Behind a load that saw one owed. An interrupt handler in between may have sent the same. One
// interrupt for all of them: each was noted as called when the call was made, and with one for
// each a host that stops this CPU at the first leaves the others asleep and passed over.
static void send_owed(struct Thread *t) {
    u8 owed = t->calls_owed;
    t->calls_owed = 0;
    if (owed) interrupt_cpus(owed);
}

// Have other CPUs look at what there is for them. In a guest an interrupt is a way out to the
// host, and a busy one runs something else then: a lock that this CPU holds is held for as long,
// and the thread that was woken needs it to leave its wait. So the interrupt goes out when the
// last lock is let go (spin_preempt_dec), or ahead of a wait for one (spin_waits). Until then
// nothing switches this thread out, and a caller with IRQs masked and no lock sends at once: no
// call waits for a thread that does not run.
//
// A handler counts from what it found (irq_locks), and has sent all of its own when it ends.
// The code that it interrupted may hold its lock for long, or wait for a CPU that is not run.
// What that code owes goes out with the handler's last lock too. A tick always takes one: so a
// hold with IRQs on delays a call by a tick at most.
_Static_assert(DTB_MAX_CPUS <= 8, "struct Thread's calls_owed has a bit for each CPU");
void sched_call_cpus(u32 cpus) {
    struct Thread *t = current_thread();
    if (t && t->magic == THREAD_MAGIC && t->preempt_count > t->irq_locks)
        t->calls_owed |= (u8)cpus;
    else
        interrupt_cpus(cpus);
}

// Around what an interrupt has a handler do. Handlers do not nest.
void sched_irq_enter(void) {
    struct Thread *t = current_thread();
    if (t && t->magic == THREAD_MAGIC) t->irq_locks = (u8)t->preempt_count;
}
void sched_irq_leave(void) {
    struct Thread *t = current_thread();
    if (t && t->magic == THREAD_MAGIC) t->irq_locks = 0;
}

void spin_preempt_inc(void) {
    struct Thread *t = current_thread();
    if (!t || t->magic != THREAD_MAGIC) return;
    if (t->preempt_count++ == 0u) {
        unsigned cpu = smp_cpu_idx_self();
        if (cpu < DTB_MAX_CPUS)
            g_spin_outer_acquire[cpu] =
                (u64)(uintptr_t)__builtin_return_address(0);
    }
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
}

void spin_preempt_dec(void) {
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    struct Thread *t = current_thread();
    if (!t || t->magic != THREAD_MAGIC) return;
    if (t->preempt_count == 0u)   // #360: unbalanced release (see above)
        extinction_with_addr(
            "spin_unlock without a counted lock (preempt underflow)",
            (uintptr_t)__builtin_return_address(0));
    if (t->calls_owed && t->preempt_count - 1u == t->irq_locks) send_owed(t);
    t->preempt_count--;
}

void spin_waits(void) {
    struct Thread *t = current_thread();
    if (t && t->magic == THREAD_MAGIC && t->calls_owed) send_owed(t);
}

// spinlock.h's leaf discipline. Written only by the holder, between its
// counted acquire and release, so no other CPU touches this CPU's slot.
static u32 g_spin_leaf_depth[DTB_MAX_CPUS];

void spin_leaf_enter(void) {
    unsigned cpu = smp_cpu_idx_self();
    if (cpu < DTB_MAX_CPUS) g_spin_leaf_depth[cpu]++;
}

void spin_leaf_exit(void) {
    unsigned cpu = smp_cpu_idx_self();
    if (cpu >= DTB_MAX_CPUS) return;
    if (g_spin_leaf_depth[cpu] == 0u)
        extinction_with_addr("spin_leaf_exit without a leaf hold",
                             (uintptr_t)__builtin_return_address(0));
    g_spin_leaf_depth[cpu]--;
}

void spin_leaf_refuse(const char *who) {
    // A thread holding no counted lock holds no leaf, and may migrate, so this
    // CPU's depth would be a stranger's. One that holds any lock is pinned
    // here, so the depth is its own.
    struct Thread *t = current_thread();
    if (t && t->magic == THREAD_MAGIC && t->preempt_count == 0u) return;
    unsigned cpu = smp_cpu_idx_self();
    if (cpu < DTB_MAX_CPUS && g_spin_leaf_depth[cpu] != 0u) extinction(who);
}

// #361 (audit-360 F2): the extinction tail of the EL0-return leak detector.
// The fast-path check (t->preempt_count != 0) is inlined at
// el0_return_die_check (kernel/proc.c) -- this out-of-line body exists only
// to read the sched-private outer-acquire breadcrumb on the never-taken
// path, keeping the per-EL0-return cost at one load + a predictable branch.
void sched_report_el0_leak(void) {
    unsigned cpu = smp_cpu_idx_self();
    extinction_with_addr(
        "counted spinlock leaked to EL0 return (acquire/release mismatch)",
        cpu < DTB_MAX_CPUS ? (uintptr_t)g_spin_outer_acquire[cpu] : 0);
}

static inline void need_resched_set(unsigned cpu) {
    if (cpu < DTB_MAX_CPUS)
        __atomic_store_n(&g_need_resched[cpu], 1u, __ATOMIC_RELAXED);
}
static inline void need_resched_clear(unsigned cpu) {
    if (cpu < DTB_MAX_CPUS)
        __atomic_store_n(&g_need_resched[cpu], 0u, __ATOMIC_RELAXED);
}
static inline bool need_resched_pending(unsigned cpu) {
    return cpu < DTB_MAX_CPUS &&
           __atomic_load_n(&g_need_resched[cpu], __ATOMIC_RELAXED) != 0u;
}

static inline struct CpuSched *this_cpu_sched(void) {
    unsigned idx = smp_cpu_idx_self();
    if (idx >= DTB_MAX_CPUS) extinction("this_cpu_sched: cpu idx out of range");
    return &g_cpu_sched[idx];
}

void sched_init(unsigned cpu_idx) {
    if (cpu_idx >= DTB_MAX_CPUS)
        extinction("sched_init: cpu_idx out of range");
    struct CpuSched *cs = &g_cpu_sched[cpu_idx];
    if (cs->initialized) extinction("sched_init called twice for the same cpu");
    if (!current_thread())
        extinction("sched_init before this CPU's idle thread is parked in TPIDR_EL1");

    spin_lock_init(&cs->lock);
    for (unsigned b = 0; b < SCHED_BAND_COUNT; b++) {
        cs->run_tree[b]  = NULL;
        cs->nr_queued[b] = 0;
    }
    cs->idle         = current_thread();   // CPU's idle thread = first
                                           // thing parked in TPIDR_EL1
                                           // before sched_init runs.
    // #801/F6: published to other CPUs by per_cpu_main's `dsb sy` after
    // sched_init returns (smp.c); a secondary's try_steal / sched read of a
    // peer's `initialized` relies on that barrier as the acquire side, so the
    // plain store suffices. If that dsb is ever removed, make this a RELEASE
    // store + the peer reads ACQUIRE loads.
    cs->initialized  = true;
}

#ifdef KERNEL_TESTS
struct Thread *sched_idle_thread(unsigned cpu_idx) {
    if (cpu_idx >= DTB_MAX_CPUS) return NULL;
    return g_cpu_sched[cpu_idx].idle;
}
#endif // KERNEL_TESTS

// ============================================================================
// HMP foundation (#864, ARCH §8.4.4): per-CPU capacity + capacity-aware
// placement. The placement POLICY is separated from the enqueue MECHANISM
// (ready_on, below) per ARCH §8.4.3. The two PURE functions
// (sched_capacity_normalize + sched_place_by_capacity) hold the load-bearing
// logic and are unit-tested against a synthetic asymmetric DTB; the safety of
// ANY placement is the composition result proved by specs/sched_alpha.tla
// (Place picks the target non-deterministically). The EMPIRICAL EAS tuning
// (PELT decay constants, energy model, schedutil/DVFS, misfit thresholds) is
// deferred to real heterogeneous hardware -- unverifiable on QEMU/HVF (the
// "verification boundary", ARCH §8.4.4). On the uniform v1.0 targets this
// whole layer is inert: g_sched_hetero is false, so select_target_cpu returns
// the prev CPU and ready() behaves exactly as it did before #864.
// ============================================================================

VISIBLE_IF_KERNEL_TESTS
bool sched_capacity_normalize(const u32 *raw_dmips, unsigned n, u32 *out_caps) {
    if (!raw_dmips || !out_caps || n == 0) return false;

    // Max declared raw value across the present cpus.
    u32 max_raw = 0;
    for (unsigned i = 0; i < n; i++)
        if (raw_dmips[i] > max_raw) max_raw = raw_dmips[i];

    if (max_raw == 0) {
        // No CPU declared capacity-dmips-mhz -- the QEMU-virt / homogeneous
        // case. Every CPU is the default full capacity; not heterogeneous.
        for (unsigned i = 0; i < n; i++) out_caps[i] = SCHED_CAPACITY_SCALE;
        return false;
    }

    // Normalize so the most-capable core maps to SCHED_CAPACITY_SCALE. A cpu
    // that did NOT declare the property (raw 0) on a board where others did is
    // assumed full capacity (never wrongly demoted). u64 math: raw <= ~10^6,
    // * 1024 fits comfortably.
    for (unsigned i = 0; i < n; i++) {
        out_caps[i] = raw_dmips[i]
            ? (u32)(((u64)raw_dmips[i] * SCHED_CAPACITY_SCALE) / max_raw)
            : SCHED_CAPACITY_SCALE;
    }

    // Heterogeneous iff any normalized capacity differs from another.
    for (unsigned i = 1; i < n; i++)
        if (out_caps[i] != out_caps[0]) return true;
    return false;
}

VISIBLE_IF_KERNEL_TESTS
unsigned sched_place_by_capacity(u32 util, unsigned prev_cpu,
                                 const u32 *caps, unsigned n, bool hetero) {
    // Homogeneous topology: the placement is the identity -- keep the prev/
    // waking CPU (the pre-#864 behavior). This is the v1.0 path.
    if (!hetero || !caps || prev_cpu >= n) return prev_cpu;

    // "Fits comfortably" on the prev CPU: util is at or below the misfit
    // fraction of its capacity. Keep it where it is (no needless migration).
    u32 prev_cap = caps[prev_cpu];
    if ((u64)util * 100u <= (u64)prev_cap * SCHED_MISFIT_PCT)
        return prev_cpu;

    // Misfit: route to the highest-capacity CPU. If prev already IS the
    // highest, the scan leaves best == prev_cpu (a heavy task on the biggest
    // core stays put).
    unsigned best = prev_cpu;
    u32 best_cap = prev_cap;
    for (unsigned i = 0; i < n; i++) {
        if (caps[i] > best_cap) { best = i; best_cap = caps[i]; }
    }
    return best;
}

u32 sched_cpu_capacity(unsigned cpu) {
    if (cpu >= DTB_MAX_CPUS) return SCHED_CAPACITY_SCALE;
    u32 c = g_cpu_sched[cpu].capacity;
    return c ? c : SCHED_CAPACITY_SCALE;
}

bool sched_topology_hetero(void) {
    return __atomic_load_n(&g_sched_hetero, __ATOMIC_ACQUIRE);
}

void sched_capacity_init(void) {
    unsigned n = dtb_cpu_count();
    if (n == 0) n = 1;
    if (n > DTB_MAX_CPUS) n = DTB_MAX_CPUS;

    u32 raw[DTB_MAX_CPUS];
    for (unsigned i = 0; i < n; i++) {
        struct dtb_cpu cpu;
        raw[i] = dtb_cpu(i, &cpu) ? cpu.capacity : 0u;   // 0 == not declared
    }

    u32 caps[DTB_MAX_CPUS];
    bool hetero = sched_capacity_normalize(raw, n, caps);

    // Stamp every slot: parsed value for 0..n, full capacity for any slot
    // beyond the DTB-reported count (defensive default).
    for (unsigned i = 0; i < DTB_MAX_CPUS; i++)
        g_cpu_sched[i].capacity = (i < n) ? caps[i] : SCHED_CAPACITY_SCALE;
    // #866 F3: RELEASE so the capacity stamps above are visible to any CPU that
    // ACQUIRE-loads g_sched_hetero==true (the publish point; see the decl).
    __atomic_store_n(&g_sched_hetero, hetero, __ATOMIC_RELEASE);
}

#ifdef KERNEL_TESTS
// Stamps caps[0..n) over the DTB's capacities and declares the topology
// heterogeneous; sched_capacity_init() puts the DTB's back. The stamps are
// written before the RELEASE, as sched_capacity_init writes them.
void sched_capacity_override_for_test(const u32 *caps, unsigned n) {
    if (n > DTB_MAX_CPUS) n = DTB_MAX_CPUS;
    for (unsigned i = 0; i < DTB_MAX_CPUS; i++)
        g_cpu_sched[i].capacity = (i < n) ? caps[i] : SCHED_CAPACITY_SCALE;
    __atomic_store_n(&g_sched_hetero, true, __ATOMIC_RELEASE);
}
#endif

// HMP foundation (#864): per-task util accounting. Accrue while RUNNING (the
// task is consuming CPU), decay while blocked. A simple EWMA stepping
// 1/2^SCHED_UTIL_SHIFT of the gap each call; the tuned PELT series is deferred
// (ARCH §8.4.4). Inert on uniform topology -- the value is maintained but
// select_target_cpu ignores it when !g_sched_hetero.
static void sched_util_accrue(struct Thread *t) {
    if (!t) return;
    u32 u = t->util;
    // Saturate at the scale. Also guards the (SCALE - u) subtraction below from
    // u32 underflow should util ever be set >= SCALE out of band (the live
    // accrue/decay dynamics keep it < SCALE, but this makes the estimator
    // robust to any future direct setter).
    if (u >= SCHED_CAPACITY_SCALE) { t->util = SCHED_CAPACITY_SCALE; return; }
    t->util = u + ((SCHED_CAPACITY_SCALE - u) >> SCHED_UTIL_SHIFT);
}

static void sched_util_decay(struct Thread *t) {
    if (!t) return;
    t->util -= (t->util >> SCHED_UTIL_SHIFT);
}

// g_sched_notify_enabled: the production gate (set once at boot between
// test_run_all and joey_run; the full semantics + the setter are at
// sched_set_notify_enabled below). Declared HERE -- ahead of its original spot
// -- so the TI-4b push-placement it gates can read it. volatile + relaxed: set
// once, observed by every CPU.
static volatile bool g_sched_notify_enabled;

// Push-complete placement (TI-4b): rotate placement across distinct idle CPUs so
// a burst from one busy producer (the boot spawn-storm) spreads instead of
// piling on the waking CPU's own tree + relying on the single best-effort kick.
// Distinct from g_try_steal_rotate (the pull side); a relaxed counter suffices
// (the spread is approximate, not strictly fair).
static volatile u32 g_idle_place_rotate;

// This CPU says that it is idle, and that nobody has called it since. In this order: whoever
// sees the mark sees no call that was made before it.
static void mark_idle(struct CpuSched *cs) {
    __atomic_store_n(&cs->called, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&cs->idle_in_wfi, true, __ATOMIC_RELEASE);
}

static bool marked_idle(const struct CpuSched *cs) {
    return __atomic_load_n(&cs->idle_in_wfi, __ATOMIC_ACQUIRE);
}

// Whoever is about to send a CPU an interrupt notes that there first, and masks IRQs until
// it is sent or owed (send_call): a switch in between would leave that CPU asleep and passed over
// until the caller runs again. True if nobody had called it since it marked itself idle.
static bool note_call(struct CpuSched *cs, u64 now) {
    u64 none = 0;
    return __atomic_compare_exchange_n(&cs->called, &none, now, false,
                                       __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

static bool first_call(struct CpuSched *cs, u64 now) {
    return marked_idle(cs) && note_call(cs, now);
}

// That CPU was called at `then` at the latest, whoever may have called it again since. One that
// has come and marked itself behind the load is left as it is.
static void note_called_before(struct CpuSched *cs, u64 then) {
    u64 called = __atomic_load_n(&cs->called, __ATOMIC_RELAXED);
    while (called && (s64)(called - then) > 0 &&
           !__atomic_compare_exchange_n(&cs->called, &called, then, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
}

#ifdef KERNEL_TESTS
static u32 g_calls_open;
u32 sched_calls_open_for_test(void) { return __atomic_load_n(&g_calls_open, __ATOMIC_RELAXED); }
#endif

static void send_call(unsigned cpu) {
#ifdef KERNEL_TESTS
    const struct Thread *t = current_thread();
    if (!irqs_masked() && !(t && t->preempt_count)) __atomic_fetch_add(&g_calls_open, 1u, __ATOMIC_RELAXED);
#endif
    sched_call_cpus(1u << cpu);
}

// It was called, and that is so long ago. Another CPU may have written the time behind `now`.
static bool called_for(const struct CpuSched *cs, u64 now, u64 ns) {
    u64 called = __atomic_load_n(&cs->called, __ATOMIC_RELAXED);
    return called && (s64)(now - called) >= (s64)ns;
}

static bool stays_away(const struct CpuSched *cs, u64 now) {
    return called_for(cs, now, SCHED_CALL_NS);
}

static bool called_just_now(const struct CpuSched *cs, u64 now) {
    return __atomic_load_n(&cs->called, __ATOMIC_RELAXED) && !stays_away(cs, now);
}

// This CPU is at rest: its idle is current and nothing is queued behind that. What
// it readies now it runs itself, at the end of the interrupt or of the park that it
// is in: another CPU would have to be woken for it. idle_in_wfi does not say so, being
// FALSE from the end of the WFI on, that is for every deadline and every interrupt
// that ended it. Only the CPU that asks can be at rest: for any other's `cs` the answer
// is no, for an idle never moves and so is current on its own CPU alone.
//
// One that comes late for a deadline does not take the sleeper: that would sleep here again
// and be late again, for as long as the host is slow to run this CPU and nobody else is awake
// to serve it (serve_late_peers). On another it is late once. With no other CPU idle it
// stays all the same.
static bool cpu_rests(struct CpuSched *cs) {
    struct Thread *cur = current_thread();
    return cur && cur == cs->idle && !cs->came_late && !cpu_has_queued_work(cs);
}

// Pick an IDLE peer (one that announced idle_in_wfi) to PLACE a waking thread on,
// so it runs there NOW -- ready_on enqueues on the peer + sched_notify_cpu IPIs
// it -- instead of the enqueue-locally + kick-ONE-peer-to-PULL path the retired
// 1 kHz re-poll backstopped (the TI-3 boot regression). Returns prev_cpu when
// the waker is itself at rest (it runs the work on its own IRQ-return -- no needless
// migration; the second of a burst goes to a peer), and DTB_MAX_CPUS when no CPU is
// idle (the saturated regime: the caller keeps it local or places it by capacity; the
// busy-side overload kick (TI-4c) then rebalances). The idle_in_wfi read is the same
// hint sched_notify_idle_peer uses; a stale TRUE only costs a harmless
// IPI to a just-woken CPU. The place+IPI no-lost-wake is sched_tickless.tla's
// register-then-observe (idle_in_wfi set BEFORE the peer's arm + WFI); safety
// under an arbitrary target is sched_alpha.tla's non-deterministic Place.
//
// One that was called and has not come gets nothing more: it may not be run at all. But a
// CPU that has come late itself (came_late) may have more sleepers than there are idle ones, and
// here each of them would be late again at every wake. Those go to one that was called just
// now, where they wait behind another once: if it does not come, this CPU takes them back at
// its next look, and by then it counts as one that stays away.
static unsigned select_idle_target(const struct Thread *t, unsigned prev_cpu) {
    if (prev_cpu >= DTB_MAX_CPUS) return DTB_MAX_CPUS;
    struct CpuSched *me = &g_cpu_sched[prev_cpu];
    if (cpu_rests(me)) return prev_cpu;
    if (smp_cpu_online_count() <= 1) return DTB_MAX_CPUS;
    bool late = me->came_late && t->sleep_timedout;
    u64 now = late ? timer_now_ns() : 0;
    unsigned second = DTB_MAX_CPUS;
    u32 base = t_atomic_fetch_add_relaxed_u32((u32 *)&g_idle_place_rotate, 1u);
    for (unsigned k = 0; k < DTB_MAX_CPUS; k++) {
        unsigned i = (unsigned)((base + k) % DTB_MAX_CPUS);
        if (i == prev_cpu) continue;
        struct CpuSched *peer = &g_cpu_sched[i];
        if (!peer->initialized || !marked_idle(peer)) continue;
        if (!__atomic_load_n(&peer->called, __ATOMIC_RELAXED) && !cpu_has_queued_work(peer)) return i;
        if (late && second == DTB_MAX_CPUS && called_just_now(peer, now)) second = i;
    }
    return second;
}

// Affinity-ready predicate (the priority/affinity pluggable seam, user-ratified
// TI-4e). True iff thread `t` is permitted to run on `cpu`. v1.0 has no
// per-thread affinity mask, so every non-cpu_pinned thread may run anywhere and
// this is unconditionally true -- a trivially-true gate today that becomes load-
// bearing the day a SYS_SCHED_SETATTR affinity mask lands (then: return
// (t->affinity_mask >> cpu) & 1u). Consulted at the two CPU-binding decisions --
// placement (select_target_cpu) and steal (try_steal's victim pick) -- so the
// balancer never binds a thread to a forbidden CPU; the future mask plugs into
// THIS one function. cpu_pinned (the idle/kthread hard pin) stays a separate,
// stronger predicate. Inert today (always true): no behavior change, only the
// seam, so the work-conservation redesign does not foreclose affinity.
static inline bool thread_may_run_on(const struct Thread *t, unsigned cpu) {
    (void)t; (void)cpu;
    return true;
}

VISIBLE_IF_KERNEL_TESTS
unsigned select_target_cpu(struct Thread *t, unsigned prev_cpu) {
    if (!t) return prev_cpu;
    // CPU-pinned threads (every per-CPU idle + kthread) NEVER migrate -- their
    // home CPU is fixed (ARCH §8.4.2 / sched_alpha.tla IdleStaysHome). This is
    // the placement-side companion to try_steal's cpu_pinned skip. prev_cpu is the
    // WAKER's, so it says nothing about where this thread lives: last_cpu is its
    // home, by induction from the KP_ZERO 0 of a thread that has never been placed.
    if (t->cpu_pinned) return __atomic_load_n(&t->last_cpu, __ATOMIC_RELAXED);
    // Push-complete placement (TI-4b): in production, prefer an IDLE CPU for a
    // waking thread -- place it where it runs NOW + IPI that CPU, instead of
    // enqueuing locally + best-effort-kicking one peer to PULL (the pull-with-
    // one-kick the retired 1 kHz re-poll backstopped -- the TI-3 boot
    // regression). Gated on g_sched_notify_enabled so the in-kernel test phase
    // stays UP-like (no cross-CPU placement; the ready_on cross-CPU enqueue test
    // relies on the placed thread sitting still until removed). Composes with
    // HMP: on a hetero topology the capacity placement below applies when no
    // CPU is idle, the waking one included.
    if (g_sched_notify_enabled) {
        unsigned idle = select_idle_target(t, prev_cpu);
        if (idle < DTB_MAX_CPUS && thread_may_run_on(t, idle)) return idle;
    } else {
        // The test phase stays UP-like for the capacity placement too: an
        // unpinned thread placed on another CPU gets no IPI there (ready_on
        // sends one only with the gate on), and a parked secondary has no
        // tick, so it would run only when cpu0's idle tick stole it.
        return prev_cpu;
    }
    // Uniform topology (v1.0 QEMU virt / RPi): identity placement -- keep the
    // waking CPU. Byte-identical to the pre-#864 ready() behavior. #866 F3:
    // ACQUIRE pairs with sched_capacity_init's RELEASE so a true result implies
    // the per-CPU capacity stamps below are visible (no torn/stale read).
    if (!__atomic_load_n(&g_sched_hetero, __ATOMIC_ACQUIRE)) return prev_cpu;

    unsigned n = smp_cpu_count();
    if (n > DTB_MAX_CPUS) n = DTB_MAX_CPUS;
    u32 caps[DTB_MAX_CPUS];
    for (unsigned i = 0; i < n; i++)
        caps[i] = g_cpu_sched[i].initialized ? g_cpu_sched[i].capacity : 0u;

    unsigned tgt = sched_place_by_capacity(t->util, prev_cpu, caps, n, true);
    // Safety: never place on an out-of-range / uninitialized CPU (an
    // uninitialized slot had caps[i]==0 so could only be chosen if prev was
    // also 0 -- defensive belt regardless). Fall back to the prev CPU.
    if (tgt >= DTB_MAX_CPUS || !g_cpu_sched[tgt].initialized) return prev_cpu;
    // Affinity-ready seam: never place on a CPU the thread's (future) mask
    // forbids; inert today (thread_may_run_on is unconditionally true).
    if (!thread_may_run_on(t, tgt)) return prev_cpu;
    return tgt;
}

#ifdef KERNEL_TESTS
bool sched_in_cpu_tree(unsigned cpu, struct Thread *t) {
    if (cpu >= DTB_MAX_CPUS || !t) return false;
    struct CpuSched *cs = &g_cpu_sched[cpu];
    if (!cs->initialized) return false;
    irq_state_t s = spin_lock_irqsave(&cs->lock);
    bool present = in_run_tree(cs, t);
    spin_unlock_irqrestore(&cs->lock, s);
    return present;
}

bool sched_remove_from_cpu_for_test(unsigned cpu, struct Thread *t) {
    if (cpu >= DTB_MAX_CPUS || !t) return false;
    struct CpuSched *cs = &g_cpu_sched[cpu];
    if (!cs->initialized) return false;
    irq_state_t s = spin_lock_irqsave(&cs->lock);
    bool held = in_run_tree(cs, t);
    if (held) {
        unlink(cs, t);
        __atomic_store_n(&t->queue_mark, THREAD_QUEUE_CLAIMED, __ATOMIC_RELAXED);
    }
    spin_unlock_irqrestore(&cs->lock, s);
    return held;
}

// The tree is named by run_tree_owner and confirmed under its lock; a thread that
// moved trees between the read and the lock is looked for again.
bool sched_claim_for_test(struct Thread *t) {
    if (!t) return false;
    for (;;) {
        struct CpuSched *cs = __atomic_load_n(&t->run_tree_owner, __ATOMIC_RELAXED);
        if (!cs) return false;
        irq_state_t s = spin_lock_irqsave(&cs->lock);
        bool held = in_run_tree(cs, t);
        if (held) {
            unlink(cs, t);
            __atomic_store_n(&t->queue_mark, THREAD_QUEUE_CLAIMED, __ATOMIC_RELAXED);
        }
        spin_unlock_irqrestore(&cs->lock, s);
        if (held) return true;
    }
}

// Test-support accessors (gated by KERNEL_TESTS, #61): the unit suite reads
// need_resched_pending() to observe the same-CPU wake-preempt path (RW-11
// SA-1b) and clears it to establish a clean baseline. Production code never
// calls either -- preemption is driven by sched()'s entry need_resched_clear
// (R5-H F93) and preempt_check_irq -- so they compile out of the production
// shape rather than sit dead in the symbol table.
bool sched_need_resched_pending(unsigned cpu) {
    return need_resched_pending(cpu);
}

void sched_clear_need_resched_for_test(unsigned cpu) {
    need_resched_clear(cpu);
}

// #360: arm this CPU's preempt flag from the test suite -- the gate test
// (sched.preempt_gate_defers_while_locked) proves preempt_check_irq DEFERS
// (does not consume) a pending resched while a plain spinlock is held.
void sched_set_need_resched_for_test(unsigned cpu) {
    need_resched_set(cpu);
}
#endif /* KERNEL_TESTS */

// P3-G: WFI signaling for ready/wakeup wake-idle-peer (closes R5-H F78).
//
// `sched_set_idle_in_wfi(true)` is called by THIS CPU immediately before
// entering `wfi` in sched_idle_park (the idle body cpu0's loop and
// per_cpu_main share); `false` is called immediately after WFI exits. Peer CPUs read these flags via `sched_idle_in_wfi(idx)`
// to identify wake targets; ready() / wakeup() send IPI_RESCHED to one
// such target so it wakes from WFI and runs sched (which try_steals the
// new work). Without this signaling, secondaries (no per-CPU timer at
// v1.0) starve runnable threads while sitting in WFI.
//
// The boot CPU participates too: post-SMP-redesign cpu0 runs a per-CPU pinned
// in-tree idle (`bootcpu_idle_main`, ARCH §8.4.2) that toggles this flag around
// its own WFI exactly like a secondary's idle -- the old "boot CPU stays FALSE
// forever / `_torpor` asm loop with no C hook" special case is retired with the
// `g_bootcpu_idle` off-tree state. See ARCH §8.4.5 + scheduler.tla `EnterWFI`.
static void sched_set_idle_in_wfi(bool in_wfi) {
    unsigned idx = smp_cpu_idx_self();
    if (idx >= DTB_MAX_CPUS) return;
    if (!g_cpu_sched[idx].initialized) return;
    if (in_wfi) mark_idle(&g_cpu_sched[idx]);
    else __atomic_store_n(&g_cpu_sched[idx].idle_in_wfi, false, __ATOMIC_RELEASE);
}

#ifdef KERNEL_TESTS
bool sched_idle_in_wfi(unsigned cpu_idx) {
    if (cpu_idx >= DTB_MAX_CPUS) return false;
    if (!g_cpu_sched[cpu_idx].initialized) return false;
    return g_cpu_sched[cpu_idx].idle_in_wfi;
}

void sched_hold_queue_for_test(unsigned cpu, bool hold) {
    if (hold) spin_lock(&g_cpu_sched[cpu].lock);
    else      spin_unlock(&g_cpu_sched[cpu].lock);
}

bool sched_parked_for_test(unsigned cpu) {
    return __atomic_load_n(&g_cpu_sched[cpu].idle_clock, __ATOMIC_ACQUIRE) & 1u;
}

void sched_say_idle_for_test(unsigned cpu, bool idle) {
    if (cpu >= DTB_MAX_CPUS || !g_cpu_sched[cpu].initialized) return;
    if (idle) mark_idle(&g_cpu_sched[cpu]);
    else g_cpu_sched[cpu].idle_in_wfi = false;
}

void sched_seen_for_test(unsigned cpu, u64 called, u64 ran) {
    if (cpu >= DTB_MAX_CPUS || !g_cpu_sched[cpu].initialized) return;
    __atomic_store_n(&g_cpu_sched[cpu].called, called, __ATOMIC_RELAXED);
    __atomic_store_n(&g_cpu_sched[cpu].ran, ran, __ATOMIC_RELAXED);
}

u64 sched_called_for_test(unsigned cpu) {
    return cpu < DTB_MAX_CPUS ? __atomic_load_n(&g_cpu_sched[cpu].called, __ATOMIC_RELAXED) : 0;
}

u64 sched_ran_for_test(unsigned cpu) {
    return cpu < DTB_MAX_CPUS ? __atomic_load_n(&g_cpu_sched[cpu].ran, __ATOMIC_RELAXED) : 0;
}
#endif // KERNEL_TESTS

// SMP redesign (ARCH 8.4.2): install cpu0's idle thread. cpu0's idle is an
// ordinary in-tree pinned thread (thread_create_bootcpu_idle), retiring the old
// off-tree real-kstack g_bootcpu_idle + its deadlock-path dispatch (the #860
// root cause). Records it as cpu0's idle (so the idle_in_wfi `next==idle` logic
// names it -- overriding the kthread placeholder sched_init(0) set) and ready()s
// it into cpu0's run_tree[IDLE], whence ordinary pick_next dispatches it.
void sched_install_bootcpu_idle(struct Thread *t) {
    if (!t)                         extinction("sched_install_bootcpu_idle(NULL)");
    if (t->magic != THREAD_MAGIC)   extinction("sched_install_bootcpu_idle: corrupted Thread");
    if (t->band != SCHED_BAND_IDLE) extinction("sched_install_bootcpu_idle: thread must be SCHED_BAND_IDLE");
    if (!t->cpu_pinned)             extinction("sched_install_bootcpu_idle: idle must be cpu_pinned");
    if (smp_cpu_idx_self() != 0)    extinction("sched_install_bootcpu_idle: must run on cpu0");
    struct CpuSched *cs = &g_cpu_sched[0];
    if (!cs->initialized)           extinction("sched_install_bootcpu_idle before sched_init(0)");
    cs->idle = t;
    ready(t);
}

// SMP redesign (ARCH 8.4.2): cpu0's idle loop. Body mirrors per_cpu_main's tail
// (kernel/smp.c) for secondaries. The mask -> set-flag -> sched -> wfi ordering
// is the R7 F128 close: a peer notifier observes idle_in_wfi=TRUE before the wfi
// commits, so a peer that ready()s new work between (flag set) and (wfi enters)
// sends an IPI that wfi sees pending and exits on. The complementary half of the
// idle_in_wfi accuracy fix (F7) lives in sched(): the flag is cleared to
// (next==idle) at every switch, so a CPU running stolen work no longer looks
// idle to peers.
//
// Reached via thread_trampoline -> blr x21 with x21 = bootcpu_idle_main (set by
// thread_create_bootcpu_idle). The trampoline already calls
// sched_finish_task_switch + msr daifclr,#2 before reaching here, so PSTATE.I is
// unmasked on entry; the first spin_lock_irqsave(NULL) re-masks for the body.
// Dispatched by ordinary pick_next from cpu0's run_tree[IDLE] (NO deadlock path).
__attribute__((noreturn))
void bootcpu_idle_main(void) {
    // Tickless idle (NO_HZ_IDLE; TI-2): the boot CPU's timer + PPI are armed
    // before this loop runs (timer_init + gic_enable_irq in boot_main), so it
    // is always tickless-eligible -- sched_idle_park(true) arms a one-shot to
    // the nearest deadline-or-backstop instead of holding the 1 kHz periodic
    // tick. The mask -> idle_in_wfi -> sched -> arm -> wfi -> restore body lives
    // in sched_idle_park (shared with per_cpu_main).
    for (;;) sched_idle_park(true);
}

#ifdef KERNEL_TESTS
// True iff `t` is in `cs`'s run tree; exact under cs->lock, the one lock its
// owner field is written under. The links cannot answer it: a thread with a
// neighbour has a link whichever CPU's tree holds it. Only the tests ask:
// production frees only a dead thread (vote M87), so nothing walks for one.
static bool in_run_tree(struct CpuSched *cs, struct Thread *t) {
    return __atomic_load_n(&t->run_tree_owner, __ATOMIC_RELAXED) == cs;
}

bool sched_queued_on_for_test(unsigned cpu, struct Thread *t) {
    return cpu < DTB_MAX_CPUS && in_run_tree(&g_cpu_sched[cpu], t);
}
#endif

// Bring `t`'s time up to `now`: what it ran since it was last stamped goes to
// run_ns and comes off its slice. On its own CPU with IRQs masked, at its
// switch-out and at each tick that finds it running, so there is one writer at a
// time and the stamp moves with every charge: nothing is counted twice, and
// between them the threads are charged for all the time there is. The atomic
// store is for the lockless /proc reader. A thread that became current without a
// switch-in (the boot thread, the idles) has no stamp yet, and gets one.
static void charge(struct Thread *t, u64 now) {
    if (t->switched_in_at) {
        u64 ran = now - t->switched_in_at;
        __atomic_store_n(&t->run_ns, t->run_ns + ran, __ATOMIC_RELAXED);
        t->slice_remaining -= (s64)ran;
    }
    t->switched_in_at = now;
}

// Give `t` a slice, and with it its place: the key is the time of the grant. All
// CPUs read one clock, so a key sorts the same wherever t goes next. A waiting
// thread has ahead of it, in its band, only threads whose slice was granted before
// its own, and the one that was running when it woke, each for no more than what is
// left of that slice: charge() takes all it runs off it, and a grant, which is by
// then a later one, is all that gives any back. So its wait ends (I-8), whatever the
// others do in between.
static void grant_slice(struct Thread *t, u64 now) {
    t->vd_t = (s64)now;
    t->slice_remaining = THREAD_SLICE_NS;
}

// A slice with under half a tick left is over. Only a tick ends the slice of a
// thread that keeps running, and one granted just after a tick is a little short of
// used up at the sixth: held to the last nanosecond it would run into a seventh.
VISIBLE_IF_KERNEL_TESTS
bool sched_slice_spent(s64 remaining) {
    return remaining < SCHED_TICK_NS / 2;
}

// Insert `t` into `cs`'s band tree, sorted ascending by vd_t. Ties (equal
// vd_t) place `t` AFTER existing equal-keyed nodes — FIFO within ties.
static void insert_sorted(struct CpuSched *cs, struct Thread *t) {
    struct Thread **head = &cs->run_tree[t->band];
    __atomic_store_n(&cs->nr_queued[t->band], cs->nr_queued[t->band] + 1u,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&t->run_tree_owner, cs, __ATOMIC_RELAXED);
    __atomic_store_n(&t->queue_mark, THREAD_QUEUE_QUEUED, __ATOMIC_RELAXED);

    // Empty band or t < head: prepend.
    if (!*head || (*head)->vd_t > t->vd_t) {
        t->runnable_prev = NULL;
        t->runnable_next = *head;
        if (*head) (*head)->runnable_prev = t;
        *head = t;
        return;
    }

    // Walk to find first node with vd_t > t->vd_t (or end of list).
    // FIFO tie-breaking: walk past nodes with vd_t == t->vd_t.
    struct Thread *cur = *head;
    while (cur->runnable_next && cur->runnable_next->vd_t <= t->vd_t) {
        cur = cur->runnable_next;
    }

    // Insert after cur.
    t->runnable_prev = cur;
    t->runnable_next = cur->runnable_next;
    if (cur->runnable_next) cur->runnable_next->runnable_prev = t;
    cur->runnable_next = t;
}

// Remove `t` from `cs`'s band tree. Caller has confirmed t is in the tree.
static void unlink(struct CpuSched *cs, struct Thread *t) {
    __atomic_store_n(&cs->nr_queued[t->band], cs->nr_queued[t->band] - 1u,
                     __ATOMIC_RELAXED);
    if (t->runnable_prev) {
        t->runnable_prev->runnable_next = t->runnable_next;
    } else {
        // t was the head.
        cs->run_tree[t->band] = t->runnable_next;
    }
    if (t->runnable_next) {
        t->runnable_next->runnable_prev = t->runnable_prev;
    }
    t->runnable_next = NULL;
    t->runnable_prev = NULL;
    __atomic_store_n(&t->run_tree_owner, NULL, __ATOMIC_RELAXED);
}

// `next` is switching in on `cpu`: bump its dispatch count, count a migration
// if it moved CPUs since its last dispatch (skipping the first, where last_cpu
// is still the KP_ZERO 0), and record the CPU it now runs on. Every switch-in
// counts, sched()'s and thread_switch's alike; both call this with IRQs masked.
void sched_note_switch_in(struct Thread *next, u16 cpu) {
    u64 old_nsched = next->nsched;
    __atomic_store_n(&next->nsched, old_nsched + 1, __ATOMIC_RELAXED);
    if (old_nsched != 0 && next->last_cpu != cpu)
        __atomic_store_n(&next->nmigrations, next->nmigrations + 1, __ATOMIC_RELAXED);
    __atomic_store_n(&next->last_cpu, cpu, __ATOMIC_RELAXED);
}

// Pick the highest-priority runnable thread from `cs`; remove from its
// tree. Returns NULL if no thread is runnable across any band.
static struct Thread *pick_next(struct CpuSched *cs) {
    for (unsigned b = 0; b < SCHED_BAND_COUNT; b++) {
        struct Thread *t = cs->run_tree[b];
        if (t) {
            // ARCH 8.4.5 steal-invariant: cs->lock is held across the whole
            // multi-step switch, so a tree reached here holds only RUNNABLE,
            // !on_cpu threads (RunqOnCpuSafe). Fail loud if a future change ever
            // shortens that hold and leaves an on_cpu/non-RUNNABLE thread linked
            // (a silent double-run / half-saved-ctx resume otherwise).
            ASSERT_OR_DIE(t->state == THREAD_RUNNABLE &&
                          !__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE),
                          "pick_next: victim not RUNNABLE-and-off-cpu (run-tree invariant)");
            unlink(cs, t);
            return t;
        }
    }
    return NULL;
}

// P3-G: notify-idle-peer toggle. Off during in-kernel tests (UP-like),
// on once production /init starts. Tests are written against UP semantics
// (e.g., rendez.basic_handoff assumes consumer runs on the same CPU that
// readied it); enabling cross-CPU work-stealing during tests breaks those
// assumptions. The toggle keeps tests UP-like while letting real workload
// (post-test, /init and beyond) benefit from work-stealing.
//
// `sched_set_notify_enabled(true)` is called from boot_main between
// `test_run_all()` and `joey_run()`. After that point, every ready() /
// wakeup() call wakes an idle peer if any, but for a thread that the waking CPU
// is at rest to take itself (cpu_rests).
//
// Reads/writes of g_sched_notify_enabled use volatile + relaxed — the
// flag is set once at boot, observed by every CPU; no synchronization
// needed beyond memory ordering of the boot-CPU's set being visible
// before the first cross-CPU read. A peer that reads it stale-false only
// keeps its periodic tick for a park; the first gic_send_ipi after the set
// (dsb ishst) publishes it.
// (The definition lives up in the push-placement section (TI-4b) so
// select_target_cpu can gate its idle-preference on it.)

void sched_set_notify_enabled(bool enabled) {
    g_sched_notify_enabled = enabled;
}

#ifdef KERNEL_TESTS
bool sched_notify_enabled_for_test(void) {
    return g_sched_notify_enabled;
}
#endif

// P3-G: pick an idle peer CPU (one currently halted in WFI, identified by
// cs->idle_in_wfi) that nobody has called yet, and send it IPI_RESCHED to wake
// it. Returns true if an IPI was sent, false if there is no such peer.
//
// Walks `g_cpu_sched[i]` for i ≠ self; the first such peer
// wins. Stops on first send — only one peer needs to wake to run try_steal.
// Multiple-peer wakes would be a thundering herd (all wake, all try_steal,
// only one gets the work).
//
// One that was called before and has not come is passed over. The interrupt of that call is
// on its way, and when the peer comes it looks at every queue. If it does not come, because
// its host does not run it, a second call would do nothing there, and would keep the word
// from every other peer. Nothing switches this thread out between the call and the IPI: IRQs stay
// masked until it is sent, or this CPU holds a lock and owes it. A switch there would leave the
// peer passed over, and asleep, until this thread runs again.
//
// Closes R5-H F78. Without this, ready/wakeup placing work on this CPU's
// tree leaves an idle peer waiting in WFI for its next 1 ms tick (or, during
// the pre-production quiescent phase — before smp_enable_secondary_preemption
// arms the secondaries' banked timers — indefinitely; only IPI wakes WFI
// there). The IPI is the prompt wake on both. Maps to scheduler.tla
// `NotifyWFIPeer(src, dst)` action.
//
// Called WITHOUT cs->lock held — peer's wake handler doesn't contend with
// this CPU's tree. The IPI itself is fire-and-forget (gic_send_ipi sets
// the SGI pend bit; GIC delivers asynchronously).
//
// The caller's CPU is excluded (self can't be in WFI while running ready).
//
// Gated by g_sched_notify_enabled — disabled during in-kernel tests,
// enabled before /init runs.
static bool sched_notify_idle_peer(u64 now) {
    if (!g_sched_notify_enabled) return false;
    if (smp_cpu_online_count() <= 1) return false;     // UP: no peers to wake.

    bool told = false;
    irq_state_t s = spin_lock_irqsave(NULL);
    unsigned self = smp_cpu_idx_self();
    // CPUs above `online` have idle_in_wfi=false (uninitialized sched state).
    for (unsigned k = 1; k < DTB_MAX_CPUS && !told; k++) {
        unsigned i = (self + k) % DTB_MAX_CPUS;
        if (!g_cpu_sched[i].initialized) continue;
        // The racy outcome (the peer woke between the read and the IPI) is benign: the
        // IPI's handler runs there as a no-op, and its next marking forgets the call.
        // gic_send_ipi returns false on an out-of-range CPU idx, which can't happen here.
        told = first_call(&g_cpu_sched[i], now);
        if (told) send_call(i);
    }
    spin_unlock_irqrestore(NULL, s);
    return told;
}

// An IPI for one CPU that is to act on what it runs: sched_kick_thread and tsleep.
// A thread placed on another CPU is announced by ready_on itself, which notes the call
// first (send_call). This IPI just makes it
// PROMPT: it traps a target running in EL1/EL0 into the kernel immediately
// (Linux's kick_process) rather than waiting up to a slice for the next timer
// tick; for an idle target it exits WFI. The sibling sched_notify_idle_peer
// instead wakes ANY idle peer to steal. Gated by g_sched_notify_enabled so the
// UP-like in-kernel tests stay quiescent (a parked secondary is not self-woken;
// the ready_on cross-CPU enqueue test relies on the placed thread sitting still
// until removed -- note need_resched_set is NOT gated, so the test still sees
// it). Never targets self.
static void sched_notify_cpu(unsigned target) {
    if (!g_sched_notify_enabled) return;
    if (target >= DTB_MAX_CPUS) return;
    if (target == smp_cpu_idx_self()) return;
    if (!g_cpu_sched[target].initialized) return;
    sched_call_cpus(1u << target);
}

#ifdef KERNEL_TESTS
static struct Thread *g_kick_watched;
static u32            g_kicks;
u32 sched_kick_watch_for_test(struct Thread *t) {
    __atomic_store_n(&g_kick_watched, t, __ATOMIC_RELEASE);
    return __atomic_exchange_n(&g_kicks, 0u, __ATOMIC_ACQ_REL);
}
#endif

// ARCH 8.8.3 (#964): make `t`, if it runs on another CPU, take an IRQ now, so
// its EL0-return tail meets a note posted for it -- Linux's kick_process. The
// reads are unlocked: a stale on_cpu or last_cpu costs a spurious IPI or a
// missed one, and the tick bounds a missed one, since a busy CPU is never
// tickless. Gated with sched_notify_cpu.
void sched_kick_thread(struct Thread *t) {
#ifdef KERNEL_TESTS
    if (t && t == __atomic_load_n(&g_kick_watched, __ATOMIC_ACQUIRE))
        __atomic_fetch_add(&g_kicks, 1u, __ATOMIC_RELEASE);
#endif
    if (!t || !__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) return;
    sched_notify_cpu(__atomic_load_n(&t->last_cpu, __ATOMIC_RELAXED));
}

// Wake-preemption policy (RW-11 SA-1b -- the 6 ms slice cliff). PURE so a unit
// test drives it against synthetic bands (the "verification boundary", like
// sched_place_by_capacity). Lower band number = higher priority (sched.h).
// Fixed-priority bands (ARCH 8.3): a strictly-higher-priority band preempts; a
// CPU running its idle yields to ANY real thread; same band is EEVDF-fair (no
// wake-preempt -- a latency-critical thread runs in the INTERACTIVE band, which
// always preempts NORMAL/IDLE). This is what enforces 8.3's "always serves the
// highest-priority band with runnable threads" ON THE WAKE PATH: without it a
// newly-runnable higher-band thread waited up to a full slice for the next
// tick-driven preempt.
VISIBLE_IF_KERNEL_TESTS
bool sched_wake_preempts(u32 woken_band, u32 cur_band, bool cur_is_idle) {
    if (cur_is_idle) return true;
    return woken_band < cur_band;
}

// Should a just-woken thread on THIS CPU preempt the thread currently running
// here? Reads current_thread() + cs->idle, so it MUST be called under cs->lock
// with IRQs masked (the window ready_on holds) where both are stable. `cs` is
// THIS CPU's sched (target_cpu == self at the only call site).
static bool sched_should_preempt_on_wake(struct CpuSched *cs, struct Thread *woken) {
    struct Thread *cur = current_thread();
    if (!cur) return false;                  // pre-thread boot: nothing to preempt
    return sched_wake_preempts(woken->band, cur->band, cur == cs->idle);
}

// HMP foundation (#864, ARCH §8.4.3): the enqueue MECHANISM, separated from the
// placement POLICY (select_target_cpu). Insert RUNNABLE `t` into target_cpu's
// run tree under that CPU's lock. On a uniform topology target_cpu is always
// the caller's own CPU (select_target_cpu returns prev), so this is identical
// to the pre-#864 ready(): enqueue locally + wake an idle peer to steal. A
// cross-CPU target enqueues onto the peer's tree + wakes the target. Safety
// under an arbitrary target is the composition result of specs/sched_alpha.tla
// (Place picks the target CPU non-deterministically). Lock discipline: holds
// exactly ONE CpuSched lock (the target's) and no other -- it never nests, so
// it cannot form a cycle with try_steal (which try_locks peers while holding
// its own) or the test claim (which takes one CPU lock at a time).
void ready_on(unsigned target_cpu, struct Thread *t) {
    if (!t)                       extinction("ready(NULL)");
    if (t->magic != THREAD_MAGIC) extinction("ready of corrupted Thread");
    if (t->state != THREAD_RUNNABLE)
                                  extinction("ready of non-RUNNABLE Thread");
    if (t->band >= SCHED_BAND_COUNT)
                                  extinction("ready: invalid band");

    // #107/F1: mask IRQs BEFORE reading the per-CPU index. `self` and the
    // `target_cpu == self` placement/preempt decisions below are a TOCTOU on the
    // CPU identity, exactly the sched() #104 bug class: a migration between this
    // read and the run-tree-lock acquire would enqueue `t` onto -- and poke -- the
    // WRONG CPU's slot. Mask-only form (spin_lock_irqsave(NULL)); `s` restored at
    // the end. (Not every caller masks: wakeup holds r->lock irqsave, but a syscall
    // body and a kernel thread such as 9p_attach.c's closer run with IRQs on.)
    irq_state_t s = spin_lock_irqsave(NULL);
    unsigned self = smp_cpu_idx_self();
    // #866 F4: a clean extinction (not an OOB g_cpu_sched[] access) if THIS CPU's
    // index is out of range -- the target-fallback below only guards `target_cpu`.
    if (self >= DTB_MAX_CPUS) extinction("ready_on: cpu idx out of range");
    // Safety: fall back to the caller's CPU for an out-of-range or uninitialized
    // target. select_target_cpu already guards this; belt for any other caller.
    if (target_cpu >= DTB_MAX_CPUS || !g_cpu_sched[target_cpu].initialized)
        target_cpu = self;
    // A pinned thread that has run lives where it ran (ARCH 8.4.2).
    if (t->cpu_pinned && t->nsched != 0 && target_cpu != t->last_cpu)
        extinction("ready_on: a pinned thread placed off its home");
    // Read while t cannot run: past the unlock below it may already be gone.
    bool pinned = t->cpu_pinned;

    // The target CPU's run-tree lock (IRQs already masked above; cross-CPU
    // contention against work-stealing peers / a peer's own sched).
    struct CpuSched *cs = &g_cpu_sched[target_cpu];
    spin_lock(&cs->lock);

    // Queued on any CPU's tree, not only the target's: a second link would put
    // it in two trees.
    if (__atomic_load_n(&t->run_tree_owner, __ATOMIC_RELAXED))
        extinction("ready of already-runnable Thread");

    // A thread that has never run joins now, behind the threads that wait: ahead
    // of them, a chain of short-lived ones would keep them waiting for as long as
    // it went on. Any other keeps the key of the slice it is still using.
    if (t->nsched == 0) grant_slice(t, timer_now_ns());

    bool takes_it = target_cpu == self && cpu_rests(cs);
    insert_sorted(cs, t);

    // Another CPU is called in the same hold, so that whoever finds the thread there knows
    // since when it waits. Also when its sleep has just ended by itself, and it has not looked
    // yet: this CPU may be late, and leaves the thread there (try_steal). A pinned thread can
    // run nowhere else, and a parked secondary has no tick in the test phase, so for one the
    // IPI is correctness and is not gated.
    bool calls = target_cpu != self && (pinned || g_sched_notify_enabled);
    if (calls) (void)note_call(cs, timer_now_ns());

    // Wake-preemption (RW-11 SA-1b): if the just-enqueued thread outranks the
    // thread currently on THIS CPU, request a reschedule so it is served at the
    // next preempt point (preempt_check_irq at IRQ-return / the EL0-return tail)
    // instead of waiting up to a full slice -- the empirically-pinned 6 ms cliff.
    // Decided HERE, under cs->lock with IRQs masked, where current_thread() +
    // cs->idle are stable. The cross-CPU branch's need_resched_set (below) is the
    // peer-targeted analog (#866 F1); the same-CPU notify (sched_notify_idle_peer)
    // is orthogonal -- it offloads the wakee to an IDLE PEER if one exists (no
    // preemption needed then); this flag covers the no-idle-peer case, the
    // saturated regime the p99.9 budget describes.
    bool preempt_self = (target_cpu == self) &&
                        sched_should_preempt_on_wake(cs, t);
    if (preempt_self) need_resched_set(self);

    spin_unlock(&cs->lock);

    // Wake the right CPU, AFTER releasing the lock so its IPI handler doesn't
    // contend on it, and ahead of any switch: IRQs are masked still, and a caller
    // with a lock of its own owes the IPI until it lets go of that. Local placement -> wake an idle peer to steal (the pre-
    // #864 path; maps to scheduler.tla NotifyWFIPeer), unless this CPU was at
    // rest and takes the thread itself. Cross-CPU placement ->
    // make the target reschedule + consider the placed thread.
    if (target_cpu == self) {
        if (!takes_it) (void)sched_notify_idle_peer(timer_now_ns());
    } else {
        // #866 F1: set the target's need_resched so its next preempt_check_irq
        // (timer tick OR the IPI below) actually reschedules and considers the
        // thread we just placed -- WITHOUT this the placed thread waits up to a
        // full slice on a busy target (the I-17/I-8 leak the audit found). This
        // is the CORRECTNESS half + is NOT gated by g_sched_notify_enabled (so a
        // busy target reschedules at its next tick even when the wake-IPI is
        // suppressed during tests). The IPI is the PROMPTNESS half: it traps the target
        // in NOW rather than at the next tick.
        need_resched_set(target_cpu);
        if (calls) send_call(target_cpu);
    }
    spin_unlock_irqrestore(NULL, s);
}

void ready(struct Thread *t) {
    if (!t)                       extinction("ready(NULL)");
    if (t->magic != THREAD_MAGIC) extinction("ready of corrupted Thread");

    // HMP foundation (#864, ARCH §8.4.3): placement POLICY then enqueue
    // MECHANISM. select_target_cpu chooses the run tree; on a uniform topology
    // (v1.0) it returns the caller's own CPU, so ready() == ready_on(self, t)
    // == the pre-#864 "enqueue on the CPU that woke you" behavior, exactly.
    // #107/F1: the smp_cpu_idx_self() here is a stale-tolerant placement HINT, not
    // a lock key -- ready_on re-reads the running CPU under its entry mask and
    // validates `target`, so a migration between this read and ready_on only
    // affects WHICH valid CPU's tree `t` lands on (benign on a uniform topology),
    // never which lock is taken.
    unsigned target = select_target_cpu(t, smp_cpu_idx_self());
    ready_on(target, t);
}

// Realize the INTERACTIVE band (ARCH 8.3) for a latency-critical USER thread.
// A thread that blocks waiting for a device IRQ (kobj_irq_wait) or for console
// input (devcons_read) is a latency-sensitive "terminal app / driver" in 8.3's
// taxonomy, so its wakes should preempt NORMAL work (via sched_wake_preempts).
// The two callers each enforce their OWN trust gate so the realized INTERACTIVE
// set stays narrow: kobj_irq_wait is implicitly CAP_HW_CREATE-gated (reaching it
// requires an IRQ kobj), and devcons_read gates on the trusted console session
// (owner/attached) -- this generic helper only adds the user-thread gate below.
// Sticky + one-way (NORMAL -> INTERACTIVE): set when the thread first takes the
// role; never demoted at v1.0 -- the dynamic boost-on-wake/demote-on-quantum
// classifier (Plan 9 sched) is the v1.x EEVDF lift (I-17).
//
// Gated to USER threads (proc->pgtable_root != 0): a kernel thread -- notably
// the in-kernel test runner, which drives both wait paths synchronously --
// stays NORMAL, so the boost never pollutes kernel scheduling or test
// isolation. Idempotent; ONLY NORMAL is promoted, so a pinned IDLE idle is
// never touched. `t->band` is written while `t` is current (RUNNING, in no run
// tree); the value publishes to a waker's under-cs->lock read via the
// sleep->wake->ready_on(insert_sorted under cs->lock) happens-before edge.
//
// Caveat (ARCH 8.3 "no aging across bands at v1.0"): a CPU-bound INTERACTIVE
// thread starves NORMAL. Bounded in practice -- the realized INTERACTIVE set is
// mostly-blocked + trusted (CAP_HW_CREATE drivers + the console-owner/attached
// session: the shell + login/corvus -- NOT an arbitrary console-stdin reader), plus
// the compositor warden designates, which is mostly blocked and NOT trusted, so at most
// SEAT_CLIENT_BAND_THREADS of its threads hold the band (8.3). The per-Proc quota (#65)
// bounds threads and pages, not CPU. Pick runs before requeue, so one spinning INTERACTIVE
// thread alternates with a NORMAL peer on its CPU; two on one CPU starve NORMAL there.
void sched_mark_interactive(struct Thread *t) {
    if (!t) return;
    if (t->magic != THREAD_MAGIC) return;
    if (!t->proc || !t->proc->as) return;                 // kernel thread: stays NORMAL
    if (t->band != SCHED_BAND_NORMAL) return;             // idempotent; never touch IDLE
    t->band = SCHED_BAND_INTERACTIVE;
}

// P2-Ce: finish_task_switch helper for thread_trampoline.
//
// A freshly-created thread's first run lands at thread_trampoline (set
// in ctx.lr by thread_create). thread_trampoline calls this helper to
// release the run-tree lock that prev held when switching to us.
// Mirrors the spin_unlock + msr daif sequence that the resume path
// of a normal sched()-via-context-switch executes — but called from
// asm, not C, since thread_trampoline doesn't have a sched() frame
// to return into.
//
// Thread_trampoline's IRQ-mask handling (msr daifclr, #2) follows
// this helper, so we don't need to touch DAIF here. This function
// only releases the lock that prev held at switch time.
//
// NULL-guard: thread_switch() (the legacy direct-switch primitive
// used by P2-A context tests) bypasses sched() and does NOT acquire
// a per-CPU run-tree lock. When a fresh thread is the target of a
// thread_switch into, the trampoline still runs, and this helper
// sees pending_release_lock = NULL (or stale from an earlier sched).
// Skip the unlock in that case. The "stale from earlier sched" case
// is closed by clearing pending_release_lock to NULL after each
// consumption.
void sched_arm_clear_on_cpu(struct Thread *prev) {
    struct CpuSched *cs = this_cpu_sched();
    cs->prev_to_clear_on_cpu = prev;
}

// B-2e2 (JIT-ON-WX-DESIGN B-2 item 4): the address space each CPU last
// installed, compared by value and never dereferenced -- a freed space's
// address reused by a new one can only add an interrupt, never lose one. The
// ASID allocator's active slot cannot serve: a rollover zeroes it while the
// CPU keeps running on its reserved ASID.
static struct AddrSpace *g_cpu_space[DTB_MAX_CPUS];

// The DSB is the switch's half of the store-buffering argument: a
// sched_sync_space that misses this store read its record after its own DSB,
// so the invalidation it published completed before this CPU's eret. It stays
// on a switch that keeps the space, where the record does not change, because
// it is also what completes prev's cache maintenance before prev can run on
// another CPU: EL0's DC CVAU; preempted; stolen; DSB ISH there says nothing of
// the DC here.
static void sched_record_space(struct AddrSpace *as) {
    unsigned cpu = smp_cpu_idx_self();
    if (cpu < DTB_MAX_CPUS)
        __atomic_store_n(&g_cpu_space[cpu], as, __ATOMIC_RELAXED);
    __asm__ __volatile__("dsb ish" ::: "memory");
}

#ifdef KERNEL_TESTS
const struct AddrSpace *sched_cpu_space(unsigned cpu) {
    if (cpu >= DTB_MAX_CPUS) return NULL;
    return __atomic_load_n(&g_cpu_space[cpu], __ATOMIC_RELAXED);
}
#endif // KERNEL_TESTS

// Checks of an outstanding ticket between offers of the CPU. An IPI round trip
// is microseconds; the kernel is not preemptible in a syscall (ARCH 8.12), so
// a target slow to unmask must not hold the caller's CPU from its other
// threads (Plan 9's procflushseg calls sched() in the same wait).
#define SYNC_SPACE_SPINS 4096u

u64 sched_sync_space(const struct AddrSpace *as) {
    u64 tickets[DTB_MAX_CPUS];
    u64 mask = 0;
    if (!as) return 0;
    // A masked wait could deadlock against a peer waiting on this CPU's ticket.
    ASSERT_IRQS_ENABLED("sched_sync_space waits for other CPUs' interrupts");
    // Everything the caller published (SYS_ICACHE_SYNC ends in DSB ISH too)
    // is complete before any record is read.
    __asm__ __volatile__("dsb ish" ::: "memory");
    // IRQs masked: the calling CPU cannot change while the records are read.
    // A thread of `as` that switches in on it later does so after the DSB.
    irq_state_t s = spin_lock_irqsave(NULL);
    unsigned self = smp_cpu_idx_self();
    unsigned n = smp_cpu_count();
    for (unsigned cpu = 0; cpu < n && cpu < DTB_MAX_CPUS; cpu++) {
        if (cpu == self) continue;
        if (__atomic_load_n(&g_cpu_space[cpu], __ATOMIC_RELAXED) != as) continue;
        u64 ticket = gic_barrier_send(cpu);
        // Unreachable: every CPU below smp_cpu_count() came online (bring-up
        // refuses a degraded boot) and is an SGI target (gic.c asserts
        // DTB_MAX_CPUS fits GICv2's list). Skipping one would void the call.
        if (!ticket) extinction("sched_sync_space: barrier IPI refused for a CPU running the space");
        tickets[cpu] = ticket;
        mask |= 1ull << cpu;
    }
    spin_unlock_irqrestore(NULL, s);
    // No timeout: a target takes the IPI when it next unmasks IRQs, and the
    // kernel's masked spans are bounded. An error here would let a stalled
    // vCPU change the caller's outcome rather than its duration.
    for (unsigned cpu = 0; cpu < DTB_MAX_CPUS; cpu++) {
        if (!(mask & (1ull << cpu))) continue;
        unsigned spins = 0;
        while (!gic_barrier_reached(cpu, tickets[cpu])) {
            __asm__ __volatile__("yield" ::: "memory");
            if (++spins == SYNC_SPACE_SPINS) {
                spins = 0;
                (void)sched_yield_hint();
            }
        }
    }
    return mask;
}

// RW-1 B-F1: the context-switch ASID pre-hook. Resolves next's Proc to its
// current-generation rolling ASID (asid_resolve; spec asid.tla FastSwitch /
// SlowSwitch) and composes the TTBR0_EL1 value into next's Context, so the asm
// cpu_switch_context loads a coherent (ASID | pgtable_root) for next's address
// space. kproc / kernel threads (pgtable_root == 0) keep the kernel TTBR0 baked
// at thread create -- the hook is a no-op for them (ASID 0, never the
// allocator). MUST run with IRQs masked on the CPU next is about to run on: the
// run-queue lock is held at the sched() call site (and thread_switch is the
// single-threaded test primitive), so smp_cpu_idx_self() names next's CPU and
// the per-CPU active slot the resolve publishes into is the right one.
//
// B-2e2: it also records the space this CPU is about to run (NULL for a kernel
// thread), for SYS_ICACHE_SYNC_SPACE, and every caller passes through here
// before next can fetch an EL0 instruction.
_Static_assert(ASID_TTBR0_SHIFT == 48 && ASID_USER_FIRST != 0,
               "context.S reads a TTBR0 whose top 16 bits are zero as a kernel thread's");

void sched_install_asid_ttbr0(struct Thread *next) {
    struct Proc *p = next->proc;
    struct AddrSpace *as = p ? p->as : NULL;
    if (as) {
        u64 asid = asid_resolve(&as->context_id, smp_cpu_idx_self());
        next->ctx.ttbr0 = (asid << ASID_TTBR0_SHIFT) | (u64)as->pgtable_root;
    }
    sched_record_space(as);
}

// LINEAGE L-2: install `t`'s CURRENT address space in the hardware, right now.
//
// Every other TTBR0 change in the tree happens at a context switch, where
// cpu_switch_context loads the value from ctx. execve is the sole path that
// swaps a LIVE thread's address space and then returns straight to EL0 through
// the exception frame -- no switch happens, so nothing would ever load the new
// root and the eret would land the new image's entry PC in the OLD translation.
//
// IRQs are masked across the pair for two reasons, both load-bearing:
//   - asid_resolve publishes into THIS CPU's active slot, and its contract
//     (arch/arm64/asid.c) is that the caller has IRQs masked on the CPU the
//     address space is about to run on;
//   - cpu_switch_context SAVES the live TTBR0_EL1 into prev->ctx.ttbr0
//     (context.S: `mrs x9, ttbr0_el1`). A preemption landing between the ctx
//     write and the msr would overwrite the freshly-composed value with the
//     stale hardware one, and the thread would resume translating through an
//     address space that is being torn down.
//
// The `isb` is what makes the switch a barrier for the caller: after it, no
// instruction fetch or data access on this CPU can still be walking the old
// root, which is the precondition addrspace_unref's teardown needs.
void sched_activate_addrspace(struct Thread *t) {
    if (!t || !t->proc || !t->proc->as) return;
    irq_state_t s = spin_lock_irqsave(NULL);
    sched_install_asid_ttbr0(t);
    __asm__ __volatile__("msr ttbr0_el1, %0\n\tisb"
                         :: "r"(t->ctx.ttbr0) : "memory");
    spin_unlock_irqrestore(NULL, s);
}

// With Proc.as NULL a switch composes no value for `t` and loads what the last one saved. So a
// switch between that store and this load would bring `t` back on the old space's ASID, which a
// rollover may have given to another space by then, and a speculative walk of the old tables
// would fill the TLB in that space's name (I-31).
void sched_leave_addrspace(struct Thread *t) {
    if (!t || !t->proc || t->proc->as) extinction("sched_leave_addrspace: the Proc has a space");
    if (!irqs_masked())                extinction("sched_leave_addrspace with interrupts on");
    t->ctx.ttbr0 = (u64)mmu_kernel_ttbr0_pa();
    __asm__ __volatile__("msr ttbr0_el1, %0\n\tisb" :: "r"(t->ctx.ttbr0) : "memory");
    sched_record_space(NULL);
}

// The resume half of every switch, run on the CPU that switched, by the thread
// it switched to, before anything else runs there: sched()'s tail, and
// sched_finish_task_switch for the trampolines and thread_switch. IRQs are
// masked throughout.
//
// P2-Cf: clearing prev's on_cpu tells a wakeup() spinner that prev's registers
// are saved and it may be made RUNNABLE. ARCH 7.3.2: an exited user prev is
// freed here, after the run-queue lock is released. Whether prev is one is
// read while on_cpu still pins it: once it clears, a sleeping prev can be
// woken, run, exit and be freed on another CPU.
static void sched_resume_tail(struct CpuSched *cs) {
    struct Thread *prev = cs->prev_to_clear_on_cpu;
    struct Thread *dead = NULL;
    cs->prev_to_clear_on_cpu = NULL;
    if (prev) {
        if (prev->state == THREAD_EXITING && prev->proc != kproc())
            dead = prev;
        __atomic_store_n(&prev->on_cpu, false, __ATOMIC_RELEASE);
    }
    spin_lock_t *lk = cs->pending_release_lock;
    cs->pending_release_lock = NULL;
    // RW-2 2A-F3: thread_switch bypasses sched() and arms no
    // pending_release_lock, so a thread it resumes can arrive with lk == NULL.
    if (lk) spin_unlock_raw(lk);   // #360: the cross-thread handoff release
    if (dead)
        thread_reap_dead(dead);
}

void sched_finish_task_switch(void) {
    sched_resume_tail(this_cpu_sched());
}

// The thread that `self` may run first out of `peer`'s queue, claimed by its on_cpu, or NULL.
static struct Thread *steal_from(struct CpuSched *peer, unsigned self, bool *contended_out) {
    if (!spin_trylock(&peer->lock)) {
        // Peer is mid-mutation (insert/remove/pick). We couldn't see
        // its tree. Mark contended so the caller can distinguish
        // "saw nothing" from "couldn't see anything".
        if (contended_out) *contended_out = true;
        return NULL;
    }

    // Pick the highest-priority STEALABLE thread from peer.
    //
    // SMP redesign (ARCH 8.4.2, invariant I-21): never migrate a CPU-pinned
    // thread (cpu_pinned). Pinned == every per-CPU idle (cpu0's bootcpu_idle
    // + each secondary's) + kthread -- all run on a static boot/idle stack
    // that belongs to one specific CPU. Under the uniform-EL1h model
    // exception frames build on the running thread's stack; migrating a
    // boot-stack thread to another CPU would build its frames on a stack its
    // origin CPU still owns -> cross-CPU stack corruption. cpu_pinned is the
    // single clean predicate REPLACING the prior (kstack_base != NULL &&
    // cand != g_bootcpu_idle) gate: the g_bootcpu_idle special case (a real
    // kstack the kstack_base gate did NOT exclude) was the #860 root cause;
    // a pinned in-tree idle is now skipped here by construction.
    struct Thread *stolen = NULL;
    for (unsigned b = 0; b < SCHED_BAND_COUNT && !stolen; b++) {
        // #866 F2: walk PAST pinned threads within the band -- a non-pinned
        // thread queued BEHIND a pinned one (behind kthread, or behind a
        // CPU's in-tree idle in BAND_IDLE) is still stealable. The prior
        // head-only check skipped the WHOLE band when its head was pinned,
        // diverging from sched_alpha.tla's StealCand (ANY non-pinned runq
        // member), and would strand what waits behind a pinned thread with an
        // older key. The vd_t sort is preserved: the FIRST non-pinned
        // thread in the band is the lowest-vd_t one.
        for (struct Thread *cand = peer->run_tree[b]; cand;
             cand = cand->runnable_next) {
            if (cand->cpu_pinned || !thread_may_run_on(cand, self)) continue;
            // ARCH 8.4.5 steal-invariant: we hold peer->lock, so peer is not
            // mid-switch (its spin_trylock would have failed) and its tree
            // holds only RUNNABLE, !on_cpu threads (RunqOnCpuSafe). Fail loud
            // if that ever breaks rather than steal a half-saved ctx.
            ASSERT_OR_DIE(cand->state == THREAD_RUNNABLE &&
                          !__atomic_load_n(&cand->on_cpu, __ATOMIC_ACQUIRE),
                          "try_steal: victim not RUNNABLE-and-off-cpu (run-tree invariant)");
            stolen = cand;
            unlink(peer, stolen);
            break;
        }
    }

    // #801/F1: claim the victim under peer->lock BEFORE releasing it.
    // Otherwise `stolen` sits out-of-tree + RUNNABLE + on_cpu==false in an
    // unlocked limbo between here and the picker's on_cpu set (~line 670),
    // so a concurrent thread_free could observe it free-able and reclaim it
    // mid-steal (a UAF on its ctx/kstack -- the F1 window the SMP prosecutor
    // found; production-unreachable today since only tests free a RUNNABLE
    // in-tree thread, but closed here for any future caller). Setting on_cpu
    // under peer->lock means a racing test claim, which also takes
    // peer->lock, either unlinked `stolen` FIRST (we won't find it) or finds
    // it gone and fails, and thread_free then refuses the readied thread
    // that has not exited. RELAXED matches the
    // picker's set; the peer->lock release/acquire is the inter-CPU publish
    // edge. on_cpu is later cleared normally when `stolen` is switched out.
    if (stolen)
        __atomic_store_n(&stolen->on_cpu, true, __ATOMIC_RELAXED);

    spin_unlock(&peer->lock);
    return stolen;
}

// P2-Ce: try to steal a runnable thread from a peer CPU's run tree.
// Returns NULL if no peer has work or all peers' locks are held by
// other ops. The stolen thread is REMOVED from the peer's tree;
// caller is responsible for inserting it (or making it `next`) in
// THIS CPU's context.
//
// Must be called with this CPU's run-tree lock HELD. Per-peer access
// uses spin_trylock — if any peer is mid-mutation, skip; the next
// sched() (or this CPU's own ready() arrival) will retry.
//
// The stolen thread keeps its key and its slice: a key is a time, the
// same on every CPU.
// P2-Dd: rotate the start index per try_steal invocation. With multiple
// CPUs concurrently trying to steal, fixed-order scanning concentrates
// spin_trylock contention on CPU 0; rotating spreads it. The counter
// is a single global atomic that all CPUs increment, so successive
// try_steal calls (from any CPU) get sequential start offsets. The
// spread is approximate, not strictly fair — CPUs racing on the
// counter may both observe similar values — but it's enough to break
// the pathological "everyone hits CPU 0 first" pattern.
static volatile u32 g_try_steal_rotate;

// P3-G: try_steal returns NULL on either "all peers genuinely empty" OR
// "some peer's lock was held — couldn't see its tree". Distinguishing
// matters at the SLEEPING-prev path: with prev blocking, NULL+contended
// is a transient race (retry); NULL+empty is a true deadlock (extinct).
// `contended_out` is set TRUE iff at least one peer was skipped due to
// spin_trylock failure. Closes R5-H F77.
//
// Out of line: sched() is in every deep chain, and its frame would be a third larger.
static __attribute__((noinline))
struct Thread *try_steal(struct CpuSched *cs, bool *contended_out) {
    if (contended_out) *contended_out = false;
    unsigned self = (unsigned)(cs - g_cpu_sched);
    u32 base = t_atomic_fetch_add_relaxed_u32((u32 *)&g_try_steal_rotate, 1u);
    u64  now  = timer_now_ns();
    bool gave = (s64)(now - cs->late_at) < (s64)SCHED_CALL_NS;

    for (unsigned k = 0; k < DTB_MAX_CPUS; k++) {
        unsigned i = (unsigned)((base + k) % DTB_MAX_CPUS);
        if (i == self) continue;
        struct CpuSched *peer = &g_cpu_sched[i];
        if (!peer->initialized) continue;
        // A CPU that came late has given its sleeper to an idle peer, and is back here before
        // that one has come, or has looked: the thread would sleep here again. If the peer
        // stays away the park is one over a peer's backlog, so this CPU looks again in 4 ms,
        // in time by then.
        if (gave && called_just_now(peer, now)) continue;
        struct Thread *stolen = steal_from(peer, self, contended_out);
        if (stolen) return stolen;
    }
    return NULL;
}

// HMP foundation (#864, ARCH §8.4.3): balance() -- the load-rebalancing
// abstraction. v1.0 body is PULL-only work-stealing (try_steal: an idle CPU
// pulls one non-pinned runnable thread from a peer). The abstraction is
// deliberately shaped to host a future capacity-aware PUSH path -- misfit
// migration, pushing a heavy task off a low-capacity CPU onto a high-capacity
// one even when the latter is not idle -- the one HMP mechanism a pull-only
// stealer structurally cannot express. The push ENQUEUE primitive already
// exists: ready_on (cross-CPU enqueue) + sched_notify_cpu (wake the target).
// So adding push is ADDITIVE (a tick-time misfit scan -> ready_on(high_cap_cpu)
// + IPI), not a scheduler rewrite -- the design-for-the-future shape the
// redesign pins (user-directed). Push is deferred to real heterogeneous HW
// (the empirical-EAS verification boundary, §8.4.4); v1.0 is pull-only. Same
// signature + contract as try_steal (the implementation it currently wraps).
static struct Thread *balance_pull(struct CpuSched *cs, bool *contended_out) {
    return try_steal(cs, contended_out);
}

void sched(void) {
    // #104/#107: MASK IRQs BEFORE resolving the per-CPU sched state. `cs` is
    // named by this_cpu_sched() = &g_cpu_sched[smp_cpu_idx_self()] (MPIDR). Read
    // with IRQs ENABLED this is a TOCTOU on the CPU identity: a timer-IRQ preempt
    // between the read and the run-tree-lock acquire can switch this thread out,
    // let a peer steal it, and resume it on ANOTHER CPU still inside this sched()
    // call -- with `cs` left pointing at the ORIGIN CPU's slot. sched() would then
    // acquire the origin CPU's lock while running elsewhere, breaking the per-CPU
    // pending_release_lock handoff and LEAKING that lock (the #104 SMP deadlock:
    // a later sched() on the origin CPU spins forever on the orphaned lock). The
    // bug is exposed under heavy migration churn -- which #60's syscall-return
    // preempt produced (every syscall return), so #104 first masked it by
    // removing that preempt; this is the real root-cause fix. Masking first pins
    // the CPU so smp_cpu_idx_self()/`cs` cannot go stale before cpu_switch_context
    // (after which the resume path re-reads this_cpu_sched() as `cs_now`). `s`
    // (the caller's DAIF) is restored on the resume + early-return paths. This is
    // `spin_lock_irqsave(NULL)` -- the mask-only form -- kept right here so the
    // per-CPU read below sits strictly inside the mask. Masking only I (not
    // A/SError) is intentional + sufficient: the sole migration vector in the
    // window is a taken IRQ (FIQ has no online source; an SError routes to
    // extinction, never a switch-out + steal).
    irq_state_t s = spin_lock_irqsave(NULL);

    // P2-Cd: read THIS CPU's sched state (migration-safe now -- IRQs masked).
    // All run-tree access goes through `cs`.
    struct CpuSched *cs = this_cpu_sched();
    if (!cs->initialized) extinction("sched() before this CPU's sched_init");

    // R5-H F93: clear the per-CPU need_resched flag at sched() entry.
    // preempt_check_irq already clears before calling, so this is a no-op
    // on the IRQ-driven path. For voluntary sched() callers (sleep,
    // exits, explicit yield), this absorbs a stale flag set by sched_tick
    // since the last preempt_check_irq -- preventing a redundant
    // preempt_check_irq -> sched() spin on the next IRQ. Under the entry mask
    // above, smp_cpu_idx_self() here names the same CPU as `cs`.
    need_resched_clear(smp_cpu_idx_self());

    // P2-Bc/Ce: per-CPU run-tree lock (IRQs already masked above). sched()
    // mutates shared state (run tree, current_thread via TPIDR_EL1); the lock
    // protects against a re-entrant preempt_check_irq ->
    // sched() AND a peer's try_steal (which try_locks and moves on if held).
    //
    // #360: RAW (uncounted) acquire -- this is the one cross-thread lock
    // handoff in the kernel: prev acquires here, the RESUMING thread (or a
    // fresh thread's trampoline) releases via pending_release_lock, so a
    // per-thread count cannot balance it. Sound without the count: IRQs are
    // masked from the entry mask above through the release, so the hold is
    // non-preemptible by masking. See spinlock.h (spin_lock_raw).
    spin_lock_raw(&cs->lock);

    // #107 loud-fail guard (the durable regression for a timing-only SMP race):
    // with the entry mask above, the per-CPU slot we just locked MUST belong to
    // the running CPU. A mismatch means a future change reintroduced the
    // read-before-mask TOCTOU -- fail loud here instead of silently leaking a
    // foreign CPU's run-queue lock (the #104 deadlock).
    ASSERT_OR_DIE((unsigned)(cs - g_cpu_sched) == smp_cpu_idx_self(),
                  "sched: per-CPU cs mismatches the running CPU (read-before-mask?)");

    struct Thread *prev = current_thread();
    if (!prev) extinction("sched() with no current thread");
    if (prev->magic != THREAD_MAGIC) extinction("sched() with corrupted current");

    // #360: a plain spinlock may never be held across sched() -- a descheduled
    // holder deadlocks every masked spinner behind it (the #359 class; the
    // lock-across-sleep twin of preempt_check_irq's gate). Every legitimate
    // caller holds none here: sleep/tsleep drop their locks first,
    // preempt_check_irq gates on count==0, exits / thread_exit_self / the
    // idle parks / the sqpoll terminal hold none. sched()'s own cs->lock is
    // the RAW-acquired handoff below -- never counted, never trips this.
    if (prev->preempt_count != 0u)   // breadcrumb names the outer acquire
        extinction_with_addr(
            "sched: plain spinlock held across sched() (lock-across-sleep)",
            (uintptr_t)g_spin_outer_acquire[smp_cpu_idx_self()]);

    // sched() respects prev->state — yield vs block dispatch:
    //   THREAD_RUNNING   → yield: prev → RUNNABLE + inserted into tree.
    //   THREAD_SLEEPING  → block: caller already transitioned. Don't
    //                       re-insert into run tree; some peer will
    //                       wake via wakeup()/ready() later.
    //   THREAD_EXITING   → exit: caller is winding down. Same as
    //                       SLEEPING — don't re-insert, ever. A user thread
    //                       is freed by sched_resume_tail on the other side
    //                       of this switch; a kernel thread by its joiner.
    //   THREAD_RUNNABLE  → INVALID — prev is current; it cannot be
    //                       both current and already runnable.
    //   _INVALID         → INVALID — magic check above caught corrupt
    //                       memory; any other state is a logic error.
    if (prev->state != THREAD_RUNNING &&
        prev->state != THREAD_SLEEPING &&
        prev->state != THREAD_EXITING) {
        extinction("sched: invalid prev state");
    }

    // One reading of the clock for the whole switch: prev is charged up to it,
    // next is stamped with it and any grant is keyed by it, so no time is counted
    // twice or lost.
    u64 now = timer_now_ns();
    charge(prev, now);

    struct Thread *next = pick_next(cs);
    bool steal_contended = false;
    if (!next) {
        // P2-Ce: try work-stealing before falling back to local
        // semantics. If a peer CPU has runnable threads we'd otherwise
        // sit idle while they're under-served — pull one over. We hold
        // our own lock through the steal (peer access uses try_lock).
        // P3-G: pass contention sentinel so we can distinguish "saw
        // peers empty" from "couldn't see peers due to lock-held".
        next = balance_pull(cs, &steal_contended);

        // P3-G F77 close: if try_steal failed AND some peer was contended
        // AND we're on the blocking path (extinction would fire below),
        // retry once. The peer's mid-mutation is transient (single critical
        // section in ready/sched/the test claim); a brief spin
        // before re-querying gives it time to release. Yield-path callers
        // (prev RUNNING) don't need the retry — they can keep running prev
        // and try again on the next sched.
        if (!next && steal_contended && prev->state != THREAD_RUNNING) {
            // Brief CPU-relax so the peer holding the contended lock has
            // time to release. The cap (~256 iters) is bounded so a
            // truly-empty system still extincts in finite time.
            for (volatile unsigned r = 0; r < 256; r++) { /* yield */ }
            next = balance_pull(cs, &steal_contended);
        }
    }
    if (!next) {
        if (prev->state != THREAD_RUNNING) {
            // SMP redesign (ARCH 8.4.2): structurally unreachable in steady
            // state. Every CPU has a pinned in-tree idle, so whenever a non-idle
            // thread is current its CPU's idle sits in run_tree[IDLE] (displaced
            // when that thread was picked) -- pick_next above ALWAYS finds at
            // least the idle (sched_alpha.tla IdleAvailable). The old design
            // dispatched the off-tree g_bootcpu_idle here on cpu0 (the #860 root
            // cause: a real-kstack thread that became stealable if leaked into a
            // tree); that special case is retired. The sole remaining way to
            // reach here is the boot window before sched_install_bootcpu_idle
            // readies cpu0's idle, or a secondary mis-init -- both are bugs. Fail
            // loud rather than run nothing.
            extinction("sched: deadlock -- current blocking, no runnable thread and no in-tree idle");
        }
    }
    if (!next) {
        // Yield path with no runnable peer: keep prev running, on a new
        // slice — sched() was called for preempt or explicit yield, and
        // either way prev is the only runnable thread.
        grant_slice(prev, now);
        // #360: RAW release pairing the RAW acquire above (a counted release
        // of an uncounted acquire underflows the per-thread count -- the
        // first-cut bug this comment memorializes). Then restore DAIF.
        spin_unlock_raw(&cs->lock);
        spin_unlock_irqrestore(NULL, s);
        return;
    }

    if (prev == next) {
        // RW-2 2A-F2: structurally impossible in the redesigned scheduler, so
        // fail loud rather than corrupt the tree. `prev` is `current` -- it is
        // on_cpu and is NOT in any run tree (it was unlinked when it became
        // current). pick_next returns only tree members; try_steal ASSERTs its
        // victim is RUNNABLE && !on_cpu (§8.4.5). Neither can return `prev`. The
        // prior body re-inserted a RUNNING, on_cpu thread into the run tree and
        // dropped the lock -- a latent RunqRunnable / RunqOnCpuSafe violation
        // (a running thread, lock-free, looking stealable) that would extinct
        // the *next* picker on its invariant ASSERT rather than here. Fail at
        // the source.
        extinction("sched: pick_next/try_steal returned the current thread");
    }

    if (prev->state == THREAD_RUNNING) {
        // Yield: a new slice, keyed later than every thread that waits, puts prev
        // at the back of its band's rotation. EVERY thread re-enters the tree here,
        // the per-CPU idles included -- an idle is an ordinary in-tree thread
        // (ARCH 8.4.2; the old g_bootcpu_idle off-tree exception is retired).
        // try_steal skips it via cpu_pinned, so an in-tree idle is never
        // migrated. This restores the "a non-idle thread is current => its CPU's
        // idle is in run_tree[IDLE]" invariant that makes the deadlock path above
        // unreachable.
        grant_slice(prev, now);
        prev->state = THREAD_RUNNABLE;
        insert_sorted(cs, prev);
    } else {
        // Block (SLEEPING) or exit (EXITING) — prev stays out of the run tree.
        // wakeup()/ready() will re-insert SLEEPING; EXITING never returns, and
        // sched_resume_tail frees it on the far side of this switch (a kernel
        // thread: its joiner). HMP foundation (#864): prev stopped
        // consuming CPU, so decay its util estimate (the dequeue-to-blocked
        // hook, ARCH §8.4.4). Inert on uniform topology + for pinned threads
        // (select_target_cpu ignores util there).
        sched_util_decay(prev);
        // A slice used up ends here as it would at a tick, behind the threads that
        // wait now, or threads that only ever sleep and wake each other would never
        // let one of them run. One with some left keeps its place: it woke briefly
        // and will again. Before the switch, so a waker, which waits for prev's
        // on_cpu to clear, reads the new key.
        if (sched_slice_spent(prev->slice_remaining)) grant_slice(prev, now);
    }

    next->state = THREAD_RUNNING;
    set_current_thread(next);

    // ARCH 8.4.5 idle_in_wfi accuracy (F7): the flag means "this CPU's current
    // thread is its idle." Set it at every switch so a CPU that switched its idle
    // AWAY to real work (next != idle) no longer looks idle to peers'
    // sched_notify_idle_peer (the F7 bug both review prosecutors found), and a CPU
    // that switched real work BACK to its idle (next == idle) is correctly marked
    // idle so the about-to-wfi resume re-declares it. The idle loop additionally
    // sets the flag TRUE before its sched() (covering the born-running first
    // iteration + the stays-idle no-switch case); together they keep the flag
    // accurate without reopening the R7 F128 window. `cs` is this CPU's slot;
    // cs->idle is the real idle (kthread placeholder overridden for cpu0 by
    // sched_install_bootcpu_idle). Set before the switch; after it we may resume
    // on a different CPU, but this set correctly describes THIS CPU's new current.
    if (next == cs->idle) mark_idle(cs);
    else cs->idle_in_wfi = false;

    // P2-Ce finish_task_switch handoff: stash the lock to be released
    // on the destination CPU. cs->pending_release_lock points at THIS
    // CPU's lock; the resuming thread reads its destination-CPU's
    // pending_release_lock (which after a cross-CPU migration steal-
    // path may differ from `cs` in our local frame). Either way, this
    // CPU's slot is the one whoever resumes here will read.
    cs->pending_release_lock = &cs->lock;

    // P2-Cf wait/wake race close: mark next as on_cpu BEFORE the
    // switch (it's about to be running), and stash prev so the
    // destination CPU's resume path can clear prev->on_cpu AFTER
    // cpu_switch_context completes (prev is fully switched out).
    // wakeup() spins on the waiter's on_cpu, so this transition
    // protects against a peer transitioning a still-running thread.
    // #801/F3: the store is RELAXED, not RELEASE -- correct because the only
    // inter-CPU edge guarding ctx/kstack reuse is the RELEASE-clear (~line 700)
    // -> ACQUIRE-load (thread_free / reap / wakeup) pairing; this set is consumed
    // in program order on this CPU. Any future reader that branches on
    // on_cpu==true for SAFETY must wait for false, never trust true. (The steal
    // path sets on_cpu earlier under peer->lock -- see try_steal -- so a stolen
    // `next` may already read true here; the idempotent re-store is harmless.)
    __atomic_store_n(&next->on_cpu, true, __ATOMIC_RELAXED);
    cs->prev_to_clear_on_cpu = prev;

    // RW-1 B-F1: install next's rolling-ASID TTBR0 before the asm switch loads
    // it. Runs here -- IRQs masked, cs->lock held, CPU stable -- so the ASID
    // resolve publishes into the active slot of the CPU next will run on.
    sched_install_asid_ttbr0(next);

    // 8a-2b (I-39): install next's Proc HW breakpoints onto THIS CPU (or clear
    // them + MDE if next is not debugged and this CPU had them loaded). Same
    // invariants as the ASID install -- IRQs masked, cs->lock held, CPU stable --
    // so the DBGB*/MDSCR writes take effect on the CPU next runs on, and the
    // per-CPU MDE isolation fires a bp ONLY while next's (debugged) Proc runs.
    hwdebug_switch_in(next);

    // prowl-1 (PROWL-DESIGN.md section 3.1): stamp the on-CPU time telemetry at
    // the switch boundary. prev was charged up to `now` above; next runs from it.
    {
        next->switched_in_at = now;

        // prowl-3a (PROWL-DESIGN.md section 3.3): the per-thread scheduler
        // counters, stamped at this same single chokepoint. Telemetry, but for
        // nsched and last_cpu: ready_on takes nsched == 0 as "has never run", to
        // grant the first slice, and a pinned thread that has run is placed on
        // last_cpu alone. Nothing outside /proc reads the others; single-writer per the
        // run_ns discipline
        // (prev switches OUT on this one CPU; next was picked by this one CPU).
        // `this_cpu` is derived from cs (asserted == smp_cpu_idx_self() above)
        // to avoid a redundant MPIDR read.
        //
        // A voluntary switch-OUT (prev going to SLEEPING) is a "park"; EXITING /
        // a yield-requeue (RUNNING->RUNNABLE) is not counted here.
        if (prev->state == THREAD_SLEEPING)
            __atomic_store_n(&prev->nsleeps, prev->nsleeps + 1, __ATOMIC_RELAXED);

        sched_note_switch_in(next, (u16)(unsigned)(cs - g_cpu_sched));

        // V-4c-2b (VIVARIUM section 6.17): the per-CPU context-switch count, the
        // /proc/stat `ctxt` source. Same chokepoint, same single-writer-per-CPU
        // discipline, same read-only-telemetry posture as the counters above --
        // and `cs` is already in hand, so this is one store to a line this CPU
        // owns. Counted for EVERY switch (idle included), which is what Linux's
        // `ctxt` counts.
        __atomic_store_n(&cs->nctxt, cs->nctxt + 1, __ATOMIC_RELAXED);
    }

    // #214 audit F1: a context switch proves the EL1h-sync handler chain on
    // this CPU is making progress -- a genuine recursive runaway (fault whose
    // handler faults, synchronously, IRQ-masked) never reaches here -- so
    // clear the recursion-depth counter. Without this, independent threads
    // time-sharing this CPU while each ASLEEP inside a legitimate EL1h-sync
    // handler (kernel-uaccess of a cold demand-paged FILE page blocking in
    // 9P) accumulate the per-CPU count and spuriously trip the depth-3 park.
    exception_sync_depth_reset_this_cpu();

    cpu_switch_context(&prev->ctx, &next->ctx);

    // Resumption: prev was switched back to. State and current_thread
    // were set by whichever peer transitioned us out of SLEEPING (via
    // wakeup → ready) or yielded back (via sched picking us). prev is
    // no longer in the run tree (the peer's pick_next removed it
    // before switching). It has the slice it was queued with: a switch-in
    // grants nothing.
    //
    // P2-Ce: lock release after migration. After cpu_switch_context
    // we may be on a DIFFERENT CPU than at sched-entry (work-stealing
    // moved us). The local `cs` variable points at our entry-CPU's
    // CpuSched, which is no longer the right lock to release. Re-read
    // this_cpu_sched() and unlock its pending_release_lock — the
    // destination CPU's prev set this field before switching to us.
    // Then restore IRQ state from our local frame's `s` (per-thread
    // value, captured at our sched entry).
    sched_resume_tail(this_cpu_sched());
    __asm__ __volatile__("msr daif, %x0\n" :: "r"(s) : "memory");
}

VISIBLE_IF_KERNEL_TESTS
unsigned sched_runnable_count_band(unsigned band) {
    if (band >= SCHED_BAND_COUNT) return 0;
    unsigned n = 0;
    for (unsigned i = 0; i < DTB_MAX_CPUS; i++) {
        struct CpuSched *cs = &g_cpu_sched[i];
        if (!cs->initialized) continue;
        n += __atomic_load_n(&cs->nr_queued[band], __ATOMIC_RELAXED);
    }
    return n;
}

unsigned sched_runnable_count(void) {
    // P2-Cd: aggregate runnable WORK across all CPUs' run trees. Diagnostic
    // only -- not a hot-path operation, and consulted by NO scheduling
    // decision (the /ctl `runnable` line, the boot print, and the in-kernel
    // quiescence assertions).
    //
    // SCHED_BAND_IDLE is EXCLUDED on purpose. The per-CPU idle threads are
    // always-runnable scheduler infrastructure, not pending work: EVERY CPU's
    // idle -- cpu0's bootcpu_idle AND each secondary's -- is an ordinary
    // BAND_IDLE in-tree thread (ARCH 8.4.2; the old off-tree g_bootcpu_idle is
    // retired), so the band filter uniformly excludes them all. Counting the
    // in-tree idles made this report a phantom backlog on an idle multi-CPU
    // system, and made the `sched_runnable_count()==0` quiescence assertions
    // race an idle thread that is in-tree (rather than the running thread) at
    // the check instant -- the #857 "smp8 cons.*" failure,
    // which was never console_mgr and never a kernel fault, just a benign idle
    // thread miscounted as work. Real runnable work (BAND_INTERACTIVE /
    // BAND_NORMAL) is still counted, so a genuinely stranded work thread is
    // never masked. Each band's count is kept under its CPU's lock by
    // insert_sorted and unlink, so nothing here follows a runnable_next that a
    // peer may be freeing.
    unsigned n = 0;
    for (unsigned b = 0; b < SCHED_BAND_COUNT; b++) {
        if (b != SCHED_BAND_IDLE) n += sched_runnable_count_band(b);
    }
    return n;
}

#ifdef KERNEL_TESTS
// Each CPU's per-band counts against a walk of its trees, under its lock.
bool sched_run_counts_match_trees_for_test(void) {
    for (unsigned i = 0; i < DTB_MAX_CPUS; i++) {
        struct CpuSched *cs = &g_cpu_sched[i];
        if (!cs->initialized) continue;
        bool ok = true;
        irq_state_t s = spin_lock_irqsave(&cs->lock);
        for (unsigned b = 0; b < SCHED_BAND_COUNT; b++) {
            u32 n = 0;
            for (struct Thread *t = cs->run_tree[b]; t; t = t->runnable_next) n++;
            if (n != cs->nr_queued[b]) ok = false;
        }
        spin_unlock_irqrestore(&cs->lock, s);
        if (!ok) return false;
    }
    return true;
}

// A CPU that takes a thread out of another's tree holds its own run lock from before
// that until it has said that it is not idle, and in between no tree has the thread and
// nobody seems to run it. So all the locks are held for the answer. One that is taken
// is a CPU at such work.
bool sched_at_rest_for_test(void) {
    const irq_state_t s = spin_lock_irqsave(NULL);
    const unsigned self = smp_cpu_idx_self();
    u32 held = 0;
    bool rest = true;
    for (unsigned i = 0; i < DTB_MAX_CPUS && rest; i++) {
        struct CpuSched *cs = &g_cpu_sched[i];
        if (!cs->initialized) continue;
        if (!spin_trylock(&cs->lock)) { rest = false; break; }
        held |= 1u << i;
        if (i != self && !cs->idle_in_wfi) rest = false;
        for (unsigned b = 0; b < SCHED_BAND_COUNT; b++)
            if (b != SCHED_BAND_IDLE && cs->run_tree[b]) rest = false;
    }
    for (unsigned i = 0; i < DTB_MAX_CPUS; i++)
        if (held & (1u << i)) spin_unlock(&g_cpu_sched[i].lock);
    spin_unlock_irqrestore(NULL, s);
    return rest;
}

bool sched_at_rest_as_cpu_takes_for_test(unsigned cpu) {
    const irq_state_t s = spin_lock_irqsave(&g_cpu_sched[cpu].lock);
    const bool rest = sched_at_rest_for_test();
    spin_unlock_irqrestore(&g_cpu_sched[cpu].lock, s);
    return rest;
}
#endif

// TI-4d: is there ANY queued non-idle runnable work anywhere? Reads ONLY each
// band's HEAD pointer (a stable slot in g_cpu_sched[]) and tests it for NULL --
// it never dereferences a Thread, so it cannot follow a runnable_next that a
// peer is concurrently freeing. That makes it safe to call lock-free on the hot
// idle-park path (3M+ times during boot). A
// relaxed load races a concurrent insert/unlink, but the answer is only used as
// a statistic-at-this-instant -- a few-ns-stale yes/no is exactly right for the
// "was work queued when I parked" sample. SCHED_BAND_IDLE excluded (the per-CPU
// idle threads are infrastructure, not pending work -- same rule as the count).
static bool sched_has_runnable_work(void) {
    for (unsigned i = 0; i < DTB_MAX_CPUS; i++) {
        struct CpuSched *cs = &g_cpu_sched[i];
        if (!cs->initialized) continue;
        for (unsigned b = 0; b < SCHED_BAND_COUNT; b++) {
            if (b == SCHED_BAND_IDLE) continue;
            if (__atomic_load_n(&cs->run_tree[b], __ATOMIC_RELAXED)) return true;
        }
    }
    return false;
}

// TI-4d work-conservation accumulators. Updated only from sched_idle_park (each
// park adds one sample); read by sched_wc_stats. Relaxed atomics -- they are
// pure statistics, no ordering dependency on other state. The tickless_* subset
// counts only parks that went tickless (production); the regression lives there.
static u64 g_wc_park_events;
static u64 g_wc_starved_events;
static u64 g_wc_starved_ns;
static u64 g_wc_max_starved_ns;
static u64 g_wc_tickless_parks;
static u64 g_wc_tickless_starved_events;
static u64 g_wc_tickless_starved_ns;
static u64 g_wc_tickless_max_starved_ns;
// Wake-source telemetry (TI-4e): a tickless park woken by an IPI (prompt, the
// common case) vs by the one-shot/backstop timer. The split is the wake-path
// health signal -- TI-4e measured 99.85% IPI under the 100 ms deep-park, proving
// the wake path correct (the boot slowdown was HVF deep-park resume LATENCY, not
// a stranding bug); under the 4 ms re-poll the one-shot share rises by design.
static u64 g_wc_tickless_oneshot_wakes;
static u64 g_wc_tickless_ipi_wakes;

// Relaxed atomic monotonic-max: store dt iff it exceeds the current value.
static void wc_max_update(u64 *slot, u64 dt) {
    u64 prev = __atomic_load_n(slot, __ATOMIC_RELAXED);
    while (dt > prev &&
           !__atomic_compare_exchange_n(slot, &prev, dt, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        // prev was reloaded by the failed CAS; retry while dt is still larger.
    }
}

void sched_wc_stats(struct sched_wc_stats *out) {
    if (!out) return;
    out->park_events    = __atomic_load_n(&g_wc_park_events, __ATOMIC_RELAXED);
    out->idle_ns        = 0;
    for (unsigned i = 0; i < DTB_MAX_CPUS; i++) out->idle_ns += sched_cpu_idle_ns(i);
    out->starved_events = __atomic_load_n(&g_wc_starved_events, __ATOMIC_RELAXED);
    out->starved_ns     = __atomic_load_n(&g_wc_starved_ns, __ATOMIC_RELAXED);
    out->max_starved_ns = __atomic_load_n(&g_wc_max_starved_ns, __ATOMIC_RELAXED);
    out->tickless_parks =
        __atomic_load_n(&g_wc_tickless_parks, __ATOMIC_RELAXED);
    out->tickless_starved_events =
        __atomic_load_n(&g_wc_tickless_starved_events, __ATOMIC_RELAXED);
    out->tickless_starved_ns =
        __atomic_load_n(&g_wc_tickless_starved_ns, __ATOMIC_RELAXED);
    out->tickless_max_starved_ns =
        __atomic_load_n(&g_wc_tickless_max_starved_ns, __ATOMIC_RELAXED);
    out->tickless_oneshot_wakes =
        __atomic_load_n(&g_wc_tickless_oneshot_wakes, __ATOMIC_RELAXED);
    out->tickless_ipi_wakes =
        __atomic_load_n(&g_wc_tickless_ipi_wakes, __ATOMIC_RELAXED);
}

// prowl-3a (PROWL-DESIGN.md section 3.4): cumulative ns `cpu` spent idle-parked
// -- the /ctl/cpu per-CPU meter denominator. 0 for an out-of-range or uninitialized
// CPU (a never-brought-up secondary reads a clean 0, not garbage).
//
// A park ends with the clock of its own CPU, read a moment before the word says so, and a
// reader in that moment is told a little more than the word says behind it. What was told
// stands: a reader takes differences.
static u64 g_idle_told[DTB_MAX_CPUS];

VISIBLE_IF_KERNEL_TESTS
u64 idle_clock_at(u64 word, u64 now_ns) {
    return ((word & 1u) ? word - 1u + 2u * now_ns : word) >> 1;
}

u64 sched_cpu_idle_ns(unsigned cpu) {
    if (cpu >= DTB_MAX_CPUS) return 0;
    if (!g_cpu_sched[cpu].initialized) return 0;
    u64 word = __atomic_load_n(&g_cpu_sched[cpu].idle_clock, __ATOMIC_ACQUIRE);
    wc_max_update(&g_idle_told[cpu], idle_clock_at(word, timer_now_ns()));
    return __atomic_load_n(&g_idle_told[cpu], __ATOMIC_RELAXED);
}

#ifdef KERNEL_TESTS
unsigned sched_test_idle_depth(unsigned cpu) {
    return cpu < DTB_MAX_CPUS ? __atomic_load_n(&g_cpu_sched[cpu].sleep.depth, __ATOMIC_RELAXED) : 0;
}
#endif

// V-4c-2b (VIVARIUM section 6.17): cumulative context switches performed on
// `cpu` -- the /proc/stat `ctxt` source, summed across CPUs by the diorama.
// Same guards as sched_cpu_idle_ns: a never-brought-up secondary reads a clean
// 0 rather than garbage.
u64 sched_cpu_ctxt(unsigned cpu) {
    if (cpu >= DTB_MAX_CPUS) return 0;
    if (!g_cpu_sched[cpu].initialized) return 0;
    return __atomic_load_n(&g_cpu_sched[cpu].nctxt, __ATOMIC_RELAXED);
}

#ifdef KERNEL_TESTS
// A snapshot of every runnable thread across ALL CPUs' run trees (every band,
// INCLUDING idle -- the dump shows everything so a quiescence failure can be
// fingerprinted), with enough identity (cpu / tid / band / state / on_cpu /
// proc) to name a thread. Each CPU's trees are copied under its lock and
// printed after it, so no thread is read after a peer may have freed it and
// the UART never runs under a run-queue lock. Called from the test-fail path
// only. This is the instrument that cracked #857 (cpu=1 tid=1 band=IDLE = a
// benign secondary idle thread, not a stranded work thread).
#define SCHED_DUMP_MAX 16u
void sched_dump_runnable(const char *tag) {
    struct {
        int        tid;
        unsigned   band;
        unsigned   state;
        bool       on_cpu;
        bool       magic_ok;
        uintptr_t  proc;
    } row[SCHED_DUMP_MAX];
    uart_puts("  [runnable-dump ");
    uart_puts(tag ? tag : "?");
    uart_puts("]\n");
    for (unsigned i = 0; i < DTB_MAX_CPUS; i++) {
        struct CpuSched *cs = &g_cpu_sched[i];
        if (!cs->initialized) continue;
        unsigned n = 0, more = 0;
        irq_state_t s = spin_lock_irqsave(&cs->lock);
        for (unsigned b = 0; b < SCHED_BAND_COUNT; b++) {
            for (struct Thread *t = cs->run_tree[b]; t; t = t->runnable_next) {
                if (n == SCHED_DUMP_MAX) { more++; continue; }
                row[n].tid      = t->tid;
                row[n].band     = b;
                row[n].state    = (unsigned)t->state;
                row[n].on_cpu   = t->on_cpu;
                row[n].magic_ok = t->magic == THREAD_MAGIC;
                row[n].proc     = (uintptr_t)t->proc;
                n++;
            }
        }
        spin_unlock_irqrestore(&cs->lock, s);
        for (unsigned k = 0; k < n; k++) {
            uart_puts("    cpu=");    uart_putdec((u64)i);
            uart_puts(" tid=");       uart_putdec((u64)(unsigned)row[k].tid);
            uart_puts(" band=");      uart_putdec((u64)row[k].band);
            uart_puts(" state=");     uart_putdec((u64)row[k].state);
            uart_puts(" on_cpu=");    uart_putdec((u64)(row[k].on_cpu ? 1u : 0u));
            uart_puts(" proc=");      uart_puthex64((u64)row[k].proc);
            uart_puts(" magic_ok=");  uart_putdec((u64)(row[k].magic_ok ? 1u : 0u));
            uart_puts("\n");
        }
        if (more) {
            uart_puts("    cpu=");    uart_putdec((u64)i);
            uart_puts(" +");          uart_putdec((u64)more);
            uart_puts(" more\n");
        }
    }
}
#endif // KERNEL_TESTS

// ============================================================================
// Plan 9 wait/wake protocol — sleep + wakeup over Rendez (P2-Bb).
//
// Maps to scheduler.tla actions:
//   sleep   ↔ WaitOnCond  (atomic cond-check + sleep transition + enqueue
//                          under r->lock).
//   wakeup  ↔ WakeAll     (atomic clear waiter + RUNNABLE transition
//                          under r->lock, and ready behind it).
//
// The atomicity that defeats the missed-wakeup race comes from r->lock:
// cond is checked under the lock; if cond is FALSE the thread enqueues
// itself + transitions to SLEEPING BEFORE the lock is released. Any
// wakeup that fires after the lock release sees the waiter and wakes
// it. Any wakeup that fires before the cond check has already set cond
// TRUE; the cond check observes TRUE and takes the fast path.
//
// IRQ discipline: r->lock is held with spin_lock_irqsave so concurrent
// IRQ-context wakeups can't preempt the cond check / sleep transition
// at UP. P2-Bc lands the timer-IRQ scheduler tick that exercises this;
// P2-C lands the SMP cross-CPU race + finish_task_switch pattern.
//
// Single-waiter discipline: at most one Thread per Rendez at a time.
// extincts on second sleeper. Multi-waiter wait queues land at Phase 5
// (poll, futex).
// ============================================================================

// P5-tsleep, C8b: the per-CPU timer bases. Every thread inside a deadlined tsleep()
// is linked on one base, sorted by deadline, and that CPU's tick expires the base's
// head (the shape of Plan 9's portclock.c and Linux's hrtimer bases). What that CPU has
// let pass by more than SCHED_LATE_NS, any other expires (serve_late_peers).
//
// A WAKE TAKES NO TIMER LOCK. wakeup() and the death and note wakers take r->lock
// alone, so a wake leaves its sleeper's entry on the base, and the SLEEPER unlinks it
// on its way out of tsleep. That is what makes an entry's r valid under the base lock:
// its owner cannot leave tsleep, and so cannot end r's life, without taking that lock
// (timer_base_leave). A stale entry is harmless: the tick takes it off and wakes
// nothing, since wake_rendez_waiter's caller re-checks SLEEPING on r under r->lock.
//
// Order: wait_lock -> a base's lock -> r->lock -> CpuSched.lock. The tick enters at the
// base's lock, and a wake has let go of the two in the middle before it takes the last.
// At most one base's lock is held, and a holder has IRQs masked: the
// tick's IRQ takes it. A CPU waits for the lock of its own base and tries another's.
//
// A sleeper links on the CPU it runs on, with IRQs masked until it has switched out,
// so its own base's tick cannot find it mid-switch. The exception is a secondary whose
// tick is not armed yet, the deterministic test phase and the moment after it, which
// links on cpu0's, whose tick always runs (timer_base_here). Another CPU can find it so,
// and passes it over by its on_cpu. specs/tsleep.tla.
//
// Insertion walks from the tail: a program's waits tend to share a timeout, so a new
// deadline is usually the latest. Mixed deadlines cost O(that CPU's timed sleepers).
struct TimerBase {
    spin_lock_t    lock;
    struct Thread *head;
    struct Thread *tail;
    // The head's deadline, 0 when the base is empty (a linked sleep_deadline is a
    // post-boot CNTVCT value, never 0). Written under the lock; read without it, so the
    // ordinary tick and an idle CPU's one-shot take no lock at all. A stale read costs a
    // lock taken for nothing, or, for a link from another CPU, the wait until that link's
    // kick lands (gic_send_ipi orders the store before it). In the test phase the kick is
    // gated off: cpu0 reads it at its next tick, or an idle cpu0 at its backstop.
    u64            earliest;
} __attribute__((aligned(64)));

static struct TimerBase g_timer_base[DTB_MAX_CPUS];

// IRQs masked: the answer holds only while this thread stays on this CPU.
static struct TimerBase *timer_base_of_this_cpu(void) {
    unsigned cpu = smp_cpu_idx_self();
    if (cpu >= DTB_MAX_CPUS) extinction("timer base: cpu idx out of range");
    return &g_timer_base[cpu];
}

// Where a sleeper on this CPU links. IRQs masked, as above.
static struct TimerBase *timer_base_here(void) {
    struct TimerBase *b = timer_base_of_this_cpu();
    if (b != &g_timer_base[0] && !g_cpu_sched[b - g_timer_base].tick_armed) return &g_timer_base[0];
    return b;
}

static void timer_base_set_earliest(struct TimerBase *b) {
    __atomic_store_n(&b->earliest, b->head ? b->head->sleep_deadline : 0, __ATOMIC_RELAXED);
}

// After the last equal deadline, so equal deadlines expire in the order they slept.
// Caller holds b->lock; t's sleep_deadline and rendez_blocked_on are set.
static void timer_base_link(struct TimerBase *b, struct Thread *t) {
    struct Thread *after = b->tail;
    while (after && after->sleep_deadline > t->sleep_deadline)
        after = after->timerwait_prev;
    t->timerwait_prev = after;
    t->timerwait_next = after ? after->timerwait_next : b->head;
    if (t->timerwait_next) t->timerwait_next->timerwait_prev = t;
    else                   b->tail = t;
    if (after) after->timerwait_next = t;
    else       b->head = t;
    __atomic_store_n(&t->timer_base_cpu, (u16)(b - g_timer_base) + 1u, __ATOMIC_RELAXED);
    timer_base_set_earliest(b);
}

// Caller holds b->lock and t is linked on b.
static void timer_base_unlink(struct TimerBase *b, struct Thread *t) {
    if (t->timerwait_prev) t->timerwait_prev->timerwait_next = t->timerwait_next;
    else                   b->head = t->timerwait_next;
    if (t->timerwait_next) t->timerwait_next->timerwait_prev = t->timerwait_prev;
    else                   b->tail = t->timerwait_prev;
    t->timerwait_next = NULL;
    t->timerwait_prev = NULL;
    __atomic_store_n(&t->timer_base_cpu, 0, __ATOMIC_RELAXED);
    timer_base_set_earliest(b);
}

// The sleeper's way off its base, ahead of clearing rendez_blocked_on: the tick reads
// that under the base lock for as long as the entry is linked. Only the tick clears the
// mark behind this thread's back, so a mark read as 0 needs no lock: the tick is done
// with this thread once this thread holds r->lock, which it takes next.
static void timer_base_leave(struct Thread *t) {
    u16 mark = __atomic_load_n(&t->timer_base_cpu, __ATOMIC_RELAXED);
    if (!mark) return;
    struct TimerBase *b = &g_timer_base[mark - 1u];
    spin_lock(&b->lock);
    if (t->timer_base_cpu) timer_base_unlink(b, t);
    spin_unlock(&b->lock);
}

// Tickless idle (NO_HZ_IDLE; docs/TICKLESS-IDLE.md TI-1). The earliest deadline on THIS
// CPU's base, the absolute CNTVCT value this CPU's one-shot must cover, or 0 if none:
// every other base has its own CPU to be woken for it. A stale entry at the head costs one
// early wake. A deadline already in the past is returned as-is: the one-shot clamp fires
// it ASAP, which is correct for an overdue sleeper.
VISIBLE_IF_KERNEL_TESTS
u64 timerwait_earliest_deadline(void) {
    irq_state_t s = spin_lock_irqsave(NULL);
    u64 earliest = __atomic_load_n(&timer_base_of_this_cpu()->earliest, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(NULL, s);
    return earliest;
}

#ifdef KERNEL_TESTS
unsigned timer_base_walk_for_test(struct Thread **out, unsigned cap,
                                  struct Thread **tail, u64 *earliest) {
    irq_state_t s = spin_lock_irqsave(NULL);
    struct TimerBase *b = timer_base_here();
    spin_lock(&b->lock);
    unsigned n = 0;
    struct Thread *prev = NULL;
    bool broken = false;
    for (struct Thread *p = b->head; p; prev = p, p = p->timerwait_next) {
        if (p->timerwait_prev != prev) broken = true;
        if (n < cap) out[n] = p;
        n++;
    }
    *tail     = b->tail;
    *earliest = __atomic_load_n(&b->earliest, __ATOMIC_RELAXED);
    spin_unlock(&b->lock);
    spin_unlock_irqrestore(NULL, s);
    return broken ? ~0u : n;
}

irq_state_t timer_base_lock_for_test(void) {
    irq_state_t s = spin_lock_irqsave(NULL);
    spin_lock(&timer_base_here()->lock);
    return s;
}

void timer_base_unlock_for_test(irq_state_t s) {
    spin_unlock(&timer_base_here()->lock);
    spin_unlock_irqrestore(NULL, s);
}

bool timer_base_is_free_for_test(void) {
    irq_state_t s = spin_lock_irqsave(NULL);
    struct TimerBase *b = timer_base_here();
    bool got = spin_trylock(&b->lock);
    if (got) spin_unlock(&b->lock);
    spin_unlock_irqrestore(NULL, s);
    return got;
}
#endif // KERNEL_TESTS

// P5-tsleep: the wake transition shared by wakeup() and the sched_tick
// timeout scan. Transitions the SLEEPING waiter t of r to RUNNABLE and
// readies it. `timed_out` records the cause in t->sleep_timedout for
// tsleep's resume.
//
// Caller holds r->lock, with IRQs masked, and has validated r->waiter == t with t SLEEPING on
// r. Any timer entry of t's stays where it is: t takes it off when it runs.
//
// r->lock is let go here, ahead of ready(). That takes the lock of a run queue, and may send an
// interrupt, and t, already run by the CPU that was called, needs r->lock to leave its sleep.
// Until ready() t is RUNNABLE and in no queue, and this CPU's alone: no other waker finds it
// on r. r is not touched behind the release, for t could end its life then.
//
// Maps to the wake effect shared by tsleep.tla's Wakeup and TickFire.
//
// A part of its two callers, and not a frame more below them (interrupt_cpus).
static inline __attribute__((always_inline))
void wake_rendez_waiter(struct Rendez *r, struct Thread *t, bool timed_out) {
    // P2-Cf SMP race: if t is still mid-switch-out on its previous CPU
    // (cpu_switch_context still saving regs to t->ctx), readying it
    // would let a peer pick it from a half-saved context. Spin until
    // the previous CPU's resume path clears on_cpu. wakeup() can hit
    // this window; timer_base_expire() pre-filters on_cpu, so the spin is
    // a no-op when the caller is the timeout scan.
    if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) spin_waits();
    while (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) {
        __asm__ __volatile__("yield" ::: "memory");
    }
    r->waiter            = NULL;
    // P6 #811: do NOT clear t->rendez_blocked_on here. Only the OWNING Thread
    // mutates it -- it is cleared on the owner's sleep/tsleep resume, under the
    // owner's own wait_lock -- so the group-terminate cascade can read it
    // lock-safely (under wait_lock). Clearing it here (under r->lock, not
    // wait_lock) would race the cascade's read. The owner is still SLEEPING at
    // this point, so rendez_blocked_on stays == r until it resumes and clears.
    t->sleep_timedout    = timed_out;
    t->state             = THREAD_RUNNABLE;
    spin_unlock(&r->lock);
    ready(t);
}

// What may end a sleep before its condition holds, each tier including the one
// before it: group death; a death that some thread has committed, in a wait that
// only CPUs bound; a terminate latch (LS-5c, ARCH §8.8.2); a caught note
// (item 11, §8.8.3). The values start at 2 so that a bool passed where a mode
// belongs (0 or 1) is refused rather than read as a mode.
enum sleep_unwind {
    SLEEP_UNWIND_DEATH = 2,
    SLEEP_UNWIND_BRIEF,
    SLEEP_UNWIND_TERMINATE,
    SLEEP_UNWIND_NOTE,
};

static bool sleep_death_pending(struct Thread *t, enum sleep_unwind unwind) {
    if (unwind == SLEEP_UNWIND_DEATH) return thread_group_death_pending(t);
    if (unwind == SLEEP_UNWIND_BRIEF) return thread_death_decided(t);
    return thread_die_pending(t);
}

// ARCH 8.8.3: publish the kind of wait `t` is entering, under its wait_lock
// (held on entry, held on return), where the posting walk re-checks a pick
// before designating it. A designation this wait cannot honour -- every family
// when the wait holds, a masked one when it unwinds -- is handed off before the
// thread blocks (specs/caught_target.tla Handoff), so a thread is never left
// holding a note it cannot take. Returns the kind to restore on the way out: a
// stop park nests a wait inside a wait.
static u8 sleep_caught_wait_enter(struct Thread *t, bool caught_ok, irq_state_t *s) {
    u8 outer = t->caught_wait;
    u8 kind  = thread_caught_wait_kind(t, caught_ok);
    __atomic_store_n(&t->caught_wait, kind, __ATOMIC_RELAXED);
    u16 keep = kind == CAUGHT_WAIT_UNWINDS ? (u16)~t->note_mask : 0u;
    if (__atomic_load_n(&t->note_target, __ATOMIC_RELAXED) & (u16)~keep) {
        spin_unlock_irqrestore(&t->wait_lock, *s);
        notes_handoff_target(t, keep);
        *s = spin_lock_irqsave(&t->wait_lock);
    }
    return outer;
}

// item 11 (ARCH §8.8.3): the shared core of sleep(), sleep_noteintr() and
// sleep_death_only(). SLEEP_UNWIND_NOTE enables the caught-note unwind
// (SLEEP_NOTEINTR): a deliverable caught note interrupts the wait ALONGSIDE the
// death-interrupt. It is OPT-IN per wait because the caught-note unwind returns
// to userspace and CONTINUES (must be fully EINTR-safe). SLEEP_UNWIND_DEATH
// drops the terminate latch as well (DEBUG-FS-DESIGN §5g): a stop park must
// hold against an interrupt, and a parent suspend must not return on a latch a
// peer can revoke while its child still shares the parent's AddrSpace. Death is
// always checked first.
static int sleep_common(struct Rendez *r, int (*cond)(void *arg), void *arg,
                        enum sleep_unwind unwind) {
    const bool caught_ok = unwind == SLEEP_UNWIND_NOTE;
    if (!r)    extinction("sleep(NULL rendez)");
    if (!cond) extinction("sleep with NULL cond");
    if (unwind != SLEEP_UNWIND_DEATH && unwind != SLEEP_UNWIND_BRIEF &&
        unwind != SLEEP_UNWIND_TERMINATE && unwind != SLEEP_UNWIND_NOTE)
        extinction("sleep: not an unwind mode");

    struct Thread *t = current_thread();
    if (!t)                       extinction("sleep: no current thread");
    if (t->magic != THREAD_MAGIC) extinction("sleep: corrupted current");

    // P6 #811: wait_lock is the OUTERMOST wait-lock (ARCH §8.8.1) and carries
    // the IRQ mask for the whole call (incl. the sched() yields). It is taken
    // BEFORE r->lock so the group-terminate cascade -- which holds a peer's
    // wait_lock while it reads rendez_blocked_on and wakeup()s the rendez --
    // is serialized against this Thread's register-then-observe of
    // group_exit_msg (the I-9 death-wake close).
    irq_state_t s = spin_lock_irqsave(&t->wait_lock);
    // A brief wait is none to the pick: the thread is at its tail soon, keeps what it is
    // designated for, and no sleeper is interrupted in its place.
    u8 outer_wait = unwind == SLEEP_UNWIND_BRIEF ? t->caught_wait
                                                 : sleep_caught_wait_enter(t, caught_ok, &s);
    spin_lock(&r->lock);

    int rc = SLEEP_OK;
    // Loop: re-check cond on each wakeup. Single-waiter UP: cond should be true
    // after a normal wakeup. The loop also absorbs spurious / cascade wakes.
    while (!cond(arg)) {
        // 8c-2 stop-of-a-sleeper (DEBUG-FS-DESIGN 5c.2): if a stop is pending
        // on this EL0 Proc -- a debugger stop OR (PTY-1f) a job-control stop;
        // the gate is proc_stop_requested's debug|job disjunction (round-2
        // R2-F2: a flag this detour does not read re-opens the #89 freeze via
        // the job axis), which reads false in a dying group, so a dying Proc's
        // closer, which reads no death here, never parks for a stop --
        // DETOUR: park on our own debug_rendez until BOTH owners clear, then
        // re-loop to re-check the ORIGINAL cond (the
        // syscall re-blocks in place; no unwind, no restart). The flag reads
        // are UNDER wait_lock, held continuously from here through the
        // register + sched-drop below, so they serialize with each deliver's
        // RELEASE-set + per-peer wait_lock wake: either we observe a set flag
        // here, or we register on r and the deliver's wake-walk (which takes
        // our wait_lock) finds us + wakes us -> the next iteration observes
        // it -- no stop-wake lost (register-then-observe, I-9). Gated
        // `r != &debug_rendez` so the nested park (which IS a sleep on
        // debug_rendez) does not recurse; gated `t->proc` so a kernel thread
        // (never stoppable) is skipped. SLEEP_INTR from the park = group death
        // while stop-parked -> unwind the outer syscall (DEATH WINS over a
        // stop, exactly as at the tail). The park sleeps death-only, so a
        // latched interrupt waits for the stop to clear; this loop's die-check
        // then unwinds for it if this wait is one that does, and a death-only
        // wait leaves it for its caller's tail (DEBUG-FS-DESIGN 5g).
        // specs/debug_stop.tla StopWakesSleeper; pty_stop.tla stopOwners.
        if (r != &t->debug_rendez && thread_stop_requested(t)) {
            // 8c-3 (#89; DEBUG-FS-DESIGN 5c.6): the elected 9P reader sets
            // stop_unwinds for its whole blocking recv. A stop must NOT park it in
            // place here -- it holds reader_active, and a parked reader freezes
            // every survivor sharing the client. UNWIND instead, at any byte of a
            // frame (ARCH 8.8.1.1: the client keeps what the reader has read, at
            // c->rx_got, for the next reader): return SLEEP_INTR
            // (reusing the death-interrupt propagation the transport recv already
            // tolerates -- leaves the transport reusable, no ERROR latch), so
            // client_wait regains control, releases + hands off the role, then
            // parks role-free (stop_unwinds cleared) via the branch below. Break
            // with the locks HELD (like the die-check below) -> the post-loop
            // release balances. The recv-return is classified at the client layer
            // via the STABLE stop_unwound latch this branch sets (below), NOT by
            // re-reading debug_stop_req (which races an async proc_debug_resume --
            // the F1 re-audit's whole-FS-DoS root cause).
            if (t->stop_unwinds) {
                // F1 re-audit: latch a STABLE stop-unwound signal the client
                // classifier reads (SLEEP_INTR aliases death + a transport error;
                // re-reading debug_stop_req races an async proc_debug_resume). Set
                // + read by THIS thread only -> a concurrent resume cannot flip it.
                // A death-only wait's callers read SLEEP_INTR as group death (a
                // vfork parent would return with its child on its stack), and
                // only the 9P client's waits set stop_unwinds (the reader's
                // recv, the rpc sleep, the progress park, the self-pump's wait
                // for a reply or room, a Tversion whose caller may not park)
                // and the wait for a fork's copy, none of which waits so.
                if (unwind == SLEEP_UNWIND_DEATH)
                    extinction("sleep_death_only: a stop-unwinding 9P wait");
                t->stop_unwound = true;
                rc = SLEEP_INTR;
                break;
            }
            spin_unlock(&r->lock);
            spin_unlock_irqrestore(&t->wait_lock, s);
            int drc = proc_stop_sleeper_park(t);
            s = spin_lock_irqsave(&t->wait_lock);
            spin_lock(&r->lock);
            if (drc == SLEEP_INTR) { rc = SLEEP_INTR; break; }
            continue;
        }

        if (r->waiter)
            extinction("sleep: rendez already has a waiter (single-waiter discipline)");
        if (t->state != THREAD_RUNNING)
            extinction("sleep: current is not RUNNING");
        if (t->rendez_blocked_on)
            extinction("sleep: current already blocked on a rendez");

        // Register under wait_lock + r->lock: enqueue + state transition. Any
        // wakeup after the unlock below sees waiter == t and walks correctly.
        r->waiter            = t;
        t->rendez_blocked_on = r;
        t->state             = THREAD_SLEEPING;

        // Register-then-observe (I-9 death-wake close, ARCH §8.8.1; widened
        // by LS-5c per §8.8.2): re-check the death predicate UNDER wait_lock
        // -- the same lock both wakers (proc_group_terminate AND
        // proc_interrupt_terminate_wake) take per peer. thread_die_pending =
        // group_exit_msg set, OR a terminate latch is armed for a family this
        // thread has not masked, which the read commits (ARCH 8.8.2), OR a
        // death is already committed. If true: either we registered before the waker's
        // walk (it finds + wakes us), or the flag-set happens-before our
        // wait_lock acquire (so the acquire-load observes it). Either way we
        // must NOT sleep through it: undo the registration and return
        // SLEEP_INTR -- the caller unwinds and the Thread dies at its
        // EL0-return tail (die-check for group exit and for the committed
        // death, by the note it names). kproc
        // never group-terminates and the latch is never armed on kproc, so
        // kernel threads never take this branch. The elected 9P reader takes it
        // at any byte of a frame, like every sleeper (ARCH 8.8.1.1): the client
        // keeps what it has read for the next reader.
        if (sleep_death_pending(t, unwind)) {
            r->waiter            = NULL;
            t->rendez_blocked_on = NULL;
            t->state             = THREAD_RUNNING;
            rc = SLEEP_INTR;
            break;
        }

        // item 11 (ARCH 8.8.3): the caught-note unwind, AFTER the die-check so
        // death always wins. Gated on caught_ok (the caller opted in). Undo the
        // registration exactly as the die-check does, but return the NON-death
        // SLEEP_NOTEINTR so the caller returns
        // -T_E_INTR and LIVES (the note delivers at its EL0-return tail).
        // 11b-9p finding #1: DATA/reply wins over a caught note (`!cond(arg)`).
        // A wake whose cond is now true (the reply demuxed, a frame is ready)
        // must return the data, not EINTR -- and abandoning a just-demuxed reply
        // would LOSE its bytes (client_run's NOTEINTR path flushes the op). The
        // guard is gated behind caught_ok so the 39 non-opted callers never pay
        // the extra cond() call. Death still wins regardless (checked above).
        // The claim goes LAST: it is taken only by a sleeper that then unwinds,
        // so one caught note unwinds one sleeper and its peers re-park (ARCH
        // 8.8.3; the other three arms below share this shape).
        if (caught_ok && !cond(arg) && thread_caught_note_unwinds(t)) {
            r->waiter            = NULL;
            t->rendez_blocked_on = NULL;
            t->state             = THREAD_RUNNING;
            // 11b-9p: an elected 9P reader (stop_no_park set) unwinds via the
            // note_unwound latch so the client_wait classifier hands the reader
            // role off (not re-block like a stop);
            // a non-reader sleep (stop_no_park clear) carries the signal in the
            // SLEEP_NOTEINTR return itself.
            if (t->stop_no_park) t->note_unwound = true;
            rc = SLEEP_NOTEINTR;
            break;
        }

        // Drop BOTH locks before sched() (the IRQ mask stays via the wait_lock
        // irqsave). wait_lock MUST NOT be held across sched() -- a descheduled
        // sleeper holding it would deadlock the cascade. sched() sees state ==
        // SLEEPING and keeps t out of the run tree; the unlock..sched window is
        // the canonical wait/wake race closed by the on_cpu finish-task-switch.
        spin_unlock(&r->lock);
        spin_unlock(&t->wait_lock);

        sched();

        // Resumed: a normal wakeup, a timeout, or the cascade transitioned us
        // RUNNABLE -> RUNNING. wake_rendez_waiter no longer clears
        // rendez_blocked_on (only the owner does), so clear it here under
        // wait_lock before re-evaluating cond. Re-acquire wait_lock then r->lock.
        spin_lock(&t->wait_lock);
        t->rendez_blocked_on = NULL;
        spin_lock(&r->lock);

        // Woken by a death/terminate waker? Return INTR rather than looping
        // (the register-then-observe above would catch it anyway -- this is
        // the prompt path). Widened to thread_die_pending (LS-5c).
        if (sleep_death_pending(t, unwind)) {
            rc = SLEEP_INTR;
            break;
        }

        // item 11: the caught-note prompt-path unwind (post-sched, woken by
        // proc_caught_note_wake or a spurious wake), AFTER the die-check so
        // death wins.
        if (caught_ok && !cond(arg) && thread_caught_note_unwinds(t)) {
            if (t->stop_no_park) t->note_unwound = true;   // 11b-9p: the reader's recv
            rc = SLEEP_NOTEINTR;
            break;
        }
    }

    spin_unlock(&r->lock);
    __atomic_store_n(&t->caught_wait, outer_wait, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&t->wait_lock, s);
    return rc;
}

// item 11 (ARCH §8.8.3): sleep() keeps the semantics its callers were written
// for: group death or a terminate latch unwinds it, a caught note does not.
int sleep(struct Rendez *r, int (*cond)(void *arg), void *arg) {
    return sleep_common(r, cond, arg, SLEEP_UNWIND_TERMINATE);
}

// sleep_noteintr() is the SLEEP_UNWIND_NOTE wrapper: a caught, deliverable note
// interrupts the wait (returns SLEEP_NOTEINTR) alongside death. Opted-in
// blocking sites (interruptible reads/waits whose unwind is fully EINTR-safe)
// call this instead of sleep(); the site maps SLEEP_NOTEINTR to -T_E_INTR.
int sleep_noteintr(struct Rendez *r, int (*cond)(void *arg), void *arg) {
    return sleep_common(r, cond, arg, SLEEP_UNWIND_NOTE);
}

int sleep_death_only(struct Rendez *r, int (*cond)(void *arg), void *arg) {
    return sleep_common(r, cond, arg, SLEEP_UNWIND_DEATH);
}

int sleep_brief(struct Rendez *r, int (*cond)(void *arg), void *arg) {
    return sleep_common(r, cond, arg, SLEEP_UNWIND_BRIEF);
}

#ifdef KERNEL_TESTS
// Sleeps that their deadline ended with the condition met: no waker came, or one came just then,
// or the condition is one that time makes true.
// The caller cannot tell them from sleeps that were woken, so a lost wake costs time and nothing else.
static u32 g_tsleep_rescued;
static int (*g_tsleep_rescued_cond)(void *arg);

u32 sched_rescued_take_for_test(int (**cond)(void *arg)) {
    *cond = __atomic_load_n(&g_tsleep_rescued_cond, __ATOMIC_RELAXED);
    return __atomic_exchange_n(&g_tsleep_rescued, 0u, __ATOMIC_RELAXED);
}

static void tsleep_met(const struct Thread *t, int (*cond)(void *arg)) {
    if (!t->sleep_timedout) return;
    __atomic_store_n(&g_tsleep_rescued_cond, cond, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_tsleep_rescued, 1u, __ATOMIC_RELAXED);
}
#else
static inline void tsleep_met(const struct Thread *t, int (*cond)(void *arg)) { (void)t; (void)cond; }
#endif

// P5-tsleep: sleep bounded by an absolute deadline. See rendez.h for the
// contract. Modeled by specs/tsleep.tla; the action names in the
// comments below cross-reference that spec.
//
// The deadline adds a third wake source (the timer, via timer_base_expire)
// to sleep's two (cond + wakeup). r->lock serializes all three so the
// waiter is woken exactly once; cond is re-checked
// first on every (re-)evaluation so a wait satisfied at the deadline
// reports AWOKEN (tsleep.tla WokenSound / TimeoutSound).
// item 11 (ARCH §8.8.3): the shared core of tsleep() and tsleep_noteintr().
// `caught_ok` enables the caught-note unwind (TSLEEP_NOTEINTR); see
// sleep_common's contract.
static int tsleep_common(struct Rendez *r, int (*cond)(void *arg), void *arg,
                         u64 deadline_ns, bool caught_ok) {
    if (!r)    extinction("tsleep(NULL rendez)");
    if (!cond) extinction("tsleep with NULL cond");

    // No deadline: tsleep degrades to plain sleep (ARCH §8.8). sleep is the
    // spec-proven path (scheduler.tla NoMissedWakeup); route through it,
    // carrying caught_ok. Map sleep's interrupts onto tsleep's: SLEEP_INTR ->
    // TSLEEP_INTR (death), SLEEP_NOTEINTR -> TSLEEP_NOTEINTR (caught note),
    // otherwise AWOKEN.
    if (deadline_ns == 0) {
        int src = sleep_common(r, cond, arg,
                               caught_ok ? SLEEP_UNWIND_NOTE : SLEEP_UNWIND_TERMINATE);
        if (src == SLEEP_INTR)     return TSLEEP_INTR;
        if (src == SLEEP_NOTEINTR) return TSLEEP_NOTEINTR;
        return TSLEEP_AWOKEN;
    }

    u64 deadline_cnt = timer_ns_to_counter(deadline_ns);

    struct Thread *t = current_thread();
    if (!t)                       extinction("tsleep: no current thread");
    if (t->magic != THREAD_MAGIC) extinction("tsleep: corrupted current");

    // P6 #811: wait_lock is the OUTERMOST wait-lock (ARCH §8.8.1), then a timer
    // base's lock, then r->lock. The irqsave on wait_lock carries the IRQ mask
    // across the whole call (incl. the sched() yields). wait_lock taken before
    // the others so the cascade's per-peer wait_lock walk is serialized against
    // this Thread's register-then-observe.
    irq_state_t s = spin_lock_irqsave(&t->wait_lock);
    u8 outer_wait = sleep_caught_wait_enter(t, caught_ok, &s);
    struct TimerBase *b = timer_base_here();
    spin_lock(&b->lock);
    spin_lock(&r->lock);

    if (t->state != THREAD_RUNNING)
        extinction("tsleep: current is not RUNNING");
    if (t->rendez_blocked_on)
        extinction("tsleep: current already blocked on a rendez");

    // Fresh wait: clear any timeout flag a prior tsleep left set.
    t->sleep_timedout = false;

    int ret;
    for (;;) {
        // cond has precedence — tsleep.tla's correct Commit checks cond first,
        // so a wait satisfied at (or past) the deadline still reports AWOKEN.
        if (cond(arg)) { tsleep_met(t, cond); ret = TSLEEP_AWOKEN; break; }

        // Timed out: the tick scan flagged us (sleep_timedout), or the deadline
        // already lay in the past at this (re-)evaluation.
        if (t->sleep_timedout || timer_get_counter() >= deadline_cnt) {
            ret = TSLEEP_TIMEDOUT;
            break;
        }

        // 8c-2 stop-of-a-sleeper (DEBUG-FS-DESIGN 5c.2), the tsleep twin of
        // sleep()'s detour: park on debug_rendez when a stop is pending from
        // EITHER owner (the PTY-1f debug|job disjunction, proc_stop_requested,
        // false in a dying group -- see sleep()'s detour), then re-loop. The detour is BEFORE
        // timer_base_link (below), so this thread is
        // on no timer base during the indefinite stop-park -- on resume
        // it re-registers with its ORIGINAL deadline. A deadline that expired while
        // stop-parked reports TSLEEP_TIMEDOUT at the re-loop's timeout check
        // (wall-clock advances while the thread is stopped -- the accepted
        // debugger-freeze / Ctrl-Z-freeze semantics; a timed wait timing out is a
        // legal outcome). Same I-9 register-then-observe + DEATH-WINS +
        // no-recursion reasoning as sleep()'s detour.
        if (r != &t->debug_rendez && thread_stop_requested(t)) {
            // 8c-3 (#89): the tsleep twin of sleep()'s stop_unwinds branch. The
            // 9P reader's recv (srvconn_client_recv) is a deadline-bounded tsleep;
            // when stop_unwinds is set, UNWIND at any byte (return TSLEEP_INTR, which
            // srvconn_client_recv maps to -1, exactly as the death-interrupt)
            // instead of parking in place, so client_wait releases the reader role
            // before parking. Break with all three locks HELD -> the post-loop
            // release balances. See sleep()'s branch for the full rationale.
            if (t->stop_unwinds) {
                t->stop_unwound = true;   // F1 re-audit: see sleep()'s branch
                ret = TSLEEP_INTR;
                break;
            }
            spin_unlock(&r->lock);
            spin_unlock(&b->lock);
            spin_unlock_irqrestore(&t->wait_lock, s);
            int drc = proc_stop_sleeper_park(t);
            s = spin_lock_irqsave(&t->wait_lock);
            b = timer_base_here();   // the park may have ended on another CPU
            spin_lock(&b->lock);
            spin_lock(&r->lock);
            if (drc == SLEEP_INTR) { ret = TSLEEP_INTR; break; }
            continue;
        }

        if (r->waiter)
            extinction("tsleep: rendez already has a waiter (single-waiter discipline)");
        if (t->timer_base_cpu)
            extinction("tsleep: current is already on a timer base");

        // Atomic under wait_lock + the base's lock + r->lock: enqueue on the
        // Rendez AND the base, then transition to SLEEPING.
        r->waiter            = t;
        t->rendez_blocked_on = r;
        t->sleep_deadline    = deadline_cnt;
        timer_base_link(b, t);
        t->state             = THREAD_SLEEPING;
        // A secondary with no tick linked on cpu0's base, and cpu0 may be parked
        // past this deadline. Its next park reads the new head. The test phase's
        // cpu0 keeps its periodic tick, and sched_notify_cpu is gated off there.
        if (b != timer_base_of_this_cpu()) sched_notify_cpu(0);

        // Register-then-observe (I-9 death-wake close, ARCH §8.8.1; widened
        // by LS-5c per §8.8.2): identical to sleep() -- thread_die_pending =
        // group-exit death OR a pending terminate-disposition `interrupt`
        // unmasked for this thread. True => undo the FULL registration
        // (rendez + timer-wait) and return TSLEEP_INTR; the caller unwinds +
        // the Thread dies at its EL0-return tail. The elected 9P reader too, at
        // any byte of a frame (ARCH 8.8.1.1; see sleep()).
        if (thread_die_pending(t)) {
            r->waiter            = NULL;
            timer_base_unlink(b, t);
            t->rendez_blocked_on = NULL;
            t->state             = THREAD_RUNNING;
            ret = TSLEEP_INTR;
            break;
        }

        // item 11 (ARCH 8.8.3): the caught-note unwind (tsleep register arm),
        // AFTER the die-check so death wins. Undo the FULL registration (rendez
        // + timer-wait) exactly as the die-check does; return TSLEEP_NOTEINTR so
        // the caller LIVES.
        if (caught_ok && !cond(arg) && thread_caught_note_unwinds(t)) {
            r->waiter            = NULL;
            timer_base_unlink(b, t);
            t->rendez_blocked_on = NULL;
            t->state             = THREAD_RUNNING;
            if (t->stop_no_park) t->note_unwound = true;   // 11b-9p: the reader's recv
            ret = TSLEEP_NOTEINTR;
            break;
        }

        // Drop all three locks (the IRQ mask stays via the wait_lock irqsave).
        // sched() sees SLEEPING and keeps t out of the run tree; wakeup() / the
        // tick / the cascade transition t back.
        spin_unlock(&r->lock);
        spin_unlock(&b->lock);
        spin_unlock(&t->wait_lock);

        sched();

        // Resumed, maybe on another CPU: off the base first (whichever wake this
        // was, the tick may still hold the entry), then clear rendez_blocked_on
        // under wait_lock (the owner clears, not wake_rendez_waiter), then
        // re-acquire in order and re-evaluate.
        spin_lock(&t->wait_lock);
        timer_base_leave(t);
        t->rendez_blocked_on = NULL;
        b = timer_base_here();
        spin_lock(&b->lock);
        spin_lock(&r->lock);

        // Woken by a death/terminate waker? Return INTR (prompt path).
        // Widened to thread_die_pending (LS-5c).
        if (thread_die_pending(t)) {
            ret = TSLEEP_INTR;
            break;
        }

        // item 11: the caught-note prompt-path unwind (tsleep), AFTER the
        // die-check so death wins.
        if (caught_ok && !cond(arg) && thread_caught_note_unwinds(t)) {
            if (t->stop_no_park) t->note_unwound = true;   // 11b-9p: the reader's recv
            ret = TSLEEP_NOTEINTR;
            break;
        }
    }

    // r's life is the caller's, and the tick reads it through a linked entry.
    if (t->timer_base_cpu) extinction("tsleep: leaving with a timer entry");
    spin_unlock(&r->lock);
    spin_unlock(&b->lock);
    __atomic_store_n(&t->caught_wait, outer_wait, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&t->wait_lock, s);
    return ret;
}

// item 11 (ARCH §8.8.3): tsleep() is the caught_ok=false wrapper (existing
// callers unchanged); tsleep_noteintr() is the caught_ok=true opt-in.
int tsleep(struct Rendez *r, int (*cond)(void *arg), void *arg, u64 deadline_ns) {
    return tsleep_common(r, cond, arg, deadline_ns, false);
}

int tsleep_noteintr(struct Rendez *r, int (*cond)(void *arg), void *arg,
                    u64 deadline_ns) {
    return tsleep_common(r, cond, arg, deadline_ns, true);
}

// ============================================================================
// Scheduler-tick preemption (P2-Bc).
//
// The timer IRQ fires at fixed Hz (1000 at v1.0). Each fire:
//   1. timer_irq_handler increments g_ticks + reloads the timer.
//   2. timer_irq_handler calls sched_tick() (defined here).
//   3. sched_tick() charges current for what it ran; with its slice
//      used up, sets need_resched. The slice stays used up, and each
//      tick asks again, until a sched() grants the next.
//   4. The vectors.S IRQ slot, after exception_irq_curr_el returns,
//      calls preempt_check_irq() (also defined here).
//   5. preempt_check_irq() sees g_need_resched, clears it, calls
//      sched(). sched() saves current's context (the "C-stack" state
//      of preempt_check_irq's invocation, including the bl-return
//      address into vectors.S), switches to next.
//   6. When the formerly-current thread is eventually resumed, its
//      cpu_switch_context's ret returns into preempt_check_irq's
//      caller frame, which returns to vectors.S, which runs
//      .Lexception_return → KERNEL_EXIT → eret. The thread continues
//      from exactly where it was IRQed.
//
// The atomicity of "charge the slice + maybe-set-need-resched" + "clear
// need-resched + call sched" is provided by the IRQ being serialized
// (one IRQ in flight at a time per CPU); concurrent SMP CPUs each have
// their own per-CPU sched_tick (P2-C). Reentrancy of sched() from
// within sched() is prevented by sched()'s irq_save (set above).
// ============================================================================

// P5-tsleep: wake every thread on `b` whose deadline has passed at `now`. IRQs masked. Maps
// to specs/tsleep.tla TickPick, TickLock and TickFire.
//
// The ordinary tick reads the base's earliest and takes no lock. Past that, threads
// are woken ONE AT A TIME: each iteration takes the lock, finds one expired entry,
// unlinks it, and releases, so a burst of simultaneous timeouts cannot stall a
// sleeper leaving this base behind one long hold (P5-tsleep audit F6). `now` is sampled
// once and each iteration unlinks one, so the loop terminates; a deadline that lapses
// later, or an entry skipped for on_cpu, meets a later tick's fresh `now`.
//
// An expired entry with on_cpu set is a stale one whose owner runs elsewhere, on its
// way to this lock, or, for another CPU than the owner's, a sleeper still switching out.
// It is not selected, so a wake never spins in the timer IRQ handler.
//
// Of a base that is not its `own` this CPU waits for no lock: the CPU that has it may be the
// one that its host does not run (TickLetGo).
static void timer_base_expire(struct TimerBase *b, u64 now, bool own) {
    for (;;) {
        u64 earliest = __atomic_load_n(&b->earliest, __ATOMIC_RELAXED);
        if (earliest == 0 || now < earliest) return;

        if (own) spin_lock(&b->lock);
        else if (!spin_trylock(&b->lock)) return;

        // A linked entry's r is valid and set: its owner clears it only after taking
        // this lock to leave. The unlink is under r->lock too: an owner that reads its
        // mark clear and skips this lock takes r->lock next, so it cannot leave tsleep,
        // and free anything, while this still touches t.
        struct Thread *t = NULL;
        struct Rendez *r = NULL;
        for (struct Thread *p = b->head; p && !t && now >= p->sleep_deadline;
             p = p->timerwait_next) {
            if (__atomic_load_n(&p->on_cpu, __ATOMIC_ACQUIRE)) continue;
            r = p->rendez_blocked_on;
            if (!r) extinction("timer_base_expire: a timer entry with no rendez");
            if (own) spin_lock(&r->lock);
            else if (!spin_trylock(&r->lock)) continue;
            t = p;
        }
        if (!t) {
            spin_unlock(&b->lock);
            return;
        }

        // The wake is not in the base's hold: the CPU whose base this is may have come, and
        // would wait here for as long as the wake takes.
        timer_base_unlink(b, t);
        spin_unlock(&b->lock);
        if (t->state == THREAD_SLEEPING && r->waiter == t) wake_rendez_waiter(r, t, true);
        else spin_unlock(&r->lock);
    }
}

// The earliest deadline there has passed by so much that its CPU was not there for it: that
// takes off what has passed, whether anybody still sleeps for it or not. Or its owner was
// woken by something else, and has been on its way out ever since: a CPU that was stopped holds
// what it needs. Then the CPU of this base counts as late for a while and is not.
// `slack` counts are let pass on top.
static bool long_past(const struct TimerBase *b, u64 now, u64 slack) {
    u64 earliest = __atomic_load_n(&b->earliest, __ATOMIC_RELAXED);
    return earliest && now > earliest && now - earliest > timer_ns_to_counter(SCHED_LATE_NS) + slack;
}

// By how much a host's timer may end a sleep of so many counts late.
static u64 host_slack(u64 asked) {
    u64 most = timer_ns_to_counter(SCHED_SLACK_NS);
    return asked / 2u < most ? asked / 2u : most;
}

_Static_assert(SCHED_LATE_NS > SCHED_CALL_NS, "a CPU that lets a deadline pass by so much does not come");

// The deadlines of the others. A CPU has the timer that calls it for its own; when one is
// long past, its host does not run it, and the sleeper would wait for that. So whoever is
// awake serves what has passed there. IRQs masked, `now` a counter value.
//
// The CPU that let it pass counts as called since before then, by its timer, and so gets
// nothing more until it has come (select_idle_target). The interrupt goes with
// the note all the same, for that CPU may have come, served what was due and marked itself
// idle again behind the load here.
static u32 note_late_peers(unsigned self, u64 now) {
    u32 late = 0;
    for (unsigned i = 0; i < DTB_MAX_CPUS; i++) {
        if (i == self || !long_past(&g_timer_base[i], now, 0)) continue;
        late |= 1u << i;
        u64 then = timer_now_ns() - SCHED_LATE_NS;
        if (first_call(&g_cpu_sched[i], then)) send_call(i);
        else note_called_before(&g_cpu_sched[i], then);
    }
    return late;
}

static void serve_late_peers(u32 late, u64 now) {
    for (unsigned i = 0; late >> i; i++)
        if (late >> i & 1u) timer_base_expire(&g_timer_base[i], now, false);
}

// What a CPU does for the deadlines at every tick and at the end of an idle one's sleep, which its
// host's timer may have ended `slack` counts late, and during which it may have been called a while
// ago (`overslept`). IRQs masked, `now` a counter value.
//
// First whether it comes late itself: what it wakes now goes by that (cpu_rests). Then which
// others are late, all of them, so that no sleeper goes to one that is. Then the wakes, and the
// interrupts last: a host may stop this CPU at the first.
//
// A sleep that its one-shot ended has a second look right behind this one: the interrupt was
// pending, and a hypervisor delivers it though the timer has been armed anew. So it is a time
// that says for how long what was given away stays so, and not the next look. And each look asks
// anew: what this CPU is in time for it keeps, however close behind a late one.
//
// Of others 2 ms are long past whatever the reason, for this CPU is awake and can serve them. Of
// itself it allows for a timer that its host lets come late.
static void timerwait_tick(unsigned self, u64 now, u64 slack, bool overslept) {
    spin_preempt_inc();
    struct CpuSched *cs = &g_cpu_sched[self];
    cs->came_late = overslept || long_past(&g_timer_base[self], now, slack);
    u32 late = g_sched_notify_enabled ? note_late_peers(self, now) : 0;
    timer_base_expire(&g_timer_base[self], now, true);
    serve_late_peers(late, now);
    if (cs->came_late) cs->late_at = timer_now_ns();    // behind the calls that it has to outlast
    cs->came_late = false;
    spin_preempt_dec();
}

#ifdef KERNEL_TESTS
void sched_serve_late_for_test(u64 now) {
    irq_state_t s = spin_lock_irqsave(NULL);
    spin_preempt_inc();
    serve_late_peers(note_late_peers(smp_cpu_idx_self(), now), now);
    spin_preempt_dec();
    spin_unlock_irqrestore(NULL, s);
}

bool sched_look_at_deadlines_for_test(u64 now, u64 asked, bool overslept) {
    irq_state_t s = spin_lock_irqsave(NULL);
    timerwait_tick(smp_cpu_idx_self(), now, host_slack(asked), overslept);
    bool still = this_cpu_sched()->came_late;
    spin_unlock_irqrestore(NULL, s);
    return still;
}

static volatile bool g_coarse_timer, g_coarse_told;
void sched_coarse_timer_for_test(bool on, bool told) {
    irq_state_t s = spin_lock_irqsave(NULL);
    g_coarse_told = told;
    g_coarse_timer = on;
    this_cpu_sched()->sleep.coarse = 0;     // what one test taught it is not the next one's
    spin_unlock_irqrestore(NULL, s);
}

u64 sched_late_at_for_test(u64 at) {
    irq_state_t s = spin_lock_irqsave(NULL);
    struct CpuSched *cs = this_cpu_sched();
    u64 was = cs->late_at;
    cs->late_at = at;
    spin_unlock_irqrestore(NULL, s);
    return was;
}
#endif

// ===========================================================================
// Tickless idle (NO_HZ_IDLE; docs/TICKLESS-IDLE.md TI-2, #299). Defined here,
// after timerwait_tick, so sched_idle_park can call the static timerwait_tick +
// timerwait_earliest_deadline directly. bootcpu_idle_main (above) +
// per_cpu_main (smp.c) reach it via the sched.h declaration.
// ===========================================================================

// One step up for a park that nobody ended, one down for a thread that ran. So a
// CPU with work is back at the short re-poll after a few of them, one that a
// thread visits now and then sleeps about as long as that stays away, and one
// with nothing to do goes to the longest. A park that an IPI or a deadline
// ended without a thread for this CPU changes nothing. Over a peer's backlog the
// look at it comes again as soon as ever.
VISIBLE_IF_KERNEL_TESTS
u64 idle_sleep_next_ns(struct idle_sleep *s, u64 nctxt, bool starved) {
    if (nctxt != s->nctxt) {
        if (s->depth) s->depth--;
    } else if (s->slept_out && s->depth < TICKLESS_IDLE_DEEPEST) {
        s->depth++;
    }
    s->nctxt     = nctxt;
    s->slept_out = false;
    return TICKLESS_IDLE_BACKSTOP_NS << (starved ? 0 : s->depth);
}

VISIBLE_IF_KERNEL_TESTS
u64 tickless_target_cnt(u64 now_cnt, u64 earliest_deadline, u64 backstop_cnt) {
    // now_cnt + backstop_cnt cannot overflow on v1.0 targets (a 62.5 MHz CNTVCT
    // has a ~300,000-year horizon before u64 wrap). If it ever did, the wrapped
    // small `backstop` would be passed to timer_arm_oneshot_cnt, whose clamp
    // turns target<=now into MIN -> a benign fire-ASAP wake, never a lost wake.
    u64 backstop = now_cnt + backstop_cnt;
    return (earliest_deadline != 0 && earliest_deadline < backstop)
         ? earliest_deadline : backstop;
}

// For how long to ask so that a coarse timer ends the sleep within `left` counts: what comes on top is
// half of that, or SCHED_SLACK_NS.
static u64 early(u64 left) {
    u64 most = timer_ns_to_counter(SCHED_SLACK_NS);
    u64 ask = left - (left + 2u) / 3u;
    if (ask < timer_ns_to_counter(TICKLESS_IDLE_WHOLE_NS)) return left;
    return ask / 2u < most ? ask : left - most;
}

// With a coarse timer the sleep is to end early, be it the re-poll that ends it: what is left to the
// deadline then is the next one's. So nothing of such a timer is allowed for on top.
VISIBLE_IF_KERNEL_TESTS
struct idle_plan idle_sleep_plan(const struct idle_sleep *s, u64 now, u64 deadline, u64 repoll) {
    bool coarse = s->coarse && deadline > now;
    if (coarse) deadline = now + early(deadline - now);
    struct idle_plan p;
    p.target = tickless_target_cnt(now, deadline, repoll);
    p.slack  = coarse || p.target <= now ? 0 : host_slack(p.target - now);
    return p;
}

// No exact timer ends a sleep late by a quarter of it, or by SCHED_LATE_NS: a CPU that was called for
// a deadline by then may have slept on for longer. A host that was busy once leaves the same mark, which
// costs up to four wakes more at each of the next deadlines. A sleep below 2 ms leaves none, for there
// little is a quarter. But it takes from one: a CPU may have no others.
VISIBLE_IF_KERNEL_TESTS
void idle_sleep_ended(struct idle_sleep *s, u64 asked, u64 late) {
    const u64 much = timer_ns_to_counter(SCHED_LATE_NS);
    if (late > asked / 4u || late > much) {
        if (asked >= much) s->coarse = TICKLESS_IDLE_DOUBTS;
    } else if (asked >= timer_ns_to_counter(TICKLESS_IDLE_WHOLE_NS) && s->coarse) {
        s->coarse--;
    }
}

void sched_mark_tick_armed(void) {
    irq_state_t s = spin_lock_irqsave(NULL);
    g_cpu_sched[smp_cpu_idx_self()].tick_armed = true;
    spin_unlock_irqrestore(NULL, s);
}

#ifdef KERNEL_TESTS
// Undo sched_mark_tick_armed. Only this CPU links sleepers on its own base,
// and only while armed (timer_base_here), so an empty base here is one no
// sleeper can be stranded on.
void sched_test_clear_tick_armed(void) {
    irq_state_t s = spin_lock_irqsave(NULL);
    unsigned cpu = smp_cpu_idx_self();
    if (cpu == 0 || cpu >= DTB_MAX_CPUS)
        extinction("sched_test_clear_tick_armed: not a secondary");
    spin_lock(&g_timer_base[cpu].lock);
    bool linked = g_timer_base[cpu].head != NULL;
    spin_unlock(&g_timer_base[cpu].lock);
    if (linked)
        extinction("sched_test_clear_tick_armed: a sleeper is linked on this CPU's timer base");
    g_cpu_sched[cpu].tick_armed = false;
    spin_unlock_irqrestore(NULL, s);
}

bool sched_test_tick_armed(unsigned cpu) {
    return cpu < DTB_MAX_CPUS && __atomic_load_n(&g_cpu_sched[cpu].tick_armed, __ATOMIC_RELAXED);
}
#endif // KERNEL_TESTS

void sched_idle_park(bool tickless) {
    irq_state_t s = spin_lock_irqsave(NULL);
    struct CpuSched *cs = this_cpu_sched();   // idle is cpu_pinned; stable
    sched_set_idle_in_wfi(true);
    sched();
    // #363 (the #33-audit F1): do NOT park over our own queue. sched() picks
    // BEFORE it requeues prev, so a slice-expiry preempt (or a yield) of a
    // thread with an otherwise-empty local queue dispatches THIS idle -- and
    // the preempted thread lands in run_tree[NORMAL] right after the pick.
    // The dispatched idle does not restart its loop; it resumes HERE, past
    // the sched() above, headed for the one-shot arm + WFI. Without this
    // re-check the CPU parks up to TICKLESS_IDLE_BACKSTOP_NS over its own
    // just-requeued RUNNABLE thread (no IPI exists for a local self-requeue;
    // the one-shot deasserted the periodic tick) -- up to ~4 ms lost per
    // 6 ms slice for a solo compute-bound thread, the misattributed source
    // of the TI-4d multi-ms starved-park records. Two relaxed head loads
    // (the #33 yield predicate); loop until our own non-idle bands are
    // empty. A peer's concurrent insert into our tree is NOT this race --
    // a peer that places ONTO us IPIs unconditionally (ready_on's
    // cross-CPU tail: need_resched_set + send_call -- NOT gated on
    // idle_in_wfi; do not "optimize" that gate in), and a peer that
    // places locally reads idle_in_wfi (set above, register-then-observe)
    // and kicks us via sched_notify_idle_peer, unless somebody has called us
    // since we set it, whose IPI is on its way -- in each case the WFI takes
    // an IPI pended (I-9; specs/sched_call.tla).
    // The deferred park is a stutter on sched_tickless.tla's Park action;
    // NoLostWake / ParkedImpliesRegistered are untouched.
    // Newidle pull: nor over a PEER's stealable backlog. A CPU whose real
    // thread blocks reaches this idle through pick_next's in-tree idle (the
    // idle band is a band like any other), so that sched() never ran
    // balance_pull; when the idle last switched out inside this park (one of
    // its sched() calls here dispatched that thread), it resumes past that
    // sched() with no steal of its own. Without a steal here the CPU sleeps
    // until its one-shot, a busy peer's tick kick (TI-4c) or a placement onto
    // it, while the thread waits on a peer that may itself be slow to run it.
    // The idle IS current and our own tree is empty, so sched() finds nothing
    // local and steals (pick_next NULL -> balance_pull). An unchanged switch
    // count means nothing was taken (pinned work, a contended peer lock): park;
    // the TI-4c kick still covers the contended case. A thread taken here runs,
    // and when it blocks the idle resumes inside this loop and looks again.
    // Production only, like the push placement and the kick, so a test-phase
    // park behaves as before. The steal is sched_alpha.tla's idle-CPU Steal
    // and sched_rebalance.tla's Pull; the park after the loop is unchanged.
    for (;;) {
        while (cpu_has_queued_work(cs))
            sched();
        if (!g_sched_notify_enabled || !sched_has_runnable_work()) break;
        u64 nctxt0 = __atomic_load_n(&cs->nctxt, __ATOMIC_RELAXED);
        sched();
        if (__atomic_load_n(&cs->nctxt, __ATOMIC_RELAXED) == nctxt0) break;
    }
    // Production-gate tickless on cpu0 (TI-4b): cpu0's bootcpu_idle_main always
    // passes tickless=true, but during the in-kernel test phase the work-steal /
    // cross-CPU-handoff re-poll the 1 kHz tick provided is load-bearing
    // (g_sched_notify_enabled is OFF -> no wake IPIs, so a cross-CPU test handoff
    // relies on cpu0's idle re-poll). Going tickless there stalled every handoff
    // to the backstop (the test-phase half of the TI-3 regression). The
    // secondaries already gate on timer_armed; this extends the same "only
    // tickless in production" discipline to cpu0 -- so the test phase is
    // byte-identical to the pre-tickless periodic idle (modulo the #363
    // park-guard above, which runs in all modes: dormant on pre-preempt
    // secondaries, and on cpu0 it only ACCELERATES requeued-work service
    // from <=1ms to immediate).
    // Asked here and not ahead of the loop: threads have run in there, and the test phase may be over.
#ifdef THYLACINE_NO_TICKLESS
    // TI-4e tickful-baseline capture (tools/build.sh --no-tickless): force the
    // old 1 kHz-always idle so the periodic tick stays the work-steal re-poll.
    // The redesign's cpubench numbers are measured against this gold standard
    // (the fast scheduler that predates the #299 tickless trade). Production
    // builds never define this -- the code below is then byte-identical.
    bool go_tickless = false;
    (void)tickless;
#else
    bool go_tickless = tickless && g_sched_notify_enabled;
#endif
    // TI-4d work-conservation sample: we are committed to parking THIS CPU.
    // Our OWN non-idle tree is empty, so a positive sched_has_runnable_work()
    // here is a PEER's queued backlog this CPU is about to sleep through: in
    // production one the pull above could not take (pinned, a contended lock)
    // or work that arrived after its look and was announced to another idle
    // peer; in the test phase any. Charge the whole park as starved if so. In
    // the periodic path the next <=1ms tick re-polls and ends a starved park
    // fast; in tickless it can run to the re-poll -- so a large starved_ns/max
    // is exactly the steal-gap regression's signature.
    bool starved = sched_has_runnable_work();
    u64 park_start = timer_now_ns();
    __atomic_store_n(&cs->idle_clock, cs->idle_clock - 2u * park_start + 1u, __ATOMIC_RELEASE);
    u64 armed_target = 0;  // TI-4e: one-shot target, kept for the wake-source classify below
    u64 repoll_at    = 0;
    u64 asked        = 0;  // for how long it is to sleep
    u64 slack        = 0;  // and how much longer its host may let it
    if (go_tickless) {
        // Arm a one-shot to the nearest deadline (or the backstop; or ahead of them
        // on a coarse timer, idle_sleep_plan) instead of leaving the 1 kHz
        // periodic tick armed -- a genuinely-idle CPU then
        // takes no timer IRQs until a real wake (the #299 fix). idle_in_wfi is
        // already TRUE (set above, BEFORE this arm + the WFI) -> register-then-
        // observe: a peer placing work sends IPI_RESCHED which the WFI sees
        // pending, so the work-arrival wake is never lost across the arm
        // (I-9; specs/sched_tickless.tla Register-before-Park).
        u64 repoll = timer_ns_to_counter(idle_sleep_next_ns(
            &cs->sleep, __atomic_load_n(&cs->nctxt, __ATOMIC_RELAXED), starved));
#ifdef KERNEL_TESTS
        if (g_coarse_timer && !starved)     // a deadline is to end the sleep, and not the re-poll
            repoll = timer_ns_to_counter(TICKLESS_IDLE_BACKSTOP_NS << TICKLESS_IDLE_DEEPEST);
        if (g_coarse_timer && !g_coarse_told) cs->sleep.coarse = 0;
#endif
        u64 now    = timer_get_counter();
        repoll_at    = now + repoll;
        struct idle_plan p = idle_sleep_plan(&cs->sleep, now, timerwait_earliest_deadline(), repoll);
        armed_target = p.target;
        slack        = p.slack;
        asked        = armed_target > now ? armed_target - now : 0;
        timer_arm_oneshot_cnt(armed_target);
    }
    __asm__ __volatile__("wfi" ::: "memory");
#ifdef KERNEL_TESTS
    // The second half of a sleep that a coarse timer ends. The host's own may have done it already. The
    // first interrupt is still pending under KVM, and ends the next sleep at once.
    if (g_coarse_timer && go_tickless && timer_get_counter() >= armed_target) {
        const u64 comes_at = armed_target + asked / 2u;
        while (timer_get_counter() < comes_at && !__atomic_load_n(&cs->called, __ATOMIC_RELAXED)) {
            timer_arm_oneshot_cnt(comes_at);
            __asm__ __volatile__("wfi" ::: "memory");
        }
    }
#endif
    // Before the mark goes: a peer that sees none asks when this CPU last ran.
    __atomic_store_n(&cs->ran, timer_now_ns(), __ATOMIC_RELAXED);
    sched_set_idle_in_wfi(false);
    if (go_tickless) {
        // Wake-source telemetry (TI-4e): now2 < armed_target -> woke BEFORE the
        // one-shot = an IPI woke us (the prompt path, the common case); >= -> the
        // one-shot/backstop timer woke us. The split is the wake-path health
        // signal -- TI-4e measured 99.85% IPI under the 100 ms deep-park, proving
        // the wake path correct (the boot slowdown was HVF deep-park resume
        // LATENCY, not a stranding gap), which the 4 ms re-poll then mitigates.
        const u64 woke = timer_get_counter();
        if (woke >= armed_target) {
            idle_sleep_ended(&cs->sleep, asked, woke - armed_target);
            __atomic_fetch_add(&g_wc_tickless_oneshot_wakes, 1, __ATOMIC_RELAXED);
            // A sleep over a peer's backlog says nothing about how quiet it is.
            cs->sleep.slept_out = armed_target == repoll_at && !starved;
        } else {
            __atomic_fetch_add(&g_wc_tickless_ipi_wakes, 1, __ATOMIC_RELAXED);
        }
        // Wake-to-running restore, under the same IRQ-masked region so it runs
        // BEFORE any placed work is dispatched. Two jobs:
        //   1. timer_arm_this_cpu() re-arms the periodic tick, so a CPU woken
        //      from tickless idle by an IPI_RESCHED runs the placed thread with
        //      1 kHz slice ticking immediately -- not up to the backstop with no
        //      tick (the I-17 window the one-shot would otherwise leave open).
        //   2. The re-arm DEASSERTS the one-shot's pending timer IRQ (CNTV_TVAL
        //      back > 0), so timerwait_tick must run here explicitly: had the
        //      one-shot fired on a passed deadline, deasserting it would stop the
        //      handler ever running timerwait_tick for it -> the sleeper would
        //      never wake (a busy-spin: re-arm a MIN one-shot on the still-past
        //      deadline, fire, deassert, repeat). Running it here wakes the
        //      sleeper now; an IPI-wake makes it a cheap no-op scan.
        timer_arm_this_cpu();
        // A CPU whose deadline another one served finds none of its own past. It was called.
        bool overslept = called_for(cs, timer_now_ns(), SCHED_LATE_NS);
        timerwait_tick(smp_cpu_idx_self(), timer_get_counter(), slack, overslept);
    }
    // TI-4d: charge the park. timer_now_ns() is monotonic CNTVCT-derived (a
    // register read, no vmexit), so bracketing the WFI is cheap. The tickless
    // subset is the load-bearing diagnostic (a tickless starved park can run to
    // the re-poll = the regression); the periodic remainder ends at the
    // next <=1ms tick (the correct pre-tickless baseline). idle_ns/park_events
    // are the denominators.
    u64 park_end = timer_now_ns();
    u64 dt = park_end - park_start;
    __atomic_store_n(&cs->idle_clock, cs->idle_clock - 1u + 2u * park_end, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_wc_park_events, 1, __ATOMIC_RELAXED);
    if (go_tickless)
        __atomic_fetch_add(&g_wc_tickless_parks, 1, __ATOMIC_RELAXED);
    if (starved) {
        __atomic_fetch_add(&g_wc_starved_events, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_wc_starved_ns, dt, __ATOMIC_RELAXED);
        wc_max_update(&g_wc_max_starved_ns, dt);
        if (go_tickless) {
            __atomic_fetch_add(&g_wc_tickless_starved_events, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_wc_tickless_starved_ns, dt, __ATOMIC_RELAXED);
            wc_max_update(&g_wc_tickless_max_starved_ns, dt);
        }
    }
    spin_unlock_irqrestore(NULL, s);
}

// Is anything queued on THIS CPU in a non-IDLE band? Reads ONLY the band HEAD
// pointers (the sched_has_runnable_work lock-free discipline -- never derefs a
// Thread, so it is safe without the run-tree lock; a racy stale read only costs
// a benign spurious or skipped look). A non-NULL INTERACTIVE/NORMAL head is a
// RUNNABLE thread queued BEHIND the running current (current is unlinked while
// running), pinned or not. SCHED_BAND_IDLE is excluded: it holds this CPU's
// pinned idle and at most best-effort IDLE-band work. This is the question the
// idle park's re-check and sched_yield_hint ask, where a pinned thread queued
// here must count: this CPU is the only one that can run it.
static bool cpu_has_queued_work(struct CpuSched *cs) {
    return __atomic_load_n(&cs->run_tree[SCHED_BAND_INTERACTIVE], __ATOMIC_RELAXED) ||
           __atomic_load_n(&cs->run_tree[SCHED_BAND_NORMAL], __ATOMIC_RELAXED);
}

// TI-4c: does THIS CPU hold queued work a parked peer could steal? try_steal's
// own predicate: a thread in INTERACTIVE or NORMAL that is not cpu_pinned,
// found by walking past the pinned ones. A pinned head alone is not surplus: a
// peer kicked for it wakes, takes nothing and parks again, every busy tick.
// The head check keeps the common nothing-queued tick lock-free. The walk
// derefs queued Threads, so it holds cs->lock. Every holder of that lock on
// this CPU masks IRQs, so on the tick only a peer can hold it: the walk takes
// it with spin_trylock, and a held lock means no kick this tick (and
// *contended_out, when asked) -- the holder is a peer stealing from this tree,
// placing onto it, taking a thread off it or reading it, and the next tick
// looks again. The walk ends at the first unpinned thread, so it passes at
// most this CPU's queued pinned threads. Stealer-agnostic: thread_may_run_on
// is asked per stealer in try_steal (always true today). The kicked peer's
// try_steal then pulls the highest band first.
static bool cpu_has_surplus_for_kick(struct CpuSched *cs, bool *contended_out) {
    if (contended_out) *contended_out = false;
    if (!cpu_has_queued_work(cs)) return false;
    if (!spin_trylock(&cs->lock)) {
        if (contended_out) *contended_out = true;
        return false;
    }
    bool found = false;
    for (unsigned b = SCHED_BAND_INTERACTIVE; b <= SCHED_BAND_NORMAL && !found; b++) {
        for (struct Thread *t = cs->run_tree[b]; t; t = t->runnable_next) {
            if (!t->cpu_pinned) {
                found = true;
                break;
            }
        }
    }
    spin_unlock(&cs->lock);
    return found;
}

// What this CPU's tick finds at its peers, a bit each.
struct peer_look {
    u32 idle;       // marked idle
    u32 away;       // and called a while ago
    u32 late;       // not seen for a while, with work in its queue that another CPU could take
};

// The CPU that has the queue comes for a thread placed on it, or tells an idle one with
// its own tick, within a millisecond. A virtual CPU that its host does not run does
// neither, and nobody else knows. So this asks when a peer was last seen: an idle one has
// been called for what is in its queue, and one that runs has ticks. Neither depends on when
// this CPU looked before, which its own host may not run either. A peer's lock is
// taken, if it is free, only when it was not seen. With no peer idle there is nobody to tell.
//
// An idle one with a thread in its queue that nobody called it for has queued that itself
// and is about to look. It is called too, or its host could stop it there unseen.
static struct peer_look look_at_peers(unsigned self, u64 now) {
    struct peer_look l = {0};
    u32 waits = 0;
    for (unsigned i = 0; i < DTB_MAX_CPUS; i++) {
        struct CpuSched *peer = &g_cpu_sched[i];
        if (i == self || !peer->initialized) continue;
        bool idle = marked_idle(peer), queued = cpu_has_queued_work(peer);
        bool away = idle ? stays_away(peer, now)
                         : (s64)(now - __atomic_load_n(&peer->ran, __ATOMIC_RELAXED)) > (s64)SCHED_LATE_NS;
        if (idle) l.idle |= 1u << i;
        if (idle && away) l.away |= 1u << i;
        if (queued && away) waits |= 1u << i;
        if (queued && idle && first_call(peer, now)) send_call(i);
    }
    if (!l.idle) waits = 0;
    for (unsigned i = 0; waits >> i; i++)
        if ((waits >> i & 1u) && cpu_has_surplus_for_kick(&g_cpu_sched[i], NULL)) l.late |= 1u << i;
    return l;
}

// All that waits on `peer` and may run here, into this CPU's own queue, where it gets its
// turn. In the tree before on_cpu clears: out of both it would look free to thread_free.
// What another CPU's hold of that queue leaves there is taken at a later tick.
static void take_over(struct CpuSched *cs, unsigned self, struct CpuSched *peer) {
    spin_lock(&cs->lock);
    struct Thread *t;
    while ((t = steal_from(peer, self, NULL)) != NULL) {
        insert_sorted(cs, t);
        __atomic_store_n(&t->on_cpu, false, __ATOMIC_RELEASE);
        if (sched_should_preempt_on_wake(cs, t)) need_resched_set(self);
    }
    spin_unlock(&cs->lock);
}

// From the tick of a CPU that runs a thread: work that waits on a peer which does not come.
// An idle peer is called, another one each tick. When each has been, a while ago, and none
// came, and the late one counts as idle, so that its queue moves by no tick of its own,
// this CPU takes the work itself, busy as it is; of more than one such queue one each tick.
// True if it called one.
static bool help_late_peers(struct CpuSched *cs, unsigned self, u64 now) {
    struct peer_look l = look_at_peers(self, now);
    if (!l.late) return false;
    if (sched_notify_idle_peer(now)) return true;
    u32 stuck = l.late & l.idle;
    if (!stuck || (l.idle & ~l.away)) return false;
    unsigned i = 0;
    while (!(stuck >> i & 1u)) i++;
    take_over(cs, self, &g_cpu_sched[i]);
    return false;
}

#ifdef KERNEL_TESTS
// Test accessors (TI-4c): the two predicates for `cpu`. Bounds-checked; false
// for an OOB/uninitialized CPU. The kick's runs with IRQs masked, as on the
// tick: holding a run-tree lock with IRQs on would let an IRQ on this CPU spin
// on it for good.
bool sched_cpu_has_queued_work_for_test(unsigned cpu) {
    if (cpu >= DTB_MAX_CPUS || !g_cpu_sched[cpu].initialized) return false;
    return cpu_has_queued_work(&g_cpu_sched[cpu]);
}

bool sched_cpu_has_surplus_for_test(unsigned cpu, bool *contended_out) {
    if (contended_out) *contended_out = false;
    if (cpu >= DTB_MAX_CPUS || !g_cpu_sched[cpu].initialized) return false;
    irq_state_t s = spin_lock_irqsave(NULL);
    bool surplus = cpu_has_surplus_for_kick(&g_cpu_sched[cpu], contended_out);
    spin_unlock_irqrestore(NULL, s);
    return surplus;
}

bool sched_peer_is_late_for_test(u64 now) {
    irq_state_t s = spin_lock_irqsave(NULL);
    unsigned self = smp_cpu_idx_self();
    bool late = look_at_peers(self, now).late != 0u;
    spin_unlock_irqrestore(NULL, s);
    return late;
}

void sched_help_late_peers_for_test(u64 now, unsigned held) {
    irq_state_t s = spin_lock_irqsave(NULL);
    unsigned self = smp_cpu_idx_self();
    if (held < DTB_MAX_CPUS) spin_lock(&g_cpu_sched[held].lock);
    (void)help_late_peers(&g_cpu_sched[self], self, now);
    if (held < DTB_MAX_CPUS) spin_unlock(&g_cpu_sched[held].lock);
    spin_unlock_irqrestore(NULL, s);
}

unsigned sched_target_for_test(struct Thread *t, bool late) {
    irq_state_t s = spin_lock_irqsave(NULL);
    unsigned self = smp_cpu_idx_self();
    bool was = g_cpu_sched[self].came_late;
    g_cpu_sched[self].came_late = late;
    unsigned target = select_target_cpu(t, self);
    g_cpu_sched[self].came_late = was;
    spin_unlock_irqrestore(NULL, s);
    return target;
}

struct Thread *sched_steal_for_test(void) {
    struct CpuSched *cs = this_cpu_sched();
    irq_state_t s = spin_lock_irqsave(&cs->lock);
    struct Thread *t = try_steal(cs, NULL);
    if (t) {
        insert_sorted(cs, t);
        __atomic_store_n(&t->on_cpu, false, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&cs->lock, s);
    return t;
}
#endif /* KERNEL_TESTS */

// SYS_YIELD (#33): voluntary yield. sched() with prev RUNNING already IS the
// yield primitive (requeue at the back of the band + dispatch -- the
// sched_alpha.tla StartSwitch kind="yield" transition tick preemption drives);
// this wrapper adds only the fast path that makes a yield SYSCALL affordable:
// the per-CPU pinned idle is ALWAYS in-tree while a non-idle thread runs
// (sched_alpha.tla IdleAvailable), so an unconditional sched() on an
// otherwise-empty queue would dispatch the idle -- two context switches for
// nothing (thread -> idle -> the #363 park-guard loop re-dispatches the
// requeued yielder), on a call the Go runtime issues from spin loops (36.8M
// osyield calls per go build). Pre-#363 the cost was far worse -- a park up
// to the tickless backstop over the requeued yielder (the #33-audit F1).
//
// The peek is cpu_has_queued_work: non-idle band heads only, relaxed loads,
// never a Thread deref. A pinned thread queued here counts, since only this
// CPU can run it (the kick's predicate skips it). Band IDLE is deliberately
// excluded -- it holds the pinned idle (+ at most best-effort work, which the
// tick path serves at slice granularity); yielding to it is never useful. In
// the model the skipped call is a stutter (no state change), trivially safe.
//
// Advisory by design, racy in both directions, both benign:
//   - stale non-NULL (the queued thread was just stolen): sched() re-picks
//     under cs->lock and dispatches the idle for one bounce (the #363 loop
//     re-checks and parks only on a genuinely-empty queue) -- wasteful once,
//     correct.
//   - stale NULL (a thread is being placed concurrently): this yield skips;
//     the placer's own wake-preemption (ready_on's need_resched_set) serves
//     the placed thread at this very syscall's return tail
//     (preempt_check_irq runs on the EL0 sync-return path), and yield
//     callers loop.
//   - CPU-identity staleness (the #104/#107 TOCTOU shape) is STILL
//     hypothetical, but the reason CHANGED at ARCH 8.12 and the old one is
//     now false. It used to be "syscalls run IRQ-masked end-to-end, so no
//     preempt can land inside the peek"; syscall bodies now run with
//     interrupts ON, so an IRQ certainly can land inside the peek.
//     What holds instead is STRONGER and does not depend on masking: a
//     syscall body is NON-PREEMPTIBLE (Thread.in_syscall gates
//     preempt_check_irq), so no INVOLUNTARY switch -- and therefore no
//     migration -- can occur between this_cpu_sched() and the loads. The
//     thread can only move at a voluntary sched(), and there is none in the
//     peek. The test callers still run on the cpu_pinned kthread.
//     An IRQ-enabled KTHREAD caller remains the one live way to peek a
//     FOREIGN CPU's heads (a kthread carries no marker and stays
//     preemptible, by #810) -- still benign for the original reason: no lock
//     is taken, nothing is mutated on the peeked slot, and sched()
//     re-derives the CPU under its own entry mask.
//
// Returns whether it dispatched (called sched()) -- consumed by the kernel
// tests; the syscall handler discards it and returns 0 (POSIX sched_yield).
bool sched_yield_hint(void) {
    struct CpuSched *cs = this_cpu_sched();
    if (!cpu_has_queued_work(cs)) return false;
    sched();
    return true;
}

// sched_preempt_point is GONE (ARCH 8.12). It unmasked a window inside an
// IRQ-masked syscall so a looping poll could not hold its CPU's interrupts --
// the SAK included -- for as long as an unprivileged producer kept it awake.
// It was a stopgap by decision, and a patch on one instance of a diagnosed
// class: the pipe's wait and chan_role_acquire had the same shape and no
// point. Syscall bodies now run interrupts-on throughout, so there is no
// window to open and nothing left for a point to do.
//
void sched_tick(void) {
    // P2-Cd: per-CPU need_resched + this CPU's sched state.
    unsigned cpu = smp_cpu_idx_self();
    if (cpu >= DTB_MAX_CPUS) return;
    if (!g_cpu_sched[cpu].initialized) return;

    // P5-tsleep: expire deadlined tsleep() waiters. Independent of the
    // current thread's slice accounting below — runs on every CPU's
    // tick regardless of what current_thread() is doing.
    timerwait_tick(cpu, timer_get_counter(), 0, false);

    struct Thread *t = current_thread();
    if (!t) return;
    if (t->magic != THREAD_MAGIC) return;     // boot transient; ignore
    if (t->state != THREAD_RUNNING) return;    // ignore non-running

    // HMP foundation (#864): the running thread consumed a tick of CPU --
    // accrue its util estimate (the tick hook, ARCH §8.4.4). Inert on uniform
    // topology + for pinned threads (select_target_cpu ignores util there).
    sched_util_accrue(t);

    // The switch boundary alone leaves a thread that is never switched out
    // uncharged for as long as it runs: one looping inside a syscall body or
    // under a plain lock, which preempt_check_irq will not preempt. A reader
    // diffing cpu_ns would see that loop as idle, and nothing would end its slice.
    u64 now = timer_now_ns();
    charge(t, now);
    __atomic_store_n(&g_cpu_sched[cpu].ran, now, __ATOMIC_RELAXED);

    // The flag is per-CPU — each CPU's IRQ writes its own slot.
    if (sched_slice_spent(t->slice_remaining)) need_resched_set(cpu);

    // TI-4c push-on-overload rebalance (sched_rebalance.tla::Overload). The busy
    // CPU's still-running tick is the work-conservation re-poll the never-stopped
    // 1 kHz tick silently WAS before NO_HZ_IDLE: a deep-parked peer no longer
    // re-runs try_steal every ms, so without this, queued work strands on a busy
    // CPU until the 100 ms backstop (the TI-3 2.4x boot regression). If THIS
    // running CPU holds surplus stealable work AND a peer is parked in WFI, kick
    // ONE peer to come steal it (it wakes -> sched() -> try_steal pulls). The
    // kick IS sched_notify_idle_peer's register-then-observe IPI: the peer set
    // idle_in_wfi BEFORE parking (sched_tickless.tla), so the IPI lifts its park
    // (Overload's NoLostWake leg -- the BUGGY_KICK_NO_LIFT counterexample). The
    // pull-realizes-the-migration shape (kick -> peer try_steals) sits inside
    // sched_alpha.tla's proven arbitrary-placement envelope. Suppressed while
    // THIS CPU runs its own idle (no surplus to push -- it would run any queued
    // work itself via preempt) and gated on g_sched_notify_enabled so the
    // in-kernel test phase stays UP-quiescent.
    struct CpuSched *cs = &g_cpu_sched[cpu];
    if (g_sched_notify_enabled && t != cs->idle &&
        !help_late_peers(cs, cpu, now) && cpu_has_surplus_for_kick(cs, NULL))
        (void)sched_notify_idle_peer(now);
}

// Not inlined: tools/check-kernel-stack.py names it, for a system call that goes no further.
__attribute__((noinline))
void preempt_check_irq(void) {
    // Fast path: scheduler isn't initialized OR no preemption pending.
    // Every IRQ-return runs this; keep it cheap. P2-Cd: per-CPU flag.
    unsigned cpu = smp_cpu_idx_self();
    if (cpu >= DTB_MAX_CPUS) return;
    if (!need_resched_pending(cpu)) return;
    if (!g_cpu_sched[cpu].initialized) return;

    struct Thread *t = current_thread();
    if (!t) return;                             // pre-thread_init IRQ
    if (t->magic != THREAD_MAGIC) return;       // corruption — defer

    // #360: never preempt a thread inside a plain-spinlock hold. The
    // interrupted thread holds (or is acquiring) a lock that IRQ-masked
    // spinners may be waiting on; switching it out RUNNABLE while every CPU
    // fills with masked spinners is the #359 permanent deadlock. Return
    // WITHOUT consuming need_resched -- the flag must stay pending (it may
    // be the #866-F1 cross-CPU placement kick, set exactly once) so the
    // deferred preempt fires at the first IRQ-return after the hold drops
    // (<= 1 tick; the same granularity as the existing tick-driven
    // preemption). Reading the pre-increment value of a mid-RMW count is
    // safe: the thread holds nothing yet at that point (spinlock.h).
    if (t->preempt_count != 0u) return;

    // ARCH 8.12: never preempt a thread INVOLUNTARILY inside a syscall body.
    // Under that chunk the body runs with interrupts ON, so an IRQ landing
    // here is normal and its handler has just run on this thread's own kernel
    // stack; what must NOT happen is a context switch out of the body. The
    // kernel is non-preemptible -- that is the property Phase 0 deferred and
    // P3-Ec accidentally implemented as "interrupts off" instead (ARCH 8.1).
    //
    // Return WITHOUT consuming need_resched, exactly as the #360 gate above
    // does and for the same reason: the flag may be the #866-F1 cross-CPU
    // placement kick, set exactly once. The deferred switch is taken at the
    // EL0-return tail, where syscall_dispatch has already cleared the marker
    // -- so THIS call site gates while the .Lel0_return one does not,
    // from one flag and no extra state.
    //
    // A kernel THREAD is not gated here: it carries no marker, stays
    // preemptible, and #810 depends on that, but for a stretch it runs as a
    // body (sched_body_begin). Modelled as `Defers` in
    // specs/syscall_irqs.tla; `syscall_irqs_buggy_marker_ignored` is this
    // check removed, and `syscall_irqs_kthread` is the control proving the
    // machinery can still switch when the marker is absent.
    if (t->in_syscall) return;

    // A thread that has committed to exit or to sleep is a few instructions
    // from its own sched(). Switched out here instead, an EXITING thread never
    // runs again (sched() does not requeue it), so the rest of its exit tail
    // is lost: a last thread out skips the srv, cap and weft notifies, and a
    // pending /cap grant's slot leaks. Only the paths with neither gate above
    // are exposed: a kthread-shaped entry (userland_enter's die-check, an exec
    // failure's exits) runs its tail with interrupts on. Return WITHOUT
    // consuming need_resched, as both gates above do: its own sched() switches.
    if (t->state != THREAD_RUNNING) return;

    // Clear the flag BEFORE sched() so a re-fire-during-sched doesn't double-
    // trigger. The cross-CPU write now exists for real (#866 F1: ready_on's
    // cross-CPU placement sets this CPU's flag so a busy target reschedules and
    // considers a just-placed thread) -- the clear here consumes both the local
    // (timer-tick) and the cross-CPU (placement) producer.
    need_resched_clear(cpu);

    // sched() does its own irqsave/irqrestore around the run-tree
    // mutation. We're called from vectors.S IRQ-return path with IRQs
    // masked already (the vector was entered with masking implicit).
    // sched()'s save/restore preserves that — the IRQ stays masked
    // through the cpu_switch_context, then is restored by
    // .Lexception_return's KERNEL_EXIT eret to whatever the IRQed
    // thread had originally.
    sched();
}

// The switch a tick or a placement has asked for, which preempt_check_irq left to
// the EL0 return.
void sched_yield_if_asked(void) {
    if (need_resched_pending(smp_cpu_idx_self())) sched();
}

bool sched_loop_pause(size_t i) {
    if (i % SCHED_LOOP_STRIDE != SCHED_LOOP_STRIDE - 1u) return false;
    struct Thread *t = current_thread();
    ASSERT_OR_DIE(!t || t->preempt_count == 0u, "sched_loop_pause under a spin lock");
    sched_yield_if_asked();
    return thread_die_pending(t);
}

void sched_loop_offer(size_t i) {
    if (i % SCHED_LOOP_STRIDE != SCHED_LOOP_STRIDE - 1u) return;
    struct Thread *t = current_thread();
    if (t && t->in_syscall && t->preempt_count == 0u) sched_yield_if_asked();
}

struct sched_body sched_body_begin(void) {
    struct Thread *t = current_thread();
    const struct sched_body was = { irqs_masked(), t->in_syscall };
    t->in_syscall = 1u;
    irq_unmask_local();
    return was;
}

void sched_body_end(struct sched_body was) {
    if (was.masked) irq_mask_local();
    current_thread()->in_syscall = was.marker;
}

// The thread-context twin, for a preempt hold that drops with IRQs on (the
// console gate's per-byte hold): a preempt deferred while the hold was up fires
// here, not at whichever IRQ happens to land between two holds. An IRQ taken on
// the next instruction would run the same check, so this adds no switch point a
// caller could not already meet.
void sched_take_deferred_preempt(void) {
    irq_state_t s = spin_lock_irqsave(NULL);
    preempt_check_irq();
    spin_unlock_irqrestore(NULL, s);
}

// ============================================================================

int wakeup(struct Rendez *r) {
    if (!r) extinction("wakeup(NULL rendez)");

    // C8b: r->lock alone covers a wake, a deadlined sleeper's too, whose timer
    // entry stays for its owner to take off (the timer bases' comment, above).
    //
    // LOAD-BEARING (PTY-4e R2): the UNCONDITIONAL r->lock acquire, even on the
    // no-waiter path, is what delivers a poster's cond write (made before this
    // call, under no lock of r's) to a STOP-PARKED waiter's resumed re-loop,
    // whose cond read pairs with THIS release. A lockless `r->waiter == NULL`
    // fast path here would sever that chain and lose a wake on a preserved wait.
    // torpor's mark takes r->lock itself, so it does not ride on this.
    irq_state_t s = spin_lock_irqsave(&r->lock);

    struct Thread *t = r->waiter;
    if (!t) {
        // No waiter — caller's cond mutation may still be useful if a
        // future sleeper checks it; nothing to do here. This is the
        // intended idempotency: wakeup is a no-op when no thread is
        // sleeping on r. (After a tsleep timeout the tick scan has
        // already cleared r->waiter, so wakeup correctly no-ops here.)
        spin_unlock_irqrestore(&r->lock, s);
        return 0;
    }

    if (t->magic != THREAD_MAGIC)
        extinction("wakeup: corrupted waiter");
    if (t->state != THREAD_SLEEPING)
        extinction("wakeup: waiter is not SLEEPING");
    if (t->rendez_blocked_on != r)
        extinction("wakeup: waiter rendez backref mismatch");

    // Under r->lock only: clear the waiter, transition to RUNNABLE. Then,
    // without it, ready. After this step, sleep/tsleep's resume re-checks cond
    // (which the caller set TRUE before calling wakeup) and exits the loop.
    wake_rendez_waiter(r, t, false);

    spin_unlock_irqrestore(NULL, s);
    return 1;
}

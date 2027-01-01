// Scheduler — Plan 9 idiom layer over EEVDF dispatch (P2-Ba sched/ready;
// P2-Bb sleep/wakeup over Rendez).
//
// Per ARCHITECTURE.md §8 (scheduler design): EEVDF on per-CPU run trees,
// three priority bands (INTERACTIVE / NORMAL / IDLE), Plan 9 idiom layer
// on top.
//
// P2-Ba lands the bare dispatch primitive: `sched()` (yield) + `ready(t)`
// (mark runnable). P2-Bb lands `sleep(r, cond, arg)` + `wakeup(r)` (the
// wait/wake protocol over a Rendez per ARCH §8.5; declarations live in
// rendez.h). Scheduler-tick preemption + IRQ-mask discipline land at
// P2-Bc.
//
// Simplified EEVDF: a thread's key vd_t is the time its slice was granted, and
// pick-next chooses the runnable thread with the least. A slice is charged for
// all the thread runs, over however many sleeps, and one that is used up or
// yielded is granted anew, behind every thread already waiting. The weighted
// math (vd_t = ve_t + slice × W_total / w_self) is not built (ARCH 8.2).

#ifndef THYLACINE_SCHED_H
#define THYLACINE_SCHED_H

#include <thylacine/spinlock.h>
#include <thylacine/types.h>

struct Thread;

// Three priority bands per ARCH §8.3. Lower numeric value = higher
// priority. The scheduler always serves the highest-priority band with
// runnable threads; within a band, pick-min-vd_t.
#define SCHED_BAND_INTERACTIVE  0u
#define SCHED_BAND_NORMAL       1u
#define SCHED_BAND_IDLE         2u
#define SCHED_BAND_COUNT        3u

// HMP foundation (deep-smp-review #864, ARCH §8.4.4). The normalized
// per-CPU capacity scale: the most-capable core(s) on a topology read
// SCHED_CAPACITY_SCALE; a less-capable core reads a proportionally smaller
// value (Linux's 1024 convention). Per-task `util` (struct Thread) shares
// this scale. On a uniform topology (QEMU virt / RPi) every CPU is
// SCHED_CAPACITY_SCALE and the placement policy is inert.
#define SCHED_CAPACITY_SCALE    1024u

// A slice: how long a thread may run, sleeps not counted, before it goes behind
// the threads that wait (ARCH 8.2). Nanoseconds, since most runs end between
// two ticks; the tick, every SCHED_TICK_NS, is what ends one that does not.
#define SCHED_TICK_HZ    1000                          // what boot_main asks timer_init for
#define SCHED_TICK_NS    (1000000000 / SCHED_TICK_HZ)
#define THREAD_SLICE_NS  (6 * SCHED_TICK_NS)

// Initialize THIS CPU's scheduler state. Must be called AFTER the CPU's
// idle thread is parked in TPIDR_EL1 — the idle thread is what sched()
// falls back to when the run tree empties (P2-Cd). For the boot CPU
// (cpu_idx=0), the idle thread is `kthread` (set up by thread_init).
// For secondaries, per_cpu_main creates a fresh idle Thread before
// calling sched_init.
//
// Each CPU initializes its own slot in the per-CPU sched state array;
// concurrent calls from different CPUs are race-free because they
// touch disjoint slots. Calling twice for the same cpu_idx extincts.
void sched_init(unsigned cpu_idx);

// P2-Ce: finish_task_switch helper. Called from thread_trampoline
// (arch/arm64/context.S) on a fresh thread's first run to release
// the run-tree lock that prev held at switch time. Also clears
// prev's on_cpu (P2-Cf) so a peer's wakeup() spin can observe
// completion.
void sched_finish_task_switch(void);

// P2-Cf: arm a clear-on_cpu handoff. Called by callers that perform
// their own context switch (currently: thread_switch, the P2-A
// direct-switch primitive). Stores `prev` in this CPU's CpuSched
// slot; the destination CPU's resume path consumes it via
// sched_finish_task_switch.
void sched_arm_clear_on_cpu(struct Thread *prev);

// RW-1 B-F1: the context-switch ASID pre-hook. Resolves next's Proc to its
// current-generation rolling ASID and installs the TTBR0_EL1 value into next's
// Context before the asm cpu_switch_context loads it. No-op for kproc / kernel
// threads (pgtable_root == 0). MUST be called with IRQs masked on the CPU next
// will run on (the run-queue lock is held at the sched() site). See
// arch/arm64/asid.{c,h}.
void sched_install_asid_ttbr0(struct Thread *next);

// LINEAGE L-2: install `t`'s current address space in the hardware immediately,
// rather than at the next context switch. Only execve needs this -- it is the
// one path that swaps a live thread's address space and then erets straight
// back to EL0, so no switch would ever load the new root. See sched.c for the
// IRQ-mask and `isb` reasoning; the barrier is also what lets the caller then
// tear the OUTGOING address space down.
void sched_activate_addrspace(struct Thread *t);

// The exit's half: `t`, the caller, whose Proc has no address space any more, goes on with a
// translation that maps nothing, as a kernel thread's does. The caller holds the lock it
// cleared Proc.as under, with interrupts masked since before that.
void sched_leave_addrspace(struct Thread *t);

// B-2e2, SYS_ICACHE_SYNC_SPACE (JIT-ON-WX-DESIGN B-2 item 4): interrupt every
// other CPU whose last-installed address space is `as`, and return once each
// has acknowledged an interrupt taken after the call began. No timeout; the
// wait yields. Returns the mask of CPUs interrupted. Thread context, IRQs on.
struct AddrSpace;
u64 sched_sync_space(const struct AddrSpace *as);
#ifdef KERNEL_TESTS
// The address space `cpu` last installed at a switch (NULL: a kernel thread,
// or the CPU never switched). A snapshot, for tests and diagnostics.
const struct AddrSpace *sched_cpu_space(unsigned cpu);

// Diagnostic accessor: per-CPU idle thread pointer. Returns the Thread
// installed at sched_init time (CPU 0 = kthread; CPU N = the per_cpu_main
// idle). NULL if sched_init has not yet been called for cpu_idx, or
// cpu_idx is out of range.
struct Thread *sched_idle_thread(unsigned cpu_idx);
#endif // KERNEL_TESTS

// SMP redesign (ARCH §8.4.2): the boot CPU's idle-loop entry. cpu0's idle
// thread (thread_create_bootcpu_idle) runs this loop, dispatched by the
// ORDINARY pick_next from cpu0's run_tree[IDLE] — exactly like a secondary's
// idle in per_cpu_main's tail. NO deadlock-path special case, NO off-tree
// state (the #860 root cause retired). Same IRQ-mask + idle_in_wfi discipline
// as per_cpu_main's tail loop (R7 F128). Noreturn.
__attribute__((noreturn))
void bootcpu_idle_main(void);

// SMP redesign (ARCH §8.4.2): install cpu0's idle thread. Records it as
// g_cpu_sched[0].idle (overriding the kthread placeholder sched_init(0) set)
// AND ready()'s it into cpu0's run_tree[IDLE]. Called once from boot_main on
// cpu0 after thread_create_bootcpu_idle. Replaces the old
// sched_set_bootcpu_idle (which stored an off-tree deadlock-path pointer).
void sched_install_bootcpu_idle(struct Thread *t);

#ifdef KERNEL_TESTS
bool sched_idle_in_wfi(unsigned cpu_idx);

// Tickless idle (NO_HZ_IDLE; docs/TICKLESS-IDLE.md TI-1, #299). The earliest
// pending deadline (absolute CNTVCT counter value) on this CPU's timer base, or 0
// if none. The idle loop (TI-2) arms its one-shot to
// min(this, now + TICKLESS_IDLE_BACKSTOP) before WFI, earlier on a timer that it has
// found coarse (idle_sleep_plan), so a genuinely-idle CPU
// takes no 1 kHz ticks yet still wakes for the next real deadline. One load.
u64 timerwait_earliest_deadline(void);

// The base a sleeper on this CPU would link on: head to tail into out (at most cap),
// its stored tail and earliest. The count, or ~0u on a broken back link.
unsigned timer_base_walk_for_test(struct Thread **out, unsigned cap,
                                  struct Thread **tail, u64 *earliest);
// That base's lock, IRQs masked, for a test that must show a path does not take it.
irq_state_t timer_base_lock_for_test(void);
void timer_base_unlock_for_test(irq_state_t s);
bool timer_base_is_free_for_test(void);
#endif // KERNEL_TESTS

// Tickless idle re-poll backstop (NO_HZ_IDLE; docs/TICKLESS-IDLE.md TI-4e, #299).
// An idle CPU arms its one-shot to min(nearest deadline, now + this), so it
// re-polls (sched() -> try_steal) at ~250 Hz while threads visit it, and less often
// where none does (TICKLESS_IDLE_DEEPEST). 4 ms (TI-4e, user-voted).
//
// WHY 4 ms not the prior 100 ms: TI-4e root-caused the tickless boot slowdown to
// the wake LATENCY, not a guest bug -- the wake path is IPI-prompt (measured:
// 99.85% of tickless parks woken by an IPI, not the backstop), but under HVF
// resuming a DEEP-parked vCPU via SGI costs ~0.85 ms vs ~7 us when hot. That is
// an EMULATION artifact (HVF GICv2-MMIO vmexits + the host vCPU-thread resume;
// #299/#890), NOT a scheduler defect: on the bare-metal production target an SGI
// to a WFI'd core is hardware-fast (~ns), so deep-park already gives fast boot +
// ~0% idle. The 4 ms re-poll keeps the dev-loop vCPUs warm enough for a fast HVF
// boot (~7 s vs the ~17-35 s the 100 ms deep-park took) at ~5% HVF idle; on bare
// metal the re-poll is ~free. The 100 ms deep-park (0.3% HVF idle, the #299
// number) is the alternative -- 4 ms trades HVF idle for HVF dev-boot speed. So
// the length follows what the CPU meets: warm while active, deep when idle.
#define TICKLESS_IDLE_BACKSTOP_NS  4000000ull

// A CPU that serves a deadline this long after it passed has missed two ticks: it was not
// run. A CPU that has a tick is one late at most, and one that sleeps is woken for it.
#define SCHED_LATE_NS (2ull * 1000ull * 1000ull)

// But a host may end a sleep late, to end several at once: macOS does, by half of it and by this
// at most. That CPU is run, and on any other a sleeper would wait as long.
#define SCHED_SLACK_NS (10ull * 1000ull * 1000ull)

// An idle CPU that was called comes within microseconds, under HVF after a deep sleep within
// 0.85 ms. One that has not after this long stays away. Less than a tick, and two of those are
// never closer, so that a tick knows about those that the one before called.
#define SCHED_CALL_NS (900ull * 1000ull)

// A CPU that finds nothing to run sleeps longer each time, twice as long as the
// last, up to 4 ms << this = 128 ms.
#define TICKLESS_IDLE_DEEPEST      5u

// A host's timer that ended one sleep late, as a coarse one does (SCHED_SLACK_NS), counts as coarse
// until so many have ended in time.
#define TICKLESS_IDLE_DOUBTS       8u
// It asks for no less than this, to come early: a shorter rest is slept in one piece.
#define TICKLESS_IDLE_WHOLE_NS     500000ull

// What an idle CPU knows of its last sleep: its count of switches then, how many times
// the re-poll is doubled, and whether that sleep lasted until its re-poll. And for how many more
// sleeps its timer counts as coarse.
struct idle_sleep {
    u64  nctxt;
    u8   depth;
    bool slept_out;
    u8   coarse;
};

// A sleep to come: when the one-shot is to end it, and how much later than that is no sign of a CPU
// that is not run. Counter values.
struct idle_plan { u64 target, slack; };

#ifdef KERNEL_TESTS
// Pure: how long the next sleep may last, in ns. `nctxt`: the CPU's switches so far, which
// tell whether a thread ran since the last one; `starved`: a peer has work queued.
u64 idle_sleep_next_ns(struct idle_sleep *s, u64 nctxt, bool starved);
// Pure: the sleep from `now` on, with the nearest deadline (0: none) and the re-poll after `repoll`.
struct idle_plan idle_sleep_plan(const struct idle_sleep *s, u64 now, u64 deadline, u64 repoll);
// Pure: the one-shot ended a sleep of `asked` counts, `late` counts after those.
void idle_sleep_ended(struct idle_sleep *s, u64 asked, u64 late);
// Pure: the ns that a CPU's idle word says at `now_ns` (struct CpuSched.idle_clock).
u64 idle_clock_at(u64 word, u64 now_ns);
unsigned sched_test_idle_depth(unsigned cpu);

// Tickless idle (NO_HZ_IDLE; docs/TICKLESS-IDLE.md TI-2). Pure: the absolute
// CNTVCT value an idle CPU arms its one-shot to, given the current counter, the
// nearest pending deadline (0 = none), and the backstop delta in counter ticks.
// min(deadline, now + backstop), or just the backstop when no deadline. Split
// out so the arm-decision is unit-testable without the live timer/list.
u64 tickless_target_cnt(u64 now_cnt, u64 earliest_deadline, u64 backstop_cnt);
#endif // KERNEL_TESTS

// Tickless idle (NO_HZ_IDLE; docs/TICKLESS-IDLE.md TI-2, #299). The shared idle
// body for bootcpu_idle_main + per_cpu_main: under one IRQ-masked region, set
// idle_in_wfi, sched() (yield to any runnable), arm a one-shot to the nearest
// deadline-or-backstop, WFI, then on wake restore the periodic tick + run the
// deadline scan. `tickless` gates the one-shot arm + restore: the boot CPU
// passes true; a secondary passes false until its timer PPI is enabled (then it
// just WFIs on IPI -- the byte-identical pre-preempt behavior). The I-9 arm-race
// holds because idle_in_wfi is set BEFORE the arm + WFI (register-then-observe;
// specs/sched_tickless.tla). See ARCH 8.6.
// This secondary's tick is armed: its timed waits can use its own timer base.
void sched_mark_tick_armed(void);

// Other CPUs, a bit each, are to look at what there is for them: an interrupt, sent when this
// CPU has let go of its last lock.
void sched_call_cpus(u32 cpus);
void sched_irq_enter(void);
void sched_irq_leave(void);
#ifdef KERNEL_TESTS
// Undo it on this secondary (its timer base must be empty); read it for any CPU.
void sched_test_clear_tick_armed(void);
bool sched_test_tick_armed(unsigned cpu);
// Timed sleeps since the last call that their deadline ended with the condition met, and the last one's condition.
u32 sched_rescued_take_for_test(int (**cond)(void *arg));
#endif // KERNEL_TESTS
void sched_idle_park(bool tickless);

// P3-G: notify-idle-peer toggle. Off (default) during in-kernel tests so
// they keep their UP-like assumptions; on (set by boot_main between
// test_run_all() and joey_run()) for production. When off, ready() /
// wakeup() do NOT send IPI_RESCHED to idle peers — work-stealing happens
// only via the secondary's natural sched cycle (which never fires while
// secondaries sit in WFI; tests that depend on cross-CPU placement send
// IPIs explicitly). When on, every ready/wakeup that places work wakes
// an idle peer, closing R5-H F78 in the production path.
void sched_set_notify_enabled(bool enabled);

// ARCH 8.8.3 (#964): IPI_RESCHED to the CPU `t` runs on, if that is another
// CPU, so a thread at EL0 enters its EL0-return tail and meets a note posted
// for it (Linux's kick_process). Unlocked reads; the tick bounds a miss. Gated
// by the notify toggle above, so the in-kernel tests send nothing.
void sched_kick_thread(struct Thread *t);
#ifdef KERNEL_TESTS
// Watch `t` (NULL ends it); how often a kick was asked for the one watched until now.
u32 sched_kick_watch_for_test(struct Thread *t);
#endif

// Yield the CPU.
//
// Picks the highest-priority runnable thread across bands; within a
// band, the thread with min vd_t. If no other thread is runnable, sched
// returns immediately and the caller continues running.
//
// Otherwise: caller transitions RUNNING → RUNNABLE, is inserted into
// its band's run tree (with a slice granted now, putting it at the back
// of the rotation); pick-next is removed from its band's tree
// and transitioned RUNNABLE → RUNNING; cpu_switch_context performs the
// register save/load.
//
// Per ARCH §8.8 Plan 9 idiom layer. P2-Bc adds scheduler-tick preemption
// (timer IRQ injects sched() when a slice expires).
void sched(void);

// The voluntary switch of a syscall body that may run for long without a sleep: calls
// sched() if this CPU was asked to reschedule. A body is never switched out otherwise
// (ARCH 8.12). The caller holds no lock.
void sched_yield_if_asked(void);

// The same for a loop whose length the caller's program chose. Ask after step
// `i` (from 0), holding no spin lock: every SCHED_LOOP_STRIDE steps it takes the
// switch, then looks for a death. True: the thread is to die, so stop and undo.
#define SCHED_LOOP_STRIDE 256u
bool sched_loop_pause(size_t i);

// The same for a free, which cannot stop half way and does not know who called it: it
// takes the switch where a syscall body may take one, and goes on where a lock is held.
void sched_loop_offer(size_t i);

// A stretch as long as its program chose, on a thread that is in no syscall's body: the steps of
// an exit and a page fault's last drop of a Burrow, with interrupts masked, and a kernel thread's
// unmaps for a program (weft.c). Between these two it runs like a syscall body (ARCH 8.12):
// interrupts served, no switch but its own (sched_loop_offer).
// The caller may sleep there; the end puts back what the begin found.
struct sched_body { bool masked; u8 marker; };
struct sched_body sched_body_begin(void);
void sched_body_end(struct sched_body was);

// Mark `t` runnable and insert into its band's run tree.
//
// Preconditions:
//   - t != NULL.
//   - t->magic == THREAD_MAGIC.
//   - t->state == THREAD_RUNNABLE (caller's responsibility — typically
//     set by thread_create or thread_wake).
//   - t is NOT already in the run tree.
//
// thread_create defaults state to RUNNABLE but does NOT call ready —
// the caller decides when t becomes schedulable. This matches Plan 9's
// thread_create + ready separation.
//
// HMP foundation (ARCH §8.4.3): ready() = ready_on(select_target_cpu(t,
// self), t) — placement POLICY (select_target_cpu) is separated from the
// enqueue MECHANISM (ready_on). On a uniform topology select_target_cpu
// returns the caller's own CPU, so ready() is byte-identical to the
// pre-#864 "enqueue on the CPU that woke you" behavior.
void ready(struct Thread *t);

// HMP foundation (ARCH §8.4.3): the enqueue MECHANISM. Insert RUNNABLE `t`
// into `target_cpu`'s run tree under that CPU's lock. target_cpu == the
// caller's own CPU is the common (and only, on uniform topology) path and
// is identical to the pre-#864 ready(); a cross-CPU target (a capacity-aware
// placement, or a future misfit push) enqueues onto the peer's tree and —
// when notify is enabled (production) — wakes it. This cross-CPU capability
// is also the load-bearing shape for balance()'s deferred push path. An
// out-of-range / uninitialized target falls back to the caller's CPU.
// Safety under arbitrary target is the composition result proved by
// specs/sched_alpha.tla (Place picks the target non-deterministically).
void ready_on(unsigned target_cpu, struct Thread *t);

// RW-11 SA-1b (ARCH 8.3): realize the INTERACTIVE band for a latency-critical
// USER thread -- one that blocks waiting for a device IRQ (kobj_irq_wait) or
// console input (devcons_read). Sticky NORMAL -> INTERACTIVE so its wakes
// preempt NORMAL work (sched_wake_preempts). No-op for kernel threads (keeps
// the in-kernel test runner NORMAL) and idempotent (never touches IDLE idles).
void sched_mark_interactive(struct Thread *t);

#ifdef KERNEL_TESTS
// HMP foundation (ARCH §8.4.3): the placement POLICY. Choose the CPU whose
// run tree `t` should be enqueued on, given the CPU it last ran on / the
// CPU waking it (prev_cpu). v1.0 homogeneous body returns prev_cpu; a CPU-
// pinned thread returns last_cpu, its home, as idles/kthread never migrate. On a
// DECLARED-heterogeneous topology it biases a high-util ("misfit") task to a
// higher-capacity CPU. Pure-ish (reads only per-CPU capacity + topology
// flag + t->util/cpu_pinned); the core decision is the testable pure
// function sched_place_by_capacity().
unsigned select_target_cpu(struct Thread *t, unsigned prev_cpu);
#endif // KERNEL_TESTS

// HMP foundation (ARCH §8.4.4): parse + normalize per-CPU capacity from the
// DTB (capacity-dmips-mhz). Called ONCE on the boot CPU during late bring-up
// (after smp_init, so dtb_cpu_count is final). Stamps each CpuSched.capacity
// and the topology-heterogeneity flag. Composes with I-15.
void sched_capacity_init(void);

// Normalized capacity class of `cpu` in [0, SCHED_CAPACITY_SCALE]. Returns
// SCHED_CAPACITY_SCALE for an out-of-range index (defensive default = full).
u32  sched_cpu_capacity(unsigned cpu);

// True iff the DTB declared a heterogeneous topology (CPU capacities differ).
// False on QEMU virt / RPi (uniform) — the placement policy is then inert.
bool sched_topology_hetero(void);

#ifdef KERNEL_TESTS
// HMP foundation (ARCH §8.4.4) — the two PURE functions that hold the
// load-bearing logic, factored out so a kernel unit test can drive them
// deterministically against a SYNTHETIC asymmetric DTB (no real perf
// asymmetry needed; the "verification boundary").
//
// sched_capacity_normalize: given each CPU's raw capacity-dmips-mhz (0 =
// the node did not declare it), produce normalized capacities in [0,
// SCHED_CAPACITY_SCALE] (scaled so the max raw maps to SCALE; an absent
// entry defaults to SCALE). Returns true iff the result is heterogeneous
// (some CPU's capacity differs from another's).
bool sched_capacity_normalize(const u32 *raw_dmips, unsigned n, u32 *out_caps);

// sched_place_by_capacity: the placement decision. Given a task's `util`,
// the CPU it would default to (prev_cpu), the per-CPU normalized `caps`
// array (n entries), and whether the topology is heterogeneous, return the
// target CPU. Homogeneous → always prev_cpu. Heterogeneous → prev_cpu unless
// `util` overruns prev_cpu's capacity (a "misfit"), in which case the
// highest-capacity CPU. Pure; no globals.
unsigned sched_place_by_capacity(u32 util, unsigned prev_cpu,
                                 const u32 *caps, unsigned n, bool hetero);

// RW-11 SA-1b wake-preemption policy, PURE (the verification boundary -- a unit
// test drives it against synthetic bands). True iff a wake of a `woken_band`
// thread should preempt a `cur_band` current thread (or the idle). Fixed-
// priority bands (ARCH 8.3, lower number = higher priority): the idle yields to
// any real thread; otherwise a strictly-higher band preempts; same band is
// EEVDF-fair (no wake-preempt). No globals.
bool sched_wake_preempts(u32 woken_band, u32 cur_band, bool cur_is_idle);

// Diagnostic (HMP tests): true iff `t` is currently linked in `cpu`'s run
// tree. Takes that CPU's lock for a consistent read. Used by the cross-CPU
// ready_on enqueue test to prove placement landed on the intended CPU.
bool sched_in_cpu_tree(unsigned cpu, struct Thread *t);
// Tests only: take t off `cpu`'s run tree if that tree holds it, asking no
// other CPU's. True if it did, and t is then claimed as sched_claim_for_test's are.
bool sched_remove_from_cpu_for_test(unsigned cpu, struct Thread *t);
// Tests only: take t off the run tree that holds it, under that tree's lock, and
// mark it claimed, so no pick or steal can find it and thread_free takes it.
// False when no tree holds it: it is running, asleep, exited, or a peer took it.
bool sched_claim_for_test(struct Thread *t);
#endif // KERNEL_TESTS

// Test-support accessors (gated by KERNEL_TESTS, #61): both are exercised only
// by the in-kernel suite, so they share the build-shape gate with their .c
// definitions.
//   - sched_need_resched_pending (HMP tests, #866 F1): true iff `cpu`'s
//     need-resched flag is set. The cross-CPU ready_on enqueue test asserts it
//     is set on the target after a cross-CPU placement -- proving the placed
//     thread is reconsidered at the next preempt_check_irq rather than waiting a
//     full slice (the I-17/I-8 leak the #864 audit found and F1 fixes).
//   - sched_clear_need_resched_for_test (RW-11 SA-1b): clears a CPU's
//     need_resched so a unit test can establish a clean baseline before
//     exercising the same-CPU wake-preempt path.
//   - sched_cpu_has_queued_work_for_test (TI-4c): is any thread queued on
//     `cpu`'s non-IDLE bands, pinned or not -- what the idle park's re-check
//     and the yield hint ask.
//   - sched_cpu_has_surplus_for_test (TI-4c): the busy-tick overload-kick
//     decision for `cpu` -- true iff a non-IDLE band holds a thread that is not
//     cpu_pinned (what a woken peer's try_steal could take). False, with
//     *contended_out set, when a peer held the run-tree lock and nothing was
//     looked at.
#ifdef KERNEL_TESTS
bool sched_need_resched_pending(unsigned cpu);
void sched_clear_need_resched_for_test(unsigned cpu);
bool sched_cpu_has_queued_work_for_test(unsigned cpu);
bool sched_cpu_has_surplus_for_test(unsigned cpu, bool *contended_out);
bool sched_peer_is_late_for_test(u64 now);  // what the tick of the calling CPU would find then
void sched_help_late_peers_for_test(u64 now, unsigned held);  // and do; `held`'s run lock taken, if a CPU
// Who sends the interrupts of sched_call_cpus. It calls gic_send_ipis itself, which NULL puts back.
// True if it was another.
bool sched_sender_for_test(bool (*send)(u32 cpus, u32 sgi_intid));
void sched_serve_late_for_test(u64 now);  // what a CPU that is awake does for the others' deadlines at that counter value
// And for all of them, its own too, at a tick (`asked` is 0) or behind a sleep of so many counts that
// it may have `overslept`. True if it still gives away what it wakes, behind the look.
bool sched_look_at_deadlines_for_test(u64 now, u64 asked, bool overslept);
// An idle CPU sleeps until its next deadline, and the timer ends each such sleep late by half. `told`:
// the CPU may conclude from it that its timer is coarse.
void sched_coarse_timer_for_test(bool on, bool told);
u64  sched_late_at_for_test(u64 at);  // when the calling CPU last came late is `at` now; what it was
void sched_hold_queue_for_test(unsigned cpu, bool hold);  // its run lock, taken and let go; IRQs masked
bool sched_parked_for_test(unsigned cpu);  // its idle sleeps, or is about to and looks at nothing more
void sched_say_idle_for_test(unsigned cpu, bool idle);  // it counts as idle, or not, until its next switch
void sched_seen_for_test(unsigned cpu, u64 called, u64 ran);  // when it was called, 0 for not, and last ran
u64  sched_called_for_test(unsigned cpu);
u64  sched_ran_for_test(unsigned cpu);
unsigned sched_target_for_test(struct Thread *t, bool late);  // where the calling CPU, late or not, would place it
struct Thread *sched_steal_for_test(void);  // what it would take from a peer, now in its own queue
void sched_set_need_resched_for_test(unsigned cpu);   // #360 gate test
void sched_capacity_override_for_test(const u32 *caps, unsigned n);
bool sched_notify_enabled_for_test(void);
bool sched_queued_on_for_test(unsigned cpu, struct Thread *t);  // in that CPU's tree; may be over at once
u32  sched_calls_open_for_test(void);       // calls so far whose IPI went out with IRQs unmasked
#endif /* KERNEL_TESTS */

// #361 (audit-360 F2): extinction tail of the EL0-return preempt-count leak
// detector. Called from el0_return_die_check (kernel/proc.c) ONLY when
// t->preempt_count != 0 at an EL0 return -- a counted-acquire/raw-release
// mismatch (or an outright leak) that would otherwise pin the CPU
// non-preemptible forever with no detector (the sched() assert needs a
// sleep; a CPU-bound EL0 loop never sleeps). Lives in sched.c to read the
// sched-private outer-acquire breadcrumb for the report.
void sched_report_el0_leak(void) __attribute__((noreturn));

// Diagnostic accessors.
unsigned sched_runnable_count(void);
#ifdef KERNEL_TESTS
unsigned sched_runnable_count_band(unsigned band);
void sched_dump_runnable(const char *tag);   // DEBUG (#857): all-CPU runnable set + RX-IRQ counters
bool sched_run_counts_match_trees_for_test(void);
bool sched_at_rest_for_test(void);                      // nothing but the caller runs or is queued, on any CPU
bool sched_at_rest_as_cpu_takes_for_test(unsigned cpu); // the same, asked while `cpu` holds its run lock
#endif // KERNEL_TESTS

// TI-4d work-conservation telemetry. A core that parks in WFI while a runqueue
// holds queued-but-not-running work is the classic "wasted core" -- the
// work-conservation invariant ("A Decade of Wasted Cores", EuroSys'16). The
// idle-park path samples sched_has_runnable_work() at the instant it commits to
// parking; if work is queued, the WHOLE park duration is charged as STARVED (a
// steal/handoff gap -- this CPU should have run that work, not slept). The
// numbers decide a scheduler workload's character: a high starved fraction says
// queued-but-unstolen work exists (push/steal rebalance is the lever); ~0 says
// the workload is genuinely sequential (idle parks are correct, the cost is
// per-park overhead). Diagnostic only -- consulted by NO scheduling decision.
// The accumulators split by idle regime: the TOTAL covers every park; the
// TICKLESS subset covers only parks that went tickless (go_tickless == true,
// i.e. production -- g_sched_notify_enabled on). The split is load-bearing for
// the TI-4 question: a starved PERIODIC park ends at the next <=1ms tick (the
// pre-tickless baseline, correct), so most boot-time starvation is periodic
// test-phase re-poll; a starved TICKLESS park can run to the re-poll, which stays at
// TICKLESS_IDLE_BACKSTOP_NS for one, so the TICKLESS starved_ns / max is the
// regression's clean signal. Work that comes DURING a park is not in it: that park
// began with nothing queued, and what ends it is the work's own IPI.
struct sched_wc_stats {
    u64 park_events;     // total idle parks (periodic + tickless)
    u64 idle_ns;         // total ns spent parked (the denominator), parks under way included
    u64 starved_events;  // total parks committed while work was queued elsewhere
    u64 starved_ns;      // total ns parked while work was queued
    u64 max_starved_ns;  // the single longest starved park (any regime)
    u64 tickless_parks;          // parks that went tickless (production)
    u64 tickless_starved_events; // tickless parks committed on queued work
    u64 tickless_starved_ns;     // ns the tickless path starved (THE regression signal)
    u64 tickless_max_starved_ns; // longest tickless starved park (= backstop if hit)
    u64 tickless_oneshot_wakes;  // TI-4e wake-source telemetry: parks woken by the one-shot/backstop
    u64 tickless_ipi_wakes;      // TI-4e wake-source telemetry: parks woken (prompt) by an IPI
};
void sched_wc_stats(struct sched_wc_stats *out);

// prowl-3a (PROWL-DESIGN.md section 3.4): cumulative ns `cpu` spent idle-parked
// -- the per-CPU meter denominator for /ctl/cpu (utilization = 1 - the idle_ns
// fraction, diffed across polls), a park that is under way included, so a reader is
// never behind by the length of one. Never less than what was told before; 0 for an
// out-of-range or not-yet-initialized CPU. READ-ONLY telemetry.
u64 sched_cpu_idle_ns(unsigned cpu);

// V-4c-2b (docs/VIVARIUM.md section 6.17): cumulative context switches performed
// on `cpu`, stamped at the same switch chokepoint as prowl's per-thread nsched.
// The kernel source for the diorama's /proc/stat `ctxt` (which the diorama sums
// across CPUs). READ-ONLY telemetry; no scheduling decision consults it. 0 for
// an out-of-range or never-brought-up CPU.
u64 sched_cpu_ctxt(unsigned cpu);

// SYS_YIELD (#33): voluntary yield. If another non-idle thread is queued
// runnable on the calling CPU, requeue the caller (sched() with prev RUNNING
// -- the modeled StartSwitch kind="yield") and dispatch it; if the only local
// tree occupant is the pinned idle, return false WITHOUT switching (skipping
// the pointless idle bounce). Lock-free advisory peek (the
// cpu_has_queued_work head predicate); a hint, never a fairness guarantee.
// Returns whether it dispatched.
bool sched_yield_hint(void);


// A thread switching in on `cpu`: its dispatch count, migrations and last
// CPU. sched() and thread_switch call it, with IRQs masked.
void sched_note_switch_in(struct Thread *next, u16 cpu);

// P2-Bc: scheduler tick. Called from the timer IRQ handler on every
// fire (1000 Hz at v1.0). Charges current_thread for what it ran; when
// its slice is used up, sets this CPU's need_resched flag so that
// preempt_check_irq triggers a context switch on IRQ-return. Cheap
// fast-path when sched_init hasn't run yet (silent no-op) — boot
// sequence safety.
void sched_tick(void);

#ifdef KERNEL_TESTS
// Whether a slice with this much left is over (sched.c).
bool sched_slice_spent(s64 remaining);
#endif

// P2-Bc: preemption check, called from vectors.S after the IRQ
// handler has returned but before .Lexception_return restores the
// interrupted thread's context. If need_resched is set + the
// scheduler is initialized + current_thread is valid + IRQs are
// safely maskable, transitions current → RUNNABLE + grants it a new
// slice + picks next + cpu_switch_context. On resume, returns up the
// stack to vectors.S which then runs KERNEL_EXIT and erets the
// (formerly preempted) thread back to its IRQed instruction.
void preempt_check_irq(void);

// preempt_check_irq from thread context with IRQs on: masks, runs the same
// check, restores. For a preempt hold that drops outside any IRQ.
void sched_take_deferred_preempt(void);

#endif // THYLACINE_SCHED_H

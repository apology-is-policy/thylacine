// SMP secondary bring-up (P2-Ca).
//
// Iterates DTB cpus, brings each non-boot secondary up via PSCI_CPU_ON
// or its spin table's word, pointing at the asm trampoline
// secondary_entry or secondary_spin_entry (in start.S). The
// trampoline runs at low PA (no MMU), flips g_cpu_online[idx], and
// parks at WFI. Primary waits for the flag with a per-CPU timeout.
//
// At P2-Ca secondaries are alive but cannot execute kernel code beyond
// the trampoline (no MMU, no PAC, no per-CPU exception stack). P2-Cb
// adds full per-CPU init bringing them into the scheduler.

#include <thylacine/context.h>           // fp_enable_this_cpu (P4-Ic5-FP)
#include <thylacine/dtb.h>
#include <thylacine/extinction.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/spinlock.h>      // R7 F128: irq_state_t + irqsave/restore
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/visibility.h>

#include "../arch/arm64/cache.h"
#include "../arch/arm64/gic.h"
#include "../arch/arm64/hwdebug.h"     // 8a-2: hwdebug_init_cpu (per-PE OS-Lock unlock)
#include "../arch/arm64/hwfeat.h"      // V-4c-2b: hw_cpu_ident_detect (per-CPU MIDR/CTR)
#include "../arch/arm64/kaslr.h"
#include "../arch/arm64/psci.h"
#include "../arch/arm64/timer.h"
#include "../arch/arm64/exception.h"   // _exception_vectors
#include "../arch/arm64/sections.h"    // _kernel_start: secondary_entry's PA
#include "../arch/arm64/uart.h"
#include "../mm/phys.h"                // phys_pa_is_ram

// Per-CPU online flag. Set by secondary_entry's trampoline (asm strb)
// before pac_apply / mmu_program / branch-to-high-VA. Earliest signal
// that "trampoline reached + idx valid + per-CPU stack assigned."
//
// #214: the trampoline strb is an MMU-off Device write (non-coherent).
// The array owns its cache line (aligned + padded) and smp_init runs
// the CIVAC mailbox protocol documented in smp.h.
__attribute__((aligned(64)))
volatile u8 g_cpu_online[SMP_MAILBOX_BYTES];

// #214 bring-up stage trace — one line per CPU (byte at idx *
// SMP_MAILBOX_BYTES); written by the secondary at each bring-up step,
// read by the primary only in the timeout diagnostics (post-CIVAC).
// See smp.h for the stage codes + the mixed-attribute rationale.
__attribute__((aligned(64)))
volatile u8 g_cpu_stage[DTB_MAX_CPUS * SMP_MAILBOX_BYTES];

// P2-Cb: per-CPU "fully initialized at high VA" flag. Set by
// per_cpu_main after VBAR_EL1 is verified and TPIDR_EL1 configured. The
// stricter "alive" signal — secondary's PAC + MMU work and the C
// runtime is reachable.
volatile u8 g_cpu_alive[DTB_MAX_CPUS];

// P2-Cb: PAC keys (8 u64 halves). See smp.h for layout. Populated by
// pac_derive_keys (asm in start.S, called once by primary); consumed
// by pac_apply_this_cpu (asm in start.S, called by every CPU).
u64 g_pac_keys[8];

// P2-Cb / P5-secondary-stack-guard: per-secondary boot stacks. 7
// secondaries × 20 KiB slots (4 KiB guard + 16 KiB usable) = 140 KiB
// BSS. Page-aligned so each slot's leading guard page is page-aligned
// for mmu.c's L3-PTE zeroing. Used by the secondary_entry asm
// trampoline and thereafter by each CPU's idle thread (idle threads
// run on this stack — they do not own a per-thread kstack).
//
// The guard page of each slot is mapped no-access by mmu_build_first
// (mmu.c) so a secondary's stack overflow faults instead of silently
// corrupting the adjacent slot or BSS. See smp.h + arch/arm64/mmu.c +
// arch/arm64/fault.c.
__attribute__((aligned(4096)))
struct secondary_stack g_secondary_boot_stacks[DTB_MAX_CPUS - 1];

// smp.h. Page-aligned like the slots above, for the same reason.
__attribute__((aligned(4096)))
struct secondary_stack g_overflow_stacks[DTB_MAX_CPUS];

// SMP redesign (deep-smp-review, ARCH 8.4.2): cpu0's idle thread runs on this
// dedicated BSS stack -- a `struct secondary_stack` EXACTLY like the secondaries'
// g_secondary_boot_stacks slots (leading guard page + 16 KiB usable), so cpu0 is
// fully symmetric with the secondaries (the idle owns no per-thread kstack;
// kstack_base==NULL -> CPU-pinned like the secondaries'). cpu0's _boot_stack
// belongs to kthread (suspended mid-wait_pid once joey_run blocks), so cpu0's
// idle needs its own stack. Page-aligned so the leading guard page is a whole
// page; mmu_build_first (mmu.c) maps it no-access alongside the secondary
// guards, so an overflow OR a wild SP faults with "kernel stack overflow
// (bootcpu-idle guard)" (fault.c) instead of silently corrupting adjacent BSS --
// the same protection the retired thread_create'd g_bootcpu_idle had. #867.
// NON-static + extern in smp.h so mmu.c + fault.c can reach .guard[0]. Retires
// the old real-kstack g_bootcpu_idle (the #860 root cause).
__attribute__((aligned(4096)))
struct secondary_stack g_bootcpu_idle_stack;

void *smp_bootcpu_idle_stack_top(void) {
    return &g_bootcpu_idle_stack.usable[SECONDARY_STACK_USABLE_SIZE];
}

// P2-Cdc: IPI_RESCHED receive counter per CPU. Incremented by the
// IPI handler on every receive; tests read to verify cross-CPU
// IPI delivery.
VISIBLE_IF_KERNEL_TESTS volatile u64 g_ipi_resched_count[DTB_MAX_CPUS];

unsigned smp_cpu_idx_self(void) {
    u64 mpidr;
    __asm__ __volatile__("mrs %0, mpidr_el1" : "=r"(mpidr));
    return (unsigned)(mpidr & 0xffu);
}

// P2-Cdc: handler for IPI_RESCHED.
//
// Called from gic_dispatch via vectors.S IRQ slot when SGI 0 is
// received on any CPU. Counts the receipt (observability) and, on a
// secondary, runs smp_secondary_arm_tick_once: once the production flag is
// up, the first IPI a secondary takes arms its tick. preempt_check_irq runs
// after this handler returns (vectors.S IRQ slot calls preempt_check_irq
// after exception_irq_curr_el -> gic_dispatch -> ipi_resched_handler), so
// that arm lands before any dispatch the IPI brings; if a cross-CPU placer
// set this CPU's need_resched, preempt_check_irq then calls sched().
static bool smp_secondary_arm_tick_once(void);

static void ipi_resched_handler(u32 intid, void *arg) {
    (void)intid;
    (void)arg;
    unsigned cpu = smp_cpu_idx_self();
    if (cpu < DTB_MAX_CPUS) {
        g_ipi_resched_count[cpu]++;
    }
    if (cpu != 0)
        (void)smp_secondary_arm_tick_once();
}

// P2-Cdc: secondary IPI bring-up. Called from per_cpu_main on each
// secondary AFTER sched_init + g_cpu_alive flag is set. Performs the
// per-CPU GIC redistributor + CPU interface init via gic_init_secondary,
// attaches the IPI_RESCHED handler, enables SGI 0 at the source, and
// unmasks DAIF.I so IRQs can be delivered. From this point on, the
// secondary can receive IPIs.
//
// Must run BEFORE the secondary's idle loop enters its first WFI; the
// loop body's `for(;;){sched();wfi;}` pattern relies on IRQs being
// enabled to wake from WFI when an IPI arrives.
static void smp_cpu_ipi_init(unsigned cpu_idx) {
    if (cpu_idx == 0) extinction("smp_cpu_ipi_init: cpu_idx 0 reserved for boot path");
    if (!gic_init_secondary(cpu_idx))
        extinction("smp_cpu_ipi_init: gic_init_secondary failed");
    if (!gic_attach(IPI_RESCHED, ipi_resched_handler, NULL))
        extinction("smp_cpu_ipi_init: gic_attach(IPI_RESCHED) failed");
    if (!gic_enable_irq(IPI_RESCHED))
        extinction("smp_cpu_ipi_init: gic_enable_irq(IPI_RESCHED) failed");

    // Unmask IRQs at PSTATE. From this point the secondary admits
    // GIC SGIs (and any per-CPU PPIs we enable later — timer, etc.).
    __asm__ __volatile__("msr daifclr, #2" ::: "memory");
}

// #868: make the BOOT CPU a full IPI_RESCHED peer. The secondaries attach this
// SGI in smp_cpu_ipi_init (above); cpu0 never did, so a peer's
// sched_notify_idle_peer that picked cpu0's idle sent an IPI cpu0 dropped --
// cpu0's idle was instead woken only by its always-armed timer (<=1 ms). This
// attaches the same handler + enables SGI 0 on cpu0's own (banked)
// redistributor, so cpu0 is woken immediately like any secondary.
//
// cpu0's GIC redistributor + CPU interface are already up (gic_init runs
// redist_init_cpu(0) + cpu_iface_init -- the same pair gic_init_secondary runs;
// cpu0's timer PPI firing proves the interface admits IRQs), so no
// gic_init_secondary here. gic_attach is idempotent (one global handler slot per
// INTID). Does NOT touch DAIF: the caller (boot_main) unmasks right after, the
// same attach-then-unmask order as the timer + the secondaries. cpu0 receives no
// IPI during the UP-like in-kernel tests -- only kthread calls smp_resched_others
// there, and it targets others-not-self; secondaries stay parked.
void smp_boot_cpu_ipi_init(void) {
    if (smp_cpu_idx_self() != 0)
        extinction("smp_boot_cpu_ipi_init: must run on cpu0");
    if (!gic_attach(IPI_RESCHED, ipi_resched_handler, NULL))
        extinction("smp_boot_cpu_ipi_init: gic_attach(IPI_RESCHED) failed");
    if (!gic_enable_irq(IPI_RESCHED))
        extinction("smp_boot_cpu_ipi_init: gic_enable_irq(IPI_RESCHED) failed");
}

// SYS_EXIT_GROUP / cross-Proc kill cross-thread shootdown (ARCH §7.9.1, I-24).
// Broadcast IPI_RESCHED to every CPU except self. The reschedule IPI traps a
// peer running in userspace on another CPU into the kernel so it reaches its
// IRQ-from-EL0 die-check (el0_return_die_check) without waiting for a timer
// tick — Linux's kick_process. A CPU not running a peer of the terminating
// Proc simply no-ops its die-check. Rare path (process group-exit / kill); at
// most ncpus-1 SGI writes, behind the caller's locks. gic_send_ipi bounds-checks the target, so an
// out-of-range / offline index is a quiet no-op (-smp 1 sends nothing).
#ifdef KERNEL_TESTS
static u32 g_resched_asked;
u32 smp_resched_asked_for_test(void) { return __atomic_exchange_n(&g_resched_asked, 0u, __ATOMIC_ACQ_REL); }
#endif
void smp_resched_others(void) {
#ifdef KERNEL_TESTS
    __atomic_fetch_add(&g_resched_asked, 1u, __ATOMIC_RELEASE);
#endif
    unsigned self = smp_cpu_idx_self();
    unsigned n    = smp_cpu_count();
    for (unsigned c = 0; c < n; c++) {
        if (c == self) continue;
        sched_call_cpu(c);
    }
}

// #810: secondary CPUs DEFER arming their per-CPU generic timer until the
// production transition (boot_main, after the UP-like in-kernel test suite).
// During the test phase, secondaries stay quiescent -- parked in WFI, woken
// only by an explicit notify IPI (sched_set_notify_enabled is OFF for tests).
// So the deterministic, single-CPU-scheduled in-kernel tests are not perturbed
// by a secondary self-waking on its own timer tick and stealing a test thread
// (which surfaced as `thread_free of RUNNING thread` in
// scheduler.preemption_smoke). This is the per-CPU-timer analog of P3-G's
// sched_set_notify_enabled gate; each secondary arms its own banked timer once
// this flag is set, at its idle loop's top or its first IPI, whichever comes
// first.
static volatile bool g_secondary_preempt_enabled;

// This secondary's tick is armed. Each slot is written only by its own CPU,
// IRQs masked.
static bool g_secondary_tick_armed[DTB_MAX_CPUS];

#ifdef KERNEL_TESTS
// A test asks a secondary to undo its arm at its next arm point (its idle
// loop's top or its next IPI), with the flag down: a park entered while armed
// may still re-enable the timer on its way out, and the next arm point comes
// after it.
static volatile bool g_secondary_disarm_req[DTB_MAX_CPUS];
#endif

// Arm THIS secondary's per-CPU tick once the flag is published, at whichever
// comes first: the top of its idle loop, or the first IPI it takes. The IPI
// leg is what closes the transition. A parked secondary has no timer, so an
// IPI is its only way out of WFI, and the handler runs before preempt_check_irq
// can dispatch what that IPI placed; a thread pushed or kicked onto it never
// runs tickless. (A secondary that dispatches a pushed thread from inside its
// masked park takes the pending IPI, and so the arm, at that thread's first
// unmask.) Masked, because the IPI leg can interrupt the loop leg on the same
// CPU. Returns whether the tick is armed.
static bool smp_secondary_arm_tick_once(void) {
    irq_state_t s = spin_lock_irqsave(NULL);
    unsigned cpu = smp_cpu_idx_self();   // after the mask: a migratable caller cannot split it
    if (cpu == 0 || cpu >= DTB_MAX_CPUS) {
        spin_unlock_irqrestore(NULL, s);
        return false;
    }
    bool up = __atomic_load_n(&g_secondary_preempt_enabled, __ATOMIC_ACQUIRE);
#ifdef KERNEL_TESTS
    if (!up && __atomic_load_n(&g_secondary_disarm_req[cpu], __ATOMIC_ACQUIRE)) {
        timer_disarm_this_cpu();
        (void)gic_disable_irq(timer_intid());
        sched_test_clear_tick_armed();
        g_secondary_tick_armed[cpu] = false;
        __atomic_store_n(&g_secondary_disarm_req[cpu], false, __ATOMIC_RELEASE);
    }
#endif
    bool armed = g_secondary_tick_armed[cpu];
    if (!armed && up) {
        if (!gic_enable_irq(timer_intid()))
            extinction("smp: gic_enable_irq(timer PPI) failed");
        timer_arm_this_cpu();
        sched_mark_tick_armed();
        g_secondary_tick_armed[cpu] = true;
        armed = true;
    }
    spin_unlock_irqrestore(NULL, s);
    return armed;
}

// Enable preemptive scheduling on secondary CPUs. Called once from boot_main
// at the production transition, after test_run_all and BEFORE
// sched_set_notify_enabled(true): no push or kick can target a secondary until
// the flag is up, and from then on the first IPI a secondary takes arms its
// tick before anything runs there. Publishes the flag, then wakes every
// secondary so it arms promptly rather than at its first placement. I-8 /
// I-17: every CPU then gets the preemptive tick, so a CPU-bound thread on a
// secondary can no longer monopolize it (the #810 exitgroup boot hang).
void smp_enable_secondary_preemption(void) {
    __atomic_store_n(&g_secondary_preempt_enabled, true, __ATOMIC_RELEASE);
    smp_resched_others();
}

#ifdef KERNEL_TESTS
// The flag without the wake broadcast, so a test can make a push the first IPI
// a parked secondary takes; and back down.
void smp_test_set_secondary_preempt(bool on) {
    __atomic_store_n(&g_secondary_preempt_enabled, on, __ATOMIC_RELEASE);
}

// The secondaries whose tick is armed, one bit per CPU index.
u32 smp_test_armed_mask(void) {
    u32 m = 0;
    for (unsigned c = 1; c < DTB_MAX_CPUS; c++)
        if (__atomic_load_n(&g_secondary_tick_armed[c], __ATOMIC_RELAXED) || sched_test_tick_armed(c))
            m |= 1u << c;
    return m;
}

// From cpu0 with the flag down: every online secondary undoes its arm (timer
// off, PPI off, both armed flags cleared) at its next arm point, which the
// broadcast makes immediate. False if the flag is up or one has not answered
// within 1 s.
bool smp_test_disarm_secondaries(void) {
    if (smp_cpu_idx_self() != 0 ||
        __atomic_load_n(&g_secondary_preempt_enabled, __ATOMIC_ACQUIRE))
        return false;
    unsigned n = smp_cpu_count();
    for (unsigned c = 1; c < n && c < DTB_MAX_CPUS; c++)
        __atomic_store_n(&g_secondary_disarm_req[c], true, __ATOMIC_RELEASE);
    smp_resched_others();
    u64 c0 = timer_get_counter(), budget = timer_freq_hz();
    for (unsigned c = 1; c < n && c < DTB_MAX_CPUS; c++)
        while (__atomic_load_n(&g_secondary_disarm_req[c], __ATOMIC_ACQUIRE))
            if (timer_get_counter() - c0 >= budget) return false;
    return true;
}
#endif // KERNEL_TESTS

static unsigned g_cpu_count;
static unsigned g_cpu_online_count;

// Per-secondary timeout. PSCI bring-up + the trampoline + the full
// per_cpu_main init (PAC, MMU, allocations, GIC) is microseconds on QEMU
// virt and low-milliseconds on the Pi 400 under KVM.
//
// #214 D1: the timeout is measured on CNTVCT_EL0 (timer_get_counter),
// NEVER on g_ticks — g_ticks advances only via cpu0's timer IRQ, which
// is not guaranteed live in every smp_init context, and a dead clock
// turned "timeout" into "frozen boot forever" the first time a
// secondary actually failed (Pi 400/KVM). The hardware counter always
// advances.
//
// #214 audit F3: a timeout is now FATAL (smp_init extincts on partial
// bring-up), so the bound carries a margin argument: 1 s is ~3 orders
// of magnitude above the worst observed full bring-up (low-ms on
// Pi/KVM), covering a contended KVM host or a slower future board
// without turning a healthy-but-slow secondary into a dead box. The
// cost lands only on the failure path — success returns at the alive
// flip, never waits the bound out.
#define SMP_BRINGUP_TIMEOUT_MS  1000u

// #214: mismatched-attribute mailbox maintenance (protocol in smp.h).
// civac (clean+invalidate to PoC), not ivac: a stray dirty copy is
// preserved into DRAM rather than discarded.
// Diagnostic read of a mailbox byte the secondaries write non-coherently
// (MMU-off Device stores): drop/flush any cached copy first so the read
// observes DRAM — the only place those stores land.
static u8 mailbox_read(const volatile u8 *p) {
    dc_civac(p);
    dsb_sy();
    return *p;
}

// Compute the PA of an entry in start.S. The trampoline is part of the
// kernel image (.text); its VA was assigned by the linker to
// KASLR_LINK_VA + offset, then patched by .rela.dyn relocations. The
// PA is kaslr_kernel_pa_start() + (VA - link_VA_of_kernel_start).
//
// Equivalently: PA = kaslr_kernel_pa_start() + (VA - link_kernel_start_VA).
// Since (link_kernel_start_VA) is the base of the kernel image's load
// address in the original linker script, and at runtime
// kaslr_kernel_pa_start() returns the actual load PA, the offset
// (entry - _kernel_start) is the same VA-relative offset
// regardless of the slide.
static u64 entry_pa(void (*entry)(void)) {
    u64 entry_va  = (u64)(uintptr_t)entry;
    u64 kernel_va = (u64)(uintptr_t)_kernel_start;
    u64 offset    = entry_va - kernel_va;
    return kaslr_kernel_pa_start() + offset;
}

// Translate a PSCI return code to a uart-printable summary.
static const char *psci_status_str(int status) {
    switch (status) {
    case 0:    return "SUCCESS";
    case -1:   return "NOT_SUPPORTED";
    case -2:   return "INVALID_PARAMETERS";
    case -3:   return "DENIED";
    case -4:   return "ALREADY_ON";
    case -5:   return "ON_PENDING";
    case -6:   return "INTERNAL_FAILURE";
    case -7:   return "NOT_PRESENT";
    case -8:   return "DISABLED";
    case -9:   return "INVALID_ADDRESS";
    default:   return "UNKNOWN";
    }
}

// Wait for `flag[idx]` to become true with timeout. Returns true if
// the flag was observed; false on timeout. What the secondary stored
// before its flag is seen with it (acquire, for per_cpu_main's release).
//
// #214 D1: the deadline rides CNTVCT_EL0, not g_ticks — see the
// SMP_BRINGUP_TIMEOUT_MS comment. This loop had never terminated by
// timeout on any substrate before the Pi (secondaries always arrived
// first), so the dead-clock path was unexercised until it froze a real
// board.
static bool wait_for_flag(volatile u8 *flag, u64 timeout_ms) {
    u64 start = timer_get_counter();
    u64 limit = (timer_freq_hz() / 1000u) * timeout_ms;
    while (!__atomic_load_n(flag, __ATOMIC_ACQUIRE)) {
        if ((timer_get_counter() - start) > limit) return false;
        // No WFI here — IRQs may not be live; we want to spin so we
        // notice the flag promptly.
    }
    return true;
}

// The word that a CPU in a spin table waits for. NULL when it is in no memory that we may
// reach.
static volatile u64 *spin_word(const struct dtb_cpu *cpu) {
    return phys_pa_is_ram(cpu->release) ? (volatile u64 *)pa_to_kva(cpu->release) : NULL;
}

// Whether nobody else waits for this word, a CPU that is off or this one included: all who
// do are let go by it, and each would take itself for the one that was meant.
static bool waits_alone(u64 release) {
    u32 node = DTB_NODE_NONE, those = 0;
    u64 pa;
    enum dtb_reg r;
    while ((r = dtb_next_release(&node, &pa)) == DTB_REG_OK) those += pa == release;
    return r == DTB_REG_NONE && those == 1;
}

// Why this CPU cannot be started, or NULL. Nothing is done to it yet.
static const char *cpu_unfit(unsigned idx, const struct dtb_cpu *cpu) {
    if (cpu->mpidr != idx) return "the CPUs are not numbered from 0 on, one by one";
    if (idx == 0) return NULL;
    if (cpu->start == DTB_CPU_PSCI || cpu->start == DTB_CPU_UNNAMED)
        return psci_is_ready() ? NULL : "it is PSCI's to start, and there is no PSCI";
    if (cpu->start != DTB_CPU_SPIN) return "nobody knows how to start it";
    if (!waits_alone(cpu->release)) return "another one waits for the same word";
    volatile u64 *const word = spin_word(cpu);
    if (!word) return "the word that it waits for is in no memory of ours";
    // Firmware wrote it past our caches. One that holds an address has let its CPU go.
    dc_civac(word);
    dsb_sy();
    return *word == 0 ? NULL : "the word that it waits for is taken";
}

// It reads the word with its caches off, so the word has to be in memory itself before the
// event wakes it. The rest of that line is firmware's, and written back as it was.
static void spin_cpu_on(const struct dtb_cpu *cpu, u64 entry) {
    volatile u64 *const word = spin_word(cpu);
    *word = entry;
    dc_civac(word);
    dsb_sy();
    __asm__ __volatile__("sev" ::: "memory");
}

// Threads go from one CPU to another, and what is signed on one is checked on the next.
static u64 g_boot_sctlr;
static u64 read_sctlr(void) {
    u64 v;
    __asm__ __volatile__("mrs %0, sctlr_el1" : "=r"(v));
    return v;
}

unsigned smp_init(void) {
    g_boot_sctlr = read_sctlr();
    g_cpu_count = dtb_cpu_count();
    if (g_cpu_count == 0 || g_cpu_count > DTB_MAX_CPUS) {
        uart_puts("  smp: CPUs that are on in the device tree: ");
        uart_putdec((u64)g_cpu_count);
        uart_puts("\n");
        extinction("smp: the device tree has no CPU that is on, or more than we can take");
    }

    // Mark boot CPU online + alive unconditionally — boot ran the
    // full init via boot_main; both flags are conceptually true.
    g_cpu_online[0] = 1;
    g_cpu_alive[0]  = 1;
    g_cpu_online_count = 1;

    // #214: publish the mailbox lines to PoC and drop every cached copy
    // BEFORE the first CPU_ON. The [0]=1 store above dirtied the online
    // line in this CPU's cache; a later writeback would clobber a
    // secondary's MMU-off Device write to the same line, and a cached
    // copy would mask it from our diagnostic reads. From here on this
    // CPU only READS these lines, and only through mailbox_read.
    dc_civac(&g_cpu_online[0]);
    for (unsigned i = 0; i < DTB_MAX_CPUS; i++)
        dc_civac(&g_cpu_stage[i * SMP_MAILBOX_BYTES]);
    dsb_sy();

    // All of them first: a CPU that is let go cannot be called back.
    struct dtb_cpu cpus[DTB_MAX_CPUS];
    u64 mpidr;
    __asm__ __volatile__("mrs %0, mpidr_el1" : "=r"(mpidr));
    bool fit = (mpidr & 0xff00ffffffull) == 0;
    if (!fit) uart_puts("  smp: this CPU is not the one with the number 0\n");
    for (unsigned i = 0; i < g_cpu_count; i++) {
        const char *const why = dtb_cpu(i, &cpus[i]) ? cpu_unfit(i, &cpus[i]) : "it is not in the device tree";
        if (!why) continue;
        fit = false;
        uart_puts("  smp: cpu ");
        uart_putdec((u64)i);
        uart_puts(" cannot be started: ");
        uart_puts(why);
        uart_puts("\n");
    }
    if (!fit) extinction("smp: the device tree's CPUs cannot all be started (see the lines above)");

    unsigned brought_up = 0;
    for (unsigned i = 1; i < g_cpu_count; i++) {
        const bool spins = cpus[i].start == DTB_CPU_SPIN;
        int rc = 0;
        if (spins) spin_cpu_on(&cpus[i], entry_pa(secondary_spin_entry));
        else rc = psci_cpu_on(cpus[i].mpidr, entry_pa(secondary_entry), /*context_id=*/(u64)i);

        if (rc == 0 || rc == -4 /*ALREADY_ON*/) {
            // Wait for the secondary to reach per_cpu_main (alive)
            // — the stricter "fully initialized at high VA" signal.
            // The earlier g_cpu_online flag (set in trampoline) means
            // "trampoline ran"; we want both, but watching alive
            // catches PAC/MMU/VBAR failures that would leave the
            // secondary stuck mid-init.
            if (wait_for_flag(&g_cpu_alive[i], SMP_BRINGUP_TIMEOUT_MS)) {
                brought_up++;
                g_cpu_online_count++;
                // Its byte went past the caches, and one of them may hold the line from before.
                // It has made its last store there, so whoever reads the byte after this sees it.
                if (!mailbox_read(&g_cpu_online[i]))
                    extinction("smp: a CPU runs whose first sign is not in memory");
            } else {
                // #214: read both mailbox bytes through the CIVAC
                // protocol (the secondary wrote them non-coherently) and
                // name the exact stage the secondary died at.
                u8 online = mailbox_read(&g_cpu_online[i]);
                u8 stage  = mailbox_read(&g_cpu_stage[i * SMP_MAILBOX_BYTES]);
                uart_puts("  smp: cpu ");
                uart_putdec((u64)i);
                if (online) {
                    uart_puts(" trampoline reached but per_cpu_main timed out");
                } else {
                    uart_puts(spins ? " did not leave its spin table" : " PSCI ok but trampoline never ran");
                }
                uart_puts(" (stage ");
                uart_putdec((u64)stage);
                uart_puts(": 0=none 1=entry 2=pac 3=mmu 4=highva 5=cmain 6=sched 7=gic)\n");
            }
        } else {
            uart_puts("  smp: cpu ");
            uart_putdec((u64)i);
            uart_puts(" PSCI_CPU_ON failed (");
            uart_puts(psci_status_str(rc));
            uart_puts(")\n");
        }
    }

    // #214: a partially-SMP boot is a lie waiting to be verified around
    // — on every v1.0 target (QEMU virt TCG/HVF/KVM) a secondary that
    // PSCI can address MUST come up, so anything less is a kernel bug.
    // Fail LOUD after the per-CPU diagnostics above, never degraded.
    if (brought_up != g_cpu_count - 1)
        extinction("smp: secondary bring-up incomplete -- refusing degraded boot (#214; see per-cpu stage lines above)");

    return brought_up;
}

unsigned smp_cpu_count(void) {
    return g_cpu_count;
}

unsigned smp_cpu_online_count(void) {
    return g_cpu_online_count;
}

// ---------------------------------------------------------------------------
// per_cpu_main (P2-Cb).
//
// Reached at the kernel's high VA from the secondary_entry asm
// trampoline (start.S) AFTER:
//   - per-CPU boot stack assigned (via SP).
//   - PAC keys loaded (pac_apply_this_cpu).
//   - MMU enabled with primary's tables (mmu_program_this_cpu).
//   - Long-branch via kaslr_high_va_addr to this function.
//
// Sets up the remaining per-CPU state:
//   1. VBAR_EL1 — verified, not set: secondary_entry installed the vector
//      table (shared with the primary) before the long branch here.
//   2. TPIDR_EL1 — per-CPU current_thread pointer. NULL at P2-Cb (no
//      per-CPU run tree yet); P2-Cd or later assigns each CPU's idle
//      thread.
//   3. Flips g_cpu_alive[idx] — the "fully initialized" signal that
//      smp_init's wait loop watches for.
//
// Then enters an idle WFI loop indefinitely. With IRQs masked (PSCI
// default), nothing wakes the CPU — at P2-Cd when GIC SGIs land, the
// boot CPU can send IPI_RESCHED to wake a secondary into useful work.
// ---------------------------------------------------------------------------

__attribute__((noreturn))
void per_cpu_main(int cpu_idx) {
    if (cpu_idx <= 0 || cpu_idx >= (int)DTB_MAX_CPUS) {
        extinction("per_cpu_main: invalid cpu_idx");
    }
    if (read_sctlr() != g_boot_sctlr)
        extinction("smp: this CPU's SCTLR_EL1 is not the boot CPU's");

    // RW-2 2A-F4: the PSCI context_id (`cpu_idx` -- used for this CPU's stack
    // slot, sched_init, and the per-CPU idle) and smp_cpu_idx_self()
    // (MPIDR&0xff -- used by EVERY runtime per-CPU access: this_cpu_sched,
    // sched_tick, preempt_check_irq, asid_resolve) MUST name the same slot. On
    // a sparse / cluster-MPIDR board (Aff1=cluster, Aff0 restarting at 0 per
    // cluster) they DIVERGE: this CPU initializes slot `cpu_idx` yet resolves
    // every runtime access to a DIFFERENT slot -- silently ALIASING another
    // CPU's live CpuSched, whose single-slot on_cpu handoff is then written by
    // two CPUs (the #860-class half-saved-ctx corruption). A bound check cannot
    // detect aliasing. This equality check makes the dense-Aff0 assumption
    // (I-15; the tracked DTB MPIDR->dense-logical-index map) FAIL LOUD on the
    // first non-dense board instead of corrupting silently. QEMU virt / RPi are
    // dense-Aff0 -> dormant on every v1.0 target.
    if ((unsigned)cpu_idx != smp_cpu_idx_self()) {
        extinction("per_cpu_main: PSCI context_id != MPIDR-derived cpu index "
                   "(sparse/cluster MPIDR topology unsupported)");
    }

    // #214 stage trace (coherent from here — MMU is on). Plain stores:
    // the primary reads these only through its CIVAC diagnostic path.
    g_cpu_stage[(unsigned)cpu_idx * SMP_MAILBOX_BYTES] = SMP_STAGE_CMAIN;

    // P4-Ic5-FP: enable CPACR_EL1.FPEN = 0b11 on this secondary CPU
    // before any context switch. Boot CPU did this in boot_main; each
    // secondary does it independently here because CPACR_EL1 is
    // banked per-CPU on AArch64.
    fp_enable_this_cpu();

    // P4-Ic-latency: enable EL0 reads of CNTPCT_EL0 via CNTKCTL_EL1
    // on this secondary. Boot CPU does it in boot_main. Per-CPU
    // register (banked) → must be set independently on each CPU.
    timer_enable_el0_counter_access();

    // Go IDE Stage 8a-2: per-PE debug bring-up on this secondary (boot CPU does
    // it in boot_main). Clears the banked OS Lock so a guest-programmed EL0
    // hardware breakpoint can deliver if the debugged thread runs here.
    hwdebug_init_cpu();

    // V-4c-2b (VIVARIUM section 6.17): record THIS secondary's hardware identity
    // (MIDR_EL1 + the CTR_EL0 line size) into its own slot. Must run on the CPU
    // it describes -- both registers are banked -- and before this CPU can run
    // any EL0 code, which the idle-loop entry below guarantees.
    hw_cpu_ident_detect((unsigned)cpu_idx);

    // secondary_entry installed VBAR_EL1 before the long branch here (#214).
    exception_vectors_verify();

    // P2-Cd: allocate this CPU's idle thread + park in TPIDR_EL1.
    // The idle thread doesn't own a kstack — it runs on the per-CPU
    // boot stack already current via SP_EL0 (set in secondary_entry).
    // We must set TPIDR_EL1 BEFORE sched_init since sched_init reads
    // current_thread() to record the per-CPU idle pointer.
    struct Thread *idle = thread_init_per_cpu_idle((unsigned)cpu_idx);
    if (!idle) extinction("per_cpu_main: thread_init_per_cpu_idle returned NULL");
    set_current_thread(idle);
    __asm__ __volatile__("msr tpidr_el0, xzr" ::: "memory");

    // Initialize THIS CPU's per-CPU sched state.
    sched_init((unsigned)cpu_idx);

    g_cpu_stage[(unsigned)cpu_idx * SMP_MAILBOX_BYTES] = SMP_STAGE_SCHED;

    // P2-Cdc: per-CPU GIC bring-up + IPI handler attachment + IRQ
    // unmask. Done BEFORE g_cpu_alive flip + the idle loop so:
    //   1. The boot CPU's smp_init wait still observes alive flip as
    //      the "fully ready" signal — by the time alive is true, this
    //      CPU is also IPI-ready.
    //   2. The first WFI in the idle loop has IRQs unmasked, so an
    //      incoming IPI_RESCHED actually wakes it.
    smp_cpu_ipi_init((unsigned)cpu_idx);
    exception_bus_error_look("another CPU's part of the GIC");

    g_cpu_stage[(unsigned)cpu_idx * SMP_MAILBOX_BYTES] = SMP_STAGE_GIC;

    // Publish the "fully alive" flag. smp_init's wait loop watches
    // this. With MMU on, the store goes through cacheable memory;
    // dsb sy ensures global visibility. Order: flag flip after
    // sched_init + IPI bring-up so a downstream observer can rely on
    // the per-CPU sched being functional + IPI-receivable whenever
    // g_cpu_alive[idx] is true.
    __atomic_store_n(&g_cpu_alive[cpu_idx], 1, __ATOMIC_RELEASE);
    __asm__ __volatile__("dsb sy" ::: "memory");

    // Per-CPU idle loop. With IRQs now unmasked + the per-CPU GIC
    // brought up, an IPI_RESCHED from any other CPU will wake this
    // CPU's WFI. sched() yields to anything placed on this CPU's run
    // tree (P2-Ce work-stealing introduces cross-CPU placement); if
    // empty, sched() returns and we WFI again until the next event.
    //
    // P3-G: idle_in_wfi flag flips TRUE before WFI, FALSE after. Peer
    // CPUs read it to identify wake targets in sched_notify_idle_peer.
    // Without this, ready/wakeup placing work elsewhere wouldn't wake
    // this CPU — it'd starve in WFI indefinitely (no per-CPU timer
    // at v1.0). Closes R5-H F78. Maps to scheduler.tla `EnterWFI`.
    //
    // R7 F128 close: IRQ-masked window around (sched, flag-set, wfi).
    //
    // Race the masking closes:
    //   B (this CPU): sched() returns empty. Pre-fix, B would set the
    //     flag AFTER sched returned, leaving a window where B looks
    //     "running" to peer notifiers but is actually about to wfi.
    //   A (peer): ready(t) places work on A's tree, calls notify_idle_peer
    //     which reads B's flag — sees FALSE (window). Skips B.
    //   B: sets flag TRUE, wfi. No pending IPI; B sleeps with work
    //     available somewhere else; runnable thread starves until next
    //     unrelated wake event.
    //
    // The fix: mask IRQs, set flag TRUE, sched (may pick + run work or
    // return empty), wfi, on wake clear flag, unmask. While IRQs are
    // masked, an incoming IPI sets the GIC pend bit but does NOT
    // deliver until unmask. WFI architecturally still exits on a pending
    // IRQ even with PSTATE.I=1 (ARM ARM C5.3.2). So if A's notifier
    // sends an IPI any time after B sets flag=TRUE, B's wfi sees the
    // pending IRQ and exits; B clears flag, unmasks, IPI handler runs, and
    // preempt_check_irq dispatches the work if the placer set B's
    // need_resched (else the loop iterates and sched picks it up).
    //
    // sched() internally takes its own spin_lock_irqsave/restore — so
    // calling sched with IRQs already masked is sound (sched saves
    // MASKED, restores MASKED).
    // #810: this secondary arms its OWN per-CPU timer the first time it
    // observes the production-preemption flag (set by smp_enable_secondary_-
    // preemption at boot_main's transition, after the UP-like in-kernel test
    // suite): here, or in the IPI handler if an IPI comes first
    // (smp_secondary_arm_tick_once). Deferred past the bringup above so a
    // secondary stays quiescent (no self-wake) during the deterministic test
    // phase, while production gets the preemptive tick on every CPU
    // (I-8/I-17). The timer + PPI registers are per-CPU banked, so each
    // secondary must arm its own (gic_enable_irq enables INTID 27 on THIS
    // CPU's redistributor).
    for (;;) {
        bool timer_armed = smp_secondary_arm_tick_once();
        // Tickless idle (NO_HZ_IDLE; TI-2): once this secondary's timer PPI is
        // enabled (timer_armed), sched_idle_park arms a one-shot to the nearest
        // deadline-or-backstop instead of holding the 1 kHz periodic tick. Until
        // then it passes false -> the byte-identical pre-preempt behavior (just
        // WFI on IPI, quiescent during the deterministic test phase). The shared
        // body lives in sched.c::sched_idle_park.
        sched_idle_park(timer_armed);
    }
}

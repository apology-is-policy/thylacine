// Thylacine kernel main entry — boot_main().
//
// Called from arch/arm64/start.S after BSS clear and stack setup. Parses
// the DTB QEMU loaded for us, updates the UART base from DTB, prints the
// boot banner per TOOLING.md §10 (load-bearing kernel ABI for the agentic
// tooling), then halts.
//
// At P1-B: DTB is parsed; mem field shows discovered RAM size; UART base
// confirmed via DTB. Remaining fields (kaslr offset, full hardening, SMP
// CPU count) are filled in at P1-C / P1-F / P1-H respectively.
//
// The `Thylacine boot OK` line is the agent's boot-success signal per
// TOOLING.md §10. Do not change without a coordinated update to
// `tools/run-vm.sh`, `tools/agent-protocol.md`, `CLAUDE.md`, and
// `TOOLING.md`.

#include "uart.h"
#include "../arch/arm64/alternatives.h"  // apply_alternatives (W1.5 LSE patcher)
#include "../arch/arm64/hwdebug.h"        // 8a-2: hwdebug_init_cpu (OS-Lock unlock)
#include "../arch/arm64/asid.h"
#include "../arch/arm64/exception.h"
#include "../arch/arm64/gic.h"
#include "../arch/arm64/hwfeat.h"
#include "../arch/arm64/kaslr.h"
#include "../arch/arm64/early.h"
#include "../arch/arm64/fwscreen.h"
#include "../arch/arm64/mmu.h"          // mmu_retire_ttbr0_identity (P3-Bda)
#include "../arch/arm64/bcm2835_pm.h"
#include "../arch/arm64/rng200.h"
#include "../arch/arm64/timer.h"
#include "../arch/arm64/rtc.h"          // rtc_read_epoch_seconds (LS-K wall clock)
#include "../mm/magazines.h"
#include "../mm/phys.h"
#include "../mm/slub.h"
#ifdef KERNEL_TESTS
#include "test/test.h"
#endif

#include <thylacine/pci_irq.h>
#include <thylacine/canary.h>
#include <thylacine/context.h>          // fp_enable_this_cpu (P4-Ic5-FP)

#include <stdint.h>
#include <thylacine/dtb.h>
#include <thylacine/memaccount.h>
#include <thylacine/retain.h>
#include <thylacine/voucher.h>
#include <thylacine/extinction.h>
#include <thylacine/handle.h>
#include <thylacine/irqfwd.h>           // irqfwd_init (P4-Ib R9 F142)
#include <thylacine/joey.h>     // joey_run (P3-F)
#include <thylacine/mmio_handle.h>      // kobj_mmio_init (P4-Ib)
#include <thylacine/mycelium.h>
#include <thylacine/pci_handle.h>       // kobj_pci_init (pci-1b)
#include <thylacine/dma_handle.h>       // kobj_dma_init (P4-Ic5b1b)
#include <thylacine/page.h>
#include <thylacine/territory.h>
#include <thylacine/power.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/thread.h>
#include <thylacine/vma.h>      // vma_init (P3-Da)
#include <thylacine/burrow.h>
#include <thylacine/image.h>    // image_cache_init (REVENANT R-3)
#include <thylacine/larder.h>   // larder_reclaim_init
#include <thylacine/vdso.h>     // vdso_init (the clock vDSO page, #343)
#include <thylacine/weft.h>
#include <thylacine/loom.h>     // loom_retire_init / loom_retirer_main
#include <thylacine/clockwatch.h>
#include <thylacine/cons.h>     // console_mgr_main (A-4c-1)
#include <thylacine/dev.h>
#include <thylacine/9p_attach.h>  // p9_closer_start (FID-LIFECYCLE section 9)
#include <thylacine/dev9p.h>
#include <thylacine/hypha.h>
#include <thylacine/waterhole.h>
#include <thylacine/pipe.h>
#include <thylacine/random.h>  // random_seed_from_devices (Lazarus W3b), kern_random_seeded
#include <thylacine/types.h>
#include <thylacine/virtio.h>
#include <thylacine/virtio_pci.h>

#include "../arch/arm64/psci.h"
#include "../arch/arm64/sections.h"
#include <thylacine/fault_test.h>

// #806 boot-stack high-water probe. Paint the unused boot stack at boot_main
// entry, scan the deepest sentinel-overwrite after the suite -> measure the
// true stack depth. Discriminates a genuine depth overflow (high-water near
// 16 KiB) from a wild-SP fault landing in the guard (shallow high-water).
#define BOOT_STACK_SENTINEL 0xB007B007B007B007ULL

static void boot_stack_paint(void) {
    u64 sp;
    __asm__ __volatile__("mov %0, sp" : "=r"(sp));
    // Paint only BELOW the live SP (with slack for this frame); the live
    // frames above are untouched. The deep test chain runs below here, so
    // the high-water it leaves is captured.
    u64 *lo = (u64 *)(uintptr_t)_boot_stack_bottom;
    u64 *hi = (u64 *)(uintptr_t)(sp - 512);
    for (u64 *p = lo; p < hi; p++) *p = BOOT_STACK_SENTINEL;
}

#ifdef KERNEL_TESTS
// #806 boot-stack high-water probe: only the gated test suite drives the deep
// stack usage this reports, so it is part of the test scaffolding (#61). The
// painter above stays unconditional (cheap; harmless in the production shape).
static void boot_stack_report(void) {
    u64 lo  = (u64)(uintptr_t)_boot_stack_bottom;
    u64 top = (u64)(uintptr_t)_boot_stack_top;
    u64 deepest = top;  // nothing touched
    for (u64 *p = (u64 *)(uintptr_t)lo; p < (u64 *)(uintptr_t)top; p++) {
        if (*p != BOOT_STACK_SENTINEL) { deepest = (u64)(uintptr_t)p; break; }
    }
    u64 used = top - deepest;
    u64 total = top - lo;
    uart_puts("  boot-stack high-water: ");
    uart_putdec(used);
    uart_puts(" / ");
    uart_putdec(total);
    uart_puts(" B used, margin ");
    uart_putdec(total - used);
    uart_puts(" B to guard; deepest SP ");
    uart_puthex64(deepest);
    uart_puts("\n");
}
#endif /* KERNEL_TESTS */

void boot_main(void);

// A-5a: the "Thylacine boot OK" banner (TOOLING.md section 10 ABI) is printed
// HERE, exactly once, on the first call -- not after joey exits. The session
// shape is "joey persists as init" (IDENTITY-DESIGN.md section 9.9): joey runs
// its boot-test asserts, then calls SYS_BOOT_COMPLETE -> this function, then
// getty-loops /sbin/login (never exiting). joey can no longer ride the
// post-reap print, so the kernel emits the banner on init's explicit signal.
// ONE-SHOT via an atomic exchange (a 2nd SYS_BOOT_COMPLETE is a no-op); the
// SYS_BOOT_COMPLETE handler additionally gates on the caller being
// console-attached so no spawned child can emit a premature banner (-> a false
// test PASS). Returns true iff this call printed the banner.
// File-scope so boot_is_complete() can read it (8a-2c F2: the hwverify verb is a
// boot-only diagnostic -- vestigial once the 8a-2b per-Proc HW install is the real
// mechanism -- so devproc.c refuses it post-boot; that keeps an unprivileged Proc
// from arming the global verify slot and swallowing another Proc's real breakpoint).
static bool g_boot_complete_done;   // BSS false

// boot_is_complete: true once SYS_BOOT_COMPLETE has fired (the boot->session
// boundary; the "Thylacine boot OK" banner). Boot-window-only gates read this.
bool boot_is_complete(void) {
    return __atomic_load_n(&g_boot_complete_done, __ATOMIC_ACQUIRE);
}

bool boot_mark_complete(void) {
    if (__atomic_exchange_n(&g_boot_complete_done, true, __ATOMIC_SEQ_CST))
        return false;
    // #152: hold the console WRITER ROLE across every line below, so a peer's
    // cons_output_write on another CPU cannot come between these lines. When they
    // were uart_puts without it the smp8 gate caught the ABI line shredded --
    //
    //     Thylacine tboapot esOKtr
    //     yd: scanout pending-direct 0 (1280x800)
    //
    // -- which is "Thylacine boot OK" woven through tapestryd's scanout line.
    // The harness greps the exact string, misses it, and reports a HEALTHY boot
    // (login reached, both users authed, 0 EXTINCTION) as a 300s timeout.
    //
    // The flush that stood here before (the #75-audit F3 fix) is now INSIDE
    // begin(), and that move is the fix: flushing alone drains what is already
    // queued, but a peer starting a write immediately after the flush refills
    // the ring mid-banner. Taking the role first makes the peer park instead.
    //
    // We run in process context (the SYS_BOOT_COMPLETE syscall from joey), so
    // parking for the role is legal here.
    bool held = cons_kernel_writer_begin();
    // TI-4b boot-duration gate: timer_now_ns() is CLOCK_MONOTONIC (ns since the
    // CNTVCT reset == since boot), so at this one-shot SYS_BOOT_COMPLETE point it
    // IS the boot duration. A greppable in-guest number (tools/ci-smp-gate.sh
    // thresholds it) -- the throughput sentinel TI-3 lacked. On HVF CNTVCT tracks
    // wall-clock, so boot-ms ~= the wall-clock seconds the #299 / TI-4 regression
    // was measured in; on TCG it is the virtual-clock elapsed, comparable
    // run-to-run. Printed BEFORE the banner so the "Thylacine boot OK" tooling
    // ABI line (TOOLING.md section 10) stays a clean standalone line.
    // Each line is one push into the ring. The role keeps programs' writes out, but
    // not what is pushed without it: an echo, or a diagnostic line on another CPU.
    u8 bytes[CONS_DIAG_LINE_MAX];
    struct cons_diag_line l;
    cons_diag_line_init(&l, bytes, sizeof bytes);
    cons_diag_line_puts(&l, "boot-ms: ");
    cons_diag_line_putdec(&l, timer_now_ns() / 1000000ull);
    cons_diag_line_puts(&l, "\n");
    cons_diag_line_say(&l);
    // TI-4d work-conservation summary for the boot itself: how much idle time
    // was spent parked WHILE work was queued elsewhere (a steal/handoff gap).
    // This is THE diagnostic for the tickless boot regression -- a large
    // starved_ms / max_ms means queued-but-unstolen work (rebalance is the
    // lever); ~0 means the boot is genuinely sequential (the cost is per-park
    // overhead, not work-conservation). The /ctl/sched `wc:` line carries the
    // live counters; this is the boot-window snapshot the ci-gate can grep.
    struct sched_wc_stats wc;
    sched_wc_stats(&wc);
    cons_diag_line_puts(&l, "boot-wc: parks=");
    cons_diag_line_putdec(&l, wc.park_events);
    cons_diag_line_puts(&l, " idle_ms=");
    cons_diag_line_putdec(&l, wc.idle_ns / 1000000ull);
    cons_diag_line_puts(&l, " starved=");
    cons_diag_line_putdec(&l, wc.starved_events);
    cons_diag_line_puts(&l, " starved_ms=");
    cons_diag_line_putdec(&l, wc.starved_ns / 1000000ull);
    cons_diag_line_puts(&l, " max_ms=");
    cons_diag_line_putdec(&l, wc.max_starved_ns / 1000000ull);
    // The tickless subset is the regression signal -- starved parks here can run
    // to the backstop (the periodic remainder ends at the next <=1ms tick).
    cons_diag_line_puts(&l, " | tickless: parks=");
    cons_diag_line_putdec(&l, wc.tickless_parks);
    cons_diag_line_puts(&l, " starved=");
    cons_diag_line_putdec(&l, wc.tickless_starved_events);
    cons_diag_line_puts(&l, " starved_ms=");
    cons_diag_line_putdec(&l, wc.tickless_starved_ns / 1000000ull);
    cons_diag_line_puts(&l, " max_ms=");
    cons_diag_line_putdec(&l, wc.tickless_max_starved_ns / 1000000ull);
    cons_diag_line_puts(&l, " wake-ipi=");
    cons_diag_line_putdec(&l, wc.tickless_ipi_wakes);
    cons_diag_line_puts(&l, " wake-oneshot=");
    cons_diag_line_putdec(&l, wc.tickless_oneshot_wakes);
    cons_diag_line_puts(&l, "\n");
    cons_diag_line_say(&l);
    // ARCH 8.12 audit F8: the kernel-stack bound that sized this chunk is
    // STATIC and has 797 unfollowed indirect edges under it, so it is a LOWER
    // bound. The runtime watermark is the other side of that question, and an
    // instrument only reachable by hand rots (#245) -- so report it on EVERY
    // boot, where the whole boot (exec, 9P, the phenotype probes) has already
    // driven the deep paths. Printed from the kernel rather than read through
    // /ctl/kstack because that leaf is CAP_HOSTOWNER-gated, and a witness that
    // needs an elevation is a witness nothing routine will take.
    //
    // peak = the deepest any live thread's stack has EVER been; usable = the
    // per-thread budget the guard sits below. The two disagreeing with ARCH
    // 8.12's static table is itself the signal -- neither is authoritative
    // alone, and a runtime peak ABOVE the static bound means the bound missed
    // an edge.
    {
        int   kpid = 0, ktid = 0;
        u32   kpeak = proc_kstack_peak_system(&kpid, &ktid);
        cons_diag_line_puts(&l, "boot-kstack: peak=");
        cons_diag_line_putdec(&l, kpeak);
        cons_diag_line_puts(&l, " usable=");
        cons_diag_line_putdec(&l, (u64)THREAD_KSTACK_SIZE);
        cons_diag_line_puts(&l, " pid=");
        cons_diag_line_putdec(&l, (u64)kpid);
        cons_diag_line_puts(&l, " tid=");
        cons_diag_line_putdec(&l, (u64)ktid);
        cons_diag_line_puts(&l, "\n");
        cons_diag_line_say(&l);
    }
    cons_diag_line_puts(&l, "Thylacine boot OK\n");
    cons_diag_line_say(&l);
    if (held) cons_kernel_writer_end();
    power_machine_up();
    return true;
}

// Since the kernel's first instructions, by the counter that start.S read there.
static u64 counts_since_start(void) {
    u64 now;
    __asm__ __volatile__("mrs %0, cntpct_el0" : "=r"(now));
    return now - _boot_start_cntpct;
}

static void put_ms(u64 counts) {
    const u64 tenths = counts * 10000u / timer_freq_hz();
    uart_putdec(tenths / 10u);
    uart_puts(".");
    uart_putdec(tenths % 10u);
}

// The banner's word on memory: all there is, from the first bank on, and with more than
// one each by itself.
static void print_banks(void) {
    const struct ram_list *banks = &phys_map()->banks;
    u64 bytes = 0;
    for (u32 i = 0; i < banks->n; i++) bytes += banks->r[i].end - banks->r[i].start;
    uart_puts("  mem:  ");
    uart_putdec(bytes / (1024UL * 1024UL));
    uart_puts(" MiB at ");
    uart_puthex64(banks->r[0].start);
    uart_puts("\n");
    for (u32 i = 0; i < banks->n && banks->n > 1; i++) {
        uart_puts("  bank: ");
        uart_puthex64(banks->r[i].start);
        uart_puts(" to ");
        uart_puthex64(banks->r[i].end);
        uart_puts("\n");
    }
    const u64 used = ram_pages(phys_map()) * PAGE_SIZE;
    if (used < bytes) {
        uart_puts("  mem:  only the lowest ");
        uart_putdec(used / (1024UL * 1024UL));
        uart_puts(" MiB are used\n");
    }
}

// Whether devices have a part of the memory to themselves (ramtree.h).
static void print_devices_memory(void) {
    const struct ram_range at = phys_map()->devices;
    switch (phys_devices()) {
    case RAM_DEVICES_ANYWHERE:
        return;
    case RAM_DEVICES_PLACED:
        uart_puts("  ram:  ");
        uart_putdec((at.end - at.start) / (1024UL * 1024UL));
        uart_puts(" MiB at ");
        uart_puthex64(at.start);
        uart_puts(" are for the buffers of devices\n");
        return;
    case RAM_DEVICES_NO_ROOM:
        uart_puts("  ram:  no room for the buffers of devices where all of them reach: no driver gets one\n");
        return;
    case RAM_DEVICES_CONTRADICTS:
        uart_puts("  ram:  the device tree contradicts itself about what devices reach: no driver gets a buffer\n");
        return;
    }
}

// The console's interrupt, by the device tree: its number, or 0 without one that we can take.
// Nobody else can claim the line after that.
static u32 console_line_reserve(bool *level) {
    u32 intid;
    return early_console_spi(&intid, level) && irqfwd_reserve(intid) ? intid : 0;
}

static u32 console_line_init(u32 intid, bool level) {
    if (level) gic_set_spi_level_triggered(intid);
    else       gic_set_spi_edge_triggered(intid);
    const u32 early = uart_rx_init();
    if (!gic_attach(intid, uart_irq_handler, NULL) || !gic_enable_irq(intid))
        extinction("boot_main: no interrupt for the console");
    return early;
}

void boot_main(void) {
#ifdef THYLACINE_FAULT_TEST_vbar_boot_main
    // A W^X fault before the banner and before exception_vectors_verify: only
    // the vectors start.S installed can turn it into an EXTINCTION line.
    {
        volatile char *text = _kernel_start;
        __asm__ __volatile__("" : "+r"(text));
        *text = (char)0xCC;
    }
#endif
    // #806 probe: paint the unused boot stack first thing, before any deep
    // call uses it. boot_stack_report() (post-suite) reads the high-water.
    boot_stack_paint();

    // P4-Ic5-FP: enable CPACR_EL1.FPEN = 0b11 on the boot CPU before
    // any context switch (and any STP/LDP Q-reg the kernel emits in
    // cpu_switch_context). Secondaries call this from per_cpu_main.
    // Idempotent and < 10 cycles; safe to call first thing.
    fp_enable_this_cpu();

    // P4-Ic-latency: enable EL0 reads of CNTPCT_EL0 via CNTKCTL_EL1.
    // Required for the IRQ-to-userspace latency benchmark + future
    // vDSO clock_gettime. Per-CPU; secondaries set it in per_cpu_main.
    timer_enable_el0_counter_access();

    // The device tree is read, the memory is known and the console is found by now
    // (arch/arm64/early.c), or this is not reached.

    // Banner. Format is kernel ABI per TOOLING.md §10; do not change.
    uart_puts("Thylacine v" THYLACINE_VERSION_STRING "-dev booting...\n");
    const u64 banner = counts_since_start();

    uart_puts("  arch: arm64\n");

    uart_puts("  el-entry: ");
    if (_entered_at_el2) {
        uart_puts("EL2 -> EL1 (dropped)\n");
    } else {
        uart_puts("EL1 (direct)\n");
    }

    {
        // CPU count printed pre-bringup; smp_init() (later in boot) brings
        // up the secondaries and reports the online count in the smp: line.
        u32 dtb_cpus = dtb_cpu_count();
        uart_puts("  cpus: ");
        uart_putdec(dtb_cpus ? (u64)dtb_cpus : (u64)1);
        uart_puts(" (DTB-reported; secondaries bring up at smp_init)\n");
    }

    print_banks();

    uart_puts("  dtb:  ");
    uart_puthex64(_saved_dtb_ptr);
    uart_puts(" (parsed)\n");

    if (uart_present()) {
        uart_puts("  uart: ");
        uart_puthex64((u64)uart_get_base());
        uart_puts(" (DTB-driven)\n");
        const struct uart_found *const found = uart_found();
        uart_puts("  uart: as firmware left it: ");
        uart_puts(found->kind == UART_AUX ? "AUX UART" : "PL011");
        uart_puts(" control ");
        uart_puthex64(found->control);
        uart_puts(", line ");
        uart_puthex64(found->line);
        uart_puts(", divisor ");
        uart_putdec(found->divisor);
        if (found->kind == UART_PL011) {
            uart_puts(" and ");
            uart_putdec(found->parts);
            uart_puts("/64");
        }
        uart_puts("\n");
    } else {
        uart_puts("  uart: none: ");
        uart_puts(console_state_str(early_console()));
        uart_puts("; what is printed stays in memory\n");
    }
    early_print_times();

    // P1-H + Lazarus W1: detect hardware hardening features. The
    // unconditional set (MMU, W^X, KASLR, vectors, IRQ, canaries,
    // extinction) holds on every target. PAC + BTI are runtime-conditional
    // (HINT-space markers, active only where start.S enabled them); LSE is
    // the LL/SC floor, patched to single-instruction LSE at boot by W1.5
    // where FEAT_LSE is present. The `features:` line below reports what the
    // running CPU actually implements. Set up `g_hw_features` early.
    hw_features_detect();

    // V-4c-2b (VIVARIUM section 6.17): record THIS CPU's identity (MIDR_EL1 +
    // the CTR_EL0 line size). Each secondary records its own in per_cpu_main --
    // both registers are per-CPU by architecture and genuinely differ on a
    // heterogeneous board, which is why /proc/cpuinfo has a per-processor block.
    hw_cpu_ident_detect(0);

    // Go IDE Stage 8a-2: per-PE debug bring-up on the boot CPU (secondaries do
    // it in per_cpu_main). Clears the OS Lock (LOCKED at reset — it suppresses
    // debug exceptions) so a guest-programmed EL0 hardware breakpoint can
    // deliver; hw_features_detect already enumerated DFR0's bp/wp counts.
    hwdebug_init_cpu();

    uart_puts("  hardening: MMU+W^X+extinction+KASLR+vectors+IRQ+canaries (unconditional); PAC/BTI/LSE conditional (P1-H; Lazarus W1)\n");

    // Per-feature live-status banner line. Reports what the CPU
    // *implements* (different from the static "we compiled with X"
    // line above). On QEMU virt with -cpu max we expect: PAC,BTI,LSE
    // (MTE is host-emulator-controlled; not always live).
    {
        char buf[64];
        unsigned n = hw_features_describe(buf, sizeof(buf));
        (void)n;
        uart_puts("  features: ");
        uart_puts(buf);
        uart_puts(" (CPU-implemented)\n");
    }

    // Print a 16-bit XOR-fold of the cookie as a presence indicator that
    // varies across boots without leaking the cookie itself. A serial-
    // console attacker who reads the full cookie can forge any canary
    // check (P1-H audit F14); the fold is one-way and non-recoverable
    // — sufficient diagnostic that the cookie was randomized, but
    // insufficient to defeat the protection.
    {
        u64 c = canary_get_cookie();
        u64 fold = (c ^ (c >> 32));
        fold = (fold ^ (fold >> 16)) & 0xFFFFu;
        uart_puts("  canary: initialized (fold ");
        uart_puthex64(fold);
        uart_puts(")\n");
    }


    uart_puts("  kernel base: ");
    uart_puthex64(kaslr_kernel_high_base());
    uart_puts(" (KASLR offset ");
    uart_puthex64(kaslr_get_offset());
    uart_puts(", seed: ");
    uart_puts(kaslr_seed_source_str(kaslr_get_seed_source()));
    uart_puts(")\n");

    // A monitor for what is printed, when the card asks for one. Until its thread is there the
    // text is painted here, before each step that a new board may not come back from.
    fwscreen_init();

    // Phase 2: bring up the physical allocator. Reads RAM range from
    // DTB, reserves [low firmware, kernel image, struct page array,
    // DTB blob], pushes the rest onto the buddy.
    if (!phys_init()) {
        extinction("phys_init failed");
    }
    u64 total_pages    = phys_total_pages();
    u64 free_pages_now = phys_free_pages();
    u64 reserved       = phys_reserved_pages();

    uart_puts("  ram: ");
    uart_putdec((total_pages * PAGE_SIZE) / (1024UL * 1024UL));
    uart_puts(" MiB total, ");
    uart_putdec((free_pages_now * PAGE_SIZE) / (1024UL * 1024UL));
    uart_puts(" MiB free, ");
    uart_putdec((reserved * PAGE_SIZE) / 1024UL);
    uart_puts(" KiB reserved (kernel + struct_page + DTB)\n");
    print_devices_memory();
    fwscreen_turn();

    // P3-Bda: relocate the DTB blob from its original PA (where QEMU
    // placed it; reachable only via TTBR0 identity) to a buddy-allocated
    // buffer in the kernel direct map. After this call, all DTB walks
    // go through the buffer's direct-map KVA. Done HERE because:
    //   - phys_init has just run; buddy is ready.
    //   - Subsequent code (gic_init at minimum) calls dtb_get_compat_reg,
    //     which must NOT touch the original PA after we retire TTBR0
    //     identity.
    if (!dtb_relocate_to_buffer()) {
        extinction("dtb_relocate_to_buffer failed (DTB > free buddy memory?)");
    }

    // Phase 3: SLUB on top of phys. Standard kmalloc-* caches plus
    // a meta cache for kmem_cache_create. Public API: kmalloc /
    // kfree / kmem_cache_*.
    slub_init();

    // Phase 4: the exception vector table (P1-F). start.S installed it before
    // the first C call (at its PA, then at its high VA before boot_main), so
    // every fault above already routed through arch/arm64/exception.c. The IRQ
    // slot is wired by P1-G below.
    exception_vectors_verify();

    fwscreen_turn();

    // Phase 5: bring up the GIC, ARM generic timer, and route the
    // timer IRQ (PPI 11 → INTID 27, the virtual timer) through. After this the kernel
    // receives SCHED_TICK_HZ ticks; tick observation below confirms the
    // interrupt path is live.
    //
    // gic_init autodetects v2-vs-v3 from DTB; v3 is QEMU virt's
    // default with run-vm.sh's gic-version=3. v2 detection extincts
    // cleanly with a deferred-to-future-chunk diagnostic.
    if (!gic_init()) {
        extinction("gic_init returned false (no extinction caught — bug?)");
    }
    exception_bus_error_look("the memory, the console and the GIC");
    fwscreen_turn();
    if (!timer_init(SCHED_TICK_HZ)) {
        extinction("timer_init failed (CNTFRQ_EL0 = 0 or hz out of range)");
    }
    // LS-K: read the PL031 RTC + anchor CLOCK_REALTIME to the monotonic
    // counter. Runs after timer_init (g_freq set, timer_now_ns live) and after
    // the MMU/vmalloc are up (gic_init mapped MMIO above), strictly before
    // smp_init, so no other CPU tells the time before it is set. Fails soft to a 0
    // epoch (no extinction) -> realtime reads 1970 + uptime if no RTC.
    timer_set_wallclock_anchor(rtc_read_epoch_seconds());
    if (!gic_attach(timer_intid(), timer_irq_handler, NULL)) {
        extinction("gic_attach(timer) failed");
    }
    if (!gic_enable_irq(timer_intid())) {
        extinction("gic_enable_irq(timer) failed");
    }
    // #868: make cpu0 a full IPI_RESCHED peer (attach the handler + enable SGI 0
    // on cpu0's redistributor) so a peer's sched_notify_idle_peer can wake cpu0's
    // idle immediately, not only via cpu0's <=1 ms timer. cpu0's GIC redist + CPU
    // interface are already up (gic_init above); attach while IRQs are still
    // masked, unmask below -- the same order as the timer + the secondaries'
    // smp_cpu_ipi_init.
    smp_boot_cpu_ipi_init();
    fwscreen_turn();
    // Unmask IRQs at PSTATE. The DAIF.I bit gates IRQ delivery;
    // clearing it via daifclr opens the gate. FIQ / SError stay
    // masked at v1.0.
    __asm__ __volatile__("msr daifclr, #2" ::: "memory");

    uart_puts("  gic:  v");
    uart_putdec((u64)gic_version());
    uart_puts(" dist PA=");
    uart_puthex64(gic_dist_pa());
    uart_puts(" KVA=");
    uart_puthex64(gic_dist_base());
    if (gic_version() == GIC_VERSION_V2) {
        // v2 has no redistributor; report the GICC CPU-interface frame.
        uart_puts(" cpuif PA=");
        uart_puthex64(gic_cpu_iface_pa());
        uart_puts(" KVA=");
        uart_puthex64(gic_cpu_iface_base());
    } else {
        uart_puts(" redist PA=");
        uart_puthex64(gic_redist_pa());
        uart_puts(" KVA=");
        uart_puthex64(gic_redist_base());
    }
    uart_puts("\n");

    uart_puts("  timer: ");
    uart_putdec(timer_get_freq() / 1000UL);
    uart_puts(" kHz freq, 1000 Hz tick (virtual timer, INTID ");
    uart_putdec((u64)timer_intid());
    uart_puts(")\n");
    fwscreen_turn();

    // Phase 6: process / thread bring-up (P2-A entry).
    //
    // territory_init creates the territory SLUB cache + kproc's empty Territory
    // (P2-Eb). Must run BEFORE proc_init so kproc has a territory to assign.
    //
    // proc_init creates kproc (PID 0) — the kernel's own process. It
    // owns the kernel address space, will own the kernel handle table
    // (Phase 2), and parents the kernel threads. thread_init creates
    // kthread (TID 0) and parks it in TPIDR_EL1 as the boot CPU's
    // current thread.
    //
    // After this point current_thread() is valid; cpu_switch_context
    // can save/load thread state; thread_create + thread_switch work.
    // The actual scheduler (EEVDF) lands at P2-B.
    // P2-Fd: burrow_init creates the BURROW SLUB cache. Order doesn't matter
    // wrt proc_init (no kproc-BURROW ownership at v1.0).
    // P3-Ba / RW-1 B-F1: asid_init initializes the rolling-ASID allocator
    // (generation + bitmap + per-CPU active/reserved/flush_pending; reads the
    // ASID width). No SLUB dependency (state lives in BSS). Runs after the MMU
    // is up (asid_hw_bits reads ID_AA64MMFR0_EL1) and before any context switch
    // calls asid_resolve.
    territory_init();
    burrow_init();
    // vDSO clock page: one kernel-owned BURROW_TYPE_ANON page, mapped RO into
    // every exec'd Proc so native userspace reads CLOCK_MONOTONIC/_REALTIME
    // without a SYS_CLOCK_GETTIME trap (docs/VDSO-DESIGN.md, #343). Runs AFTER
    // burrow_init (it burrow_create_anons the page), timer_init (freq known,
    // line 398), and the boot wall anchor (offset set, line 406) so the page
    // seeds correct values. Best-effort: on OOM the page is absent + readers
    // fall back to the syscall.
    vdso_init();
    image_cache_init();    // REVENANT R-3: the qid-keyed shared-text Image cache (BSS-backed; after burrow_init)
    larder_reclaim_init(); // after it: an idle image goes before a page somebody's session cached
    vma_init();
    asid_init();
    // P4-Ib: kobj_mmio_init sets up the MMIO claim-tracking table.
    // Independent of proc/thread/sched bring-up.
    kobj_mmio_init();
    // P4-Ic5b1b: kobj_dma_init sets up the DMA-handle subsystem.
    // No state to allocate (buddy is the claim layer); the call is
    // a one-time init guard + boot-banner diagnostic. Must run AFTER
    // phys_init (alloc_pages must be live by the time the first
    // kobj_dma_create fires).
    kobj_dma_init();
    account_init();
    retain_init();
    voucher_init();
    // B-1a': size the user pool: what is free here, less the TCB's reserve. As late as it
    // can be, since the first Proc is seeded with it (proc_init's kproc, then every
    // proc_alloc). Until then only an exempt charge lands.
    capacity_init();
    proc_init();
    thread_init();
    sched_init(0);                              // boot CPU's per-CPU sched state

    // P4-A: bring up the device subsystem. spoor_init allocates the
    // Spoor SLUB cache; dev_register(&devnone) seeds the bestiary; the
    // bestiary walk calls each ->init() once (no-op for devnone at v1.0;
    // P4-B's cons / null / zero / random will hook here). Order: after
    // sched_init so that any future driver-side dev->init that allocates
    // a Spoor + walks has a working scheduler context.
    fwscreen_turn();
    dev_init();

    // P5-attach-dev: register the dev9p proxy Dev. After dev_init so
    // dev_register's bestiary array is initialized. The 9P stack itself
    // (codec / session / transport / client) needs no init — each
    // p9_client is caller-allocated and initialized per-mount.
    dev9p_init();
    // net-6b-2b: the dev9p.poll readiness registry + lock + kthread rendez. Just
    // initializes state here; the poll-pump kthread is spawned later (after
    // sched + kproc are up, alongside console_mgr).
    dev9p_poll_init();

    // P5-pipe: register devpipe + allocate SLUB caches for the pipe
    // ring + endpoint structs. After dev9p_init for grouping with the
    // 9P-adjacent registrations; both are post-dev_init since they
    // need spoor_init to have run.
    pipe_init();
    mycelium_init();
    hypha_init();
    waterhole_init();

    // P4-F: VirtIO MMIO transport probe. Walks DTB for "virtio,mmio"
    // nodes; maps each MMIO range; reads transport identity. Order:
    // after dev_init since virtio_init prints to UART (cons must be
    // up) and after slub_init since virtqueue_create uses kmalloc.
    fwscreen_turn();
    virtio_init();
    fwscreen_turn();

    // Lazarus W3b: pull strong entropy from the kernel virtio-rng device,
    // or from the BCM2711's generator, now that the MMIO transport is
    // probed. Upgrades the CSPRNG from its boot-time DTB/cntpct seed
    // (devrandom_init, during dev_init) to real entropy. Best-effort: if
    // no RNG device is attached, the chacha
    // pool keeps the DTB seed and this prints "unavailable".
    {
        const struct random_pulls got = random_seed_from_devices();
        u64 rng_spin = 0;
        const char *rng_reason = kern_random_pull_diag(&rng_spin);
        if (rng200_present())
            uart_puts(got.rng200 ? "  random: BCM2711 generator reseed OK\n"
                                 : "  random: BCM2711 generator reseed FAILED: no good words from it in time\n");
        if (got.virtio) {
            uart_puts("  random: virtio-rng reseed OK (");
            uart_putdec((u64)got.virtio);
            uart_puts(" bytes mixed, polled ");
            uart_putdec(rng_spin);
            uart_puts(" iters)\n");
        } else if (!rng200_present()) {
            // #188: report WHICH site failed -- the historic "no RNG device"
            // text was misleading (the device is usually present; a transient
            // poll-timeout is the real mode). The chacha pool keeps the boot
            // DTB/cntpct seed; on a target with no RNDR this means readiness
            // (kern_random_seeded) stays false -- the fail-closed cascade.
            uart_puts("  random: virtio-rng reseed FAILED: ");
            uart_puts(rng_reason);
            uart_puts(" (polled ");
            uart_putdec(rng_spin);
            uart_puts(" iters; chacha keeps the boot seed)\n");
        }
    }

    exception_bus_error_look("the random number generator and the clock");
    fwscreen_turn();

    // Vote 18 (PORTABILITY.md section 6): no EL0 code runs on an unseeded pool.
    // This reseed is the last one before the suite's probes and init, and
    // g_rng_seeded never goes back to false, so every exec after this line
    // draws from a seeded pool.
    if (!kern_random_seeded())
        extinction("CSPRNG unseeded: no source gave the boot reseed entropy; "
                   "refusing to start userspace");

    // The reseed above was the last reader of the firmware's seeds. The slide and
    // the stack cookie follow from them (I-16) and /hw shows the tree to every
    // program, so they go before the first program runs.
    if (!dtb_wipe_seeds())
        extinction("the device tree's seeds could not be wiped; refusing to start userspace");

    // P4-Ib R9 F142: reserve kernel-owned INTIDs in g_intid_claimed
    // so that subsequent kobj_irq_create (via SYS_IRQ_CREATE syscall
    // from a userspace driver) can't accidentally clobber the timer
    // or IPI_RESCHED handler slots. Runs AFTER timer_init (the virtual-timer
    // PPI is attached) but BEFORE smp_init (RW-7 R1-F4: irqfwd_init pre-claims
    // SGI 0 = IPI_RESCHED here; smp_init attaches its handler later via
    // gic_attach, which bypasses the claim layer -- the reservation is
    // order-independent) and BEFORE any user-driven kobj_irq_create.
    irqfwd_init();

    // P4-Ic2 R10 F154: reserve kernel-owned MMIO PA ranges in
    // g_mmio_claims so that subsequent kobj_mmio_create (via
    // SYS_MMIO_CREATE / SYS_MMIO_MAP from a userspace driver) can't
    // claim PA ranges that the kernel uses directly (GIC, PL011,
    // ECAM, VirtIO MMIO). Mirrors irqfwd_init's pattern. Must run
    // AFTER kobj_mmio_init + dtb_init + after the kernel has mapped
    // its own MMIO (so we know the full claim set).
    kobj_mmio_reserve_kernel_ranges();
    fwscreen_turn();

    // P4-H: VirtIO PCIe enumeration. Probes the DTB-described PCIe
    // ECAM (pci-host-ecam-generic), maps bus 0's config space via
    // kobj_mmio_map_kernel, walks (dev, fn) on bus 0, and records every
    // VirtIO PCI device (vendor 0x1AF4 + device IDs 0x1000..0x107F).
    // Silent skip when no PCIe root is present in DTB.
    virtio_pci_init();

    // pci-1b: the KObj_PCI claim subsystem. Must follow virtio_pci_init (it
    // claims from the enumerated g_virtio_pci_devs[]). No DTB/HW access of its
    // own -- BARs are assigned lazily from dtb_pci_mem_window on the first claim.
    kobj_pci_init();

    // The shared lines that the kernel takes for itself, before anybody asks for the lines of
    // the MSI frames: a frame whose lines are said to be these is not used.
    bool cons_level = false;
    const u32 cons_line = console_line_reserve(&cons_level);
    clockwatch_reserve();
    pci_irq_init();
    exception_bus_error_look("the PCI bus and its interrupts");
    fwscreen_turn();

    // W1.5: boot-time LSE alternatives-patching. Rewrites the LL/SC atomic
    // sites (the spinlock test-and-set, the Spoor/SrvConn refcounts, the
    // scheduler steal-rotate) to single-instruction LSE on FEAT_LSE cores.
    // Runs HERE -- after hw_features_detect + the MMU/allocator are up, and
    // strictly BEFORE smp_init -- so it executes single-CPU (no peer runs a
    // site mid-patch; secondaries start later with cold I-caches and fetch
    // already-patched bytes). No-op on a non-LSE core (A72). It self-modifies
    // .text through a transient RW-not-X alias, so W^X / I-12 holds
    // throughout (PORTABILITY.md 4.5; audit-trigger surface, ARCH 25.4).
    apply_alternatives();

    // SMP secondary bring-up (P2-Ca): each /cpus/cpu@N (N>0) by PSCI or by
    // its spin table, to the asm trampoline secondary_entry. Each secondary
    // flips its online flag + parks at WFI; primary waits with timeout. One
    // that cannot be started, or does not come up, ends the boot.
    if (!psci_init()) bcm2835_pm_init();
    exception_bus_error_look("what switches the machine off");
    fwscreen_turn();
    unsigned secondaries_online = smp_init();

    // Take the first map away: the image and the firmware's device tree at their own
    // addresses. All secondaries are through their trampoline, which turns the MMU on in
    // it, and the tree is read from its copy in the direct map. After this, any low
    // address faults. TTBR0_EL1 still points at the emptied first level; a context switch
    // puts a process's own there.
    fwscreen_turn();
    mmu_retire_ttbr0_identity();

    uart_puts("  smp:  ");
    uart_putdec((u64)smp_cpu_online_count());
    uart_puts("/");
    uart_putdec((u64)smp_cpu_count());
    uart_puts(" cpus online (boot + ");
    uart_putdec((u64)secondaries_online);
    struct dtb_cpu second;
    if (dtb_cpu(1, &second) && second.start == DTB_CPU_SPIN) {
        uart_puts(" secondaries via spin tables");
    } else if (!psci_is_ready()) {
        uart_puts(" secondaries");
    } else {
        dtb_psci_method_t m = dtb_psci_method();
        uart_puts(" secondaries via PSCI ");
        uart_puts(m == DTB_PSCI_HVC ? "HVC" : m == DTB_PSCI_SMC ? "SMC" : "NONE");
    }
    uart_puts(")\n");
    if (!psci_is_ready())
        uart_puts(bcm2835_pm_present() ? "  power: no PSCI; the BCM2835's watchdog ends this machine\n"
                                       : "  power: no PSCI; nothing here can switch this machine off\n");

    uart_puts("  exception: uniform EL1h (SPSel=1; exception frames on the per-thread kernel stack)\n");

    uart_puts(gic_version() == GIC_VERSION_V2
              ? "  ipi:  GICv2 SGIs live (IPI_RESCHED=SGI 0 via GICD_SGIR; banked SGI/PPI + IRQ unmask on secondaries)\n"
              : "  ipi:  GICv3 SGIs live (IPI_RESCHED=SGI 0; per-CPU GIC redist + IRQ unmask on secondaries)\n");

    uart_puts("  kproc:   pid=");
    uart_putdec((u64)kproc()->pid);
    uart_puts(" threads=");
    uart_putdec((u64)kproc()->thread_count);
    uart_puts("\n");

    uart_puts("  kthread: tid=");
    uart_putdec((u64)kthread()->tid);
    uart_puts(" state=RUNNING (current_thread = kthread)\n");

    // SMP redesign (ARCH §8.4.2): allocate cpu0's idle thread -- distinct from
    // kthread, an ordinary CPU-pinned in-tree BAND_IDLE thread on a dedicated BSS
    // stack -- and ready() it into cpu0's run_tree[IDLE] via
    // sched_install_bootcpu_idle. Ordinary pick_next dispatches it whenever
    // kthread (or any cpu0 thread) blocks with no other runnable work: idle WFI
    // loops until an IRQ makes some thread RUNNABLE, then its own sched() picks
    // that thread up. This retires the old off-tree real-kstack g_bootcpu_idle +
    // its deadlock-path dispatch (the #860 root cause: a real kstack made it
    // stealable if it ever entered a tree).
    //
    // Must be installed BEFORE test_run_all() since rendez tests cause kthread to
    // sleep; before the idle is in cpu0's tree, such a sleep with no runnable
    // peer would hit the (now-defensive, structurally-unreachable) deadlock
    // extinction. By construction once installed, cpu0's idle is always either
    // current or in run_tree[IDLE], so pick_next always finds it.
    {
        struct Thread *bootcpu_idle =
            thread_create_bootcpu_idle(bootcpu_idle_main, smp_bootcpu_idle_stack_top());
        if (!bootcpu_idle) extinction("boot_main: bootcpu_idle alloc failed");
        sched_install_bootcpu_idle(bootcpu_idle);
    }

    // HMP foundation (#864, ARCH §8.4.4): parse + normalize per-CPU capacity
    // from the DTB's capacity-dmips-mhz (composes with I-15). Once, on cpu0,
    // after smp_init so dtb_cpu_count is final and every CpuSched slot exists.
    // Uniform on QEMU virt / RPi (no capacity-dmips-mhz declared) -> every CPU
    // SCHED_CAPACITY_SCALE, hetero=0, and the capacity-aware placement policy
    // is inert (select_target_cpu returns the prev/waking CPU, so ready() keeps
    // the pre-#864 behavior exactly). A declared-heterogeneous DTB activates
    // the capacity bias. The placement LOGIC is unit-tested against a synthetic
    // asymmetric DTB; the empirical EAS tuning is deferred to real hetero HW.
    sched_capacity_init();
    uart_puts("  sched:   topology ");
    uart_puts(sched_topology_hetero() ? "HETEROGENEOUS caps=[" : "homogeneous caps=[");
    {
        unsigned ncpu = smp_cpu_count();
        if (ncpu > DTB_MAX_CPUS) ncpu = DTB_MAX_CPUS;
        for (unsigned i = 0; i < ncpu; i++) {
            if (i) uart_puts(" ");
            uart_putdec((u64)sched_cpu_capacity(i));
        }
    }
    uart_puts("] (scale=1024; HMP placement inert when homogeneous)\n");

    // A-4c-1: kernel UART console RX + the console_mgr kthread. Unmask the
    // PL011 RX IRQ, route it to the console RX handler (fills the cons input
    // ring; Ctrl-C -> a deferred `interrupt` note to the console owner), and
    // spawn the console_mgr kthread that services deferred console actions in
    // process context (the RX IRQ handler is wakeup-only, since notes_post is
    // not IRQ-safe). On the kernel UART Dev (dc='c'); the userspace
    // virtio-input path is separate (ARCH §17.1). Spawned
    // after sched_init + kproc + bootcpu_idle so the kthread can block + be
    // scheduled; RX bytes arriving before it runs simply sit in the ring.
    const u32 typed_early = cons_line ? console_line_init(cons_line, cons_level) : 0;
    // #75 / P1-F: only now can the TX ring rely on an interrupt to drain it, so
    // this is where the buffered path arms. Every print before this point took
    // the direct bounded uart_putc; the ring is empty at arm time, so the
    // transition cannot reorder output. A console without an interrupt has a thread for it;
    // where there is no console the ring is empty as soon as something is in it.
    cons_tx_arm();
    if (!cons_line && uart_present()) {
        struct Thread *poll = thread_create(kproc(), cons_tx_poll_main);
        if (!poll) extinction("boot_main: cons_tx_poll alloc failed");
        ready(poll);
    }
    {
        struct Thread *console_mgr = thread_create(kproc(), console_mgr_main);
        if (!console_mgr) extinction("boot_main: console_mgr alloc failed");
        ready(console_mgr);
        struct Thread *cons_held = thread_create(kproc(), cons_held_main);
        if (!cons_held) extinction("boot_main: cons_held alloc failed");
        ready(cons_held);
    }
    // Tells whoever polls an account that a level of memory pressure has changed. Asleep until one
    // that somebody looked at does.
    {
        struct Thread *teller = thread_create(kproc(), pressure_teller_main);
        if (!teller) extinction("boot_main: pressure_teller alloc failed");
        ready(teller);
    }
    // net-6b-2b: the global dev9p.poll-pump kthread. Drives the 9P elected reader
    // for outstanding readiness probes (a poll() caller parks, so nothing else
    // pumps the reader) + walks the poll hook lists in process context, and reads
    // for a 9P server whose answers nobody reads (docs/SRV-DRAIN-DESIGN.md).
    // Parked until a poll submits a probe or a server asks.
    {
        struct Thread *poll_pump = thread_create(kproc(), dev9p_poll_pump_main);
        if (!poll_pump) extinction("boot_main: dev9p_poll_pump alloc failed");
        ready(poll_pump);
    }
    // The 9P closer pool's first thread (docs/FID-LIFECYCLE-DESIGN.md section
    // 9): it sends the Tclunks a dying thread could not, and spawns a spare
    // when it takes work. Idle until the first hand-off; no cost otherwise.
    if (p9_closer_start() != 0) extinction("boot_main: p9 closer alloc failed");

    // The clock chip's interrupt, for the wall clock's look at the chip.
    clockwatch_init();
    exception_bus_error_look("the interrupts of the console and of the clock");

    // G-3 (R2-F3): the orphaned-weave reaper -- force-reclaims a dead
    // compositor's stale client weave mappings after a bounded grace
    // (TAPESTRY.md section 18.12; the tapestry_present.tla ServerDeath leg's
    // kernel half). Parks indefinitely while no weave binding is registered.
    weft_reap_init();
    {
        struct Thread *weft_reaper = thread_create(kproc(), weft_reaper_main);
        if (!weft_reaper) extinction("boot_main: weft_reaper alloc failed");
        ready(weft_reaper);
    }

    // The private-ring retirer. A private Loom's last reference can be dropped
    // by a thread that must not block, so the teardown -- which settles the
    // ring's charge and releases the image pin -- is handed to this thread
    // instead. Parks indefinitely while nothing is queued; the queue is bounded
    // by rings that are already charged, so it needs no admission control.
    loom_retire_init();
    {
        struct Thread *retirer = thread_create(kproc(), loom_retirer_main);
        if (!retirer) extinction("boot_main: private Loom retirer alloc failed");
        ready(retirer);
    }
    if (cons_line) {
        uart_puts("  cons:  UART RX live (INTID ");
        uart_putdec((u64)cons_line);
        uart_puts("); console_mgr kthread up\n");
        if (typed_early) {
            uart_puts("  cons:  typed before it listened: ");
            uart_putdec(typed_early);
            uart_puts("\n");
        }
        if (!uart_hears_breaks()) uart_puts("  cons:  this wire knows no break: no secure attention from it\n");
    } else {
        uart_puts(uart_present() ? "  cons:  no input: the console has no interrupt that we can take\n"
                                 : "  cons:  no input: there is no console\n");
    }

    uart_puts("  sched:   bands=3 (INTERACTIVE/NORMAL/IDLE) runnable=");
    uart_putdec((u64)sched_runnable_count());
    uart_puts(" (counts console_mgr work; per-CPU idles are BAND_IDLE, excluded)\n");

    fwscreen_turn();

    // In-kernel test harness. Runs every test in g_tests[] (kaslr
    // mix64 avalanche, DTB chosen seed presence, refactored phys
    // alloc smoke, refactored slub kmem smoke). Tests cover stable
    // leaf APIs only — internal data-structure invariants are
    // tested implicitly via the smoke flows so we don't pin
    // ourselves to evolving subsystem layouts. Future host-side
    // sanitizer matrix lands at P1-I.
#ifdef KERNEL_TESTS
    // #58: the spawn tests resolve the binary through the caller's namespace
    // (exec_resolve_from_namespace -> stalk), so the test Proc (kproc) needs a
    // root_spoor. Root it at devramfs BEFORE the suite; joey_run idempotently
    // re-roots it later for the boot chain. NOTE (#58 audit F5): kproc's root is
    // now devramfs for the WHOLE suite -- no test may assume an unrooted kproc or
    // FROM_ROOT == -1 (pre-#58 kproc was already devramfs-rooted for joey, so
    // there is no behavior delta; this just moves the root earlier).
    joey_root_kproc_at_devramfs();
    uart_puts("  tests:\n");
    test_run_all();
    // For a gate whose devices and programs come after the suite: from here on too each page that
    // says it is clean is read before that is believed (mm/phys.h).
    if (dtb_bootargs_has_token("thylacine.doubt-clean")) {
        phys_doubt_clean_for_test(true);
        uart_puts("  phys: a page that says it is clean is read first, for good\n");
    }
    uart_puts("  tests: ");
    uart_putdec(test_passed());
    uart_puts("/");
    uart_putdec(test_total());
    if (test_all_passed()) {
        uart_puts(" PASS");
        if (test_soft_warns() > 0) {
            // Host-fragility budgets (e.g. the irq-bench QEMU latency
            // ceiling) tripped without failing the suite -- surfaced so a
            // throttled CI host is visible, not silently swallowed.
            uart_puts(" (");
            uart_putdec(test_soft_warns());
            uart_puts(" soft-warn)");
        }
        if (test_skipped() > 0) {
            // Tests this configuration could not run (a device, a second CPU
            // or an MSI controller the launcher did not declare): not
            // passes, and never silent.
            // Appended last, so every `tests: N/M PASS` reader still matches.
            uart_puts(" (");
            uart_putdec(test_skipped());
            uart_puts(" skipped)");
        }
        uart_puts("\n");
    } else {
        uart_puts(" FAIL\n");
        extinction("kernel test suite failed");
    }

    // #806 probe: report the boot-stack high-water left by the suite.
    boot_stack_report();
#else
    // Production shape (#61, KERNEL_TESTS=OFF): the in-kernel suite is not
    // compiled. Emit a one-line marker so a production boot is self-identifying.
    // The "tests:" PASS line is informational -- only "Thylacine boot OK" + the
    // "EXTINCTION:" prefix are the binding tooling ABI (TOOLING.md §10).
    uart_puts("  tests: DISABLED (KERNEL_TESTS=OFF production build)\n");
#endif

    // The monitor is painted by a thread from here on.
    fwscreen_start();

    // The look itself, once a minute. After the suite, whose tests of the timed sleepers
    // count every one there is: this thread always is one.
    clockwatch_start();

    // The ager of what the 9P client holds back (LARDER-DESIGN 12.7). After the suite too:
    // its tests count what is on the wire, and look in the ager's place themselves.
    u32 save_after_s;
    if (!dtb_bootargs_number("thylacine.commit-interval=", 86400u + 1u, &save_after_s) || save_after_s != 0) {
        struct Thread *ager = thread_create(kproc(), dev9p_wb_ager_main);
        if (!ager) extinction("boot_main: dev9p_wb_ager alloc failed");
        ready(ager);
    }

    // Wait for ticks to confirm IRQ delivery, then print the count.
    // 5 ticks at 1000 Hz = 5 ms — enough to demonstrate the path is
    // live without elongating the boot. WFI inside the loop puts the
    // CPU to sleep until the next IRQ arrives.
    timer_busy_wait_ticks(5);
    uart_puts("  ticks: ");
    uart_putdec(timer_get_ticks());
    uart_puts(" (kernel breathing)\n");

    // #788: count of thread_free calls that had to wait out an in-flight
    // cpu_switch_context away from the victim (SLEEPING/EXITING but still
    // on_cpu). Silent at 0; a non-zero value flags that the #788 UAF window
    // was hit on this boot (host-stalled secondary; common only under E-core
    // contention) AND the on_cpu gate handled it instead of corrupting.
    {
        u64 waits = thread_free_oncpu_waits();
        if (waits > 0) {
            uart_puts("  thread_free on_cpu-waits: ");
            uart_putdec(waits);
            uart_puts(" (#788 gate engaged -- race window hit + handled)\n");
        }
    }

    // The target is the banner's (VISION 4.5, ROADMAP 4.2). What came before the kernel is in none of the three.
    {
        const u64 here = counts_since_start(), waited = uart_waited();
        uart_puts("  boot-time: ");
        put_ms(here);
        uart_puts(" ms to here, ");
        put_ms(banner);
        uart_puts(" ms to the banner (target < 500 ms), ");
        put_ms(waited);
        uart_puts(" ms of waiting for the serial line\n");
    }

    uart_puts("  phase: " THYLACINE_PHASE_STRING "\n");

    // P1-I deliberate-fault test (no-op in production builds). When
    // THYLACINE_FAULT_TEST is set, this triggers exactly one
    // hardening protection (canary smash / W^X / BTI); the resulting
    // EXTINCTION: line is what tools/test-fault.sh checks for.
    fault_test_run();

    // #810: enable preemptive scheduling on secondary CPUs (each arms its own
    // per-CPU generic timer). Like the notify gate below, this is OFF during
    // the UP-like in-kernel tests -- a secondary self-waking on a timer tick
    // and stealing a test thread surfaced as `thread_free of RUNNING thread`
    // in scheduler.preemption_smoke. From here on, every CPU gets the
    // preemptive tick, so a CPU-bound thread on a secondary can no longer
    // monopolize it (the exitgroup boot hang) -- invariants I-8 / I-17.
    smp_enable_secondary_preemption();

    // P3-G: enable cross-CPU work-stealing IPIs from ready()/wakeup().
    // Off during in-kernel tests so they keep their UP-like single-CPU
    // assumptions; on for /init and beyond so secondaries actually
    // pick up runnable work instead of sitting in WFI indefinitely.
    // Closes R5-H F78. See sched.c::sched_notify_idle_peer. AFTER the
    // preemption flag above: a push or kick before it could reach a
    // secondary whose tick is not armed yet, and that thread would run
    // tickless until it blocked.
    sched_set_notify_enabled(true);

    // P3-F: /init is the first userspace process. v1.0 embedded blob —
    // prints "hello\n" via SYS_PUTS and exits via SYS_EXITS(0). Validates
    // the kernel→exec→userspace→syscall→kernel chain end-to-end in the
    // production boot path (no test-harness scaffolding). Trip-hazard
    // #157 (second-userspace-exec hang) means we run /init exactly once
    // per boot and don't follow it with another userspace exec; the
    // prior `userspace.exec_exits_ok` test was retired in favor of this.
    // Failure (rfork OOM / exec_setup error / non-zero exit before the
    // boot-complete signal) extincts inside joey_run.
    //
    // A-5a: joey is now the long-running session supervisor. On SUCCESS it
    // calls SYS_BOOT_COMPLETE (-> boot_mark_complete prints the banner) and
    // then NEVER exits (it getty-loops /sbin/login), so joey_run's by-pid
    // wait_pid_for blocks forever and this call does not return. On FAILURE joey exits
    // non-zero before the banner -> joey_run extincts. Either way the banner
    // is no longer printed here -- it rides SYS_BOOT_COMPLETE while joey is
    // alive (IDENTITY-DESIGN.md section 9.9).
    joey_run();

    // Reached only if joey exits cleanly WITHOUT persisting (not a v1.0 path;
    // the banner already printed via SYS_BOOT_COMPLETE if joey got that far).
    // boot_main() must not return; start.S falls through to _torpor, but be
    // explicit.
    _torpor();
}

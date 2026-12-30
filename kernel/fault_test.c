// Deliberate-fault test stubs (P1-I).
//
// One of these provokers is invoked from `boot_main` BEFORE
// "Thylacine boot OK" when the kernel is built with
// `THYLACINE_FAULT_TEST=<variant>`. Each provoker is a deliberate
// trigger of one v1.0 hardening protection so tools/test-fault.sh
// can observe a specific EXTINCTION: message and PASS on that.
//
// In a production build (THYLACINE_FAULT_TEST unset) `fault_test_run`
// is a no-op — the file compiles to a single bare return.
//
// Per ARCHITECTURE.md §24 (hardening) + ROADMAP §4.2 exit criteria
// (deliberate-fault verification of canaries / W^X / BTI).

#include "../arch/arm64/mmu.h"
#include "../arch/arm64/uart.h"
#ifdef THYLACINE_FAULT_TEST_screen_gone
#include "../arch/arm64/fwscreen.h"
#include "../mm/phys.h"
#include <thylacine/extinction.h>
#include <thylacine/fwpicture.h>
#include <thylacine/page.h>
#endif
#ifdef THYLACINE_FAULT_TEST_screen_of_qemu
#include <thylacine/dtb.h>
#include <thylacine/fwpicture.h>
#endif
#include <thylacine/power.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/fault_test.h>

// ---------------------------------------------------------------------------
// canary_smash — write past stack-array bounds; canary check fires.
//
// `-fstack-protector-strong` arms the canary because `buf` is an array.
// At entry the function reads __stack_chk_guard and stores it just
// below the saved frame pointer; the loop overwrites that slot; at
// exit the function reads __stack_chk_guard again and compares —
// mismatch → __stack_chk_fail → extinction("stack canary mismatch").
//
// `volatile` on the loop counter prevents the compiler from optimising
// the obvious out-of-bounds write away under -O2.
// ---------------------------------------------------------------------------

#ifdef THYLACINE_FAULT_TEST_canary_smash
// Launder the pointer through inline asm so clang loses track of
// `p == buf` and can't reason "writes beyond buf[15] are UB so I
// can elide them." The empty asm with "+r"(p) constraint forces
// a register reload of an "unknown" pointer; subsequent OOB writes
// are emitted faithfully.
//
// `volatile char *` ALONE is insufficient — clang at -O2 happily
// folds the volatile writes when it can prove the underlying object
// is `buf` and the indices exceed bounds. The asm laundering is the
// classic anti-DCE-on-UB pattern (Linux uses it for fault-injection
// in arch/arm64/include/asm/uaccess.h's barriers; we use it for the
// same reason here).
__attribute__((noinline))
static char provoke_canary_smash(void) {
    char buf[16];
    char *p = buf;
    __asm__ __volatile__("" : "+r"(p));    // launder; clang loses track
    for (unsigned i = 0; i < 64; i++) {
        p[i] = (char)0xAA;
    }
    return p[0];
}
#endif

// ---------------------------------------------------------------------------
// wxe_violation — write to .text (mapped RO + executable). The MMU's
// W^X enforcement (PTE_AP_RO_EL1 on PTE_KERN_TEXT) raises a
// permission fault; the existing exception handler recognises FAR
// inside [_kernel_start, _kernel_end) AND fsc_is_permission(fsc) and
// emits extinction("PTE violates W^X (kernel image)").
// ---------------------------------------------------------------------------

#ifdef THYLACINE_FAULT_TEST_wxe_violation
#include "../arch/arm64/sections.h"

__attribute__((noinline))
__attribute__((no_stack_protector))
static void provoke_wxe_violation(void) {
    volatile char *target = _kernel_start;
    *target = (char)0xCC;
}
#endif

// ---------------------------------------------------------------------------
// wxe_install_{kernel,block,gib,user} — W^X at the leaf encoders, one variant
// per encoder (L3 kernel page, L2 block, L1 block, L3 user page). The provoker
// has mmu.c encode a writable + executable leaf; the encoder's check
// (pte_wxe_checked) extincts before the value can reach a table, with
// "PTE violates W^X at install (kernel page)", "(kernel L2 block)",
// "(kernel L1 block)" or "(user page)". Without the check the encode returns,
// the FAIL line prints and the boot goes on.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// bti_fault — indirect branch to a target without a `bti` landing pad.
//
// SCTLR_EL1.BT0=1 (set in start.S), kernel-text pages have PTE_GP=1
// (PTE_KERN_TEXT), and `-mbranch-protection=bti` is on; the compiler
// emits `bti c` at every C function's prologue. We define a hand-
// rolled asm target whose first instruction is `nop` (NOT `bti`).
// Calling it via a function-pointer (which lowers to `blr`) sets
// PSTATE.BTYPE = 01; the target's first instruction is not a matching
// `bti c` / `bti jc`; ARM raises a Branch Target Exception
// (ESR_EL1.EC = 0x0D), which exception_sync_curr_el now recognises
// and emits extinction("BTI fault (...)").
//
// The target lives in `.text` so it inherits PTE_GP=1 from the
// kernel-text mapping. If `.text` ever gets split or some target is
// emitted without GP=1, the test would silently pass (BTI not
// enforced) — which is itself a regression worth catching, but the
// catch would be elsewhere.
// ---------------------------------------------------------------------------

#ifdef THYLACINE_FAULT_TEST_bti_fault
__asm__ (
    ".section .text, \"ax\"\n"
    ".globl _bti_unguarded_target\n"
    ".type _bti_unguarded_target, %function\n"
    "_bti_unguarded_target:\n"
    "    nop\n"          // first instruction is NOT bti j/c/jc
    "    ret\n"
    ".size _bti_unguarded_target, . - _bti_unguarded_target\n"
);

extern void _bti_unguarded_target(void);

__attribute__((noinline))
__attribute__((no_stack_protector))   // canary would fire first otherwise
static void provoke_bti_fault(void) {
    // `volatile` on the function pointer prevents clang from
    // devirtualising the call to a direct `bl _bti_unguarded_target`.
    // BL doesn't set PSTATE.BTYPE, so BTI wouldn't fire — only BLR
    // (indirect call) sets BTYPE=01 at the target. The volatile
    // forces a load+blr sequence.
    void (*volatile fp)(void) = _bti_unguarded_target;
    fp();   // blr → BTYPE=01 → target's `nop` doesn't match → BTI fault
}
#endif

// ---------------------------------------------------------------------------
// kstack_overflow — recurse on a thread_create'd kstack until SP runs
// off the bottom of the 16 KiB usable region into the 16 KiB guard, which is
// unmapped address space. The next store raises a data abort with SP in the
// guard, and the 0x200 vector, reading that SP, takes the frame to the CPU's
// overflow stack. The gate requires the body that path alone prints: a stack
// whose slot below happens to be mapped would otherwise pass by descending into
// it, without the vector having done anything.
//
// Each recursion frame allocates a 1 KiB volatile array; ~16 frames
// chew through the 16 KiB usable stack and SP drops into the guard.
// `volatile` blocks any inlining or DCE; touching the array each call
// forces the actual stack store.
// ---------------------------------------------------------------------------

#ifdef THYLACINE_FAULT_TEST_kstack_overflow
__attribute__((noinline))
__attribute__((no_stack_protector))
static void recurse_into_guard(unsigned depth) {
    volatile char buf[1024];
    buf[0] = (char)depth;
    buf[1023] = (char)~depth;
    // Tail-call avoidance: use the local after the recursive call. The guard
    // ends the descent near depth 16; the bound only gives the function a path
    // that returns, without which -Winfinite-recursion proves it never does.
    if (depth < (1u << 20)) recurse_into_guard(depth + 1);
    buf[0] ^= buf[1023];
    (void)buf[0];
}

static void provoke_kstack_overflow_entry(void *arg) {
    (void)arg;
    uart_puts("  fault-test: invoking kstack_overflow (recursing)...\n");
    recurse_into_guard(0);
    uart_puts("FAIL: recurse_into_guard returned (kstack guard did not fire)\n");
    exits("err");
}

static void provoke_kstack_overflow(void) {
    // Spawn a thread with a fresh guarded kstack and switch into it.
    // We can't recurse on the boot stack — it has its own static guard
    // (from start.S) but no per-thread guard, and the test target is
    // the per-thread P2-Dc mechanism specifically.
    struct Thread *t = thread_create_with_arg(kproc(),
                                              provoke_kstack_overflow_entry,
                                              NULL);
    if (!t) {
        uart_puts("FAIL: thread_create_with_arg returned NULL\n");
        return;
    }
    thread_switch(t);
    // Unreachable: t recurses + faults via the guard. extinction halts
    // the kernel before thread_switch returns.
    uart_puts("FAIL: thread_switch returned (overflow thread did not fault)\n");
}
#endif

// ---------------------------------------------------------------------------
// The shapes recursing into the guard does not reach. Each thread moves its own SP,
// and never returns from it:
//   kstack_overflow_frame -- SP 16 bytes above the stack's bottom, then a read of the
//     guard. SP is still in the stack and the frame is not, so the test must read the
//     frame's address; and x0, held inside SP for three instructions, must come back.
//   kstack_overflow_irq -- the same SP, IRQs on, in wfi. The IRQ slot makes no SP test:
//     the first store of its frame faults, and the sync slot takes that.
//   kstack_overflow_peer -- the first shape on a secondary, on its own overflow stack.
//   kstack_dump_at_top -- SP 16 bytes under the stack's top, then a read of the guard.
//     The frame fits, so the fault handler reports it, and the dump starts one line
//     from the next slot's guard: the shape of any extinction taken from a syscall.
// ---------------------------------------------------------------------------

#if defined(THYLACINE_FAULT_TEST_kstack_overflow_frame) || \
    defined(THYLACINE_FAULT_TEST_kstack_overflow_irq) || \
    defined(THYLACINE_FAULT_TEST_kstack_overflow_peer)
#define FAULT_TEST_KSTACK_X0 0x5a17c0de5a17c0deull      // test-fault.sh requires this value
#endif

#if defined(THYLACINE_FAULT_TEST_kstack_overflow_frame) || \
    defined(THYLACINE_FAULT_TEST_kstack_overflow_peer)
__attribute__((noreturn))
static void kstack_frame_entry(void) {
    u64 bottom = (u64)(uintptr_t)current_thread()->kstack_base + THREAD_KSTACK_GUARD_SIZE;
    uart_puts("  fault-test: a frame straddling the guard...\n");
    __asm__ __volatile__("mov sp, %0\n\t"
                         "mov x0, %1\n\t"
                         "ldr x1, [%2]\n\t"
                         : : "r"(bottom + 16u), "r"(FAULT_TEST_KSTACK_X0), "r"(bottom - 4096u)
                         : "x0", "x1", "memory");
    __builtin_unreachable();
}
#endif

#ifdef THYLACINE_FAULT_TEST_kstack_overflow_irq
__attribute__((noreturn))
static void kstack_irq_entry(void) {
    u64 bottom = (u64)(uintptr_t)current_thread()->kstack_base + THREAD_KSTACK_GUARD_SIZE;
    uart_puts("  fault-test: an IRQ with no room for its frame...\n");
    // Masked until x0 is set, so the frame the dump reads holds the value.
    __asm__ __volatile__("msr daifset, #2\n\t"
                         "mov sp, %0\n\t"
                         "mov x0, %1\n\t"
                         "msr daifclr, #2\n\t"
                         "1:\n\t"
                         "wfi\n\t"
                         "b 1b\n\t"
                         : : "r"(bottom + 16u), "r"(FAULT_TEST_KSTACK_X0)
                         : "x0", "memory");
    __builtin_unreachable();
}
#endif

#ifdef THYLACINE_FAULT_TEST_kstack_dump_at_top
__attribute__((noreturn))
static void kstack_at_top_entry(void) {
    u64 base = (u64)(uintptr_t)current_thread()->kstack_base;
    uart_puts("  fault-test: a fault with the stack just begun...\n");
    __asm__ __volatile__("mov sp, %0\n\t"
                         "ldr x1, [%1]\n\t"
                         : : "r"(base + THREAD_KSTACK_TOTAL_SIZE - 16u), "r"(base)
                         : "x1", "memory");
    __builtin_unreachable();
}
#endif

#if defined(THYLACINE_FAULT_TEST_kstack_overflow_frame) || \
    defined(THYLACINE_FAULT_TEST_kstack_overflow_irq) || \
    defined(THYLACINE_FAULT_TEST_kstack_dump_at_top)
static void provoke_kstack_shape(void (*entry)(void)) {
    struct Thread *t = thread_create(kproc(), entry);
    if (!t) {
        uart_puts("FAIL: thread_create returned NULL\n");
        return;
    }
    thread_switch(t);
    uart_puts("FAIL: thread_switch returned (the thread did not fault)\n");
}
#endif

#ifdef THYLACINE_FAULT_TEST_kstack_overflow_peer
#include <thylacine/smp.h>
#include "../arch/arm64/timer.h"

static void provoke_kstack_overflow_peer(void) {
    if (smp_cpu_count() < 2u || smp_cpu_idx_self() != 0u) {
        uart_puts("FAIL: kstack_overflow_peer needs cpu 1 free, from cpu 0\n");
        return;
    }
    // The peers are parked, as in provoke_extinction_peer_chatter.
    sched_set_notify_enabled(true);
    struct Thread *t = thread_create(kproc(), kstack_frame_entry);
    if (!t) {
        uart_puts("FAIL: thread_create returned NULL\n");
        return;
    }
    t->cpu_pinned = true;
    ready_on(1u, t);
    u64 t0 = timer_now_ns();
    while (timer_now_ns() - t0 < 5000ull * 1000ull * 1000ull)
        __asm__ __volatile__("yield" ::: "memory");
    uart_puts("FAIL: the thread on cpu 1 did not extinct\n");
}
#endif

// ---------------------------------------------------------------------------
// secondary_stack_guard — write into a secondary CPU's boot-stack guard
// page. P5-secondary-stack-guard maps the leading page of every
// g_secondary_boot_stacks slot no-access (mmu_build_first, mmu.c); the
// write raises a data abort with FAR inside the guard, and the exception
// handler's addr_is_stack_guard() recognizes it → extinction("kernel
// stack overflow"). Pre-fix the slot was bare RW BSS and the write
// landed silently → provoker returns → test FAIL.
//
// The guard PTEs are established at mmu_enable time, so this needs no
// secondary CPU to be running; the boot CPU writes via the guard page's
// kernel-image high VA. Targets slot 0 (CPU 1's boot stack).
// ---------------------------------------------------------------------------

#ifdef THYLACINE_FAULT_TEST_secondary_stack_guard
#include <thylacine/smp.h>

__attribute__((noinline))
__attribute__((no_stack_protector))
static void provoke_secondary_stack_guard(void) {
    // Launder the pointer through inline asm so clang cannot prove the
    // store targets a known BSS object and elide it.
    volatile char *g = (volatile char *)&g_secondary_boot_stacks[0].guard[0];
    __asm__ __volatile__("" : "+r"(g));
    *g = (char)0xA5;
}
#endif

// ---------------------------------------------------------------------------
// overflow_stack_guard — write into an overflow stack's guard page (smp.h),
// mapped no-access by mmu_build_first. The dump that runs on one has this below
// it, and a stack the gate never saw fault is a guess.
// ---------------------------------------------------------------------------

#ifdef THYLACINE_FAULT_TEST_overflow_stack_guard
#include <thylacine/smp.h>

__attribute__((noinline))
__attribute__((no_stack_protector))
static void provoke_overflow_stack_guard(void) {
    volatile char *g = (volatile char *)&g_overflow_stacks[1].guard[0];
    __asm__ __volatile__("" : "+r"(g));
    *g = (char)0xA5;
}
#endif

// ---------------------------------------------------------------------------
// bootcpu_idle_guard (#867) — write into cpu0's idle-stack guard page.
// g_bootcpu_idle_stack is a struct secondary_stack whose leading page is mapped
// no-access by mmu_build_first (mmu.c), exactly like the secondary slots; the
// write raises a data abort with FAR inside the guard, and fault.c's
// stack_guard_overflow_msg recognizes it → extinction("kernel stack overflow
// (bootcpu-idle guard)"). Pre-#867 the page was bare RW BSS and the write landed
// silently → provoker returns → test FAIL. Proves the guard genuinely faults,
// not just that it boots.
// ---------------------------------------------------------------------------

#ifdef THYLACINE_FAULT_TEST_bootcpu_idle_guard
#include <thylacine/smp.h>

__attribute__((noinline))
__attribute__((no_stack_protector))
static void provoke_bootcpu_idle_guard(void) {
    volatile char *g = (volatile char *)&g_bootcpu_idle_stack.guard[0];
    __asm__ __volatile__("" : "+r"(g));
    *g = (char)0xA5;
}
#endif

// ---------------------------------------------------------------------------
// recursive_kernel_fault — #806 regression. Reproduce the root condition of
// the F-B/#806 saga: a wild current_thread() (TPIDR_EL1). arch_fault_handle's
// stack_guard_overflow_msg dereferences current_thread()->magic, so the first
// kernel data abort below makes that deref re-fault. WITHOUT the #806
// re-entrancy guard the handler recurses one KERNEL_ENTRY frame per fault
// until the boot stack crosses its guard -> "kernel stack overflow
// (boot-stack guard)" (the misleading symptom that cost a year). WITH the
// guard, the second entry to the kernel-fault dispatch extincts ->
// "recursive kernel fault (handler re-entered)". test-fault.sh asserts the
// latter, so this FAILS on the pre-fix code and PASSES on the fix.
// ---------------------------------------------------------------------------

#ifdef THYLACINE_FAULT_TEST_recursive_kernel_fault
__attribute__((noinline))
__attribute__((no_stack_protector))
static void provoke_recursive_kernel_fault(void) {
    // Wild current_thread: an unmapped TTBR1 VA. Any subsequent kernel fault
    // makes stack_guard_overflow_msg's t->magic deref re-fault.
    __asm__ __volatile__("msr tpidr_el1, %0" :: "r"((u64)0xdead000000000000ULL));
    // Deliberate kernel data abort at an unmapped high VA -> the fault
    // dispatch runs with the wild current_thread set above.
    volatile u64 *p = (volatile u64 *)0xffff999900000000ULL;
    __asm__ __volatile__("" : "+r"(p));
    *p = 0xbadu;
}
#endif

// ---------------------------------------------------------------------------
// el1_sync_runaway -- #246. The EL1-sync depth ladder tops out at
// EL1_SYNC_DEPTH_MAX == 3 and el1_sync_runaway fires at EXACTLY that depth, so
// nothing in the suite or in any other variant can reach it: the #806 guard
// extincts at depth 2, and a healthy extinction path then prints and parks.
// The ONLY route to depth 3 is a fault taken from INSIDE the extinction path,
// which is precisely the shape #244 had by accident -- and #244 went unseen for
// a month because no harness drove this arm.
//
// So: the same entry as recursive_kernel_fault (a wild current_thread makes the
// first kernel abort's handler re-fault, taking EL1-sync depth to 2, where the
// #806 guard calls extinction_with_addr), plus a compile-time-guarded fault
// inside extinction_with_addr itself, which takes depth to 3.
//
// This FAILS on the pre-7dd5be19 code and PASSES on the fix, which is the point:
// there, el1_sync_runaway's own pre-emit flush used the COUNTED spin_trylock,
// whose spin_preempt_inc dereferences the wild current_thread -- so it faulted
// to depth 4, hit the depth > MAX arm, and parked SILENTLY, emitting nothing at
// all. A test that would have caught the bug, rather than one written to agree
// with the fix.
// ---------------------------------------------------------------------------

#ifdef THYLACINE_FAULT_TEST_el1_sync_runaway
void fault_test_behind_the_banner(void) {
    volatile u64 *q = (volatile u64 *)0xffff999911000000ULL;
    __asm__ __volatile__("" : "+r"(q));
    *q = 0xdeadu;
}

__attribute__((noinline))
__attribute__((no_stack_protector))
static void provoke_el1_sync_runaway(void) {
    __asm__ __volatile__("msr tpidr_el1, %0" :: "r"((u64)0xdead000000000000ULL));
    volatile u64 *p = (volatile u64 *)0xffff999900000000ULL;
    __asm__ __volatile__("" : "+r"(p));
    *p = 0xbadu;
}
#endif

// ---------------------------------------------------------------------------
// extinction_peer_chatter -- every peer CPU writes the console directly
// (uart_puts, the path the kernel test runner takes) in a tight loop, and cpu0
// extincts mid-chatter. The banner must still start its own line and end it:
// test-fault.sh matches the WHOLE line. Without the per-byte console gate
// (extinction_tx_enter) the peers' bytes land inside the banner and no
// `^EXTINCTION:` line exists at all.
// ---------------------------------------------------------------------------

#ifdef THYLACINE_FAULT_TEST_extinction_peer_chatter
#include <thylacine/extinction.h>
#include <thylacine/smp.h>
#include "../arch/arm64/timer.h"

static u32 g_chatter_running;

// Bounded, so a kernel without the gate (whose banner never forms) leaves a
// small log for test-fault.sh to time out on, not minutes of chatter.
#define CHATTER_NS (5000ull * 1000ull * 1000ull)

static void chatter_entry(void) {
    __atomic_fetch_add(&g_chatter_running, 1u, __ATOMIC_RELEASE);
    u64 t0 = timer_now_ns();
    while (timer_now_ns() - t0 < CHATTER_NS)
        uart_puts("  chatter: a peer cpu writes the console directly\n");
    for (;;) __asm__ __volatile__("wfe" ::: "memory");
}

__attribute__((noinline))
static void provoke_extinction_peer_chatter(void) {
    unsigned self = smp_cpu_idx_self();
    unsigned n = smp_cpu_count();
    if (n > DTB_MAX_CPUS) n = DTB_MAX_CPUS;
    // The peers are parked (notify is off through the suite, and main.c turns it
    // on only after this hook); ready_on must wake them.
    sched_set_notify_enabled(true);
    u32 want = 0;
    for (unsigned c = 0; c < n; c++) {
        if (c == self) continue;
        struct Thread *t = thread_create(kproc(), chatter_entry);
        if (!t) continue;
        t->cpu_pinned = true;
        ready_on(c, t);
        want++;
    }
    if (want == 0) {
        uart_puts("FAIL: extinction_peer_chatter needs a peer cpu (-smp >= 2)\n");
        return;
    }
    u64 t0 = timer_now_ns();
    while (__atomic_load_n(&g_chatter_running, __ATOMIC_ACQUIRE) < want) {
        if (timer_now_ns() - t0 > 2000ull * 1000ull * 1000ull) {
            uart_puts("FAIL: extinction_peer_chatter: the peers never started chattering\n");
            return;
        }
        __asm__ __volatile__("yield" ::: "memory");
    }
    // Let every peer get well into its loop before the banner.
    t0 = timer_now_ns();
    while (timer_now_ns() - t0 < 20ull * 1000ull * 1000ull)
        __asm__ __volatile__("yield" ::: "memory");
    // The extinction entry must mask IRQs before it claims; test-fault.sh
    // forbids the line a claim taken with IRQs on prints. Only a caller with
    // IRQs on can tell the two apart.
    u64 daif;
    __asm__ __volatile__("mrs %0, daif" : "=r"(daif));
    if (daif & (1ull << 7)) {
        uart_puts("FAIL: extinction_peer_chatter must extinct with irqs on\n");
        return;
    }
    extinction("peer chatter: this banner must reach the wire whole");
}
#endif

// ---------------------------------------------------------------------------
// vbar_pre_reloc / vbar_pre_mmu / vbar_boot_main -- a fault before
// exception_vectors_verify, when only the vectors start.S installed can turn it
// into an EXTINCTION line. The two pre-MMU variants call the load below: with stage 1
// off every access is to Device memory, where an unaligned one always takes an
// Alignment fault (the realistic pre-MMU fault: a misaligned DTB field). Its own
// frame, so the dump's ELR names it. vbar_boot_main's provoker is the top of
// boot_main.
// ---------------------------------------------------------------------------

#if defined(THYLACINE_FAULT_TEST_vbar_pre_reloc) || defined(THYLACINE_FAULT_TEST_vbar_pre_mmu)
__attribute__((noinline))
void fault_test_unaligned_load(void) {
    static u64 word;
    u64 v;
    u64 p = (u64)(uintptr_t)&word + 1u;
    __asm__ __volatile__("ldr %0, [%1]" : "=r"(v) : "r"(p) : "memory");
    (void)v;
}
#endif

// ---------------------------------------------------------------------------
// Public entry point. Called from boot_main before the success line.
//
// In a production build, evaluates to a single return.
// ---------------------------------------------------------------------------

#ifdef THYLACINE_FAULT_TEST_screen_of_qemu
// Two of its answers are none that a board gives. It does not know the question for the display's id and calls it answered,
// with nothing; and it names the picture by the CPU's address, not by the bus'. They are made a board's before anybody
// judges them. The setting `thylacine.test-firmware=` has it answer nothing at all (`lost`), nothing to the fourth
// question, which is the one for the picture (`unknown`), or give a picture of another depth (`refused`).
// Or the kernel faults later, with the picture there (`fault`), once more behind the banner (`fault-again`), or both times
// inside a handler (`runaway`): the three other ends that have last words.
static struct fwp_mail g_qemu;
static u32 g_asked;

static bool told(const char *word) { return dtb_bootargs_word("thylacine.test-firmware=", word) == DTB_WORD_IS; }

static u32 board_get(u32 at) {
    const u32 v = g_qemu.get(at);
    return at == 0x18u && (told("lost") || (g_asked == 4u && told("unknown"))) ? 1u << 30 : v;      // "empty"
}

static void board_handed_over(void) {
    g_asked++;
    g_qemu.handed_over();
}

static void board_taken_back(void) {
    g_qemu.taken_back();
    volatile u32 *const w = g_qemu.page;
    for (u32 at = 2; at + 4u < FWP_WORDS && w[at] != 0; at += 3u + w[at + 1u] / 4u) {
        if (w[at] == 0x00040016u) {
            w[at + 2u] = 0x80000004u;
            w[at + 3u] = 2u;
        }
        if (w[at] == 0x00040001u) w[at + 3u] |= 0xc0000000u;
        if (w[at] == 0x00048005u && told("refused")) w[at + 3u] = 32u;
    }
}

static bool g_once_more;

void fault_test_behind_the_banner(void) {
    volatile u64 *const nowhere = (volatile u64 *)0xffff999911000000ull;
    if (g_once_more) *nowhere = 0xdeadu;
}

__attribute__((noinline))
__attribute__((no_stack_protector))
static void provoke_an_end(void) {
    const bool runaway = told("runaway");
    g_once_more = runaway || told("fault-again");
    if (!g_once_more && !told("fault")) return;
    volatile u64 *const nowhere = (volatile u64 *)0xffff999900000000ull;
    if (runaway) __asm__ __volatile__("msr tpidr_el1, %0" :: "r"(0xdead000000000000ull));       // as el1_sync_runaway above
    *nowhere = 0xbadu;
}

void fault_test_screen_of_qemu(struct fwp_mail *m) {
    g_qemu = *m;
    m->get = board_get;
    m->handed_over = board_handed_over;
    m->taken_back = board_taken_back;
}
#endif

void fault_test_run(void) {
#if defined(THYLACINE_FAULT_TEST_canary_smash)
    uart_puts("  fault-test: invoking canary_smash...\n");
    provoke_canary_smash();
    uart_puts("FAIL: provoke_canary_smash returned (canary did not fire)\n");
#elif defined(THYLACINE_FAULT_TEST_wxe_violation)
    uart_puts("  fault-test: invoking wxe_violation...\n");
    provoke_wxe_violation();
    uart_puts("FAIL: provoke_wxe_violation returned (W^X did not fire)\n");
#elif defined(THYLACINE_FAULT_TEST_wxe_install_kernel) || \
    defined(THYLACINE_FAULT_TEST_wxe_install_block) || \
    defined(THYLACINE_FAULT_TEST_wxe_install_gib) || \
    defined(THYLACINE_FAULT_TEST_wxe_install_user)
    uart_puts("  fault-test: invoking wxe_install...\n");
    mmu_fault_test_wxe_install();
    uart_puts("FAIL: a W+X leaf was encoded (the encoder check did not fire)\n");
#elif defined(THYLACINE_FAULT_TEST_bti_fault)
    uart_puts("  fault-test: invoking bti_fault...\n");
    provoke_bti_fault();
    uart_puts("FAIL: provoke_bti_fault returned (BTI did not fire)\n");
#elif defined(THYLACINE_FAULT_TEST_kstack_overflow)
    provoke_kstack_overflow();
#elif defined(THYLACINE_FAULT_TEST_kstack_overflow_frame)
    provoke_kstack_shape(kstack_frame_entry);
#elif defined(THYLACINE_FAULT_TEST_kstack_overflow_irq)
    provoke_kstack_shape(kstack_irq_entry);
#elif defined(THYLACINE_FAULT_TEST_kstack_overflow_peer)
    provoke_kstack_overflow_peer();
#elif defined(THYLACINE_FAULT_TEST_kstack_dump_at_top)
    provoke_kstack_shape(kstack_at_top_entry);
#elif defined(THYLACINE_FAULT_TEST_secondary_stack_guard)
    uart_puts("  fault-test: invoking secondary_stack_guard...\n");
    provoke_secondary_stack_guard();
    uart_puts("FAIL: provoke_secondary_stack_guard returned (guard did not fire)\n");
#elif defined(THYLACINE_FAULT_TEST_overflow_stack_guard)
    uart_puts("  fault-test: invoking overflow_stack_guard...\n");
    provoke_overflow_stack_guard();
    uart_puts("FAIL: provoke_overflow_stack_guard returned (guard did not fire)\n");
#elif defined(THYLACINE_FAULT_TEST_bootcpu_idle_guard)
    uart_puts("  fault-test: invoking bootcpu_idle_guard...\n");
    provoke_bootcpu_idle_guard();
    uart_puts("FAIL: provoke_bootcpu_idle_guard returned (guard did not fire)\n");
#elif defined(THYLACINE_FAULT_TEST_recursive_kernel_fault)
    uart_puts("  fault-test: invoking recursive_kernel_fault...\n");
    provoke_recursive_kernel_fault();
    uart_puts("FAIL: provoke_recursive_kernel_fault returned (no fault fired)\n");
#elif defined(THYLACINE_FAULT_TEST_el1_sync_runaway)
    uart_puts("  fault-test: invoking el1_sync_runaway...\n");
    provoke_el1_sync_runaway();
    uart_puts("FAIL: provoke_el1_sync_runaway returned (no fault fired)\n");
#elif defined(THYLACINE_FAULT_TEST_screen_of_qemu)
    provoke_an_end();
#elif defined(THYLACINE_FAULT_TEST_screen_gone)
    // The last words are painted behind all that goes over the wire: a picture that is not there must not cost a line of it.
    struct page *const block = alloc_pages(9, KP_ZERO);
    if (!block) {
        uart_puts("FAIL: no 2 MiB for a picture\n");
        return;
    }
    fwscreen_show_for_test(pa_to_kva(page_to_pa(block)), FWP_WIDTH * 2u);
    fwscreen_lose_for_test();
    extinction("a picture that is not there");
#elif defined(THYLACINE_FAULT_TEST_extinction_peer_chatter)
    uart_puts("  fault-test: invoking extinction_peer_chatter...\n");
    provoke_extinction_peer_chatter();
#elif defined(THYLACINE_FAULT_TEST_machine_off) || defined(THYLACINE_FAULT_TEST_machine_reboot)
    // No fault, and no line of its own: tools/board-boots.py --ends asks the emulator how it ended.
#ifdef THYLACINE_FAULT_TEST_machine_off
    (void)power_write(kproc(), "off", 3);
#else
    (void)power_write(kproc(), "reboot", 6);
#endif
    uart_puts("FAIL: the machine is still there\n");
#elif defined(THYLACINE_FAULT_TEST_el2_trap)
    // From a kernel that came from EL2: the CPU ends there, and tools/board-boots.py --stop reads why.
    uart_puts("  fault-test: invoking el2_trap...\n");
    __asm__ __volatile__("hvc #0" ::: "x0", "x1", "x2", "x3", "memory", "cc");
    uart_puts("FAIL: the HVC came back\n");
#elif defined(THYLACINE_FAULT_TEST_bus_error)
    uart_puts("FAIL: an SError waits since start.S, and nobody has asked\n");
#else
    // No fault test selected — production build.
#endif
}

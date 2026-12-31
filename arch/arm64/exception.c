// ARM64 exception handlers.
//
// vectors.S saves all GP regs + special regs into a struct
// exception_context, then calls into the C handlers below. Each
// handler decides whether to:
//   - Recover (P1-G: IRQ handler returns normally; vectors.S issues
//     KERNEL_EXIT to ERET. Phase 2's page-fault handler will COW etc.).
//   - extinction with a specific diagnostic.
//
// At P1-G the live diagnostics + handlers are:
//   - "kernel stack overflow" — translation/permission fault with
//     FAR inside the boot-stack guard region.
//   - "PTE violates W^X" — permission fault in kernel image area
//     (write to .text/.rodata or exec from .data/.bss).
//   - IRQ — gic_acknowledge → gic_dispatch → gic_eoi.
// All other faults extinction with the raw ESR/FAR/ELR for forensic
// analysis.
//
// Per ARCHITECTURE.md §12.

#include "exception.h"
#include "fault.h"                    // P3-C: arch_fault_handle / fault_info_decode
#include "gic.h"
#include "halls.h"                    // HX-1: per-CPU live-frame tracking for the crash dump
#include "hwdebug.h"                  // 8a-2a: the EL0 hardware-breakpoint verify (EC 0x30 swallow)
#include "kaslr.h"                    // what the image's addresses can be, for the SP test's pins
#include "mmu.h"                      // the ranges the SP test tells apart
#include "uaccess.h"                  // R12-uaccess: kernel-mode user-VA fault-fixup
#include "fwscreen.h"
#include "uart.h"                     // #214: raw banner in the recursion-guard runaway path

#include <thylacine/cons.h>           // #214: cons_tx_claim_for_dump in the runaway path
#include <thylacine/extinction.h>
#include <thylacine/notes.h>          // P6 #3a: NOTE_NAME_SNARE_* constants for proc_fault_terminate
#include <thylacine/page.h>           // KERNEL_DIRECT_MAP_BASE, for the SP test's pins
#include <thylacine/proc.h>           // R12-uaccess: struct Proc for demand-page synth; P6 #3a: proc_fault_terminate
#include <thylacine/sched.h>          // sched_irq_enter
#include <thylacine/smp.h>            // #214: smp_cpu_idx_self for the recursion guard
#include <thylacine/syscall.h>        // P3-Ec: syscall_dispatch
#include <thylacine/thread.h>         // R12-uaccess: current_thread()
#include <thylacine/types.h>

// ---------------------------------------------------------------------------
// Sanity-check the exception_context layout. vectors.S writes by
// fixed byte offsets; if the struct ever drifts these asserts fail
// the build before we miscompare register-saved state at runtime.
// ---------------------------------------------------------------------------

_Static_assert(sizeof(struct exception_context) == EXCEPTION_CTX_SIZE,
               "exception_context size mismatch with EXCEPTION_CTX_SIZE");
_Static_assert(__builtin_offsetof(struct exception_context, regs) == 0,
               "regs[0] must be at offset 0");
_Static_assert(__builtin_offsetof(struct exception_context, sp) == 0xF8,
               "sp must be at offset 0xF8");
_Static_assert(__builtin_offsetof(struct exception_context, elr) == 0x100,
               "elr must be at offset 0x100");
_Static_assert(__builtin_offsetof(struct exception_context, spsr) == 0x108,
               "spsr must be at offset 0x108");
_Static_assert(__builtin_offsetof(struct exception_context, esr) == 0x110,
               "esr must be at offset 0x110");
_Static_assert(__builtin_offsetof(struct exception_context, far) == 0x118,
               "far must be at offset 0x118");

// ---------------------------------------------------------------------------
// ESR_EL1 EC values used directly by the sync-handler dispatch.
// Page-fault classification + handling moved to arch/arm64/fault.{h,c}
// at P3-C; this file dispatches data/instruction aborts there and
// handles the remaining sync exceptions inline.
//
// Per ARM ARM D17.2.40.
// ---------------------------------------------------------------------------

#define ESR_EC_SHIFT       26
#define ESR_EC(esr)        (((esr) >> ESR_EC_SHIFT) & 0x3F)

#define EC_INST_ABORT_LOWER 0x20    /* instruction abort from lower EL */
#define EC_INST_ABORT_SAME 0x21     /* instruction abort from current EL */
#define EC_DATA_ABORT_LOWER 0x24
#define EC_DATA_ABORT_SAME 0x25
#define EC_SP_ALIGN        0x26
#define EC_PC_ALIGN        0x22
#define EC_BTI             0x0D     /* Branch Target Exception (FEAT_BTI) */
#define EC_BRK             0x3C     /* deliberate brk #imm */
#define EC_SVC_AARCH64     0x15     /* svc #imm at EL0 (AArch64) */
#define EC_BREAKPOINT_LOWER 0x30    /* HW breakpoint from lower EL (8a-2) */
#define EC_SOFTSTEP_LOWER   0x32    /* software step from lower EL (8a-2b-2) */
#define EC_WATCHPOINT_LOWER 0x34    /* data watchpoint from lower EL (8a-2b-3) */

// ---------------------------------------------------------------------------
// HX-1: per-CPU live-frame tracking. Each public exception entry point is a
// thin wrapper that records its register frame in the per-CPU Halls slot for
// the duration of the handler, so halls_dump (reached from extinction) reads
// the dying frame without threading ctx through every signature. A normal
// return restores the previous slot; a noreturn extinction inside the handler
// skips the restore, leaving the slot at the dying frame; a BLOCKING handler
// that resumes on another CPU runs its restore there, stranding the slot.
// halls_dump never trusts the raw slot regardless -- HX-I4's plausibility gate
// rejects an implausible slot and falls back to capture-current (see halls.c).
// ---------------------------------------------------------------------------

static void exception_sync_curr_el_impl(struct exception_context *ctx);
static void exception_irq_curr_el_impl(struct exception_context *ctx);
static void exception_sync_lower_el_impl(struct exception_context *ctx);
__attribute__((noreturn))
static void exception_unexpected_impl(struct exception_context *ctx, u64 vector_idx);

// #214: EL1h-sync recursion guard. A fault whose HANDLER faults descends
// forever: every re-entry runs KERNEL_ENTRY on the same stack, and with a
// mapped SP each iteration lands a 288-byte frame and keeps going — past
// the kstack guard (SP arithmetic never faults; stores resume wherever SP
// re-enters mapped territory), scribbling exception frames across physical
// RAM through the directmap until the page tables themselves are eaten.
// Observed end-state on the Pi 400 (#214 autopsy): the TTBR1 L1 table
// overwritten with 'THRD'-magic frames, every CPU's vector fetch then
// faulting at level 1. The classic seed is fault -> extinction ->
// halls_dump faults -> fault -> extinction (extinction.c carries the
// matching re-entrancy guard).
//
// The counter measures SYNCHRONOUS recursion only. A legitimate EL1h-sync
// handler can SLEEP (a kernel-uaccess of a cold demand-paged FILE page
// blocks in 9P — the R12-uaccess → userland_demand_page slow path), and
// independent threads time-sharing this CPU can each be asleep inside
// such a handler — so the raw per-CPU count is NOT bounded by 1 under
// legitimate load (#214 audit F1: three interleaved cold-file uaccess
// sleepers would spuriously hit the cap). The scheduler therefore clears
// this counter at EVERY context switch (exception_sync_depth_reset_this_
// cpu from sched()): a switch proves forward progress, and a genuine
// runaway — fault whose handler faults, synchronously, IRQ-masked —
// never reaches sched(), so its count survives to trip at 3. The reset
// to 0 on successful unwind (rather than decrement) additionally keeps a
// cross-CPU-migrated handler's exit from stranding a foreign increment.
// Residual: a hypothetical recursive chain that UNMASKS IRQs mid-chain
// could be preempt-cleared and evade this guard — the extinction
// re-entrancy guard below still bounds the observed #214 class (its loop
// runs IRQ-masked), and the failure mode of any miss is a spin, not
// corruption.
//
// ARCH 8.12 (syscall bodies run with interrupts ON) does NOT open that
// residual, and the reason is worth stating because the chunk looks like it
// should. The unmask is confined to the SVC BODY -- syscall_dispatch's
// wrapper, not the vector. Kernel fault handling -- what this counter measures
// -- enters through the SEPARATE 0x200 current-EL sync slot, which the wrapper
// never touches and which masks at exception entry, so it runs masked but for one
// stretch: a file fault's last drop of its Burrow (sched_body_begin), which takes no
// sync exception and comes after a read that may have slept, whose switch cleared
// the counter already. (The slot the SVC shares is 0x400, lower-EL sync, whose other
// occupant is EL0 fault handling, which this counter does not measure.) A syscall body that faults enters EL1-sync through the
// normal vector, which masks at exception entry, so the recursive chain this
// guard bounds is masked exactly as before.
//
// The other half of the discriminator survives too: the counter is cleared at
// every context switch, and a syscall body is NON-PREEMPTIBLE
// (Thread.in_syscall), so an IRQ landing in a body does not switch and
// therefore cannot spuriously clear it.
//
// The runaway path deliberately does NOT halls_dump (the dump machinery
// is the likely faulting amplifier): print one raw banner with the frame
// that killed the handler, and park THIS CPU with the stack corpse intact
// for a debugger/QMP autopsy. The banner prints only at exactly DEPTH_MAX:
// if the banner itself faults, the next entry parks silently instead of
// looping through the print. It IS the "EXTINCTION: " ABI line, so it is
// subject to the same two serializers as extinction()'s (extinction.c):
// exactly one emitter per boot -- a PEER holding the console word is
// already dumping, so this CPU parks silent like any loser, while the
// classic seed (extinction -> halls_dump faults -> ... -> here, on the
// SAME cpu) already OWNS the word and may print -- and the console TX
// ring lock (cons_tx_claim_for_dump: bounded raw try-spin, flushes the
// staged ring so stranded diagnostics reach the wire, then HELD FOREVER),
// so a peer's normal write cannot land inside the banner. Both are
// lock-free-or-bounded and never park, per HX-I.
#define EL1_SYNC_DEPTH_MAX 3u
static volatile u8 g_el1_sync_depth[DTB_MAX_CPUS];

void exception_sync_depth_reset_this_cpu(void) {
    unsigned cpu = smp_cpu_idx_self();
    if (cpu < DTB_MAX_CPUS) g_el1_sync_depth[cpu] = 0;
}

__attribute__((noreturn))
static void el1_sync_runaway(unsigned cpu, const struct exception_context *ctx) {
    if (!extinction_console_claim_or_own()) _torpor();   // a peer is dumping: park silent
    // Held forever on success; on a miss emit anyway (torn beats silent) and
    // say so AFTER the line, on extinction()'s exact terms -- the note must not
    // precede the ABI line and must carry no EXTINCTION token at column 0.
    bool ring = cons_tx_claim_for_dump();
    const u64 from = uart_written();
    uart_puts("\nEXTINCTION: el1-sync recursion, cpu ");
    uart_putdec((u64)cpu);
    uart_puts(" elr ");
    uart_puthex64(ctx->elr);
    uart_puts(" esr ");
    uart_puthex64(ctx->esr);
    uart_puts(" far ");
    uart_puthex64(ctx->far);
    uart_puts(" (parked; corpse intact)\n");
    if (!ring)
        uart_puts("  console-ring: NOT held (a peer kept it past the bound; the line above may be torn)\n");
    fwscreen_last(from);                                 // the last thing: nobody handles a fault of it
    _torpor();
}

void exception_sync_curr_el(struct exception_context *ctx) {
    unsigned cpu = smp_cpu_idx_self();
    if (cpu >= DTB_MAX_CPUS) cpu = 0;
    u8 depth = (u8)(g_el1_sync_depth[cpu] + 1u);
    g_el1_sync_depth[cpu] = depth;
    if (depth >= EL1_SYNC_DEPTH_MAX) {
        if (depth == EL1_SYNC_DEPTH_MAX) el1_sync_runaway(cpu, ctx);
        _torpor();
    }

    const struct exception_context *prev = halls_enter_frame(ctx);
    exception_sync_curr_el_impl(ctx);
    halls_leave_frame(prev);

    g_el1_sync_depth[cpu] = 0;
}

// The two bits vectors.S reads SP with, against the ranges they tell apart. A
// tag bit set anywhere else would send a healthy stack's fault to the overflow
// stack and kill the machine; one clear in the range would miss every overflow.
_Static_assert((KSTACK_RANGE_BASE >> KSTACK_RANGE_TAG_BIT) & 1u,
               "the tag bit is set at the bottom of the stack range");
_Static_assert(((KSTACK_RANGE_BASE + KSTACK_RANGE_SIZE - 1u) >> KSTACK_RANGE_TAG_BIT) & 1u,
               "and at the top of it");
_Static_assert(!((KERNEL_DIRECT_MAP_BASE >> KSTACK_RANGE_TAG_BIT) & 1u),
               "the tag bit is clear in the direct map");
_Static_assert(!((VMALLOC_BASE >> KSTACK_RANGE_TAG_BIT) & 1u),
               "and in the MMIO range");
_Static_assert(!(((KASLR_LINK_VA + KASLR_OFFSET_MASK + (1ull << KASLR_ALIGN_BITS)) >>
                  KSTACK_RANGE_TAG_BIT) & 1u),
               "and everywhere KASLR can put the image, whose stacks the boot and idle threads run on");
_Static_assert((1u << KSTACK_USABLE_BIT) == THREAD_KSTACK_SIZE &&
               THREAD_KSTACK_GUARD_SIZE == THREAD_KSTACK_SIZE,
               "a stack's span is two equal halves, so one bit tells the guard from the usable half");

// Its x0 was spent getting here, so the value comes in by hand. Nothing here may
// try to handle the fault that raised this: it could be any fault, taken with
// too little stack left for its frame.
void exception_kstack_overflow(struct exception_context *ctx, u64 overflowed_frame,
                               u64 x0_at_entry) {
    ctx->regs[0] = x0_at_entry;
    // The SP the fault was taken with, or the stack's bottom if that SP had already
    // left it: the frames that overflowed are what the dump should read.
    u64 sp = overflowed_frame + EXCEPTION_CTX_SIZE;
    u64 usable = (sp & ~((u64)THREAD_KSTACK_TOTAL_SIZE - 1u)) + THREAD_KSTACK_GUARD_SIZE;
    halls_anchor_stack(sp > usable ? sp : usable);
    halls_enter_frame(ctx);
    extinction_with_addr("kernel stack overflow (thread stack, caught at the vector)",
                         (uintptr_t)overflowed_frame);
}

void exception_irq_curr_el(struct exception_context *ctx) {
    const struct exception_context *prev = halls_enter_frame(ctx);
    exception_irq_curr_el_impl(ctx);
    halls_leave_frame(prev);
}

void exception_sync_lower_el(struct exception_context *ctx) {
    const struct exception_context *prev = halls_enter_frame(ctx);
    exception_sync_lower_el_impl(ctx);
    halls_leave_frame(prev);
}

void exception_unexpected(struct exception_context *ctx, u64 vector_idx) {
    // F6: the discarded prev + missing leave are safe ONLY because
    // exception_unexpected_impl is noreturn (it always extincts) -- the
    // machine dies before the slot's staleness matters, and halls_dump reads
    // the frame we just set. If this vector group is ever made recoverable
    // (vectors.S flags a future SError-recovery stack), restore save/restore
    // symmetry with the other three wrappers (prev = halls_enter_frame(ctx)
    // ... halls_leave_frame(prev)).
    halls_enter_frame(ctx);
    exception_unexpected_impl(ctx, vector_idx);
}

// ---------------------------------------------------------------------------
// exception_vectors_verify. Without start.S's install a fault before this point
// vectors through a reset-UNKNOWN VBAR_EL1 and wedges with no line, and a
// re-set here would hide that it was missing.
// ---------------------------------------------------------------------------

void exception_vectors_verify(void) {
    u64 vbar;
    __asm__ __volatile__("mrs %0, vbar_el1" : "=r"(vbar));
    if (vbar != (u64)(uintptr_t)_exception_vectors)
        extinction_with_addr("VBAR_EL1 is not the high-VA vector table start.S installs",
                             (uintptr_t)vbar);
}

// ---------------------------------------------------------------------------
// A device that does not answer is told as an SError, later than the access, and the kernel
// runs with those masked: it would come up at the first instruction of the first program, with
// that program's address, or not at all where the boot ends before one. So each step of the boot
// that has touched a device for the first time asks, on the CPU that did.
// ---------------------------------------------------------------------------

void exception_bus_error_look(const char *step) {
    u64 isr;
    __asm__ __volatile__("dsb sy\n isb\n mrs %0, isr_el1" : "=r"(isr) :: "memory");
    if (!(isr & (1ull << 8))) return;                    // ISR_EL1.A
    uart_puts("  bus:  an SError waits, and what came last is: ");
    uart_puts(step);
    uart_puts("\n");
    extinction("a device did not answer the kernel (see the line above)");
}

// ---------------------------------------------------------------------------
// Sync handler at current EL with SPx (the kernel's normal mode).
//
// Page-fault classification (data/instruction aborts) is handed to
// arch_fault_handle in fault.c. Other sync exceptions (alignment, BTI,
// BRK) are handled inline below.
// ---------------------------------------------------------------------------

static void exception_sync_curr_el_impl(struct exception_context *ctx) {
    u64 esr = ctx->esr;
    u64 far = ctx->far;
    u32 ec  = (u32)ESR_EC(esr);

    switch (ec) {
    case EC_DATA_ABORT_SAME:
    case EC_INST_ABORT_SAME: {
        // P3-C: structured fault dispatch. Decode + classify, then hand
        // to arch_fault_handle. The handler either resolves the fault
        // (returns FAULT_HANDLED — ERET resumes the interrupted
        // instruction) or extincts internally with a specific
        // diagnostic. FAULT_UNHANDLED_USER is unreachable here (this
        // handler is wired to the Current EL/SPx vector, never sees
        // lower-EL aborts); P3-E will add `exception_sync_lower_el`
        // with the same dispatcher and the user-mode handling.
        struct fault_info fi;
        fault_info_decode(esr, far, ctx->elr, &fi);

        // R12-uaccess: kernel-mode user-VA fault recovery. SYS_PUTS
        // and similar kernel-mode user-VA dereferences may fault on
        // a translation if the user page is in a VMA but not yet
        // PTE-installed (lazy demand-paging hasn't fired). Pre-R12,
        // these reached arch_fault_handle's "unhandled kernel
        // translation fault" extinction. Now we:
        //   1. Recognize FAR in user half + faulting PC in fixup table.
        //   2. Call userland_demand_page on the current Proc.
        //      userland_demand_page reads vaddr + is_write +
        //      is_instruction only — `from_user` is not inspected,
        //      so the kernel-mode fi is passed through unchanged.
        //      On success the PTE is installed and ERET re-executes
        //      the load.
        //   3. On demand-page failure (no VMA / perm denied / OOM),
        //      transfer control to the fixup label by overwriting
        //      ctx->elr — the fixup label returns -1 to the caller
        //      (e.g. uaccess_load_u8 → -1 → SYS_PUTS returns -1).
        // FAR's user-half check is the only thing distinguishing
        // uaccess from a genuine kernel-pointer-corruption fault
        // (which still extincts via arch_fault_handle below).
        if (!fi.from_user && fi.vaddr < UACCESS_USER_VA_TOP &&
            (fi.is_translation || fi.is_permission || fi.is_access_flag)) {
            u64 fixup_pc = uaccess_fixup_lookup(fi.elr);
            if (fixup_pc != 0) {
                struct Thread *t = current_thread();
                if (t && t->magic == THREAD_MAGIC &&
                    t->proc && t->proc->magic == PROC_MAGIC &&
                    t->proc->as != NULL) {
                    // R12-uaccess F211 close: pass `fi` (kernel-mode
                    // fault) through unchanged rather than
                    // synthesizing from_user=true. userland_demand_page
                    // intentionally ignores from_user; a synthesis
                    // here would leave fi.ec mismatched against
                    // fi.from_user (EC_DATA_ABORT_SAME vs the
                    // EC_DATA_ABORT_LOWER that the rest of the
                    // fault_info contract implies for user-mode
                    // faults). Less synthesis = less to keep
                    // consistent.
                    if (userland_demand_page(t->proc, &fi) == FAULT_HANDLED) {
                        return;   // ERET re-executes the faulting load.
                    }
                }
                // Demand-page failed (no thread / no proc / no VMA /
                // perm denied / OOM). Hand off to the primitive's
                // fixup label so the syscall surface returns -1
                // instead of extincting.
                ctx->elr = fixup_pc;
                return;
            }
        }

        // A bus error taken BY a uaccess instruction is the user's address
        // answering badly -- a device window whose device refused the access
        // -- and not a kernel fault: the same abort, reported synchronously
        // from EL0, costs that Proc a snare:bus, so here it costs the syscall
        // its copy. No page install resolves it, so straight to the fixup.
        //
        // The address is checked where the abort reports one. Where it does
        // not, the PC alone decides, and that is sound because a crossing
        // cannot reach the bus through a kernel address: every instruction in
        // the fixup table is an unprivileged load or store (LDTR/STTR), UAO
        // is never set, and no kernel-half leaf grants EL0 access, so a
        // kernel-half operand takes a permission fault first, which is still
        // fatal. uaccess.fixup_ops_are_unprivileged holds the first of those.
        //
        // An alignment fault stays fatal: a crossing that takes one was handed
        // an address its caller should have refused.
        if (!fi.from_user && fault_is_user_access_bus(&fi)) {
            u64 fixup_pc = uaccess_fixup_lookup(fi.elr);
            if (fixup_pc != 0) {
                ctx->elr = fixup_pc;
                return;
            }
        }

        enum fault_result r = arch_fault_handle(&fi);

        switch (r) {
        case FAULT_HANDLED:
            return;          // ERET resumes the faulting instruction.
        case FAULT_UNHANDLED_USER:
            extinction_with_addr("unhandled user-mode fault (no VMA / SIGSEGV pending)",
                                 (uintptr_t)fi.vaddr);
        case FAULT_USER_BUS:
            // REVENANT: only userland_demand_page (the EL0 / uaccess demand-page
            // path) ever returns FAULT_USER_BUS; arch_fault_handle never does,
            // so this is unreachable here (a uaccess FILE-fault routes through
            // the `== FAULT_HANDLED` fixup branch above, not this switch).
            // Defense-in-depth + -Wswitch completeness: a genuine EL1 abort
            // returning it would be a kernel-side bug -> extinct, don't mask.
            extinction_with_addr("arch_fault_handle returned FAULT_USER_BUS (EL1)",
                                 (uintptr_t)fi.vaddr);
        case FAULT_USER_DYING:
            // Same reasoning: only userland_demand_page returns it.
            extinction_with_addr("arch_fault_handle returned FAULT_USER_DYING (EL1)",
                                 (uintptr_t)fi.vaddr);
        case FAULT_FATAL:
            // Reserved — current arch_fault_handle paths extinct
            // internally. Defense-in-depth.
            extinction_with_addr("arch_fault_handle returned FAULT_FATAL",
                                 (uintptr_t)fi.vaddr);
        }
        // Unreachable (extinction is noreturn); fallthrough silences any
        // future compiler warning if the enum gains new values.
        extinction_with_addr("arch_fault_handle returned unknown result",
                             (uintptr_t)fi.vaddr);
    }

    case EC_SP_ALIGN:
        extinction_with_addr("SP alignment fault", (uintptr_t)far);

    case EC_PC_ALIGN:
        extinction_with_addr("PC alignment fault", (uintptr_t)ctx->elr);

    case EC_BTI:
        // ARMv8.5+ Branch Target Exception. Raised when an indirect
        // branch (br/blr) lands on an instruction that is NOT a `bti
        // j/c/jc` matching PSTATE.BTYPE, IF the target page has
        // PTE_GP=1 AND SCTLR_EL1.BT0=1. Both conditions are set up in
        // start.S + mmu.h at boot. Forging an indirect-call target to
        // bypass the canary would land here on FEAT_BTI hardware.
        extinction_with_addr("BTI fault (indirect branch to non-guarded target)",
                             (uintptr_t)ctx->elr);

    case EC_BRK:
        // Deliberate brk #imm — assertion failure or debug trap.
        // ESR.ISS[15:0] = brk immediate.
        extinction_with_addr("brk instruction (assertion?)",
                             (uintptr_t)ctx->elr);

    default:
        extinction_with_addr("unhandled sync exception (EC in ESR_EL1)",
                             (uintptr_t)esr);
    }
}

// ---------------------------------------------------------------------------
// Catch-all for unexpected vector entries (every entry except sync at
// current EL with SPx, at P1-F). vector_idx is the index 0..15 from
// vectors.S so the diagnostic narrows down which one fired.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// IRQ handler at current EL with SPx.
//
// Acknowledge → dispatch → EOI is the GICv3 single-step flow with
// ICC_CTLR_EL1.EOImode=0. A spurious INTID (1023) skips the dispatch
// AND the EOI per ARM IHI 0069 §3.7.
//
// Returns normally; vectors.S issues KERNEL_EXIT (eret) on return,
// resuming the interrupted code with all GP regs restored.
// ---------------------------------------------------------------------------

static void exception_irq_curr_el_impl(struct exception_context *ctx) {
    (void)ctx;       // available for scheduler use at Phase 2
    u32 intid = gic_acknowledge();
    // INTIDs 1020..1023 are reserved per ARM IHI 0069 §2.2.1 (1023 is
    // explicitly "spurious"; 1020..1022 are also reserved and must not
    // be dispatched or EOI'd). Treat the full range as spurious.
    if (intid >= GIC_NUM_INTIDS && intid <= GIC_INTID_SPURIOUS) {
        return;
    }
    sched_irq_enter();
    gic_dispatch(intid);
    sched_irq_leave();
    gic_eoi(intid);
}

// =============================================================================
// P3-Ea: sync handler for EL0 exceptions.
// =============================================================================
//
// Counterpart to exception_sync_curr_el for EL0 → EL1 sync exceptions.
// Routes through the same arch_fault_handle dispatcher — fault_info_decode
// inspects EC and sets `from_user=true` for EC_DATA_ABORT_LOWER /
// EC_INST_ABORT_LOWER, which routes the user-mode case through
// userland_demand_page (P3-Dc).
//
// On FAULT_HANDLED the function returns normally; vectors.S slot 0x400
// branches to .Lexception_return which ERETs to ELR_EL1 (the faulting
// EL0 instruction).
//
// On FAULT_UNHANDLED_USER (no VMA / permission denied) the handler
// terminates the faulting Proc via proc_fault_terminate(NOTE_NAME_SNARE_*,
// addr) -- the kernel does NOT extinct. Per docs/ERRORS.md (scripture
// e45a571) the snare:* note name family signals the fault kind to the
// uart log, and since gcpark-b to the parent's packed wait as the note's
// POSIX signal (docs/ERRORS.md "Exit-status semantics").
//
// SVC (EC 0x15) routes through syscall_dispatch at v1.0 -- userspace
// syscalls land at P3-Ec; does NOT extinct.
//
// EC_PC_ALIGN / EC_SP_ALIGN / EC_BTI / EC_BRK from EL0 also terminate
// via proc_fault_terminate (snare:align / snare:bti / snare:brk
// respectively).
static void exception_sync_lower_el_impl(struct exception_context *ctx) {
    // 8c-2 (#88): publish THIS EL0-entry frame as the current thread's debug
    // trapframe, so a thread that DETOUR-parks (proc_stop_sleeper_park --
    // the stop-of-a-sleeper) while blocked in a syscall/demand-page sleep has a
    // valid frame for /proc/<pid>/regs. el0_return_stop_check records the frame
    // from its own vector ctx at the RETURN tail, but a detour-parked sleeper is
    // stopped WITHOUT reaching that tail, so devproc_build_regs would read a NULL
    // debug_trapframe and return EPERM (the #88 regression: bt/print on a
    // multi-M Go target whose head thread was sleeping-in-a-syscall at stop-time).
    // The EL0-entry frame is the outermost EL0->EL1 frame, valid on the kstack for
    // the whole syscall/fault -- the correct "ptrace at the syscall boundary" EL0
    // register state. Only read when the thread is fully-stopped (parked); the
    // tail-park path overrides it with its return ctx (same frame for a syscall,
    // fresh for an IRQ-kicked EL0 stop), and the death/resume clears keep NULLing
    // it on the parked lifecycle. Cheap (one store of an in-register ctx to the
    // already-hot current Thread); read-gated on fully-stopped, so a non-debugged
    // Proc never reads its own stale-between-syscalls value.
    struct Thread *cur = current_thread();
    if (cur && cur->magic == THREAD_MAGIC)
        cur->debug_trapframe = ctx;

    u64 esr = ctx->esr;
    u64 far = ctx->far;
    u32 ec  = (u32)ESR_EC(esr);

    switch (ec) {
    case EC_DATA_ABORT_LOWER:
    case EC_INST_ABORT_LOWER: {
        struct fault_info fi;
        fault_info_decode(esr, far, ctx->elr, &fi);
        enum fault_result r = arch_fault_handle(&fi);

        switch (r) {
        case FAULT_HANDLED:
            // #107: the EL0-return tail -- preempt_check_irq ->
            // el0_return_die_check (I-24) -> el0_return_stop_check ->
            // notes_deliver_at_el0_return (DEBUG-FS-DESIGN 4.2) -- now
            // runs at the VECTOR level (vectors.S .Lel0_return), AFTER this
            // handler returns and its halls frame is closed. That clean-frame
            // preempt mirrors the 0x480 IRQ slot and avoids the mid-handler steal
            // hazard (#104). The fault was resolved; ERET (via KERNEL_EXIT)
            // resumes the faulting EL0 instruction, with the die-check + any
            // pending note applied on the way out.
            return;
        case FAULT_UNHANDLED_USER:
            // P6 hardening #3a (scripture e45a571): terminate the
            // faulting Proc with the snare:segv tag; the kernel does
            // NOT extinct. proc_fault_terminate emits a uart
            // diagnostic + calls exits_note(NOTE_NAME_SNARE_SEGV). Parent
            // reaps via wait_pid: raw status 1, packed SIGSEGV.
            // Diagnostic preserves the visibility the prior
            // extinction_with_addr line provided.
            proc_fault_terminate(NOTE_NAME_SNARE_SEGV, (uintptr_t)fi.vaddr);
        case FAULT_USER_BUS:
            // REVENANT / I-36 condition 6 (the dedicated enum value the
            // FAULT_FATAL comment below anticipated): a file-backed
            // (BURROW_TYPE_FILE) demand-page I/O error -- a dead/wedged FS
            // server, or a failed/death-interrupted dev->read while faulting in
            // executable text -- or an abort no page install resolves, an
            // alignment fault or a synchronous external abort on a mapped page
            // (B-1a' audit F17). Terminate the faulting Proc with snare:bus (POSIX
            // SIGBUS for an I/O error on a mapped file), attributable to the
            // faulting VA -- NEVER a silent zero-fill of text, NEVER a kernel
            // extinction. proc_fault_terminate is noreturn (exits()).
            proc_fault_terminate(NOTE_NAME_SNARE_BUS, (uintptr_t)fi.vaddr);
        case FAULT_USER_DYING:
            // The thread's death was pending when the fault went unresolved
            // (I-24): no user-fault line and no snare:* status of its own. A
            // group death is acted on by the vector tail's el0_return_die_check
            // before any EL0 instruction. A committed death (ARCH 8.8.2) is
            // acted on HERE: the tail defers a note while a handler runs or while
            // the user SP is unusable, and the faulting instruction would
            // re-execute into this same fault forever.
            if (!thread_group_death_pending(cur)) notes_fault_dying_latch(cur);
            return;
        case FAULT_FATAL:
            // F3 audit close: FAULT_FATAL's documented contract (per
            // arch/arm64/fault.h) is "kernel-side invariant violation;
            // the dispatcher extincted internally; this return value
            // is reserved for paths that can't extinct from inside."
            // It is NOT "user-mode SIGBUS-class fault". Routing it to
            // snare:bus would silently terminate the offending user
            // Proc while leaving the kernel in the broken state that
            // FAULT_FATAL was meant to surface. Keep extinction so a
            // future arch_fault_handle path returning FAULT_FATAL per
            // the documented contract is escalated, not masked.
            // SIGBUS-class user faults (the v1.x lift) will land via
            // a new dedicated enum value or via FAULT_UNHANDLED_USER
            // with a sub-classification, not by overloading FAULT_FATAL.
            extinction_with_addr("arch_fault_handle returned FAULT_FATAL (EL0)",
                                 (uintptr_t)fi.vaddr);
        }
        // Unknown fault_result from arch_fault_handle is a kernel-side
        // bug (enum grew without this switch updating). Extinct -- the
        // dispatcher itself can't classify the user fault, so we can't
        // attribute a snare:* tag confidently.
        extinction_with_addr("arch_fault_handle returned unknown result (EL0)",
                             (uintptr_t)fi.vaddr);
    }

    case EC_SVC_AARCH64:
        // svc #imm at EL0. P3-Ec: route through syscall_dispatch which
        // reads nr from x8, args from x0..x5, writes return value to
        // x0. SYS_EXITS does not return (kernel exits() + sched()
        // pick another thread). All other syscalls return normally;
        // vectors.S ERETs to EL0 with the result in x0.
        syscall_dispatch(ctx);
        // EL0-return tail runs at the VECTOR level now (vectors.S
        // .Lel0_return), AFTER this handler returns + its halls frame is
        // closed: (1) preempt_check_irq -- the #107 syscall-return preempt, the
        // RW-11 SA-1b wake-preemption consumer, re-added at a CLEAN saved frame
        // mirroring the 0x480 IRQ slot (the #104 deadlock was a per-CPU `cs`
        // TOCTOU in sched(), fixed at the root by masking IRQs before the
        // this_cpu_sched() read -- so this preempt no longer risks the
        // mid-handler steal/leak); (2) el0_return_die_check -- I-24, AFTER the
        // preempt so a Proc group-terminated during the preempt-switch is caught
        // before any EL0 instruction runs; (3) el0_return_stop_check -- the stop
        // park; (4) notes_deliver_at_el0_return -- the P6-pouch-signals async
        // note delivery, after the stop (DEBUG-FS-DESIGN 4.2). SYS_EXITS / a die
        // path do not
        // return here (kernel exits() + sched()).
        return;

    case EC_PC_ALIGN:
        // EL0 PC alignment fault -- terminate Proc with snare:align.
        proc_fault_terminate(NOTE_NAME_SNARE_ALIGN, (uintptr_t)ctx->elr);

    case EC_SP_ALIGN:
        // EL0 SP alignment fault -- terminate Proc with snare:align.
        proc_fault_terminate(NOTE_NAME_SNARE_ALIGN, (uintptr_t)far);

    case EC_BTI:
        // EL0 indirect branch to non-`bti j/c/jc` target -- terminate
        // with snare:bti. On FEAT_BTI hardware this catches the
        // forge-indirect-call leg of a ROP/JOP chain; v1.0 boot is
        // green on QEMU virt which doesn't raise BTI (defense-in-
        // depth for hardware that does).
        proc_fault_terminate(NOTE_NAME_SNARE_BTI, (uintptr_t)ctx->elr);

    case EC_BRK:
        // EL0 brk #imm -- userspace assertion or debug trap, fatal to the
        // Proc. ISS[15:0] is the instruction's immediate: Pouch's abort()
        // executes SNARE_ABORT_BRK_IMM and dies of snare:abort (SIGABRT);
        // every other immediate is snare:brk (SIGTRAP).
        if ((u32)(esr & 0xffffu) == SNARE_ABORT_BRK_IMM)
            proc_fault_terminate(NOTE_NAME_SNARE_ABORT, (uintptr_t)ctx->elr);
        proc_fault_terminate(NOTE_NAME_SNARE_BRK, (uintptr_t)ctx->elr);

    case EC_BREAKPOINT_LOWER:
        // A hardware breakpoint from EL0. Three arms, in order:
        //   (8a-2a) the self-scoped `hwverify` bp -- ELR-matched, swallowed +
        //           disarmed (the empirical delivery witness).
        //   (8a-2b) a real per-Proc debugger breakpoint -- hwdebug_breakpoint_
        //           from_el0 matches ELR against the current Proc's armed table:
        //           a HIT delivers a whole-Proc stop (the thread returns here ->
        //           the EL0-return tail's stop-check parks it; the debugger
        //           learns via /proc/<pid>/wait), and a benign STALE bp (armed
        //           before a detach cleared the table) disables this CPU's debug
        //           regs and resumes the instruction. Either way -> return.
        //   (fatal) only a Proc that was NEVER debugged (no debug_hw) reaches
        //           here; since ONLY the kernel arms a bp (EL0 cannot touch
        //           MDSCR/DBGB*), this is impossible in practice -- terminate
        //           with snare:ill as a defensive backstop.
        if (hwdebug_verify_on_ec(ctx->elr)) return;
        if (hwdebug_breakpoint_from_el0(ctx->elr)) return;
        proc_fault_terminate(NOTE_NAME_SNARE_ILL, (uintptr_t)esr);

    case EC_SOFTSTEP_LOWER:
        // 8a-2b-2: a software-step exception from EL0. hwdebug_singlestep_from_el0
        // handles an armed step (one instruction executed -> disarm SS + re-stop
        // the Proc so the thread re-parks and the debugger reads the advanced PC),
        // or a spurious step (benign: clear SS + resume). It returns false only
        // for a corrupt thread/Proc -- fatal, since EL0 cannot arm MDSCR.SS so a
        // step EC is always kernel-originated.
        if (hwdebug_singlestep_from_el0(ctx->elr)) return;
        proc_fault_terminate(NOTE_NAME_SNARE_ILL, (uintptr_t)esr);

    case EC_WATCHPOINT_LOWER:
        // 8a-2b-3: a data watchpoint from EL0. hwdebug_watchpoint_from_el0 handles
        // an armed wp (deliver the whole-Proc stop; the thread parks at the tail and
        // the debugger reads regs.pc == the accessing instruction) or a spurious/
        // stale wp (benign: disable this CPU's debug regs + resume). It returns false
        // only for a Proc that was never debugged -- fatal, since EL0 cannot arm a wp
        // (MDSCR/DBGW* are EL1-only), so a wp EC is always kernel-originated. FAR
        // carries the faulting VA (imprecise-within-the-block on arm64).
        if (hwdebug_watchpoint_from_el0(ctx->elr, far)) return;
        proc_fault_terminate(NOTE_NAME_SNARE_ILL, (uintptr_t)esr);

    default:
        // Unknown EC from EL0 -- terminate with snare:ill (illegal
        // instruction / unknown sync EC). ESR encoded in the addr
        // slot for forensics.
        proc_fault_terminate(NOTE_NAME_SNARE_ILL, (uintptr_t)esr);
    }
}

static void exception_unexpected_impl(struct exception_context *ctx, u64 vector_idx) {
    // Stash ESR / FAR / ELR / vector_idx into recognizable diagnostic.
    // extinction_with_addr is the closest match in the existing API;
    // we encode the vector index in the message so a developer can
    // tell which vector fired.
    static const char *names[16] = {
        "[Curr EL/SP0] Sync",      "[Curr EL/SP0] IRQ",
        "[Curr EL/SP0] FIQ",       "[Curr EL/SP0] SError",
        "[Curr EL/SPx] Sync",      "[Curr EL/SPx] IRQ",
        "[Curr EL/SPx] FIQ",       "[Curr EL/SPx] SError",
        "[Lower EL a64] Sync",     "[Lower EL a64] IRQ",
        "[Lower EL a64] FIQ",      "[Lower EL a64] SError",
        "[Lower EL a32] Sync",     "[Lower EL a32] IRQ",
        "[Lower EL a32] FIQ",      "[Lower EL a32] SError",
    };
    const char *name = vector_idx < 16 ? names[vector_idx] : "[? vector]";
    (void)ctx;          // ESR/FAR/ELR available if a future handler wants them
    extinction(name);   // halts; never returns
}

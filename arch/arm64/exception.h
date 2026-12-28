// ARM64 exception handling — synchronous fault dispatch + IRQ stub.
//
// At P1-F: the vector table is armed; sync faults route to ESR/FAR
// decode and the first deliberate extinction callers (stack-overflow
// detection on the boot-stack guard page, W^X-violation detection on
// kernel image writes/execs). IRQ / FIQ / SError / lower-EL entries
// all extinction with an index — they're unexpected at this phase
// (no GIC, no userspace yet). GIC + IRQ-driven UART land at P1-G or a
// P1-F-extras chunk; userspace exception entry at Phase 2.
//
// Per ARCHITECTURE.md §12 (interrupt handling).

#ifndef THYLACINE_ARCH_ARM64_EXCEPTION_H
#define THYLACINE_ARCH_ARM64_EXCEPTION_H

// Total size: 31 + 5 = 36 u64s = 288 bytes. Exposed as a constant so
// vectors.S can #include this header (via .S preprocessing) and use
// the same value in `sub sp, sp, #EXCEPTION_CTX_SIZE`.
#define EXCEPTION_CTX_SIZE   288

// What vectors.S reads a kernel SP with. The first bit is set in every address
// of the kernel stack range and in no other address a kernel SP holds; the
// second is set in a stack's usable half and clear in its guard, a stack's span
// being aligned to itself. exception.c pins both against the ranges they test.
#define KSTACK_RANGE_TAG_BIT  44
#define KSTACK_USABLE_BIT     14

#ifndef __ASSEMBLER__

#include <thylacine/types.h>

// State saved on exception entry, to be restored on eret.
//
// LAYOUT IS LOAD-BEARING — vectors.S's KERNEL_ENTRY macro writes
// fields by byte offset. _Static_asserts in exception.c verify the
// offsets match. If you reorder fields here, fix vectors.S in the
// same commit.
struct exception_context {
    u64 regs[31];   // x0..x30 (lr is x30)
    u64 sp;         // SP_EL0 at fault (irrelevant for current-EL faults but saved for symmetry)
    u64 elr;        // ELR_EL1 (faulting / interrupted PC)
    u64 spsr;       // SPSR_EL1 (process state at fault)
    u64 esr;        // ESR_EL1 (exception syndrome)
    u64 far;        // FAR_EL1 (faulting address; valid for translation / alignment faults)
};

// SPSR_EL1.SS (bit 21), the software-step state the eret installs. It is the
// kernel's step machine, never part of a saved user context (DEBUG-FS-DESIGN 5.5).
#define SPSR_EL1_SS (1ull << 21)

// SPSR_EL1.BTYPE (bits 11:10), the branch type BTI checks the next instruction
// against. An IRQ can arrive between an indirect branch and its target, so a
// note handler's entry clears it; the saved context keeps it (ARCH 7.6.4).
#define SPSR_EL1_BTYPE (3ull << 10)

// start.S installs VBAR_EL1: on the boot CPU at the vectors' PA before its
// first C call, then at the high VA before boot_main; on a secondary at the
// high VA before per_cpu_main (its earlier C, the frameless
// mmu_program_this_cpu, runs with none). boot_main and per_cpu_main call this
// to extinct if the value is anything but the high-VA vector table.
void exception_vectors_verify(void);

// Ends the boot when a bus error waits on this CPU, and says behind which step.
void exception_bus_error_look(const char *step);

// C handlers called by vectors.S. The vector table is laid out as
// 4 "EL source" groups × 4 "exception type" entries each = 16 total.
//
// At P1-G we route:
//   - Current-EL-SPx Sync     → exception_sync_curr_el
//   - Current-EL-SPx IRQ      → exception_irq_curr_el (P1-G)
//   - All other 14 entries    → exception_unexpected
//
// (Lower-EL and Current-EL-SP0 entries are unexpected at this phase
// — no userspace yet, kernel always uses SP_EL1. Phase 2 wires up
// the lower-EL group when userspace lands.)
__attribute__((noreturn))
void exception_unexpected(struct exception_context *ctx, u64 vector_idx);

void exception_sync_curr_el(struct exception_context *ctx);

// P3-Ea: sync handler for exceptions taken from EL0 (userspace).
//
// Routes data/instruction aborts through `arch_fault_handle`'s user-mode
// dispatch path (P3-Dc demand paging). On FAULT_HANDLED returns
// normally — vectors.S slot 0x400 ERETs via .Lexception_return,
// resuming the faulting EL0 instruction.
//
// SVC (EC 0x15) extincts at v1.0; P3-Ec adds the real syscall dispatcher.
//
// All other EC values extinct with a recognizable diagnostic.
void exception_sync_lower_el(struct exception_context *ctx);

// IRQ handler at current EL with SPx (the kernel's normal mode).
// Acknowledges via gic_acknowledge, dispatches to the registered
// handler via gic_dispatch, then issues gic_eoi. Returns normally —
// vectors.S resumes via KERNEL_EXIT after this returns. ctx is
// available for handlers that need to inspect interrupted state
// (e.g., scheduler tick observing PSTATE for preemption decisions
// at Phase 2).
void exception_irq_curr_el(struct exception_context *ctx);

// #214 audit F1: clear this CPU's EL1h-sync recursion-depth counter.
// Called by the scheduler at every context switch: a switch proves the
// handler chain on this CPU is making progress (a genuine runaway
// faults synchronously and never reaches sched()), so interleaved
// SLEEPING handlers -- kernel-uaccess demand paging blocks in 9P --
// cannot accumulate a false park.
void exception_sync_depth_reset_this_cpu(void);

// vectors.S: the vector table VBAR_EL1 points at, and the terminal park every
// unrecoverable path ends in.
extern char _exception_vectors[];
void _torpor(void) __attribute__((noreturn));

// vectors.S found SP in a thread stack's guard and built this frame on the CPU's
// overflow stack. overflowed_frame is where the frame would have gone.
__attribute__((noreturn))
void exception_kstack_overflow(struct exception_context *ctx, u64 overflowed_frame,
                               u64 x0_at_entry);

#endif // __ASSEMBLER__

#endif // THYLACINE_ARCH_ARM64_EXCEPTION_H

// ARM64 exception vector table.
//
// 16 entries × 0x80 bytes each = 0x800 (2 KiB). Base must be 0x800-
// aligned (VBAR_EL1 holds bits [63:11]; bits [10:0] read as zero).
//
// Vector layout (per ARM ARM D1.10):
//
//   Offset  EL source              Exception type
//   ------  ---------------------  ---------------
//   0x000   Current EL with SP_EL0  Synchronous   (unexpected — see below)
//   0x080   Current EL with SP_EL0  IRQ            (unexpected — see below)
//   0x100   Current EL with SP_EL0  FIQ            (unexpected)
//   0x180   Current EL with SP_EL0  SError         (unexpected)
//   0x200   Current EL with SP_ELx  Synchronous   ← LIVE: kernel sync faults
//   0x280   Current EL with SP_ELx  IRQ            ← LIVE: kernel IRQs
//   0x300   Current EL with SP_ELx  FIQ            (unexpected)
//   0x380   Current EL with SP_ELx  SError         (unexpected)
//   0x400   Lower EL using AArch64  Synchronous   ← LIVE: EL0 sync / SVC
//   0x480   Lower EL using AArch64  IRQ            ← LIVE: EL0 IRQs
//   0x500   Lower EL using AArch64  FIQ            (unexpected)
//   0x580   Lower EL using AArch64  SError         (unexpected)
//   0x600   Lower EL using AArch32  Synchronous   (we don't run AArch32)
//   0x680   Lower EL using AArch32  IRQ            (we don't run AArch32)
//   0x700   Lower EL using AArch32  FIQ            (we don't run AArch32)
//   0x780   Lower EL using AArch32  SError         (we don't run AArch32)
//
// SPSel discipline (P5-el1h-kernel; ARCHITECTURE.md §12.1, invariant
// I-21). The kernel runs UNIFORMLY at EL1h — PSTATE.SPSel=1 at all
// times, sp = SP_EL1 = the running thread's own kernel stack. There is
// no EL1t kernel mode and no separate per-CPU exception stack.
//
// Exception entry from the kernel (EL1) keeps SPSel=1 and dispatches
// to the SP_ELx group (0x200 sync / 0x280 IRQ); KERNEL_ENTRY's
// `sub sp, ...` builds the register frame on the same per-thread
// kernel stack the interrupted code was using. Exception entry from
// EL0 hardware-switches to SP_EL1 (= the thread's kernel stack) and
// dispatches to the lower-EL group (0x400 / 0x480). The "Current EL
// with SP_EL0" group (0x000 / 0x080) is UNREACHABLE: the kernel never
// runs at EL1t, so an exception arriving there means SPSel was somehow
// cleared — a soundness violation, routed to the unexpected-vector
// diagnostic.
//
// Because exception frames live on the per-thread kernel stack, they
// travel with the thread across a context switch or a cross-CPU
// migration — there is no per-CPU exception-stack locality to break.
// This is what makes SMP work-stealing of a mid-exception thread
// sound; the former P2-Cc EL1t model could not (a thread's exception
// frame was on a per-CPU stack it could not carry).
//
// The IRQ slots call exception_irq_curr_el then (P2-Bc) preempt_check_irq,
// then resume the interrupted code via the shared .Lexception_return
// trampoline (KERNEL_EXIT lives there to keep each slot ≤ 0x80 bytes;
// `.L` prefix keeps it out of the symbol table). preempt_check_irq is a
// C function that consults g_need_resched (set by sched_tick when the
// current thread's slice expired) and may call sched() to context-
// switch — sched()'s save captures the C-stack state of
// preempt_check_irq's invocation, so when the formerly-current thread
// is eventually resumed, control flows back through the
// preempt_check_irq frame, into vectors.S, and through KERNEL_EXIT to
// eret the IRQed instruction. KERNEL_EXIT runs at EL1h (the only kernel
// mode), so its `msr sp_el0` always writes the non-current bank — the
// architecturally well-defined form.
//
// A thread's stack overflows into address space with nothing behind it, and
// what lies below that may be just as empty, so KERNEL_ENTRY could descend
// through it for as long as SP lasts, storing nothing and printing nothing. The
// 0x200 slot therefore reads SP before it stores anything: el1h_sync. A frame
// that would land in a guard goes on this CPU's overflow stack, and that CPU
// never returns. The other sync and IRQ slots need no test of their own: a frame
// they start in a guard faults at its first store, and that fault comes here.
//
// The boot and idle stacks live in the image, each with a one-page guard and
// mapped BSS below it. There a recursive fault still descends through the guard
// and lands in that BSS, and the C-side depth guard in exception.c
// (exception_sync_curr_el) parks the CPU (#214: such a descent once scribbled
// frames across RAM through the direct map on the Pi 400). A wild SP that is
// nowhere at all still recurses store-free below the C layer: harmless to
// memory, but that CPU spins.

#include "exception.h"

.section ".text", "ax"

// ---------------------------------------------------------------------------
// KERNEL_ENTRY — save GP regs + special regs onto the current stack.
//
// Layout matches struct exception_context:
//   sp+0x000:  x0, x1
//   sp+0x010:  x2, x3
//   ...
//   sp+0x0E0:  x28, x29
//   sp+0x0F0:  x30, sp_el0
//   sp+0x100:  elr_el1, spsr_el1
//   sp+0x110:  esr_el1, far_el1
// Total: 0x120 = 288 bytes (matches EXCEPTION_CTX_SIZE).
// ---------------------------------------------------------------------------

.macro KERNEL_SAVE
    stp     x0,  x1,  [sp, #0x000]
    stp     x2,  x3,  [sp, #0x010]
    stp     x4,  x5,  [sp, #0x020]
    stp     x6,  x7,  [sp, #0x030]
    stp     x8,  x9,  [sp, #0x040]
    stp     x10, x11, [sp, #0x050]
    stp     x12, x13, [sp, #0x060]
    stp     x14, x15, [sp, #0x070]
    stp     x16, x17, [sp, #0x080]
    stp     x18, x19, [sp, #0x090]
    stp     x20, x21, [sp, #0x0A0]
    stp     x22, x23, [sp, #0x0B0]
    stp     x24, x25, [sp, #0x0C0]
    stp     x26, x27, [sp, #0x0D0]
    stp     x28, x29, [sp, #0x0E0]
    mrs     x10, sp_el0
    stp     x30, x10, [sp, #0x0F0]
    mrs     x11, elr_el1
    mrs     x12, spsr_el1
    stp     x11, x12, [sp, #0x100]
    mrs     x13, esr_el1
    mrs     x14, far_el1
    stp     x13, x14, [sp, #0x110]
.endm

.macro KERNEL_ENTRY
    sub     sp, sp, #EXCEPTION_CTX_SIZE
    KERNEL_SAVE
.endm

// KERNEL_EXIT — mirror of KERNEL_ENTRY; the live shared recoverable-exit
// path (via .Lexception_return) for the sync + IRQ slots (0x200/0x280/
// 0x400/0x480). It is the single most load-bearing exit in the kernel:
// every syscall-return, IRQ-return, and EL0-fault-return passes through it.
// It is ALWAYS reached IRQ-masked (hardware masks DAIF on entry; no handler
// unmasks in a way live here -- sched()'s irqsave/restore re-masks, and
// cpu_switch_context preserves DAIF), and it installs elr/spsr from the
// saved frame in the same masked instant it erets -- so unlike the #713
// trampoline bug, there is no interruptible ELR-set..eret window here.
.macro KERNEL_EXIT
    ldp     x11, x12, [sp, #0x100]
    msr     elr_el1, x11
    msr     spsr_el1, x12
    ldp     x30, x10, [sp, #0x0F0]
    msr     sp_el0, x10
    ldp     x28, x29, [sp, #0x0E0]
    ldp     x26, x27, [sp, #0x0D0]
    ldp     x24, x25, [sp, #0x0C0]
    ldp     x22, x23, [sp, #0x0B0]
    ldp     x20, x21, [sp, #0x0A0]
    ldp     x18, x19, [sp, #0x090]
    ldp     x16, x17, [sp, #0x080]
    ldp     x14, x15, [sp, #0x070]
    ldp     x12, x13, [sp, #0x060]
    ldp     x10, x11, [sp, #0x050]
    ldp     x8,  x9,  [sp, #0x040]
    ldp     x6,  x7,  [sp, #0x030]
    ldp     x4,  x5,  [sp, #0x020]
    ldp     x2,  x3,  [sp, #0x010]
    ldp     x0,  x1,  [sp, #0x000]
    add     sp, sp, #EXCEPTION_CTX_SIZE
    eret
.endm

// VEC_UNEXPECTED — boilerplate for entries that aren't expected to
// fire at P1-F. Calls exception_unexpected(ctx, idx); never returns.
.macro VEC_UNEXPECTED idx
    KERNEL_ENTRY
    mov     x0, sp
    mov     x1, #\idx
    bl      exception_unexpected
    b       _torpor                   // unreached; silences the assembler
.endm

// ---------------------------------------------------------------------------
// The vector table itself. Each entry must fit in 0x80 bytes (32
// instructions). KERNEL_ENTRY is ~24 instructions; +4 for dispatch +
// safety branch fits in 32.
// ---------------------------------------------------------------------------

.align 11    /* 0x800 alignment per ARM ARM */
.globl _exception_vectors
.type _exception_vectors, %function
_exception_vectors:

    // ------------------------------------------------------------------
    // Current EL with SP_EL0 — UNREACHABLE under the uniform-EL1h kernel
    // model (P5-el1h-kernel; ARCHITECTURE.md §12.1, invariant I-21).
    //
    // The kernel runs uniformly at EL1h (PSTATE.SPSel=1, sp = SP_EL1 =
    // the running thread's kernel stack). An exception taken at the
    // current EL while SPSel=0 therefore means PSTATE.SPSel was somehow
    // cleared — a soundness violation, not a normal control path. Both
    // slots route to the unexpected-vector diagnostic (KERNEL_ENTRY runs
    // on SP_EL1, which hardware selects on entry regardless), which
    // extincts with the vector index so the failure is loud + greppable.
    //
    // The former P2-Cc design ran normal kernel code at EL1t and made
    // these the live kernel-exception entries; P5-el1h-kernel moved the
    // kernel to uniform EL1h, so kernel exceptions now always enter via
    // the SP_ELx group (0x200 / 0x280) below.
    // ------------------------------------------------------------------
    .org _exception_vectors + 0x000      /* Sync EL1t — must not happen */
    VEC_UNEXPECTED 0

    .org _exception_vectors + 0x080      /* IRQ EL1t — must not happen */
    VEC_UNEXPECTED 1

    .org _exception_vectors + 0x100      /* FIQ */
    VEC_UNEXPECTED 2

    .org _exception_vectors + 0x180      /* SError */
    VEC_UNEXPECTED 3

    // ------------------------------------------------------------------
    // Current EL with SP_ELx — the kernel-exception group. Under the
    // uniform-EL1h kernel model (P5-el1h-kernel) the kernel always runs
    // at EL1h, so EVERY exception taken while in the kernel dispatches
    // here: 0x200 for a synchronous fault (page fault, alignment, BTI,
    // BRK, kernel-mode uaccess fault), 0x280 for an IRQ. KERNEL_ENTRY
    // builds the register frame on the interrupted thread's own kernel
    // stack (SP_EL1). KERNEL_EXIT / .Lexception_return restores it and
    // erets — staying at EL1h for a kernel→kernel return.
    // ------------------------------------------------------------------
    .org _exception_vectors + 0x200      /* Sync */
    b       el1h_sync                  /* the SP test and the frame exceed 0x80 bytes */

    .org _exception_vectors + 0x280      /* IRQ — recoverable */
    KERNEL_ENTRY
    mov     x0, sp
    bl      exception_irq_curr_el
    bl      preempt_check_irq            /* P2-Bc: maybe context-switch */
    b       .Lexception_return           /* shared KERNEL_EXIT trampoline (local) */

    .org _exception_vectors + 0x300      /* FIQ */
    VEC_UNEXPECTED 6

    .org _exception_vectors + 0x380      /* SError */
    VEC_UNEXPECTED 7

    // ------------------------------------------------------------------
    // Lower EL using AArch64 — userspace.
    //
    // P3-Ea: sync (0x400) routes EL0 page faults through
    // exception_sync_lower_el → arch_fault_handle → userland_demand_page
    // (P3-Dc demand paging). On FAULT_HANDLED the trampoline ERETs to
    // resume the faulting EL0 instruction. SVC stubs extinct at v1.0;
    // P3-Ec adds the syscall dispatcher.
    //
    // IRQ (0x480) reuses exception_irq_curr_el — same GIC ack→dispatch→
    // EOI flow regardless of EL source. KERNEL_ENTRY captures SP_EL0
    // (the user's stack at fault) for the saved context. Both slots then take
    // the one EL0-return tail, .Lel0_return (#964: an IRQ return delivers
    // notes, so a thread that never traps still takes them).
    //
    // FIQ + SError still extinct (no FIQ source online; SError indicates
    // hardware-level corruption that v1.0 can't recover from cleanly).
    // ------------------------------------------------------------------
    .org _exception_vectors + 0x400      /* Sync from EL0 */
    KERNEL_ENTRY
    mov     x0, sp
    bl      exception_sync_lower_el
    b       .Lel0_return                 /* #107: clean-frame preempt + die-check + stop + notes, then ERET */

    .org _exception_vectors + 0x480      /* IRQ from EL0 */
    KERNEL_ENTRY
    mov     x0, sp
    bl      exception_irq_curr_el
    b       .Lel0_return                 /* #964: the same tail, notes leg included */

    .org _exception_vectors + 0x500
    VEC_UNEXPECTED 10

    .org _exception_vectors + 0x580
    VEC_UNEXPECTED 11

    // ------------------------------------------------------------------
    // Lower EL using AArch32 — we don't run AArch32 code anywhere.
    // ------------------------------------------------------------------
    .org _exception_vectors + 0x600
    VEC_UNEXPECTED 12

    .org _exception_vectors + 0x680
    VEC_UNEXPECTED 13

    .org _exception_vectors + 0x700
    VEC_UNEXPECTED 14

    .org _exception_vectors + 0x780
    VEC_UNEXPECTED 15

    .org _exception_vectors + 0x800
.size _exception_vectors, . - _exception_vectors

// ---------------------------------------------------------------------------
// el1h_sync -- the 0x200 slot, under a symbol of its own so a dump names it: file
// local, like .Lexception_return, and for that reason. Nothing is free yet to test
// SP with, so x0
// travels inside SP for three instructions: SP holds frame + x0, x0 holds the
// frame, and the two subtractions at 1: undo it. Testing the frame's address,
// not SP's, catches a frame that would straddle the guard before any store, so
// ELR and FAR still name the fault that got here.
// ---------------------------------------------------------------------------
el1h_sync:
    sub     sp, sp, #EXCEPTION_CTX_SIZE
    add     sp, sp, x0                   /* sp = frame + x0 */
    sub     x0, sp, x0                   /* x0 = frame */
    tbz     x0, #KSTACK_RANGE_TAG_BIT, 1f
    tbz     x0, #KSTACK_USABLE_BIT, el1h_sync_overflow
1:  sub     x0, sp, x0                   /* x0 = x0 at entry */
    sub     sp, sp, x0                   /* sp = frame */
    KERNEL_SAVE
    mov     x0, sp
    bl      exception_sync_curr_el
    b       .Lexception_return           /* R12-uaccess: see 0x000 slot. */

// This CPU is finished, so EL0's two thread registers can carry what the frame
// needs: nothing returns to the thread they belong to. The slot arithmetic is
// (cpu + 1) * SECONDARY_STACK_SLOT_SIZE, the top of this CPU's slot, with the
// literals smp.h pins.
el1h_sync_overflow:
    msr     tpidr_el0, x0                /* the frame that had nowhere to go */
    sub     x0, sp, x0                   /* x0 at entry */
    msr     tpidrro_el0, x0
    mrs     x0, mpidr_el1
    and     x0, x0, #7
    add     x0, x0, #1
    add     x0, x0, x0, lsl #2
    lsl     x0, x0, #12
    mov     sp, x0
    adrp    x0, g_overflow_stacks
    add     x0, x0, :lo12:g_overflow_stacks
    add     sp, sp, x0
    KERNEL_ENTRY
    mov     x0, sp
    mrs     x1, tpidr_el0
    mrs     x2, tpidrro_el0
    bl      exception_kstack_overflow
    b       _torpor                      /* unreached */

// ---------------------------------------------------------------------------
// .Lexception_return — shared trampoline for recoverable exception paths.
//
// Each vector slot is capped at 0x80 bytes (32 instructions). KERNEL_ENTRY
// is ~25 instructions; KERNEL_EXIT is ~23. The combined sequence
// (entry + handler call + exit) is 50+ instructions, well over the budget.
// We factor KERNEL_EXIT into this trampoline so any recoverable slot fits
// as: KERNEL_ENTRY + mov x0,sp + bl handler + b .Lexception_return = 28
// instructions.
//
// **Local label** (`.L` prefix; not exposed in the symbol table). This
// prevents accidental control transfer from outside the vector path —
// branching to `_exception_return` as a global would let any kernel
// caller invoke KERNEL_EXIT on whatever happens to sit on the current
// SP, ERETing to attacker-controllable ELR_EL1 + SPSR_EL1. Phase 2's
// recoverable sync-fault paths (page-fault COW, etc.) will branch here
// from within vectors.S the same way the IRQ slot does — no need for
// a global symbol.
//
// The trampoline doesn't peek at SP_EL0 / x0 — it restores everything
// KERNEL_ENTRY saved, then ERETs to ELR_EL1 with SPSR_EL1.
// ---------------------------------------------------------------------------
.section ".text", "ax"

// ---------------------------------------------------------------------------
// .Lel0_return — the EL0-return tail of both lower-EL slots. The 0x400 slot
// (#107) branches here AFTER exception_sync_lower_el returns and its HX-1 halls
// frame is closed (the wrapper ran halls_leave_frame); the 0x480 slot (#964)
// after exception_irq_curr_el has acked, dispatched and EOIed with IRQs masked
// and closed its frame. Either way this is a CLEAN saved frame with no live C
// handler on the stack and no kernel lock held, which is what the notes leg
// requires (ARCH 7.6.4). The sync slot arrives ONLY from the recoverable
// returns (SVC-return, FAULT_HANDLED); the terminating fault paths are noreturn
// and never arrive. Until #964 the IRQ slot ran the first three legs and
// skipped the notes leg, so a thread that never trapped never took a note.
//
// Ordering (preempt BEFORE die-check):
//   1. preempt_check_irq — the syscall/fault-return wake-preempt (RW-11 SA-1b,
//      the #60 latency win). A sched() inside it saves THIS trampoline's frame,
//      so a thread preempted + stolen here resumes at a clean frame (never
//      mid-C-handler) and sched() reads its per-CPU state under the entry mask
//      (#107 sched.c fix) — no stale-cs handoff leak (the #104 deadlock).
//   2. el0_return_die_check — I-24 group-terminate self-exit (noreturn if so),
//      AFTER the preempt so a Proc group-terminated during the preempt-switch is
//      caught before any EL0 instruction runs.
//   3. el0_return_stop_check(ctx = sp) — I-39 / job-control stop park, AFTER the
//      die-check (death wins) and BEFORE the notes (a stop wins over a note, and a
//      note latched during the stop is taken as it clears; DEBUG-FS-DESIGN 4.2).
//   4. notes_deliver_at_el0_return(ctx = sp) — P6-pouch-signals async delivery,
//      the last C call (it asserts the #713 mask); sp still points at the
//      KERNEL_ENTRY trapframe here. On an IRQ return it can stop EL0 at any
//      instruction, which the whole-context save already covers (7.6.4).
// ---------------------------------------------------------------------------
.Lel0_return:
    bl      preempt_check_irq
    bl      el0_return_die_check
    mov     x0, sp                       /* 8a-1c: x0 := the EL0 trapframe (SP == trapframe base here) */
    bl      el0_return_stop_check        /* 8a-1b-beta I-39: park if a stop is pending (AFTER the die-check -- death wins) */
    mov     x0, sp
    bl      notes_deliver_at_el0_return  /* AFTER the stop (DEBUG-FS-DESIGN 4.2); the #713 assert */
    b       .Lexception_return

.Lexception_return:
    KERNEL_EXIT

// ---------------------------------------------------------------------------
// The first entry to EL0 (thread-model C7, F-7). Every thread's first EL0
// instruction is reached the way every later one is: from a saved EL0 frame,
// through the EL0-return tail -- the preempt check, the die-check, the stop leg
// and the notes leg -- and KERNEL_EXIT. A thread born into a stopped Proc
// therefore parks before its first instruction, one born into a dying group
// dies, and a note pending at its birth is met there; a first entry that erets
// straight from registers runs EL0 code until its first trap. Three shapes
// build the frame, and all take the one tail:
//
//   thread_user_trampoline -- the first switch-in of a thread whose frame its
//       creator built at the top of its kstack: a spawned thread
//       (thread_alloc_user: a fresh frame of zeros, ELR = entry, SP_EL0 = sp,
//       x0 = arg) and a forked one (thread_alloc_forked: the parent's frame,
//       x0 = 0, its own sp). Restoring a copied frame and starting a fresh one
//       are the same act here.
//   userland_enter -- a kernel-entry thread's first eret (an exec thunk): the
//       frame takes the top of the kstack, over the caller's frames, and is
//       built by el0_birth_frame_init, as a fresh thread's is.
//   userland_enter_held -- userland_enter's held twin (DEBUG-FS-DESIGN 5f),
//       whose stop leg is the birth park.
//
// They live HERE, not in context.S, because they end in .Lel0_return, a LOCAL
// label: no kernel caller outside this file can eret on whatever sits on the
// current SP, and reusing the one audited exit beats a second hand-rolled one
// on the tree's most load-bearing path. KERNEL_EXIT loads every GPR from the
// frame, so a fresh frame of zeros is the guarantee the old register sweeps
// gave: no kernel register state crosses into EL0.
//
// DAIF: every tail leg runs masked and KERNEL_EXIT inherits the mask (#713; the
// stop and notes legs assert it). The trampoline arrives masked (sched()
// switches under irqsave and cpu_switch_context preserves DAIF) and re-masks
// locally anyway, so the property does not lean on a caller's discipline. The
// two enter functions are called from C with IRQs on: the frame is built
// unmasked, then everything is masked for the tail.
// ---------------------------------------------------------------------------

// Leave the caller's frames and build a fresh EL0 frame at the top of the
// kstack: x0 = entry_pc, x1 = user_sp on entry; sp = the frame afterwards.
// SP_EL1 after the eret is where every later EL0 entry of the thread lands its
// frame, so whatever is still under it here stays under every syscall for the
// thread's life. The caller never gets control back, and what it was given is
// in registers: its frames are dead, and an interrupt between the two sp writes
// may already overwrite them. A kstack is aligned to its own span (exception.c
// asserts it), so the top comes from sp alone; the - 1 keeps an sp that is at
// the top there. x29 = 0 ends a backtrace here: the records above are gone.
.macro EL0_FIRST_FRAME
    mov     x2, sp
    sub     x2, x2, #1
    orr     x2, x2, #((1 << (KSTACK_USABLE_BIT + 1)) - 1)
    add     x2, x2, #1
    mov     sp, x2
    mov     x29, xzr
    sub     sp, sp, #EXCEPTION_CTX_SIZE
    mov     x2, x1                       /* user_sp */
    mov     x1, x0                       /* entry_pc */
    mov     x0, sp                       /* the frame */
    bl      el0_birth_frame_init
.endm

// ctx.sp is the frame: the switch-in's `ret` lands here on the stack its
// creator built, and the tail's C calls run below the frame, unable to
// disturb it.
.globl thread_user_trampoline
.type thread_user_trampoline, %function
thread_user_trampoline:
    bti     c
    /* Release the run-tree lock prev held when switching to us -- the
     * discipline every trampoline and the sched() resume path share. */
    bl      sched_finish_task_switch
    msr     daifset, #0xf
    b       .Lel0_return
.size thread_user_trampoline, . - thread_user_trampoline

.globl userland_enter
.type userland_enter, %function
userland_enter:
    bti     c
    EL0_FIRST_FRAME
    msr     daifset, #0xf
    b       .Lel0_return
.size userland_enter, . - userland_enter

// ---------------------------------------------------------------------------
// userland_enter_held -- the birth hold (DEBUG-FS-DESIGN 5f; I-39). The first
// EL0 entry of a SPAWN_DEBUG_HELD child: x0 = entry_pc, x1 = user_sp; never
// returns. The held spawn thunk calls it where every other spawn calls
// userland_enter.
//
// The same frame as userland_enter's and the same tail, but its stop leg is
// the birth park, which also holds while the child is held. A debugger that
// converts the hold therefore finds a real saved frame (regs reads the entry, a
// regs write lands in the frame, a step arms SPSR.SS in it), and KERNEL_EXIT
// erets from that frame when the child is released. It spells the tail out
// rather than branching to .Lel0_return, whose stop leg is the plain stop
// check.
//
// The birth park comes before the notes leg, as the stop check does at the
// sync tail (DEBUG-FS-DESIGN 4.2): neither park ends for a latched interrupt
// (5g), and the notes leg takes the note as the park returns. The tail is
// straight-line; the notes leg's own re-passes are bounded by its budget.
// ---------------------------------------------------------------------------
.globl userland_enter_held
.type userland_enter_held, %function
userland_enter_held:
    bti     c
    EL0_FIRST_FRAME
    msr     daifset, #0xf
    bl      preempt_check_irq
    bl      el0_return_die_check         /* I-24: noreturn if the Proc is group-terminating */
    mov     x0, sp
    bl      el0_birth_park               /* parks while held or stopped (AFTER the die-check) */
    mov     x0, sp
    bl      notes_deliver_at_el0_return  /* AFTER the park (DEBUG-FS-DESIGN 4.2); the #713 assert */
    b       .Lexception_return
.size userland_enter_held, . - userland_enter_held

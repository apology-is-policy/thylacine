// Halls of Extinction -- Tier-1 crash dump (HX-1).
//
// When the kernel dies, that boot's lineage is extinct (see
// kernel/extinction.c). The Halls record the fallen: at the fatal moment,
// capture everything hard or impossible to obtain after the fact --
// registers, a frame-pointer backtrace, a stack hexdump, the KASLR slide --
// and UART it under a greppable "HALLS:" prefix, AFTER the "EXTINCTION: "
// ABI line (TOOLING.md section 10) and BEFORE _torpor().
//
// Design scripture: docs/HALLS-OF-EXTINCTION.md. As-built: docs/reference.
//
// AUDIT-TRIGGER SURFACE (CLAUDE.md / ARCHITECTURE.md section 25.4: exception
// entry). The per-CPU live-frame pointer is set/restored by the exception
// entry C handlers; the dump reads the saved register frame and walks a
// live stack. Invariants HX-I1 (re-entrancy guard) + HX-I2 (bounded,
// sanity-gated fp walk) keep a dump that faults from looping or recursing.

#ifndef THYLACINE_ARCH_ARM64_HALLS_H
#define THYLACINE_ARCH_ARM64_HALLS_H

#include <thylacine/types.h>

struct exception_context;

// Tier-1 crash dump. Called from extinction()/extinction_with_addr() AFTER
// the "EXTINCTION: <msg>" line, BEFORE _torpor(). `ctx`:
//   - non-NULL: dump that saved exception frame (the fault/IRQ/unexpected
//     entry register state -- the valuable case: a kernel fault's full
//     register set + backtrace).
//   - NULL: consult the per-CPU live exception frame (set by the exception
//     entry handlers via halls_enter_frame). If that is also NULL -- a bare
//     extinction()/ASSERT_OR_DIE deep in code with no exception frame --
//     capture the CURRENT sp/fp/lr and walk from there (the GP register
//     VALUES at the assert are gone post-call, so they are labelled
//     unavailable; the backtrace is the artifact).
// HX-I1: re-entrant-safe. A fault DURING the dump trips a per-CPU guard and
// returns immediately; the caller then reaches _torpor().
void halls_dump(const struct exception_context *ctx);

// Where the last dump has the values of x0 to x28, in all that was ever printed (uart_written).
// Nothing before the first dump. For a screen that has no room for all of it.
void halls_registers(u64 *from, u64 *to);

// Per-CPU live-exception-frame tracking. The exception entry C handlers
// (exception.c) call halls_enter_frame at the top and halls_leave_frame on
// normal return. An extinction (noreturn) inside the handler skips the
// leave, so the per-CPU slot still points at the dying frame when
// halls_dump(NULL) reads it from the extinction path.
//
// enter returns the previous slot value; leave restores it -- so a nested
// exception saves/restores correctly rather than clobbering an outer frame. A
// handler that BLOCKS and resumes on another CPU (a blocking EL0 syscall) runs
// its leave on that other CPU, stranding/clobbering the per-CPU slot with a
// stale value -- harmless because halls_dump trusts the slot only through HX-I4's
// plausibility gate (see halls.c).
const struct exception_context *halls_enter_frame(const struct exception_context *ctx);
void halls_leave_frame(const struct exception_context *prev);

// The SP the dump names and reads up from, when the frame in the slot is not on the
// stack worth reading: an overflow's frame sits on the overflow stack, and what
// overflowed is the thread's. Only for a CPU about to extinct: nothing clears it.
void halls_anchor_stack(u64 sp);

#ifdef KERNEL_TESTS
// The current per-CPU live exception frame (NULL if none). For tests.
const struct exception_context *halls_current_frame(void);

// HX-I2 (pure; exposed for tests): frame-pointer sanity gate. True iff `fp`
// is a plausible next AAPCS64 frame: 16-byte aligned, strictly greater than
// `prev_fp` (the kernel stack grows down, so caller frames sit at higher
// addresses -- the chain is strictly increasing), and within [lo, hi). The
// strict-increase kills cycles; [lo, hi) + a caller-side depth cap bound the
// walk; the walk also asks whether a sane fp translates before reading it.
bool halls_fp_is_sane(u64 fp, u64 prev_fp, u64 lo, u64 hi);

// HX-I4 (pure; exposed for tests): true iff the per-CPU slot `frame` is a
// PLAUSIBLE live exception frame given the dumper's current SP -- it must sit
// at-or-above cur_sp and within one stack of it (the handler -> extinction ->
// halls_dump chain is shallow). A slot stranded by a since-exited Proc points
// at a freed/other-thread stack (gap huge or negative) and is rejected, so a
// stale slot never produces a fabricated dump nor suppresses capture-current.
bool halls_frame_is_live(u64 frame, u64 cur_sp);

// How many of the hexdump's bytes from `ksp` translate, in whole dump lines: the dump
// stops at the first line with nothing behind it.
u32 halls_stack_dump_extent(u64 ksp);
#endif // KERNEL_TESTS

// Translate a runtime code address to its link-time address by removing the
// KASLR slide (so `addr2line -e thylacine.elf <link-addr>` resolves it).
// Underflow-guarded: if addr < offset (addr is not a slid kernel code
// address -- a stack/heap/zero value), returns addr unchanged.
u64 halls_link_addr(u64 addr, u64 kaslr_offset);

#ifdef KERNEL_TESTS
// The dump's translation of a return address: one inside the kernel image's PA
// range [pa_start, pa_end) -- code that ran before the MMU -- is rebased onto
// KASLR_LINK_VA; any other address goes through halls_link_addr.
u64 halls_code_link_addr(u64 addr, u64 kaslr_offset, u64 pa_start, u64 pa_end);
#endif // KERNEL_TESTS

// 8a-1b-gamma-3 (I-39; DEBUG-FS-DESIGN.md section 4.6): walk a LIVE stopped
// thread's kernel frame-pointer chain into `out` -- canonical (PAC-stripped)
// return addresses, out[0] = the frame-0 PC, out[1..] = saved LRs walked from
// start_fp. EXPLICIT [lo, hi) bounds (the thread's USABLE kstack, excluding the
// guard) plus a per-frame `fp + 16 <= hi` gate keep every read in-bounds, so --
// unlike the dying-machine halls_dump path -- this is fault-safe on the live
// debug path (there is no HX-I1 guard to catch a bad read there). A SEPARATE
// function from halls_backtrace so the audited dump path stays byte-unchanged.
// Returns the frame count (>= 1 when max >= 1). Translate each result via
// halls_link_addr (KASLR), then name out[0] with halls_symbolize and out[1..]
// with halls_symbolize_return (halls_symtab.h). out[0] is not named at a call:
// a thread that has never run resumes at its trampoline's first instruction.
unsigned halls_walk_kernel_frames(u64 pc, u64 start_fp, u64 lo, u64 hi,
                                  u64 *out, unsigned max);

#endif // THYLACINE_ARCH_ARM64_HALLS_H

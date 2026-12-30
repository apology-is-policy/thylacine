---
id: sub-kernel-halls
type: sub
title: "Halls of Extinction — the crash dump and the live-thread backtrace"
parent: moc-kernel-entry
code: ["arch/arm64/halls.c", "arch/arm64/halls.h", "arch/arm64/halls_symtab.h", "arch/arm64/halls_symtab.stub.c", "kernel/extinction.c", "kernel/include/thylacine/extinction.h", "kernel/test/test_halls.c"]
audit: hard
guarded-by: []
validated-by: [gate-smp]
locks: []
hazards: []
abis: []
design: ["docs/HALLS-OF-EXTINCTION.md", "docs/TOOLING.md section 10"]
created: 2026-08-03
updated: 2026-12-30
---
## Purpose

When the kernel dies, capture what cannot be recovered afterwards — registers,
a frame-pointer backtrace, a stack window, the address-space randomization
slide — and push it out the UART before halting. Everything here runs on a
machine already known to be broken, so the governing rule is not *be complete*
but **never loop, never recurse, and survive your own faults**.

A second, later consumer reuses the same frame-pointer walk on a *live* thread
for the debugger's kernel backtrace. The two look alike and their safety
arguments are opposites; see Caveats.

## Contract

`extinction(msg)` / `extinction_with_addr(msg, addr)` — the ELE entry
(`kernel/extinction.c`). It prints `EXTINCTION: <msg>` on a fresh line — the
agentic loop's catastrophic-exit ABI marker, matched **literally**, so a torn
prefix is a false negative (the tooling times out reporting no marker) on a boot
that genuinely died, not merely a messy line — then runs `halls_dump` and ends in
`_torpor()`: halt forever, the boot's lineage over. `ASSERT_OR_DIE(expr, msg)` is
the assert wrapper. A **recursive** extinction — `halls_dump` itself faulting on
state the crash destroyed — is caught: the second entry prints a marker and parks
suppressed rather than recursing into a stack overflow. The crash emitter takes
the console ring lock and holds it to `_torpor` ([[sub-kernel-cons]]), never the
parking writer role — a dying machine must never block on a wake that may never
come. With the MMU off (the boot CPU before `mmu_program_this_cpu`, where every data access
is Device memory and an exclusive pair need not complete) it takes no claim, no
ring lock and no per-byte console gate, and says so after the dump with
`console-claim: skipped with the MMU off`.

`halls_dump(ctx)` — the whole dump. Called from the extinction path *after* the
`EXTINCTION:` line and *before* the halt. A non-NULL `ctx` dumps that saved
exception frame; NULL means "consult the per-CPU live frame, and if that is not
trustworthy, synthesize one from the current stack".

`halls_enter_frame` / `halls_leave_frame` — the per-CPU live-frame slot, driven
by the exception entry wrappers in [[sub-kernel-exception]]. Enter returns the
previous value; leave restores it, so a nested exception does not clobber an
outer frame.

Six pure helpers, exposed because they are the testable part:
`halls_fp_is_sane` (the frame-pointer gate), `halls_frame_is_live` (the
plausibility gate on the per-CPU slot), `halls_link_addr` (remove the slide),
`halls_code_link_addr` (the dump's form: rebase an address inside the image's
physical range onto the link base, else remove the slide),
`halls_symbolize_table` (the symbol lookup over an explicit table) and
`halls_symbolize_return_table` (the same lookup for a return address, which is
named at its call).

`halls_walk_kernel_frames` — the live-thread twin of the backtrace, for the
debugger's kernel-stack read in [[sub-kernel-devproc]]. Takes **explicit**
bounds and returns canonical addresses: the resume PC, then the saved return
addresses. The reader names the first with `halls_symbolize` and the rest with
`halls_symbolize_return`.

## Mechanism

**Output order is a decision.** The register block is emitted first, because it
is pure field reads off the saved frame; the backtrace and stack hexdump come
after, because both touch live and possibly corrupt memory. If the dump dies
partway, the data most likely to matter has already left the machine.

**Both ask before they read.** A thread's stack ends at the next slot's unmapped
guard, and a thread's outermost frame sits at the top of it, so a hexdump reading
upward from an extinction taken in a syscall starts within a line or two of that
guard. The walk and the hexdump ask `AT S1E1R` first, and the hexdump's header states
how many bytes it read (`halls_stack_dump_extent`, witnessed by
`thread.kstack_dump_stops_at_the_top` and by `tools/test-fault.sh kstack_dump_at_top`,
whose dump must say 16 bytes and finish). A fault here would be caught, but it would cost
the reports `extinction()` prints after the dump.

**A frame can name another stack.** `halls_anchor_stack` sets the SP the dump names and
reads up from, per CPU. Only the vector's overflow path sets it: that frame sits on the
overflow stack, and the frames worth reading are the thread's ([[sub-kernel-exception]]).
Nothing clears it, since the CPU is about to extinct.

**Three sources for the frame, in order.** An explicit `ctx` from the caller; else
the per-CPU slot; else a synthetic frame built from the current stack pointer,
`__builtin_frame_address`, `__builtin_return_address`, and a best-effort read of
the syndrome registers. The synthetic case is honest about what it lost — it
prints `x0..x28 not captured` and labels the resume address stale, because at a
bare assertion the general registers are gone and only the backtrace survives.

**The plausibility gate is what makes the per-CPU slot usable.** A live exception
frame sits just above the current stack pointer — the chain from handler to
extinction to dump is a few hundred bytes. A slot stranded by a Proc that has
since exited points at a freed stack, so the gap is enormous or negative. The
gate accepts only a frame at-or-above the current stack pointer and within
16 KiB of it, which is far above the real chain depth and far below the distance
between two stacks. A rejected slot falls through to capture-current rather than
producing a fabricated dump.

**The frame-pointer walk** follows the saved-frame chain, reading the return
address at a fixed offset from each frame pointer. Three things bound it: a
depth cap, a sanity gate (16-byte aligned, strictly increasing, within range),
and — for the dying-machine path only — a span ceiling above the starting frame.
The strict-increase requirement is what kills cycles; the cap and the range
handle everything else. A read of an address that is sane but unmapped still
faults, and that is caught by the re-entrancy guard.

**A frame sourced from EL0 is not walked.** Its frame pointer is a user address,
so walking it would read user memory from kernel mode and let a faulting Proc
plant fabricated "kernel" frames in the crash dump. The register block and the
syndrome registers still carry the signal.

**Symbolization** is a binary search over a sorted table of link-relative
offsets, generated per build directory from the linked image and living in
read-only data. It reads no stack, takes no lock, allocates nothing, and is
bounded by the log of the entry count — the properties that let it run on the
dying path at all. The address it is given is a link address: one inside the
kernel image's physical range — code that ran before the MMU, which executes at
its load address, and `start.S`'s frame beneath `boot_main` — is rebased onto the
link base; any other has the slide removed.

**Return addresses are stripped, not authenticated.** On a core with pointer
authentication the spilled return address carries a signature in the unused high
bits; stripping restores the canonical address. The check reads the identification
register directly rather than the boot-populated feature block, because the dump
can fire before feature detection has run — a rare and correct instinct: the crash
path must not depend on initialized global state.

**On a monitor** (2026-12-30). Behind the last line on the wire `extinction` paints from its banner on, for a board that has a picture ([[sub-kernel-fwscreen]]): where the banner begins
is taken from the console's count before its first byte, and a recursion that comes before there was one takes its own. The screen has no room for all of a dump, so `halls_registers` says where the values of x0 to x28 lie in it, and those are left out there; the wire's order stays, with
what cannot fault before the walks. The recursion's banner and `el1_sync_runaway`'s are painted too. A fault in the painting is a second extinction on
that CPU, or a third, which prints nothing: `tools/test-fault.sh screen_gone`. That each of the ends reaches the monitor is shown on an emulated board (`tools/board-boots.py --screen`): the banner with an address, the recursion's and the runaway's.

## Data structures

Two per-CPU arrays: the live-frame slot and the in-dump guard byte. Both plain,
both indexed by the CPU's affinity field.

`struct halls_sym` is a pair of 32-bit values — a link-relative code offset and a
byte offset into a NUL-separated name blob. Storing **offsets rather than
absolute addresses is load-bearing and the reason is written down**: an absolute
address in initialized data draws a relative relocation that the boot stub
slides, which would both bloat the relocation section by one entry per symbol
*and* turn each stored value into a runtime address — defeating the whole
link-relative design. A 32-bit offset is a plain constant.

The table is generated; a committed stub with a zero count seeds a bare build so
the kernel always links and runs, degrading to raw addresses. It is read from the
linked kernel and linked in again (`tools/regen-halls-symtab.sh`). A table that cannot
be made is no failure. A second link that fails is one: lld has taken the ELF of the
first link away by then, and the script went on to exit 0 until 2026-12-25, with the
flat binary of the first link left beside no ELF (`tools/test-regen-halls-symtab.py`).

## Concurrency

**No atomics, and the argument is per-CPU exclusivity**: each CPU's slot is
written only by that CPU's own exception wrappers and read only by that CPU's
dump. Two CPUs never touch one slot.

The slot can nonetheless go stale two ways, both named in the source. A handler
that departs by a path that never returns — an EL0 fault terminating the Proc —
skips its leave and strands the slot at a stack that will later be freed. And a
*blocking* syscall handler can resume on a different CPU, so its leave runs
there: it writes a stale value into the second CPU's slot and strands the first.
That is not a data race — the writer moved sequentially, it did not become
concurrent — and the stale value is exactly what the plausibility gate exists to
reject.

The in-dump guard is per-CPU and one-way within a dump. The contract it rests on
is stated: **every caller halts afterwards**, so a dump that faults leaves the
guard set on a CPU that is about to stop.

## Invariants enforced

Three local invariants, numbered in the design scripture and carried in the
source:

- **A fault during the dump does not loop.** The guard is set before any
  potentially-faulting read; a recursive extinction sees it, prints a marker, and
  returns, so the caller reaches the halt. The marker matters: a suppressed dump
  is never silent.
- **The frame-pointer walk is bounded.** Depth cap plus sanity gate; a wild frame
  pointer can neither spin nor read unboundedly.
- **The per-CPU slot is trusted only when plausible.** The gate above.

A fourth invariant in the same family is about output rather than code: the
`EXTINCTION:` line is a tooling ABI and stays first and unchanged, with the dump
following under its own prefix. That one is enforced by the extinction path and
the harness, not by this file.

## Error paths

The design is deliberately short of error returns — nothing here can fail
usefully, so every degradation is a *fallback that still prints something*:

- Re-entered dump → one marker line, return.
- Symbol lookup misses (empty table, address below the table base, offset past
  the 32-bit window) → the raw and link addresses print alone, which is the
  pre-symbolization behaviour.
- An address below the slide → left unchanged rather than underflowed, so the
  operator is not shown a nonsense translation.
- No live frame → the synthetic frame, explicitly labelled.

## Performance

Irrelevant by construction: this runs once, on a machine that is about to stop.
The bounds exist for termination, not speed. The live-thread walk is the one
place cost is real, and it is a capped loop over at most a few dozen frames plus
one logarithmic symbol lookup per frame, under the process table lock.

## Prosecution

On any change, re-establish:

- The guard is still set **before** the first faulting read, and every caller
  still halts. A caller added that survives the dump breaks the guard's contract
  — the source says so, and says the fix would be save/restore.
- The walk still terminates on a hostile frame pointer: alignment, strict
  increase, range, depth.
- EL0-sourced frames are still not walked, and their link addresses still
  suppressed.
- The plausibility gate still rejects a stranded slot without rejecting a real
  one — the fault-to-extinction chain must keep passing it.
- The symbol table stays relocation-free. A change that stores an absolute
  address reintroduces a per-symbol relocation *and* slides the stored values.
- The live-thread walk's callers still pass genuinely mapped bounds. Its
  fault-safety is entirely a property of its **caller**, not of the function.

## Seams

**A device-mapped address would stall, not fault.** On real hardware a read into
strongly-ordered device space can hang the interconnect instead of faulting, and
the re-entrancy guard only catches faults. Dormant on the emulated target, whose
memory is all RAM-backed, and largely unreachable now that only a plausible live
frame is dumped. Recorded against the bare-metal arc; the fix there is a
normal-memory predicate on the peek targets. Under a hypervisor the same stray
read traps, and the peek is one of `arch/arm64/mmio.h`'s fixed-form loads so
that the hypervisor can decode it and the dump continues; it would still
acknowledge an interrupt if it landed on the controller's acknowledge register.

**An out-of-range CPU index aliases onto CPU 0.** Documented as dormant — the
supported topologies use a dense affinity field within the maximum. Worth noting
that the sibling file in this tier handles the identical condition by returning
early instead, and a third site clears the hardware but skips the bookkeeping:
three dispositions for one impossible input.

**The symbol table has no end sentinel.** See Caveats — this is the one seam with
a live consumer.

**`IPI_HALT` is owed, so peers keep running after an extinction (#243).** A peer
admitted after the claim can no longer tear the banner: the winner holds the
console ring lock, and the per-byte console gate drops a peer's direct
`uart_putc` byte once the console is claimed (the 2026-10-14 appends below). A
peer already mid-byte, or holding the ring lock, is waited out under a bound;
past it the banner prints anyway and the report lines say it may be torn. The
peers themselves run on, their output dropped, until an `IPI_HALT` stops them.

## Caveats

**The symbolizer has no upper bound, and one of its two consumers depends on it
having one.**

The lookup returns the greatest entry whose offset is at or below the query. Its
documented failure modes are all on the *low* side — an empty table, an address
below the table base, an address below the first symbol — and each is guarded. On
the high side there is nothing: the generator collects only text symbols and
emits no end marker, so **any address from the last function up to 4 GiB above
the table base resolves to that last function with a large offset.** The unit
test pins this deliberately, in as many words: *past the last symbol, still the
last, no upper bound at v1.0*.

The kernel image is a few megabytes and read-only data follows text, so the
window that misresolves is not exotic. **A pointer to any kernel global, string
literal, or the symbol table itself symbolizes as the last text function.** Stack
words holding such pointers are ordinary.

For the crash dump this is tolerable, and that is *why it was acceptable when it
was written*: every symbolized line prints the raw address and the link address
beside the name, so a reader who sees a five-digit offset discounts it, and the
whole artifact is a best-effort snapshot of a dead machine.

The live debugger path removed exactly that. The kernel-stack read splits its
output on capability, because raw kernel addresses disclose the randomization
slide: the capability tier sees raw, link, and symbol; the **owner tier sees the
symbol alone**, on the argument that a link-relative `name+offset` reveals no
slide. That argument is sound about the slide and silent about honesty — with no
address to check against and no upper bound in the lookup, **a garbage frame is
presented to the owner as a named function, indistinguishable from a real one.**
The `<unknown>` branch that exists for precisely this purpose can only fire for
the low-side failures, so it never fires for anything above the last symbol.

What makes this worth recording rather than filing and forgetting: the same
sub-chunk that introduced the live walk was *scrupulous* about not sharing the
frame-pointer walker, and said why — the dying-machine path is audited, its
invariants must not be perturbed, so the live path got its own function with its
own bounds. That judgment was exactly right about fault-safety. The symbolizer
was shared without the same question being asked, and the property that made it
safe in the first consumer was the raw address printed next to it — which the
second consumer's own security fix then removed.

**The guard-clear comment and the guard-contract comment disagree about a future
caller.** One says a caller that survives the dump would require converting the
guard to save/restore; the other says the tail clear already keeps the slot
honest for such a caller. Both are half right — the tail clear covers the clean
path and not the faulting one — but a reader who finds the second comment first
will conclude the case is handled.

## Provenance

Design scripture is the Halls document; the output prefix ordering is a tooling
ABI. The dump is an audit-trigger surface as part of exception entry, so the
per-CPU frame slot and the walk carry named invariants rather than prose. The
live-thread walk arrived with the debugger's settled-thread inspect and is
governed by [[inv-i39]]; its capability split on raw addresses is an [[inv-i16]]
consequence and came from a review finding, not from the original design.

Unit coverage is the pure helpers — the frame-pointer gate in four cases, the
slide translation both ways, the enter/leave nesting, the plausibility gate, and
the symbol lookup. The dump itself has no unit test and cannot easily have one;
its witness is that the machine keeps booting and that the fault harness produces
a dump end to end.

[[chg-2026-09-06-extinction-doc-absorb]] added `kernel/extinction.c` (previously
unowned) — the `extinction()`/`extinction_with_addr` ELE entry, the `EXTINCTION:`
tooling-ABI marker, the recursive-extinction suppression, the `_torpor` halt, and
the owed-`IPI_HALT` line-tearing seam (#243) — at the 04-extinction absorption.

**Console gate append (2026-10-14).** A peer CPU's direct console write
(`uart_putc`: the kernel test runner, every boot diagnostic) could land inside
an extinction banner; the TX ring lock never covered it. Observed in a mutant
boot: the banner came out interleaved with peers' test lines, no
`^EXTINCTION:` line existed, and main's own extinction lost the claim and
parked silently, so the gate read a timeout. `uart_putc` now brackets every
byte with `extinction_tx_enter`/`exit`: once a CPU owns the console a peer's
byte is dropped, and the winner waits (bounded, 50 ms) for a byte a peer had
already committed to (Dekker order, seq_cst both sides). Tests:
`extinction.tx_gate_admits_only_the_owner_once_claimed`,
`extinction.tx_wait_waits_out_a_peer_byte`, and test-fault.sh's
`extinction_peer_chatter`, matched as a whole line. IPI_HALT (stopping the
peers) stays a reservation. The per-CPU mark is a depth, not a flag: an
exception taken inside `uart_putc` may print through the gate again, and a
flag cleared by that inner exit (or by its refusal under a fresh claim) would
let the outer byte land unwaited inside the banner
(`extinction.tx_gate_counts_nested_bytes`).

**Console gate round 2 append (2026-10-14).** The mark is per CPU, so two
facts must stay on one CPU, and both had relied on a kernel thread not being
switched out. `extinction_tx_enter` now holds the calling thread's preempt
count until `extinction_tx_exit`: a thread switched out mid-byte would have
let another thread's exit clear the mark, or carried its byte to a CPU that
never raised one. `extinction()` and `extinction_with_addr()` mask IRQs as
their first statement, before the re-entry guard and the claim: the wait
after the claim runs up to its bound, and a dying kernel thread switched out
in it could resume on a CPU the gate does not admit, every byte of its banner
dropped. The wait has one bound for all peers together (50 ms, or 2^24
iterations before the timer runs), where it had one per peer. A claim taken
with IRQs on prints `console-claim: taken with irqs on` after the dump; no
fixed path can, and test-fault.sh forbids it for `extinction_peer_chatter`.
Test: `extinction.tx_enter_holds_the_thread_on_its_cpu`.

**Console gate round 3 append (2026-10-14).** The round-2 hold read
`current_thread()` on every byte, the dying path's included: under a wild
TPIDR_EL1 (the #806 class, which recursive_kernel_fault and el1_sync_runaway
construct) the banner's first byte faulted and the CPU parked with nothing
printed, the same silence the counted trylock once caused in the runaway's
flush. The hold is now taken only when IRQs are on: with IRQs masked nothing
can switch the thread, and every exception path and all of `extinction()`
run masked, so the dying path reads no thread state. `extinction_tx_enter`
returns a token (`EXTINCTION_TX_HELD` or `EXTINCTION_TX_BYTE`) that
`extinction_tx_exit` takes. When a held byte's hold drops, a preempt that
came due under it is taken at once (`sched_take_deferred_preempt`), so a kernel
thread printing a long line is not left non-preemptible for most of it.
Tests: the masked leg of `extinction.tx_enter_holds_the_thread_on_its_cpu`,
and `extinction.tx_exit_takes_a_pending_preempt`.

The function is `sched_take_deferred_preempt`; ARCH 8.12's deleted
`sched_preempt_point` was a different mechanism (an unmask window inside a
masked syscall body). `extinction.tx_exit_takes_a_pending_preempt` reads its
verdict from an iteration no timer tick crossed (up to eight tries), since a
tick in the test's short unheld windows would take the preempt itself.

**MMU-off path append (2026-10-27).** Before `mmu_program_this_cpu` stage 1 is off and
every data access is Device-nGnRnE, where an exclusive pair is IMPLEMENTATION
DEFINED. The claim, the per-byte gate and the ring lock are all exclusives, so an
extinction there (the first tables' own, or a W^X composite's folded one)
printed nothing: the `extinction_mmu_off` fault variant timed out with zero bytes
under HVF on Apple silicon, and under KVM on thyla-pi's Cortex-A72 the boot CPU
sat at the claim's `stlxr` loop. Read from `SCTLR_EL1.M`, never from a flag in
memory, an MMU-off extinction now takes the console word with a plain store and
marks itself owner; `extinction_tx_enter` returns `EXTINCTION_TX_UNGATED` before
any atomic, and `extinction_tx_exit` does nothing for it; `cons_tx_claim_for_dump`
returns at once, which covers the second banner emitter (`el1_sync_runaway`)
too; the ring report is skipped; `console-claim: skipped with the MMU off`
follows the dump.
Skipping the claim is sound because only the boot CPU runs C with the MMU off: a
secondary's MMU-off window is `start.S` and the frameless
`mmu_program_this_cpu`. The dump's code addresses were physical there and printed
as their own "link" addresses; `halls_code_link_addr` rebases a return address
inside the image's PA range (and, since the vectors below, a live frame's ELR;
never a stale one), so the pre-MMU dump names its frames: `extinction`, `mmu_build_first`, `early_tables`, then `_el1_main`, the boot path from EL1 on (a symbol of its own since 2026-12-28; before, such a frame had the name of the function in front of it).
Tests: `halls.code_link_addr_rebases_the_image_pa`, and `tools/test-fault.sh`'s
`extinction_mmu_off`, which requires the report line and a symbolized
`extinction+0x` frame besides the banner.

**Vectors before the MMU (2026-10-27, later).** The boot CPU now has vectors from
before its first C call: `start.S` installs VBAR_EL1 at their load PA, then at
the high VA before `boot_main` ([[sub-kernel-boot-entry]]). So a fault with the
MMU off reaches `fault.c` and this dump, and two things above changed. A live
frame's ELR can be a PA now (the faulting code ran there), so `halls_emit_code_addr`
rebases the ELR line and backtrace `#0` of a live frame (`HALLS_CODE_PC`) as
well as return addresses (`HALLS_CODE_RET`); a stale ELR (`HALLS_CODE_STALE`, a
bare extinction) is still never rebased. And HX-I1 holds before the MMU: a fault inside the pre-MMU dump
re-enters through the vectors, meets the #806 guard and then
`extinction_reentry_guard` at depth 2 with the owner set by the MMU-off claim,
prints the recursive banner and parks; depth 3 reaches `el1_sync_runaway`, whose
claim-or-own and ring claim take their MMU-off arms. The fault path reads no
relocated pointer before the MMU, in either image state (the audit's census of
all 4997 relocation targets found none in the objects on the path; the
unexpected-vector name table is a relative lookup table). Witnesses:
`test-fault.sh`'s `vbar_pre_reloc` and `vbar_pre_mmu` require
`  fault_test_unaligned_load+0x`, which only the live-ELR rebase prints (with the
rebase removed for the ELR, `vbar_pre_reloc` fails on it).

**Return addresses are named at their call (2026-10-28).** A return address is
the instruction after its call. When that call is its function's last
instruction, as a call to a noreturn function (`extinction`, `_torpor`) can be,
the return address is the next function's first byte, and the dump used to name
the frame after that next function: the `extinction_mmu_off` image of the time printed
`mmu_enable`'s frame as `mmu_retire_ttbr0_identity+0x0`, because `mmu_enable`
ended in `bl extinction`. `halls_symbolize_return` looks the name up at the call,
four bytes back, and prints the return address's own offset from it, so
`name+off` still equals the link column beside it (gdb's frame names, Linux's
`%pB`); a frame whose call is not
last prints exactly as before. `halls_emit_code_addr` takes the kind of address
it prints: a return address (the walked frames and the LR line) is named at
its call; a live frame's ELR names the instruction it took, since a fault's
ELR is the faulting instruction and an interrupt's is the next one to run; a
stale ELR is neither rebased nor named at a call. The LR line reads x30 as a
return address, which it is not in one window: after `cpu_switch_context`'s
`ret` has entered a never-run thread's trampoline, x30 is the trampoline's first
instruction, and an exception there prints the symbol before it with its size as
the offset (the raw and link columns are beside it). The common case goes the
other way: `extinction` ends in `bl _torpor`, so a dump taken in `_torpor` has
x30 one past `extinction`'s end, which only the call-site lookup names. The kernel-stack read in
[[sub-kernel-devproc]] applies the same rule from its second frame on; its
first is a resume PC, which for a thread that has never run is its trampoline's
first instruction. Tests: `halls.symbolize_return_table` (a synthetic table
with the call at a function's end), `devproc.debug_kstack_names_returns_at_call`
(the linked table), and two fault variants, one per kind: `extinction_mmu_off`
requires a `  provoke_wxe_mmu_off+0x` frame (a return address), and `bti_fault` requires
`  _bti_unguarded_target+0x0` (a live ELR at a function's first instruction,
which the call-site lookup would name after `__stack_chk_fail`). The first rests
on that provoker ending in its call, which `_Noreturn` and `noinline` see to; it exists for
this, since the call in `mmu_enable`'s successor need not be last.

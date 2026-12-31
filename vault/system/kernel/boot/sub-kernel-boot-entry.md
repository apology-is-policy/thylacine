---
id: sub-kernel-boot-entry
type: sub
parent: moc-kernel-boot
title: "The pre-C stub and the image layout"
code:
  - arch/arm64/start.S
  - arch/arm64/sctlr.h
  - arch/arm64/kernel.ld
  - arch/arm64/early.c
  - arch/arm64/early.h
  - tools/board-boots.py
audit: hard
guarded-by: [inv-i16, inv-i21]
validated-by: [prose, gate-smp, gate-v80-floor]
locks: []
abis: [abi-boot-banner]
design:
  - "docs/ARCHITECTURE.md section 5"
  - "docs/reference/08-exception.md"
  - "docs/BOARD-MEMORY-DESIGN.md section 13"
created: 2026-08-02
updated: 2026-12-31
---
## Purpose

Take control from a bootloader that knows nothing about Thylacine, and hand a C
function a machine it can run on: a stack, cleared BSS, deterministic per-CPU
registers, PAC keys, a randomized high-VA mapping, and a program counter that has
already moved into it.

The kernel presents itself as a Linux arm64 `Image`, so this stub also *is* the
image header. That choice is load-bearing rather than cosmetic: QEMU's
`load_aarch64_image()` only passes a DTB pointer when it recognizes a Linux-shaped
kernel. Without the header, the ELF path runs, the DTB is never placed in RAM,
and [[sub-kernel-dtb]] has nothing to parse.

## Contract

Entry is the Linux arm64 boot protocol: MMU off, caches off, interrupts masked,
one CPU running, `x0` = DTB physical address, aligned to eight bytes. The image lies at any
address that is 512 KiB behind a multiple of 2 MiB, as it was linked; the pages of the tree are
nobody else's. Entry at EL1 or EL2 is supported; one at EL3 leaves a number in memory, because reporting
the problem needs a stack and a console neither of which exists yet. On a Cortex-A72 the
loader has to have set `CPUECTLR_EL1.SMPEN` on every core, which its manual wants before any
maintenance of caches or TLB.

On exit the kernel is executing `boot_main` at a randomized high virtual address
with `SP_EL1` anchored to the same image's high-VA boot stack. `boot_main` never
returns; if it does, the stub falls through to the halt loop.

## Mechanism

**Refuse a load address that cannot work.** The high map is made of the linker's own offsets in
2 MiB, so an image that lies otherwise in its 2 MiB would jump to a wild address much later. That
is asked first, before the exception level. A tree that begins in the image, or reaches into it,
is refused before the BSS clear destroys it; only its header is read for that. Neither stop has a
console to speak on: the number stays in `_boot_stop` (1 and 2), for whoever can read the memory. So do 3,
an entry at EL3, 4, a CPU whose EL2 is a hypervisor's host for good (`HCR_EL2.E2H` reads as one, and the other registers of
EL2 mean something else then), and 5 and 6, below.

**Establish the exception level.** `CurrentEL` selects between proceeding directly and
`drop_to_el1`, which the secondaries take as well where they start at EL2, by PSCI or out of a
spin table (`secondary_spin_entry`, [[sub-kernel-sched-smp]]). The architecture
leaves the EL2 registers undefined at reset and firmware need not have set them, so each one that
has a say in what EL1 may do is given a value: no stage 2 and no trap, FP and the PMU left to EL1,
the counters with no offset, EL2's own timer off, the ID registers answering as they are, the
GICv3 interface by system registers. A register of a feature that the CPU does not have is
undefined too, so the traps of pointer authentication, the PMU, the GICv3 and FEAT_FGT are asked
for in the ID registers first. EL2 is left with vectors of its own (`el2_vectors`, 2026-12-28), which do nothing but
leave 5 in `_boot_stop`, `ESR_EL2` in its upper half, and park the CPU: a trap that was forgotten, or an HVC, for which a
tree may ask though that EL2 was ours. `psci_init` does not take such a tree at its word ([[sub-kernel-power]]).
On a Cortex-A72 up to r0p3 bit 32 of `CPUACTLR_EL1` is set here, Arm's cure of erratum 859971: such a CPU may fetch
the first 64 bytes of a page that is not executable when an executable one lies before it, and a program chooses
where a device's registers are mapped. A Trusted Firmware built with the workaround has set the bit, and then nothing is written.
One built without it traps the write to itself and ends the CPU: 6 is in `_boot_stop` while it is tried.
Which path was taken is recorded and surfaced in the banner.
`THYLACINE_EL2=1` makes `tools/run-vm.sh` enter at EL2.

**Give `SCTLR_EL1` its value, whoever came before** (`sctlr.h`, 2026-12-28), on both ways in and on every CPU. Only
the way from EL2 did until then; at EL1 the kernel ran with what it found, three values on three machines. It is QEMU's own
value with the bits that are RES1 on a CPU whose programs are AArch64 alone: a stack pointer that is not on 16 bytes
faults, a program may wait. PAC and BTI are added by `pac_apply_this_cpu` and the MMU by `mmu_program_this_cpu`; a secondary whose word is
not the boot CPU's in the end stops the boot.

**Take the stack, in the right bank.** `SPSel` is asserted to 1 *before* the
stack pointer is written, so the write lands in `SP_EL1` regardless of how
firmware left the bank. This is [[inv-i21]] at its origin: the kernel is
uniformly EL1h from its first instruction, so a thread's execution mode is never
a function of its scheduling history.

**Throw away what lies over the BSS, then clear it.** The boot protocol obliges a loader to clean what it loaded, and that
is the file. The BSS is only free for use: lines of the loader's own may lie dirty over it, and one written back later would come
down on what is stored past the cache from here to the MMU, the page tables among it (Linux does the same for its first
tables). So the lines are invalidated before the first store (2026-12-28), and all of the image's once more below.

**Make the per-CPU registers deterministic.** `TPIDR_EL0`,
`TPIDR_EL1` and `TPIDRRO_EL0` have architecturally UNKNOWN reset values, so "BSS
is zero" does not cover them — a pre-`thread_init` read of `current_thread()`
would otherwise return firmware residue, and `TPIDR_EL0` would leak that residue
into the first thread's saved TLS.

The third register is on a different axis from the other two and is worth
separating. The kernel never writes it, and userspace can always read it — so a
boot leftover there is not a correctness hazard that resolves at the first
thread creation, it is **disclosure that persists for the machine's uptime**.
Two of the three are about being wrong; the third is about being seen.

### The trampoline did not inherit any of it

The secondaries enter through a separate stub in this same file, and for a long
time that stub zeroed none of these registers. The reset values are UNKNOWN at
power-on-secondary entry for exactly the reason they are UNKNOWN at cold boot;
the argument that motivated the primary's fix applied verbatim, and the code
that implemented it was never copied across.

**What kept it invisible is the sharper half.** Every emulated substrate the
project runs on resets these registers to zero, so the thread-pointer read
returned NULL and the NULL guard downstream held — *by accident*, on a value the
platform supplied rather than the code. Real hardware under a hypervisor that
deliberately poisons unknown-reset registers produced a non-zero, non-NULL
pointer instead, and the first dereference walked into the poison.

So the guard was never doing the work it appeared to do, and no amount of
testing on the usual substrates could show that: **a guard that passes because
the environment happens to supply the value it checks for is indistinguishable
from a guard that works, until the environment changes.**

This is the reason the project keeps a real-silicon host in the loop, stated
concretely rather than as a principle.

**And it is the canonical shape of a fix that stops at one site.** The two entry
paths are in the same file, a few hundred lines apart, doing the same job for
different CPUs. The primary's version carried a comment explaining precisely why
the zeroing was necessary — which is what made it feel handled, and what stopped
the question being asked one screen further down.

**Derive and apply PAC keys.** Keys come from the counter, are derived once, and
are stored so every CPU can apply the *same* ones. Per-CPU keys would be
stronger and would break thread migration: a return address signed on one CPU
must authenticate on whichever CPU resumes the thread. Both routines are leaf
functions with no compiler prologue, because the routine that enables PAC cannot
itself have signed a return address with a key that is not yet loaded.

**Look at the board before a table is written** (`early_inventory`, 2026-12-28). The tree is
read, the map of memory made ([[sub-kernel-mm-phys]]) and the console found
([[sub-kernel-uart]]), all with the MMU off, so that a board which contradicts itself stops here,
with a line on its console when it has one that is safe to write to. That it is safe is known only
when every bank and all that firmware keeps is on the map, so a stop before that says its line to
memory alone. How long each part took is kept in raw counts and printed later on the banner's
`early:` line; no emulator tells what an access costs there.

**Randomize and relocate** — see [[sub-kernel-kaslr]] — then write the first tables and the
console's high address (`early_tables`, [[sub-kernel-mmu]]).

**Throw away what the caches hold of the image, then turn the MMU on.** All that was stored until
then went past the cache, and the boot protocol lets clean lines of the image's range be in it at
entry: a walk would find an old line where a table is. So one piece of assembly, with no stack and
no store in it, invalidates every line from `_kernel_start` to `_kernel_end` and calls
`mmu_program_this_cpu`, a leaf without a frame. Invalidate and not clean: a clean would write an
old line over what was just stored. The boot CPU alone does it; by the time a secondary comes these
lines are in use.

**Re-anchor and long-branch.** The stack pointer taken earlier is a load PA;
after the MMU is on, it must move to the high VA of the same physical memory,
before the identity map is retired later in boot. Then the target address of
`boot_main` is converted from PA to high VA and reached with `blr` — deliberately
`blr` and not `br`, because a call sets a different branch-type state than a
jump, and the compiler emits a call-shaped landing pad.

## Data structures

The image header is the first 64 bytes of `.text`: a branch, a nop, load offset,
image size, flags, and the magic. `image_size` covers BSS, per the boot protocol,
so a bootloader reserving that many bytes has room for the kernel's whole
footprint. The assembler cannot subtract two external symbols, so the linker
computes it as an absolute symbol.

The linker script fixes the layout the MMU later enforces: each section starts on
a page boundary so `.text` can be RX, `.rodata` R, `.data`/`.bss` RW with no
spillover — I-12 (W^X) begins as a *layout* property here, before any PTE
exists; its enforcement home is the MMU, unswept. The boot stack lives in BSS with a guard page immediately below it, so an
overflow takes a translation fault instead of quietly eating BSS.

**The rules of the time before the MMU** stand in `early.h`, for every file with code that runs
then: no access that is not aligned to its own size (those files are built with
`-mstrict-align`, listed in `kernel/CMakeLists.txt`), no exclusive, and no pointer that the image
holds ready, for that is a link address. No table of strings, for one: the banner's words for why
there is no console are read after the MMU is on.

The image, with the firmware's reservation in front of it, must fit the window the MMU maps at page grain (ARCH 6.2): 8 MiB, and 16 MiB in a sanitizer's kernel with the suite. The build gives the linker the size (`KERNEL_WINDOW_BITS`), and one assertion fails a link that overflows it. A second fails 256 KiB earlier. Every test static grows the image, so without the floor the first warning would be every build with the suite failing at once. When the UBSan image shared the 8 MiB it was the nearest to the limit; since 2026-12-26 it has a window of its own with half of it free, and the ordinary kernel with the suite is the nearest: 184 KiB from its floor on main that night. `tools/build.sh` says after each link how far the kernel it has built is from it. The floor is a build-policy margin, not the limit ARCH 6.2 names: that stays the window assertion. The remedy the floor's message names is moving large test buffers to the heap through the harness's `test_scratch`, or `test_fixture` for one a kernel thread may still reach after its test ([[sub-substrate-kernel-suite]]), as ARCH 6.2 already asks, not lowering the floor. The suite's files inline only what is marked `inline` (`-fno-inline-functions`, `kernel/CMakeLists.txt`), the kernel's own are compiled as they ship: the tests are half of the image, and their helpers inlined at each use were 406 KiB of the UBSan one (2026-12-25). Nor are their loops unrolled, and what they repeat is shared (`-fno-unroll-loops -moutline`), in every kernel with the suite since 2026-12-31: 387 KiB less in the ordinary one, which had come within 60 KiB of its floor. `-Os` would save 40 more and does not link: it calls `memcpy` and `memset`, which the kernel has not. In a sanitizer build only, the suite's loops are not unrolled and the instruction sequences it repeats are shared (`-fno-unroll-loops -moutline`): with 135 tests more than main's 3137 that image had come to 8104 KiB with the reservation, 168 past the floor, and it is 7788 so, 148 under it (2026-12-26). No check is dropped by the two options, and the default image is the same to the byte. That was one landing's room, so the sanitizer's window became 16 MiB the same day. A backtrace out of a test may name an `OUTLINED_FUNCTION_n` there, with the test as its caller. What counts is the link with the symbol table, which is the second one and some 270 KiB larger than the first.

Read-only metadata tables — the uaccess fixup table, the alternatives table and
its replacements — are placed inside `.rodata` with bracketing symbols. All three
use PC-relative offsets rather than absolute addresses, which is what keeps them
free of relocations and therefore independent of the slide: entry and target move
together, so the stored delta stays valid.

## Concurrency

None, and that is the point. One CPU executes this file's primary path; the
secondary trampoline in the same file runs one CPU at a time under a serialized
bring-up owned by [[sub-kernel-sched-smp]]. Every subsequent design that relies
on "single-CPU at this moment" is relying on where its call sits relative to
this.

**The trampoline's stores are not coherent with the primary's view, and that is
architectural rather than incidental.** It executes with the MMU off, so its
writes are Device-typed and go straight to the point of coherency, while the
primary is reading the same locations through a cacheable mapping. The two do
not see each other without explicit maintenance, so the online handshake is a
deliberate protocol — the flag isolated to its own cache line and published with
an explicit clean — rather than an ordinary shared variable. The subsystem's own
notes had recorded this as a caveat before it caused anything; it later did.

The same hazard bounds what the trampoline may *call*. A helper invoked across
the point where the MMU is enabled would push its call frame as a Device write
and pop it as a cacheable read of a possibly-stale line, so a routine used there
must be genuinely leaf, and the constraint is documented at the call rather than
assumed — with the compiler's output checked, since leaf-ness is a property of
what was generated and not of what was written.

**The vector base is installed here, before any C runs, on every CPU.** It used
to stay at its UNKNOWN reset value until later in bring-up: on a secondary until
`per_cpu_main` (fixed by #214), and on the boot CPU until 2026-10-27, when
`exception_init` set it only after the allocators were up. A fault in that window
vectored somewhere arbitrary, and the failure mode was silence, since a wrong
vector base reports nothing. The boot CPU now installs it twice. At the load PA,
right after the BSS clear and before the first C call, so a fault in pre-MMU C
reaches `fault.c` and prints through the extinction path's MMU-off arm; the PA
stays fetchable with the MMU on, through the TTBR0 identity. Then at the high
VA, before the long branch to `boot_main`, because `boot_main` later retires that
identity. A secondary installs only the high VA, after its MMU is on: it must
take no exception with the MMU off, since the MMU-off extinction path skips the
console claim on the premise that one CPU runs then. C installs nothing:
`exception_vectors_verify`, called by `boot_main` and `per_cpu_main`, extincts
unless VBAR_EL1 already holds the high-VA table, so a lost install fails every
boot instead of reopening the silent window.

## Invariants enforced

- **[[inv-i21]]** — `SPSel` is set to 1 before the first stack write, on the
  primary and on every secondary, and `SP_EL0` is zeroed as a non-current bank.
  There is no path that runs kernel code at EL1t.
- **[[inv-i16]]** — the stub calls the slide chooser and long-branches to the
  result; the mechanism is [[sub-kernel-kaslr]]'s.
- **I-12** — established as section-aligned layout here; enforced as page
  permissions by the MMU. Recorded as a claim this area upholds rather than one
  it owns: the enforcement home is `arch/arm64/mmu.c`, not yet swept.

## Error paths

Deliberately mute. An invalid secondary index and a
`boot_main` that returns reach the same halt loop with no output, because
every reporting channel needs something not yet established. A wrong load address, a tree over
the image, a wrong entry EL, an EL2 that is not ours to leave and a trap to one that we left have their number in `_boot_stop`. From `early_inventory` on, a stop is an
`EXTINCTION:` line, on the console or in memory. The halt loop
carries a branch-target landing pad even though every current reach is a direct
branch — one instruction against the class of bug where a future indirect
dispatch into it faults.

An unsupported relocation type is a breakpoint instruction. The vectors stand by then, at their load address, and the
console is found, so it ends as an `EXTINCTION:` line like any other.

## Performance

Not a factor; the whole stub is a few hundred instructions. The boot-time budget
is measured from a counter read taken as the first act of `_el1_main`,
before BSS is cleared — which is why the value is stashed in a callee-saved
register and written to memory only after the clear.

## Prosecution

- **The eret window.** Any hand-rolled path that sets `ELR_EL1` and returns to
  EL0 must mask all of DAIF across the window; this file's EL2 drop and the
  userspace-entry paths are the tree's instances. The rule's full statement lives
  with [[sub-kernel-exception]].
- **Bank confusion.** Every `mov sp` in this file must be preceded by an asserted
  `SPSel`, and every `msr sp_el0` must be executing at `SPSel=1` where `SP_EL0` is
  the non-current bank. A write to the wrong bank is silent.
- **PAC key uniformity.** Keys must be derived once and applied identically
  everywhere. A change that makes them per-CPU breaks migration in a way that
  surfaces as a corrupted return address, far from here.
- **PC-relative discipline.** Everything reached before the long branch must be
  addressed PC-relative; an absolute reference resolves to a link-time VA that is
  not mapped yet.
- **The stack re-anchor must precede identity-map retirement.** Both are in the
  sequence, in different files.
- **Every determinism step owed by the primary is owed by the trampoline.** They
  are two entry paths to the same state, in one file, and the trampoline is the
  one that gets forgotten. Anything zeroed, installed or asserted before C runs
  on the boot CPU must be checked against the secondary path explicitly — a
  comment on the primary explaining *why* it is needed is the thing most likely
  to make the omission feel already handled.
- **A guard whose passing depends on the substrate is not a guard.** The NULL
  check downstream of the thread pointer held on every emulator and on no real
  machine. When a check tests for a value the platform happens to supply,
  nothing in the test suite distinguishes it from a working one.
- **Nothing reached before the MMU is enabled may make a non-leaf call.** A frame
  pushed as a Device write and popped as a cacheable read is a silent corruption,
  and leaf-ness must be verified in the generated code rather than inferred from
  the source.

## Seams

- Cross-language constants are duplicated by necessity. The assembly's are frozen by
  a compile-time assertion on the C side that names the other copy. The linker
  script's link address and window are compared with C's at the link, by two
  assertions over symbols that `kaslr.c` exports ([[sub-kernel-kaslr]]).
- `tools/board-boots.py` drives the entry, and the boot up to the first program, on boards that QEMU's own is not: the image and the
  tree in other places, no tree, a tree over the image, memory in two banks with a hole, a console
  that is off, unknown or missing, an interrupt controller whose frames have no place or are another CPU's, messages on the
  console's line, controllers and slots that the tree puts over memory, CPUs in another
  order, off, or with no way to be started. Two of its
  boards are QEMU's Raspberry Pi 4 with the uConsole's own tree. On four more the tree says what devices reach: a part, only the end, too
little, and something that cannot be. The clean lines that a board's loader leaves behind are not
  among them: no emulator has a cache.

## Caveats

**Two literals are hardcoded in assembly because assembly cannot include a C
header** — the secondary stack slot size and the CPU-count bound. Both are
handled correctly, by the only technique available: the C header carries a
`_Static_assert` pinning its own constant to the literal the assembly hardcodes,
with a message naming the assembly file. That does not compare the two languages,
but it does guarantee that changing the C side fails the build with a pointer at
the other copy. This is the tree's idiom for the problem. A constant that the
linker script holds needs no such pin: a symbol lets the linker compare the two.

**`_torpor` is the halt loop's name**, part of the project's thematic naming.
`CLAUDE.md` still lists the rename from `_hang` as a proposal "held for explicit
signoff"; the tree contains no `_hang` at all. The rename landed and the record
of it did not.

**The first real-silicon failure was four stacked defects, and this file owns
only the root.** The uninitialized thread pointer is here; the recursion that
turned one bad dereference into physical-memory corruption is bounded in
[[sub-kernel-exception]]; the bring-up timeout that had never fired in its entire
history — and so froze rather than reporting — is in
[[sub-kernel-sched-smp]], which also records the decision to treat a partial
bring-up as fatal rather than continue on fewer CPUs than were asked for. A
reader tracing that failure needs all three; no single dossier holds it, and this
note exists so the trail does not end here.

## Provenance

Read from `arch/arm64/start.S` (704 lines) and `arch/arm64/kernel.ld` (255) in
full, 2026-08-02, during the boot sweep. Re-read 2026-08-16 at `efd83109` —
`start.S` now 798, the linker script unchanged; the delta is the secondary
trampoline's determinism fix and its instrumentation
([[chg-2026-08-16-boot-entry-trampoline]]). The linker script carries five
build-time assertions — link address, boot stack size, guard page size, and two
about the kernel image fitting inside the fixed page-grain mapping (the one about a GiB
boundary went on 2026-12-28: the first map takes a table for each GiB it needs). They are the only
mechanical protection against
a layout change that would silently place kernel bytes outside the region the MMU
maps at page granularity. Re-read 2026-11-20: a sixth assertion, the floor 256 KiB under the 8 MiB window
([[chg-2026-11-20-ubsan-headroom]]).

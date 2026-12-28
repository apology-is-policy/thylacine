---
id: sub-kernel-kaslr
type: sub
parent: moc-kernel-boot
title: "KASLR — choosing the kernel base, and the addresses that are not yet true"
code:
  - arch/arm64/kaslr.c
  - arch/arm64/kaslr.h
audit: hard
guarded-by: [inv-i16]
validated-by: [prose, gate-smp]
locks: []
abis: []
design:
  - "docs/ARCHITECTURE.md section 5.3"
created: 2026-08-02
updated: 2026-12-28
---
## Purpose

Pick a randomized offset for the kernel's high virtual base, apply any
relocations that offset invalidates, and hand the result back to the stub so the
MMU can be programmed and the long branch taken. It also seeds the stack-canary
cookie, because this is the earliest point where entropy exists.

## Contract

Called once, from [[sub-kernel-boot-entry]], with the MMU off and the program
counter at the load physical address. Returns the chosen slide. After it returns,
the accessors reporting the offset, the seed source, the runtime high base, and
the cached load-PA bounds are all valid, and the canary cookie is live.

The slide is **always non-zero** and always aligned to the kernel's window, 8 MiB. Non-zero is a
contract, not an accident: if the entropy mixes to zero in the masked bits the
result is forced to the minimum alignment rather than left at zero, so there is
no input under which the kernel runs unslid.

## Mechanism

**Entropy, in priority order.** A firmware-supplied dedicated seed is preferred;
then a general random seed, which is what QEMU publishes; then the architectural
counter as a last resort. Which one was used is recorded and printed, because the
counter path is materially weaker — a few milliseconds of boot variance in the
low bits — and a developer needs to be able to tell at a glance whether the
randomization is real.

**The seed is a secret for as long as the kernel runs.** The mix is a bijection
and published, so whoever reads the firmware's seed has the slide and the stack
cookie. `boot_main` therefore wipes both properties from the device tree after
their last reader and before the first program (`dtb_wipe_seeds`,
[[sub-kernel-dtb]]). Until 2026-12-28 every program could read them in
`/hw/chosen`. The slide itself can be had from `/ctl/kernel-base` (host owner),
from another process's `kstack` and `kregs` (host owner or `CAP_DEBUG`,
[[sub-kernel-devproc]]) and from the console's boot lines and fault dumps.

**Mixing.** A standard multiply-xorshift avalanche spreads structured low-bit
entropy across all 64 bits. It matters most on the counter path, where the raw
value's high bits are nearly constant across boots. The mix is exposed for
testing precisely because it is the one part of this file that is a pure function
— everything else is entangled with the machine state.

**The slide.** Masking preserves eleven bits at 8 MiB alignment, giving 2048
masked values inside a 16 GiB range; the non-zero contract folds the zero value
onto the first step, so 2047 distinct slides. That is deliberately narrower than the
address space allows. The alignment has been widened twice, each time because a
sanitizer build's image outgrew the fixed page-grain mapping, and each widening
costs a bit of entropy — the current figure is the accumulated result of image
growth, not a security calculation. The third widening is the sanitizer's alone:
its kernel, which only the tests run, has a window of 16 MiB and a slide of ten
bits, and an assertion in `kaslr.c` refuses to compile any other kernel with a
window that is not 8 MiB. The size comes from `KERNEL_WINDOW_BITS` in
`kernel/CMakeLists.txt`, for the compiler and the linker both. Bounding the range also keeps the slide
inside a single top-level table entry, which is what lets the table builder stay
simple.

**Relocations.** The relocation section is walked and every relative entry gets
the slide added to its addend. Target addresses are stored as link-time VAs, so
each is converted to a physical address using the runtime-derived delta — the
writes happen with the MMU still off. The section is not empty: measured
2026-10-27, the kernel ELF carries 4997 `R_AARCH64_RELATIVE` entries (pointers
in static data), and the linker leaves each slot 0 in the image, so until the
walk runs every such pointer reads 0, and after it a high VA that is unmapped
until the MMU is on. Code that runs before the MMU, the fault path included,
must read no such pointer.

**The canary.** The cookie is seeded from the same mixed entropy, mid-function,
which forces this function to opt out of stack-protection: its prologue would
save the pre-init magic and its epilogue would compare against the post-init
cookie. Functions called before the seeding see the old value at both ends;
functions called after see the new one at both ends, the relocation walk among
them (it runs after the seeding). The single function that straddles the change
is the one exempted.

## Data structures

Four file-scope values: the offset, the seed source, and the load-PA bounds of
the image. The last two are `volatile`, and that is **load-bearing rather than
stylistic**.

Under PIE at optimization, clang observes that the bounds are only ever assigned
from the address of a linker symbol — which it is entitled to treat as a
link-time constant — and rewrites the storage as a one-byte "was it set" flag,
returning the link-time address from the accessor. That is correct everywhere
except here: before the long branch, the PC-relative computation at the
assignment site yields the *load physical address*, and the link-time VA is a
different number. Forcing real eight-byte memory traffic is what makes the
accessor return the address that was actually computed.

The same expression evaluates differently before and after the long branch, which
is exactly why the values are cached at all: later consumers that need the load
PA cannot recompute it, because by then the identical source line yields a high
VA.

## Concurrency

None. Single CPU, MMU off, interrupts masked. Everything written here is
read-only for the remainder of the boot and the system's life.

## Invariants enforced

- **[[inv-i16]]** — a randomized, never-zero kernel base, with the entropy source
  reported rather than assumed.

## Error paths

There is no failure return. Absent entropy sources degrade to the next source
and, in the limit, to a counter read that always yields something. An
unsupported relocation type halts at a breakpoint instruction rather than
proceeding — the reasoning being that a relocation the walker cannot apply leaves
a wrong address in the image, which becomes a fault somewhere unrelated much
later; stopping at the point of detection is the only way that ever gets
diagnosed. Since 2026-10-27 that stop prints: the boot CPU's vectors are
installed at their load PA before the first C call ([[sub-kernel-boot-entry]]),
so the breakpoint reaches the exception path and extincts with the MMU off.
Before that, it vectored through a reset-UNKNOWN base and hung silently. The comment is candid that this is a build misconfiguration surfacing
at runtime because there is nowhere better to catch it.

## Performance

Irrelevant. One counter read, one hash, a walk over an empty section.

## Prosecution

- **Where the seed can be read.** A new source of entropy, or a new view of what
  the firmware left, owes the question who can read it once programs run.
- **The cookie gives the seed back.** `mix64` can be undone, so one leaked stack
  cookie is the slide as well (`dtb.seeds_wiped` does just that).
- **The never-zero guarantee** must survive any change to the mask or the mixing.
  A slide of zero is not a crash; it is a silently unrandomized kernel.
- **The seed-source reporting must stay honest.** The value of the diagnostic is
  entirely that it distinguishes real entropy from the counter fallback; a change
  that reports the intended source rather than the used one removes the only
  signal that randomization degraded.
- **The `volatile` on the cached PA bounds is not removable.** It looks like
  redundant defensive typing and is the fix for a specific observed
  miscompilation.
- **The exemption from stack protection is bounded to exactly the function that
  changes the cookie.** Widening it, or moving the seeding into a callee, breaks
  the prologue/epilogue pairing argument in a way nothing would detect.
- **The relocation walk writes through physical addresses derived at runtime.** A
  change that used link-time addresses directly would write to unmapped memory
  before the MMU is on.

## Seams

None. The link-time base stands in this header and in the linker script, since
position-independent code cannot read the linker's. `kaslr.c` exports C's value and
C's window as the absolute symbols `c_kernel_link_va` and `c_kernel_window_bits`,
and `kernel.ld` refuses to link when either differs from its own
([[seam-kaslr-link-va-unchecked]], closed).

## Caveats

**The relocation walk runs on every boot (corrected 2026-10-27).** This note
said the section was empty and the walker's loop body had never run; the image
had gained absolute references since, and a 2026-10-27 measurement counted 4997
entries. Every boot that reaches the banner exercises the walk. The test it lacks
is a direct one: nothing compares a relocated slot with its expected value.

**Widening the slide is not free in the way it looks.** The alignment is coupled
to the fixed page-grain kernel mapping: this header, the linker assertions and
the table builder all take it from the build's `KERNEL_WINDOW_BITS`. Raising that
number for the kernel people run takes a bit from its base, and the assertion in
`kaslr.c` is there so that nobody does it in passing.

**A fault-test provoker sits in `kaslr_init` (2026-10-27).** Under
`THYLACINE_FAULT_TEST_vbar_pre_reloc` it calls `fault_test_unaligned_load` right
after the DTB parser is initialized, before the seeding and the relocation walk:
an Alignment fault with the MMU off and the image unrelocated, which only the
boot CPU's PA vectors turn into an `EXTINCTION:` line ([[sub-kernel-boot-sequence]]).

## Provenance

Read from `arch/arm64/kaslr.c` (275 lines) and `kaslr.h` (115) in full,
2026-08-02, during the boot sweep. One registered test covers the avalanche
property of the mix function. `dtb.seeds_wiped` (2026-12-28) computes the seed
from the cookie and the slide from the seed, so it fails when the slide and the
cookie do not come from one draw. The relocation walk has no direct test — it is
covered by the boot succeeding.

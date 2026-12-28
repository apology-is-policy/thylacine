---
id: sub-kernel-dtb
type: sub
parent: moc-kernel-boot
title: "The device tree — where the hardware view comes from"
code:
  - lib/dtb.c
  - tools/test-pci-msi-dtb.py
  - tools/test-dtb-seeds.py
  - tools/host-tests/dtb-seeds.c
  - kernel/include/thylacine/dtb.h
  - kernel/test/test_dtb.c
audit: hard
guarded-by: [inv-i15, inv-i16]
validated-by: [prose, gate-smp]
locks: []
abis: []
design:
  - "docs/ARCHITECTURE.md section 5"
created: 2026-08-02
updated: 2026-12-28
---
## Purpose

Parse the flattened device tree the bootloader placed in RAM, and answer every
question the rest of the kernel asks about the machine: where RAM is, where the
console is, how many CPUs there are and how to start them, where the interrupt
controller and the timer live, how PCI interrupts are routed, and what entropy
the firmware left behind.

This file is the sole source of hardware knowledge — [[inv-i15]] in one
sentence. Nothing else in the tree is permitted to know a hardware address by
having it compiled in, with two argued exceptions the invariant names.

## Contract

Initialized once from the physical address the bootloader passed, before anything
else in boot. Every accessor is read-only (the one writer is the wipe of the
seeds, below), returns a boolean or a sentinel for
absent, and never faults on a tree that lacks what was asked for — a missing
property is an ordinary answer, not an error, because the same kernel binary must
boot on machines that differ.

There is a second, later contract: after relocation, the parser reads from a
kernel-owned buffer rather than the bootloader's memory, and the original blob's
mapping may be withdrawn.

## Mechanism

**Reads are constrained to four aligned bytes, through `volatile`.** Before the
MMU, kernel data accesses are Device-nGnRnE, which mandates natural alignment for
the access width; the structure block is only guaranteed four-byte aligned. Clang
was observed fusing two adjacent four-byte reads into one eight-byte load, which
faults. The `volatile` is what prevents the fusion. This is the second place in
the boot path where a correct compiler optimization is wrong because the machine
is not the one being modelled.

**The walker is a token loop**, and the entry points are built on it in two
distinct styles, for a reason that was learned the hard way.

The simple style tracks "am I inside the node I want" with a flag and reads the
property when it appears. It works for nodes matched by *name* — memory, chosen,
the power-management node — because the name arrives at the node's opening token,
before any property.

The other style cannot use a flag, because **property order within a node is not
guaranteed**. A node's `compatible` property may appear *after* its `reg`, and it
does for the console on the reference platform. So node-matching lookups keep a
per-depth accumulator stack, collect both the match and the payload wherever they
appear, and emit at the node's closing token. The comment records the earlier
single-flag version as the bug this replaced.

One lookup of this kind answers with an interrupt: `dtb_get_compat_spi` gives the
number and the trigger of a device's first line from its `interrupts`, the three
cells of the interrupt controller's binding. It answers only for a shared
interrupt inside the architecture's range, and writes nothing when it refuses.
The clock chip's alarm uses it ([[sub-kernel-timer]]).

**Depth is capped**, and exceeding it degrades to not-found rather than
misbehaving: the stack index advances unconditionally but every access is guarded,
so a node nested deeper than the cap is simply never matched, and a parent's
accumulators are not disturbed by descending past it.

**Relocation to a kernel buffer.** The blob is copied to buddy-allocated pages
once the allocator exists, and the parser switches to reading through the kernel
direct map. This is what allows the identity map to be retired later in the boot
sequence. The comment is honest that reading the original through the direct map
*before* this point empirically fails, and attributes it to cache state inherited
from the pre-MMU window — an observation, not a proof.

**The firmware's seeds leave the tree before the first program runs.** The
kernel's slide, its stack cookie and a part of the CSPRNG's first key are
computed from `/chosen`'s `kaslr-seed` or `rng-seed` by published code
([[inv-i16]]), and [[sub-kernel-discovery]] shows the tree to every program. So
`dtb_wipe_seeds`, called once by `boot_main` after the seeds' last reader
([[sub-kernel-boot-sequence]]), overwrites each property of these two names, in
any node of the tree, with `FDT_NOP` tokens: header, length and value, as
libfdt's `fdt_nop_property` does it. It does so in the parser's copy and at the
same offsets of the firmware's own blob, which stays in reserved RAM. Nothing has
to remember to hide such a file: no walk finds it. Both seed getters answer 0
from then on.

It has a walk of its own, stricter than the parser's. The parser's walker ends at
a malformed token as it does at the end token, which is soft for a reader and
would be a hole here: a seed behind such a token would be missed with a good
answer. So the wipe answers true only when it saw the whole tree: both blocks
inside the blob and apart from each other, one root at the start of the structure
block, every name ended and every value inside its block, and the end token as the
block's last word (the specification's own rule, 5.4.1: words behind it could hold
a seed that no reader finds). On false the boot stops, since programs come next;
`tools/test-fault.sh seeds_left` is the witness. Nothing else in this file checks a
whole tree ([[seam-dtb-blob-internally-trusted]]); the tree-walk calls bound the
one entry they are asked for.

A tree with `FDT_NOP`s in front of its root is refused as well, although the
specification allows it: the root is offset 0 for every caller here, as it is for
libfdt, and neither can read such a tree.

**An entry's offset is taken from the token that was found.** `dtb_node_iter` and
`dtb_node_parent` once took it from where the search for the token began. With
`FDT_NOP`s in front of an entry the two differ, and the offset named a NOP: the
entry that follows a wiped property could be listed and walked to but neither
read nor asked for its size. Firmware writes such trees by itself when it takes
something out.

**Two PCI memory windows, and the second exists because a device outgrew the
first.** The host-bridge ranges property encodes an address-space code in its
high word; the walker originally matched only the 32-bit code, because every
device the tree had ever placed fits the roughly 750 MiB window that code names.

A graphics device configured with host memory presents a **multi-gigabyte**
region, which that window **structurally cannot place** — not "does not
currently", cannot. So the second code, the 64-bit window, is now matched too;
on the reference board it is a half-terabyte span.

The walker was **generalized to take the code as a parameter** rather than
copied, and the two entry points are one-line wrappers. That matters more than
it looks: the parsing is the part that took several attempts to get right (the
property-order hazard above), and a parallel copy would have duplicated exactly
the fragile half while diverging on the trivial half.

**The constant that had to change was invisible as a constant.** It appeared as
a literal comparison inside a filter — the shape that reads as *validating* the
entry rather than *selecting among* several. A reader auditing the walker sees a
well-formed check against a specification value and has no reason to ask "which
of the legal values is this, and are the others reachable?"

The generalization's own comment then had to be corrected in a later round,
because it still said the function returns the 32-bit window — true of the
wrapper, false of the shared walker it now describes. **A function that gains a
parameter gains a new contract, and the sentence above it keeps the old one.**

**The tree-walk API** is a separate, later surface: offset-addressed node and
property accessors that let a device expose the tree to userspace. Its discipline
is different from the boot accessors' — every caller-supplied offset is
bounds-checked against the block size before a pointer is formed, and name scans
are length-bounded, so a forged or stale offset from userspace is rejected rather
than followed.

**The launcher's declarations are read through the tree-walk API.**
`dtb_bootargs_count` finds the root's `chosen` node and its first `bootargs`
property, and counts the complete words equal to a token -- the launcher adds
one per device instance -- and `dtb_bootargs_has_token` asks whether there is
one. `dtb_bootargs_scan_count` and `dtb_bootargs_scan` are that word test
alone, over bytes, so the kernel suite can prove it on strings it controls
(`dtb.bootargs_whole_words`, which counts two instances, a longer word and an
absent one). A word is
delimited by spaces or tabs and never matched as a substring --
`serial-sak=10` does not answer `serial-sak=1` -- and a NUL inside the property
ends the string. Two readers rely on it: the serial SAK posture
(`thylacine.serial-sak=1`, [[sub-kernel-cons]]) and the kernel tests that need a
virtio device, which ask whether the launcher declared it
(`thylacine.virtio-net` and the rest, [[sub-substrate-kernel-suite]]). Unlike
the boot accessors' `chosen` walk, which takes a node of that name at any depth,
this reads only the root's child: the serial SAK reader had that rule before it
moved here, and an authorization token must not be satisfiable by a nested node.

## Data structures

One file-scope record: readiness, the original base, the block offsets and sizes
taken from the header, and — after relocation — kernel virtual addresses for the
structure and strings blocks. A single cached CPU count, computed on first ask.

The walker itself is three fields: a cursor, an end, and a depth. The
accumulator stacks are per-call locals sized to the depth cap.

## Concurrency

None by construction. Initialization, relocation and the wipe of the seeds all
happen on the boot CPU before secondaries exist; everything afterwards is
read-only. The cached CPU
count is written once during that window.

## Invariants enforced

- **[[inv-i15]]** — every hardware address, interrupt number, CPU identity and
  capability the kernel acts on is derived from the tree by this file.
- **[[inv-i16]]** — no program can read what the slide was computed from:
  `dtb_wipe_seeds`.

## Error paths

Uniformly soft. An absent tree, a bad magic, an unsupported version, a missing
node, a missing property, a property too short to hold what was asked for — all
return false or zero, and callers degrade. The boot survives a tree that
describes less than expected; the banner reports which lookups fell back.

Two failures are hard. Relocation running out of memory is fatal because the
identity map is about to be withdrawn. A tree whose seeds cannot be wiped is
fatal because the next thing the boot does is run programs that could read them;
so is one that is not whole, since a seed may have been missed in it.

## Performance

Every lookup is a full walk of the structure block; there is no index. On a tree
of a few hundred tokens, called a few dozen times during boot, this is
immaterial, and the simplicity buys the absence of a cache that could go stale
across the relocation.

## Prosecution

- **Property order independence.** Any new node-matching lookup must accumulate
  and emit at the closing token, not act on first sight. The flag style is
  correct only for name matches.
- **Alignment.** Every read of blob bytes must go through the four-byte
  `volatile` accessor. A widened or fused access is a fault before the MMU and a
  silent misread of a misaligned field after it.
- **Bounds on the userspace-facing surface.** The tree-walk accessors are reached
  with an offset that crossed a trust boundary; each must validate before forming
  a pointer, and name scans must be length-bounded.
- **Cap behaviour.** Exceeding the depth cap must stay a clean not-found. The
  guards are on every stack access, not on the index advance.
- **A literal inside a filter is a selection, not a validation.** The address-
  space comparison in the ranges walker looked like a well-formed check against
  a specification value and was actually a choice among several legal ones, with
  the rest silently unreachable. Any new comparison of a tree-encoded enum owes
  the question *which of the legal values is this, and who needs the others?* —
  the answer is not visible from a correct-looking equality test.
- **A parameterized walker's comment describes the wrapper, not the walker.**
  When a lookup gains a selector, its own doc comment inherits the pre-parameter
  contract and now describes only one of its callers.
- **A secret in the tree is a secret in `/hw`.** Whatever else firmware may put
  there that the kernel keeps to itself has to be wiped by the same function,
  and a new reader of the seeds has to come before it.
- **Offsets come from the token.** Any new function that hands out a
  structure-block offset takes it from the name or the data that the walker
  returned, never from the cursor before the call.
- **Relocation ordering.** The copy must happen after the allocator and before
  the identity map is retired, and both halves of that sandwich live in another
  file.

## Seams

- [[seam-dtb-blob-internally-trusted]] — the parser validates the header's magic
  and version, and validates caller-supplied offsets, but takes the blob's own
  internal offsets and lengths at face value.

## Caveats

**The depth cap's comment says it would panic; it does not.** The stated
behaviour on an over-deep tree is "we'd panic, not silently corrupt". The safety
half is right — there is no out-of-bounds access — but the mechanism is a silent
degradation to not-found. Arguably the better behaviour of the two; the comment
simply describes a different one.

**The two userspace-facing accessors validate different things.** The property
accessor checks that the name offset lies within the strings block and that the
name is terminated inside it. The iterator returns a name pointer formed from the
same untrusted offset with neither check, then measures it with an unbounded
scan. Both are reachable from the same device. The asymmetry is invisible today
because the blob is firmware-supplied; it is the concrete shape of
[[seam-dtb-blob-internally-trusted]].

## Provenance

Read from `lib/dtb.c` (1205 lines) in full, 2026-08-02, during the boot sweep.
Three registered tests: the seeds (`dtb.seeds_wiped`, below; until 2026-12-28 a
test that they were there), PCI interrupt routing, and the PCI memory window. The bootargs word test
(`dtb.bootargs_whole_words`, 2026-10-22) proves the word rule on synthetic
strings, each refusal beside an acceptance one variable away. The parser's structural behaviours — property
ordering, the depth cap, relocation — have no direct test and are covered by the
boot, which consults this file for every hardware fact it prints.

The second PCI memory window and the parameterized ranges walker are
[[chg-2026-08-16-dtb-second-window]].

`dtb.seeds_wiped` computes this boot's seed back from the stack cookie, shows
that it gives the slide, and then looks for it in the parser's copy and in the
firmware's blob, as it is and as the fold of eight cells.
`devhw.chosen_shows_no_seed` asks `/hw` for both files. On the host
`tools/test-dtb-seeds.py` drives the wipe over 19 trees and 26 broken ones under
the address and undefined-behaviour sanitizers: `tools/fdt.py` must read from the
wiped blob the tree that was written without the seeds, and this parser must list
the same for both. `--mutants` plants 31 faults and has `dtc` vouch for the blobs
(2026-12-28).

## PCI MSI discovery

`dtb_pci_msi_route` resolves the sole supported PCI host's `msi-map` and
optional mask, or its no-sideband `msi-parent`. It follows a unique controller
phandle, derives DeviceID from the requester ID, recognizes GICv2m/ITS and
translates the controller's register extent through ancestor `ranges`.
Disabled nodes/ancestors, unknown controllers, ambiguous matches, malformed
four-cell maps and overflowing extents fail without modifying the output.
ITS requires a sideband map; a bare parent cannot supply its DeviceID.
V2m's paired SPI base/count overrides are validated against the SPI namespace.

`dtb_msi_controller_n` enumerates controller frames independently of the PCI
relationship for [[sub-kernel-hwcap]] MMIO reservation, including disabled and
unreferenced frames. Discovery does not enable an MSI backend. MSI-X delivery,
ITS tables and vector retirement remain separate implementation work under
`docs/PCI-INTERRUPTS-DESIGN.md`.

Guest tests cover unaligned map bytes, masking/translation, exclusive bounds,
truncation, overflow, invalid phandles, ambiguity and malformed later rows.
The live-DTB test checks controller identity and distinct ITS DeviceIDs; the
hardware-claim test checks that controller pages are not claimable by EL0.
See [[dec-2026-09-17-pci-interrupt-domains]].

The host regression `tools/test-pci-msi-dtb.py` compiles the actual parser and
checks 29 synthetic device trees, including nonempty address translation,
disabled ancestors, absent sideband identity and ambiguous relationships. All
29 pass. Live discovery and protected-frame tests pass on GICv2/HVF and
GICv3/TCG (2026-09-17); neither result alone proves MSI delivery.

Optional MSI properties distinguish absent from malformed/duplicate; a duplicate
status or mask cannot silently become the default. The parser also checks the
MSI node's parent GIC against the initialized distributor's translated address.
The native fixtures cover both the matching and nonmatching parent, duplicate
parent registers, and duplicate status, mask, cells, phandle, compatible, map
and ranges properties.

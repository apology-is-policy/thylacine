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
  - tools/test-board-tree.py
  - tools/host-tests/board-tree.c
  - tools/host-tests/dtb/uconsole-cm4.dts
  - tools/host-tests/dtb/qemu-virt.dts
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
updated: 2026-12-30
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
is not the one being modelled. Since 2026-12-28 the file is also built with
`-mstrict-align`: the newer readers put a cell together from bytes, and clang had
joined those loads just the same.

**One whole tree, or none.** `dtb_init` looks at the whole blob once, and every
other function stands on that. The header has to be on eight bytes, of version 17
or readable as such, at most 2 MiB long (the boot protocol's bound); both blocks
lie inside the blob, behind the header and apart from each other; the header's
table of reserved memory ends before another block begins, for zeros of theirs are
no end of this table. The structure block has one root and at offset 0, which is
what `DTB_NODE_ROOT` says; every name ends and every value lies in its block; a
node's properties come before its children; no node is deeper than sixteen; and the
end token is the block's last word. A tree with `FDT_NOP`s in front of its root is
refused although the specification allows it: libfdt cannot read it either.
`dtb_health` keeps the reason, since a stop this early has no console to say it on.

**One place turns a `reg` into an address.** `dtb_node_reg` takes the widths from
the node's parent (2 and 1 where it gives none), picks the tuple, and carries the
address up through the `ranges` of every parent. It has three answers. `OK`. `NONE`:
there is no such tuple, it is empty, or it is no CPU address (PCI's three cells, a
CPU's number). `BAD`: the tree says something and contradicts itself, or the CPU
cannot reach the bus: no `ranges`, a length that is not whole, a range that wraps,
unlike widths under an identity, a parent whose addresses are not the CPU's. Of
windows that lie over one another the first that has a part of the tuple decides, as in
Linux, and it must hold all of it: a Raspberry Pi 4 has two narrow ones on its `scb`
bus and behind them one over all below 0xfc000000. All other lookups by kind
(`dtb_get_compat_reg_n`, `dtb_for_each_compat_reg`, the MSI frames) are callers, and
they pass over a node that is not on, or lies under one that is not: a board names
devices that nobody may touch. `dtb_next_compat` gives the disabled ones too, for
the kernel's list of what it keeps to itself.

**`status` has three answers** (`dtb_node_state`, over the node and all its parents): on,
off (one of them says "disabled", once), and other, for "reserved", "fail", a word nobody
knows or two of them. What we use has to be on. What keeps us away from something is void
only when it is off. Until 2026-12-28 there were two answers, and a child of
`/reserved-memory` with `status` twice was memory to give out.

**Memory, and what firmware keeps of it.** `dtb_next_memory` gives the banks one by one: all
tuples of all nodes at the root with `device_type` "memory", the empty ones
passed over, and says of each whether its node is on. The RAM of one that is not is
somebody else's (QEMU shows the secure world's so), and still no place for a device. One that contradicts itself ends the list with `BAD`, not with a
shorter list. `dtb_next_memreserve` reads the header's table, `dtb_next_reserved` the
children of every `/reserved-memory` that are not off; one without registers asks for room somewhere
and names no place; `placed` tells it from one whose registers cannot be read.
`dtb_next_release` gives the words that start the CPUs which wait in firmware's code, of
disabled CPUs too: the map holds their pages, and the start of the CPUs counts who waits for a word. `dtb_chosen_initrd` gives the place of the initial file system: two
addresses of one or two cells, both in one `/chosen` and once, or `BAD`; half a pair is not
"no file system". [[sub-kernel-mm-phys]] makes the map of memory from all of this.

**What a device reaches** (2026-12-28). `dtb_next_dma_bus` gives the buses that are on and have a `dma-ranges` with
something in it, and `dtb_dma_window` the pieces of the CPU's addresses that the devices of one reach. The way up is the one that
`ranges` takes, with two differences, both Linux's: a bus that says nothing passes an address on as it is, and an
empty property does so between unlike widths too. PCI's addresses have three cells, and the first, which says of what
kind one is, is passed over. A window that says more than the buses above let through is cut to what gets through, by the first of their windows
that has a part of it; until audit round 50 such a tree counted as one that contradicts itself, and so did any bus below a PCI function (a Raspberry Pi 5's). A piece of no size, or
one of which nothing gets through, is `OK` with size 0, so that the ones
behind it are not lost. With each piece comes by which address the devices have its first byte: of a window that is cut at its
beginning, that much further on. [[sub-kernel-mm-phys]] asks for the pieces, and [[sub-kernel-fwscreen]] for the one that has a page of ours in it.

**The console that firmware names.** `dtb_stdout` follows `/chosen/stdout-path` to its node: a path, or
the name of an alias, up to the colon. A step of the path without its unit address fits the only
child that has the name before its `@`, and none when there are two. A property that is there
twice, or is no string, is `BAD` and not "none named": the caller would go on to another console
([[sub-kernel-uart]]).

**The clock of a device.** `dtb_node_clock` gives the node that `clocks` leads to and which of
its clocks it is. The number in the property is a phandle, which a firmware build is free to
change, so it is resolved and never compared with a constant. A node with none or several, a
provider that counts its clocks with other than one cell, or two nodes with one phandle: no.
The only caller is the console's, for the switch of an AUX UART ([[sub-kernel-uart]]). `dtb_node_mailbox` goes by the same
rules from `mboxes` to the one mailbox of a node, which counts with no cell ([[sub-kernel-fwscreen]]).

**What a walk costs.** The map of memory is made with the MMU off, where every word is an
access to the memory itself. A lookup by number starts at the front each time, and the first
form of these readers did so: a vendor's tree of 2,547 tokens was gone over some fifteen times
(counted by Astra, 2026-12-28). So each of the three lists above keeps its place in the record that
is handed back, `node_prop` ends at the node's first child, and a bank is read with the root as
its known parent. `dtb_node_parent` still walks from the front: no loop over nodes may ask it
more than once for each.

**The walker is a token loop**, and nearly all lookups go through two functions
above it: `dtb_next_node` gives the nodes in the tree's order, and `node_prop` one
property of one node, with a third answer for a property that is there twice. So
**the order of the properties within a node does not matter** to them; it is not
guaranteed, and a node's `compatible` does come after its `reg` for the console on
the reference platform. The power-management node is found with a flag, which is enough
for a node known by its name.

**The CPUs** (`dtb_cpu`, 2026-12-28) are the children of `/cpus` that are on and whose
`device_type` is "cpu", in the order of their numbers, whatever the order in the tree. A
number is a `reg` as wide as `/cpus` says, with no size, and only affinity bits in it; a
CPU without such a one comes last, with a number that none has. With it come its
capacity and the way it is started: PSCI, a word to wait for, none named, or one that
nobody knows or that contradicts itself. The table is read once and holds the first
eight; the count is of all. Until then any node with that `device_type` counted, wherever
it stood and whether or not it was on, by one cell of its `reg`.

**What the whole tree says of a shared line** is `dtb_line_of`: unnamed, edge, level, disputed, when two nodes differ or one says what
no shared line can be, or unreadable, when nobody names it that can be read and there is a list that cannot. The nodes that are on are
asked first, and those that are off when none of these has the line: it is wired as the device that is off says, for whoever turns that
one on. **A node's own interrupts** (`own_line_next`) are its `interrupts-extended`, where each entry names its controller and an empty
place is a handle of 0 alone, or else its `interrupts`. A bridge without an `interrupt-map-mask` compares every bit. These are Linux's
rules; until the second review (2026-12-28) such a map, the entries behind an empty place and a device that was off were passed over in silence. **An `interrupt-map` is walked row by row** (`line_map_next`), each as long as the bridge's node and the
row's own controller say. The two questions about PCI's lines use it too; until 2026-12-28 the length of a row was guessed from the first
handle that came again, and three cells were taken for every controller. **The PCI host's windows** (`pci_window`) go through the same way up as
a `reg` (`seen_by_cpu`), with the width of the host's parent, and one that the devices behind the bridge see at another address
than the CPU is refused, for the kernel writes the CPU's address into a BAR.

**A device's interrupt** (`dtb_node_spi`, 2026-12-28) is asked of the node that its registers are
from, since the next node of its kind is another device: until then the clock's line could come
from a second chip (found by Astra). The answer is the first of the node's own interrupts, when its
controller is the one that the kernel drives (`gic_node`): up the tree, by `interrupt-parent`
where a node has one, to the first with `#interrupt-cells`. Everything that is not a plain shared
line is refused and nothing is written: a length that is no whole number of entries, flags that are anything
but the rising edge or the high level alone, a fourth cell that is not zero, a phandle that two
nodes have. What else the flags and the fourth cell can hold names the CPUs of a private interrupt. `dtb_timer_ppi` reads the
virtual timer's private interrupt by the same rules. The console and the clock
chip's alarm use it ([[sub-kernel-uart]], [[sub-kernel-timer]]).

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

It answers false only when the tree was never read or not yet copied, and the boot
stops then, since programs come next; `tools/test-fault.sh seeds_left` is the
witness. It needs no checks of its own, for `dtb_init` has seen the whole tree. (On
main, before that check came, the wipe has a strict walk of its own.)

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
delimited by blanks (`bootargs_blank`: space, tab, and the ends of a line, the set that
joey and the Warden split the same line by) and never matched as a substring --
`serial-sak=10` does not answer `serial-sak=1` -- and a NUL inside the property
ends the string. Two readers rely on it: the serial SAK posture
(`thylacine.serial-sak=1`, [[sub-kernel-cons]]) and the kernel tests that need a
virtio device, which ask whether the launcher declared it
(`thylacine.virtio-net` and the rest, [[sub-substrate-kernel-suite]]). It reads
only the root's child, for an authorization token must not be satisfiable by a
nested node; since 2026-12-28 the boot's own reads of `/chosen` do the same.

`dtb_bootargs_number` is the reader of a word with a number behind it, for the one word that the
kernel and joey both act on (`thylacine.commit-interval=`, [[sub-kernel-ninep-dev9p]]). It is joey's
rule, `bootarg_after` and `bootarg_number`, to the letter: the word stands once, the number is whole,
below the limit, and the read ends at joey's 4095 bytes, NUL or not. Two rules that differ on one
spelling would have one of the two save by the clock and the other not. `dtb.bootargs_number` has its
table, and `tools/test-joey-disks.py` runs both functions, cut from their sources, over every line of
up to five pieces out of eleven and over words at the end of the read.

`dtb_bootargs_word` reads a setting that is one word or nothing: the name once, and behind it the value it
is asked for, to the word's end. It has three answers, for a setting that is there and not understood has to
be said: none, this one, another (another value, the name twice and be it alike, a word that the end of the
read may have cut). It shares the search for the name with `dtb_bootargs_number` (`bootargs_named`).
`dtb_bootargs_count` would not do: of `x=on x=off` it counts one `x=on`. Nobody asks it yet; it is for
`thylacine.log-screen=` (BOARD-SCREEN-DESIGN 4). `dtb.bootargs_word` has its table.

## Data structures

One file-scope record: readiness, the original base, the block offsets and sizes
taken from the header, and — after relocation — kernel virtual addresses for the
structure and strings blocks. The table of the CPUs, read on the first ask.

The walker itself is three fields: a cursor, an end, and a depth. The stacks by
depth are per-call locals, and `dtb_init` refuses a tree that is deeper.

## Concurrency

None by construction. Initialization, relocation and the wipe of the seeds all
happen on the boot CPU before secondaries exist; everything afterwards is
read-only. The table of the CPUs is
written once during that window.

## Invariants enforced

- **[[inv-i15]]** — every hardware address, interrupt number, CPU identity and
  capability the kernel acts on is derived from the tree by this file.
- **[[inv-i16]]** — no program can read what the slide was computed from:
  `dtb_wipe_seeds`.

## Error paths

Soft for what is not there: a missing node, a missing property, a property too
short to hold what was asked for return false or zero, and callers degrade. The
boot survives a tree that describes less than expected; the banner reports which
lookups fell back. An absent tree and one that is not whole make `dtb_init` false,
and every accessor after it.

Two failures are hard. Relocation running out of memory is fatal because the
identity map is about to be withdrawn. A tree whose seeds cannot be wiped is
fatal because the next thing the boot does is run programs that could read them.

## Performance

Every lookup is a full walk of the structure block; there is no index. On a tree
of a few hundred tokens, called a few dozen times during boot, this is
immaterial, and the simplicity buys the absence of a cache that could go stale
across the relocation.

## Prosecution

- **One reader.** A new lookup asks `node_prop` and `dtb_node_reg`; it does not read
  a `reg` with widths of its own, and does not act on a property before it knows the
  node. `BAD` is not `NONE`: a caller that treats them alike goes on with a tree
  that contradicts itself.
- **The whole check comes first.** No function here bounds the blob's own lengths
  again. Whatever makes the blob change after `dtb_init` (an overlay, a second tree)
  owes that check anew.
- **Alignment.** Every read of blob bytes must go through the four-byte
  `volatile` accessor. A widened or fused access is a fault before the MMU and a
  silent misread of a misaligned field after it.
- **Bounds on the userspace-facing surface.** The tree-walk accessors are reached
  with an offset that crossed a trust boundary; each must validate before forming
  a pointer, and name scans must be length-bounded.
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

None open. [[seam-dtb-blob-internally-trusted]] closed on 2026-12-28.

## Caveats

**A node of a kind answers alone.** `dtb_get_compat_reg_n` asks the first enabled
node of the kind; when its registers are `BAD` it is false, and a second node of the
same kind is not tried.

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
`tools/test-dtb-seeds.py` drives the wipe over 19 trees under the address and
undefined-behaviour sanitizers: `tools/fdt.py` must read from the wiped blob the
tree that was written without the seeds, and this parser must list the same for
both. `--mutants` plants 10 faults.

`tools/test-board-tree.py` (2026-12-28) asks everything else. Two boards are written
by hand in `tools/host-tests/dtb`, the uConsole with a Compute Module 4 and QEMU's
`virt`, and what the reader has to say of them is written down by hand as well. For
these and for the random trees, 13,292 registers up to eight buses deep, the reader
must agree with a model in Python that shares no formula with it: it cuts a tuple
where a window begins or ends and asks who holds each piece. Fifty trees with a lie
in them must be refused for the reason that is meant. Three hundred more random trees are of controllers,
devices and bridges, and what they say of their lines is written down as they are made: that has to be what
the model reads in them, and what the reader says (the second reviewer's idea). `--mutants` plants 194 faults,
and has `dtc` vouch for the blobs. Asked about the uConsole, the reader of
main at 71324a138 finds one bank of 0x3b40000000000000 bytes, no console, and an
interrupt controller at an address that does not exist.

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
Its blobs live in a temporary folder that goes with the run: one that an earlier
run left would stand in for one that `dtc` did not write.

Optional MSI properties distinguish absent from malformed/duplicate; a duplicate
status or mask cannot silently become the default. The parser also checks the
MSI node's parent GIC against the initialized distributor's translated address.
The native fixtures cover both the matching and nonmatching parent, duplicate
parent registers, and duplicate status, mask, cells, phandle, compatible, map
and ranges properties.

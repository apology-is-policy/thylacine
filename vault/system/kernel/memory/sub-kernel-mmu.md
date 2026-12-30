---
id: sub-kernel-mmu
type: sub
parent: moc-kernel-memory
title: "The MMU — page tables, the PTE encoders, and the aliases that keep W^X true"
code: [arch/arm64/mmu.c, arch/arm64/mmu.h, arch/arm64/pte.h, arch/arm64/directmap.c, arch/arm64/directmap.h, arch/arm64/firstmap.c, arch/arm64/firstmap.h, tools/test-direct-map.py, tools/host-tests/direct-map.c, tools/test-first-map.py, tools/host-tests/first-map.c, kernel/test/test_mmu.c, kernel/test/test_directmap.c]
audit: hard
guarded-by: [inv-i12, inv-i13, inv-i16, inv-i31, inv-i32, inv-i39]
validated-by: [prose, gate-smp]
locks: [lock-vma]
hazards: []
abis: []
design: ["docs/ARCHITECTURE.md", "docs/PORTABILITY.md"]
created: 2026-08-03
updated: 2026-12-30
---
## Purpose

Everything that turns an address into a physical location. The boot-time table
construction, the permission encoding that [[inv-i12]] is made of, the kernel's
own three views of memory, the per-Proc user tables, and the two places the
kernel deliberately holds a second mapping of a page it already has.

The largest file in the memory area and the one with the most invariants
sitting on it, because it is where policy stops being a rule and becomes bits.

## Contract

Grouped by what they are for, since the file is long:

| group | entry points |
|---|---|
| bring-up | `mmu_build_first`, `mmu_program_this_cpu`, `mmu_retire_ttbr0_identity` |
| kernel views | `mmu_map_ram`, `mmu_map_mmio`, `mmu_map_shown`, `pa_to_kva` / `kva_to_pa` (in `page.h`) |
| kernel stack range | `mmu_kstack_map`, `mmu_kstack_unmap` |
| per-Proc tables | `proc_pgtable_create` / `_destroy`, `mmu_install_user_pte[_attr](as, exempt, ..)` (1 on an identical leaf), `mmu_replace_user_pte_attr` (the COW break's in-place leaf replace), `mmu_user_pte_admits` (the fault path's resolved-by-a-peer probe), `mmu_uninstall_user_range(as, ..)` (returns the leaves cleared), `mmu_clear_user_range` with `mmu_clear_end` (the same with the wait and some tables left for later) -- the tables charged and reclaimed since B-1a' (below) |
| self-modification | `mmu_patch_text`, `arch_icache_sync_range` |
| cross-Proc | `mmu_cross_proc_read` / `_write` |
| W^X | none: the leaf encoders check every value through `pte_violates_wxe` (`pte.h`) |

## Mechanism

**Three kernel views of memory, one user view.**

`TTBR1` (high addresses) carries the kernel: the image at a KASLR-slid address,
a **direct map** giving every page of RAM in use a fixed kernel address by linear
offset, and a **vmalloc** range where device registers get page-grain mappings
discovered from the device tree. `TTBR0` (low addresses) carries whichever
Proc is running.

**The first map of low addresses** (`firstmap.c`, 2026-12-28) is what the MMU is turned on with: the
pages of the image and of the firmware's device tree at their own addresses, the tree read only,
and nothing else. Until then it was the low 4 GiB in blocks, devices and what a board has no
memory at included, all of it open to a CPU that reads ahead. Its upper tables come from a pool of
seven by need; by the lengths of the image and the tree there can be no more. The image's own
tables are the ones that the high mapping has. A tree in one of the image's 2 MiB gets a copy of
that table for the low map alone, or its pages would appear in the kernel's high window.
`tools/test-first-map.py` walks the tables of 20,000 random boards on the host.

It is **retired** once nothing needs it — the device tree has moved to a direct-map buffer, the
stacks to the direct map, and the console never was in it. Retiring it means a stray "use a
physical address as a virtual one" bug faults loudly instead of quietly working. The root is
emptied and stays in place, so the register never points at physical zero.

A kernel thread runs on that emptied root, on ASID 0, and the switch reads ASID 0
as "this thread holds no V state". The root's address was captured before the MMU
came on, and it is `volatile` for the reason `kaslr.c`'s image bounds are: clang
sees one store of one link-time constant, shrinks it to a was-it-set byte, and
answers a read by computing the address again at the reader's PC, which by then is
a high VA.

**The permission encoding is the invariant.** Composite constants —
`PTE_KERN_TEXT` (read-only, executable at EL1), `PTE_KERN_RO` and `PTE_KERN_RW`
(both execute-never) — make the forbidden combination unconstructible, and
fifteen `_Static_assert`s pin the bits of all seven composites, the EL1 leg
(read-only or `PXN` on each) and the EL0 leg (`UXN` on all seven: EL0
instruction fetch ignores AP), so a refactor that made kernel text writable, or
any kernel memory executable at EL0, fails the build rather than the boot.

**And every leaf is checked as it is built** (operator vote 22, 2026-10-27).
Four encoders build every leaf descriptor there is -- `make_block_pte_l1`
and `make_block_pte_l2` (kernel blocks), `make_page_pte_l3` (kernel pages) and
`make_user_pte_l3` (a user's; the other three are in `pte.h`) -- and each returns its value through `pte_wxe_checked`,
which asks `pte_violates_wxe` (writable, AP bit 7 clear, with `PXN` or `UXN`
clear) and extincts with `PTE violates W^X at install (kernel L1 block)`,
`(kernel L2 block)`, `(kernel page)` or `(user page)` before any table can hold
the value. For a kernel leaf the compiler does the checking: every kernel caller
passes a constant composite, so a clean one folds the check away (neither shipped
kernel contains the kernel bodies) and one edited past its asserts folds to an
unconditional extinction at its first use, in `mmu_build_first` with the MMU
off (Caveats) or in the direct map's. For a user leaf, whose prot is a run-time value, the check runs
every time. It is the backstop, not the gate:
the composites are clean by the asserts, and a user `WRITE|EXEC` never reaches
the encoder (`vma_alloc` refuses the VMA, and both install entries refuse the
prot). What it catches is a regression in either -- a composite edited past its
asserts, or a caller that bypassed the VMA layer.

`make_user_pte_l3` derives user permissions from a VMA's prot: writable →
read-write for both levels; readable → read-only for both; neither → no EL0
load or store at all (`AP[2:1]=10`, read-only at EL1). That last row is the
**execute-only** leaf of a sealed code region (B-2b, 2026-10-07): EXEC without
READ, which `vma_alloc` lets exist only over a code Burrow
([[sub-kernel-vma]]); before B-2b the encoder read "neither" as read-only for
both, and prot none never reaches a leaf. Executable → user-execute allowed,
otherwise not. The kernel-execute bit is set unconditionally, because
the kernel never executes user pages. The cacheability attribute is a MAIR index
the caller passes directly — `NORMAL_WB` for cacheable RAM (the anon/code/DMA
default), `DEVICE` (nGnRnE) for MMIO registers, and, since V-2, `NORMAL_NC`
(write-combining) for host-visible shared memory. Two encoder-level guards sit
beneath the syscall layer as defence in depth: the index must name a defined
MAIR byte, so an out-of-range value **extincts** rather than selecting an
unimplemented attribute or overflowing the field; and — the W^X half — an
executable mapping **extincts** unless its index is `NORMAL_WB`. That last guard
was widened at V-2 from *reject execute-on-device* to *confine execute to
cacheable RAM*, which also rejects execute on the new write-combining index: an
executable page is only ever legitimate on Normal-WB, so this is [[inv-i12]] one
level below the VMA gate that already forbids W^X.

The install entry keeps its original boolean device-flag form as a thin wrapper
over the index-aware `mmu_install_user_pte_attr`, so the boolean→index mapping
lives in exactly one place — a bare `false` and `MAIR_IDX_DEVICE` share the bit
pattern 0, and letting every caller supply a raw index would invite exactly that
fat-finger.

**Two deliberate aliases**, and they are the same idea used twice:

*Self-modification.* The boot-time instruction patcher writes kernel `.text`
through a scratch mapping that is read-write and execute-never, while the
canonical mapping stays read-only and executable. Two virtual addresses, one
physical page, neither PTE ever both writable and executable — not even
momentarily. It resolves the physical address by *asking the hardware to
translate* rather than assuming the image's load offset, so it is correct under
any KASLR slide. Then instruction-cache maintenance: clean the data side at the
scratch address, invalidate the instruction side at the canonical one — the same
physical line, since the caches are physically tagged.

*Cross-Proc debug access.* Walk a target's tables through the direct map to
read or write its memory without a fault-in. The write refuses a read-only leaf,
so a debugger writes data and never text.

**Nothing writes a direct-map leaf at runtime.** A kernel stack's guard once had to be
whole pages of the direct map, which meant demoting large blocks, a break-before-make
while a peer walks the same tables. #808 closed that by page-mapping the whole allocator
zone at boot, at a cost of 0.2% of RAM and all of the direct map's TLB reach. Stacks now
live in a range of their own, so neither the toggles nor the page map has a reason to
exist. Since 2026-11-03 the zone keeps the blocks it was given, and the race went with the
transition it needed.

**The direct map is the board's map of memory** (`directmap.c`, 2026-12-28). It has every
page of RAM in use that firmware lets us map, and no other address: the CPU may read ahead
in whatever is Normal memory, so a block that reaches past a bank's end is an access to a
device waiting to happen. Until then GiB 1 to 8 were mapped whole, which is right for a
QEMU guest and for no board. An entry is a block of 1 GiB or 2 MiB where memory fills it,
and a table where the memory has an edge or the kernel lies. The image's pages take their
rights from the image's own table: read only where that is, absent at its guards, never
executable, so a write to `.text` has no way round I-12 and no second list of sections or
guards can drift.

`mmu_map_ram` builds it, once, when [[sub-kernel-mm-phys]] has the map and before the
first page is given out. The tables are counted first, lie in the lowest free run and are
held from then on; the 36 KiB (68 in a sanitizer's kernel) that the image had for them are
gone. They are written through two scratch pages of the vmalloc range, one for each level,
since nothing else maps them yet: what a slot had before is broken and invalidated before
it has the next, or a table would be written over the one before it
(`directmap.scratch_page_changes_hands`). The first level is linked into the root last, so no walk finds a table
that is not whole.

The file that works all this out knows no register, so `tools/test-direct-map.py` walks its
tables on the host: 10,000 random boards, every run of pages, its rights and where it leads
against what the ranges alone say, and no table where a block would do. In the guest
`directmap.is_the_map` asks the hardware's translation the same, and
`directmap.image_is_alike_in_both` compares the image's two mappings page by page.

The region for devices ([[sub-kernel-devmem]]) is in it as blocks of 2 MiB that are Normal and not cacheable
(`PTE_KERN_RW_NC_BLOCK`), and a GiB that has a part of it is a table. It begins and ends at 4 MiB, so no
block has both kinds, and it is there from the first table on: no leaf changes its attribute later.

**The image's own mapping ends with the image.** The rest of its window was mapped as well,
which gave memory of the allocator a second, writable address.

**Unmapping and the invalidate.** Clearing a user PTE is not enough; the stale
translation must be flushed. The range clear (`mmu_uninstall_user_range`) goes from leaf table
to leaf table (`next_leaf_table`): each step starts from the root, so that a table may be
reclaimed between two, and passes the absent entries of one table in place. Until 2026-12-25
it walked from the root for each of them, 512 times for a page in a GiB (audit round 30, F1;
`protect.uninstall_range_passes_tables_in_place`). It
clears each leaf, then broadcasts an invalidate by address and waits for it. Skipping this was a real
bug: detached memory kept working through cached translations, and when the
allocator returned a *different* physical page for the same address on
re-attach, writes went to the recycled page — content-dependent corruption that
only fired under particular allocation patterns.

**A picture that the display reads** (`mmu_map_shown`, 2026-12-30) is somebody else's memory, in no other map of ours: Normal, past the caches, never
executable, out of the same range as `mmu_map_mmio`. That range ends the kernel when it runs out, so this one asks first: unless `leave` pages are left for all
that is mapped later it is `NULL` and nothing is taken. The caller has made sure that no memory of ours is in it ([[sub-kernel-fwscreen]]).

## Data structures

Static tables in BSS for the kernel's own maps: two roots, the first level of the
direct map, and the page-grain tables covering the image and the vmalloc range. The
rest of the direct map's tables come from memory at boot. Per-Proc trees are allocated from the buddy, zeroed, and freed by
a recursive walk that frees **only translation-table pages** — leaf pages belong
to the VMA layer and are freed through the Burrow's refcounts.

Every page-table page is wiped as it returns to the allocator, by `free_pages` as every page is
(since 2026-12-29; by a function of this file until then): a freed
level-3 table is full of physical addresses of user pages, and a speculative
walker reaching a recycled page should find zeros.

## Concurrency

The kernel tables are built once, single-CPU, before secondaries start; they are
read-mostly for the rest of the boot. The runtime mutation paths are the leaf
flips described above, which need no lock by construction, and the per-Proc
paths, which are serialized by the caller's address-space lock ([[lock-vma]];
[[sub-kernel-fault]] holds it across the whole resolve-and-install).

### How other CPUs see tables this one built — and a safety argument that was fiction

The primary builds and mutates the tables through **cacheable** mappings, and
there is **no cache clean anywhere** on that path. That is sound for every
walker, and the reason is a translation-control setting rather than any
maintenance: the walks themselves are configured cacheable and inner-shareable,
so a secondary's table walker **participates in coherency** and observes the
primary's dirty lines directly.

This dossier previously said nothing about that, which is worth admitting
plainly: it was not wrong here, it was silent, and **an omission that happens to
avoid an error is not a correct treatment of the topic.**

The account that *was* written down, in the source, was **false twice over**. It
claimed the table builder cleans the tables to the point of coherency, and named
the instruction it used to do so. No such clean exists — and the named
instruction operates to the point of *unification*, not coherency, so it would
not have accomplished what was claimed even if it had been there.

Nothing was ever broken, because the coherent walker never needed it.

**That is the whole lesson: a safety argument can be entirely fictional while the
system is correct, which proves the argument was never what made it correct.** A
reader auditing multi-processor coherence would have found that comment, believed
the tables were cleaned, and reasoned from a false premise to a true conclusion —
with nothing available to signal the gap, because the conclusion checks out. The
comment survived precisely *because* it was describing something inessential; a
fictional account of a load-bearing mechanism would have been falsified by the
first failure.

The genuinely non-coherent accesses on this path are elsewhere and are handled
explicitly: the secondary's own writes before its translation is enabled, which
bypass the caches and are confined to a documented mailbox protocol
([[sub-kernel-boot-entry]]).

The patcher runs single-CPU with interrupts fully masked, before any secondary
exists. Full masking rather than interrupt-only is deliberate: it also closes
the window between asking the hardware for a translation and reading the result.

Per-Proc table *teardown at death* is safe against a concurrent walk because
the Proc is provably not running anywhere by then — its last thread has exited,
switched out for the last time and been freed ([[inv-i48]]) — and its leaf mappings were already
invalidated. The freed tables can therefore be recycled immediately. A table
reclaimed while the space is LIVE (B-1a' audit F1, below) has no such argument
available -- a sibling thread may be running on another CPU -- so it is a
break-before-make on the table descriptor: the parent entry written invalid,
`dsb ishst`, `tlbi vaae1is` on a VA under it, `dsb ish`, and only then the
page freed; the software walkers of a user tree (the debugger's
`mmu_cross_proc_*`, the clone, the drain) all run under the space's lock,
which the reclaim holds.

## Invariants enforced

[[inv-i12]] — the composites, the fifteen asserts, the encoders' check of every
leaf, the user encoder, and both transient aliases. The **gate** is not here: it
is `vma_alloc`'s rejection ([[sub-kernel-vma]]). This file makes the invariant
*representable*, unbreakable-by-refactor and fail-closed at the leaf; one `if` a
layer up makes it *true*.

[[inv-i13]] — the address-space split itself. Kernel and user live in different
translation roots.

[[inv-i16]] — the image is mapped at a slid address; the slide is what the
direct map's translation helpers and the patcher's hardware-translate both have
to be correct under.

[[inv-i31]] — the rolling ASID model's counterpart here: the invalidate on
unmap is all-ASID at the tightest address scope, which is why the ASID argument
threaded through these functions is vestigial and documented as such.

[[inv-i39]] — cross-Proc read and write, confined to the target's own tables,
never faulting anything in, and refusing to write a read-only page. Since B-2b
`cross_proc_resolve` also refuses a leaf with no EL0 read (`AP[1]` clear): the
debug reader resolves the leaf to its page and copies through the direct map,
where no permission bit of the leaf applies, so without the check
`/proc/<pid>/mem` would read back a sealed region's bytes.

It refuses a leaf whose physical address is not RAM, too (`phys_pa_is_ram`: the
allocator's zone, which is the RAM the direct map covers). A driver's MMIO
window, a PCI BAR window and a host-memory window are leaves like any other,
but nothing in the direct map stands for them: on the emulated machine their
addresses lie below the first mapped gigabyte, or far above the last one (a BAR
too large for the 32-bit window is placed at 512 GiB), and the copy took a
kernel translation fault and ended the world; on a board whose devices sit inside the
mapped range it would have been a byte-wise, cacheable access to device
registers. The test is on the address and not on the leaf's memory attribute,
because a cached host-memory window is a device behind a Normal attribute. To
the debugger a device window reads as a hole. `devproc.debug_mem` maps the
interrupt distributor's address into a target three times, behind the Device
attribute and behind both Normal ones, and maps a RAM page behind the Device
attribute: the three are refused and the RAM page is served, so a resolver that
judged by the attribute fails the test. A copy that starts in RAM and runs into
a device window or a hole is short at the page boundary.

The test leans on a device window never being RAM, and that is enforced where
windows are made: `kobj_mmio_create` refuses a claim that shares a byte with
the machine's memory bank ([[sub-kernel-hwcap]]). Before 2026-11-10 it refused only the ranges
the kernel reserved for its own devices, so a holder of the broad hardware
allowance could claim a window over the kernel image; that leaf was in the
zone, and a copy through the image's read-only alias took a permission fault.

**`TCR_EL1.E0PD1`** is set where `ID_AA64MMFR2_EL1.E0PD` says that there is one (2026-12-28): a program's look at the upper
half faults then in a time that does not say whether something is mapped there, which would give it the kernel's slide
([[inv-i16]]). A Cortex-A72 has no such bit.

**`mmu_first_map_stands`** says whether a low address can still be the kernel's own; [[sub-kernel-fault]] asks it before it
gives a fault there a name of the kernel's.

**The window that devices are mapped in** has a lock since 2026-12-28 (`g_vmalloc_lock`, a leaf): a claim of a PCI function
maps registers while the machine runs, and two CPUs that did so at once could be given one place. The boot takes none before the
MMU is on. `directmap.two_cpus_map_at_once` holds the lock while another CPU comes to map, which has to wait, and then has the two map in step and looks what is at each address. Nothing is ever given back.

**`mmu_pa_bits`** is the number of physical address bits a translation may
output: the CPU's implemented size (`ID_AA64MMFR0_EL1.PARange`), capped at the
40 that `TCR_EL1.IPS` is programmed for (a static assertion ties the cap to
that setting). `mmu_install_user_pte` and the leaf replace refuse an address
past it, and `mmu_map_mmio`, whose callers are the kernel's own, extincts on
one; all three used to compare against 40 whatever the CPU had. An Apple core
under its hypervisor reports 36, and a leaf above that takes an address size
fault on first use. From EL0 the pager answers that with `snare:bus`; a kernel
copy through such a leaf had no answer and ended the kernel (measured:
`unclassified kernel fault (ESR) 0x96000003` at `uaccess_load_u8`).

**I-42** — the JIT's outward generalization of the self-modification alias
(the [[sub-kernel-burrow]] `BURROW_TYPE_CODE` dual mapping), and its two I-cache
obligations both ride this file's primitive, `arch_icache_sync_range`. *At
create*: a code Burrow's backing is a recycled anon page, and zeroing it — which
makes an un-emitted page decode as `UDF #0` rather than run residue — does **not**
touch the instruction cache, and nothing on the free path does either (unmap
broadcasts a TLBI, a *TLB* operation; `free_pages` performs no cache maintenance).
So a fresh code region could carry a previous region's I-cache lines and execute
bytes the Proc never emitted; the I-cache is therefore invalidated over each
fresh page before any RX PTE can name it (the CL-7k-3 F1 finding — the code
Burrow had been the sole executable backing in the tree that skipped this, where
`exec.c`'s eager paths and `fault.c`'s FILE demand-page arm already did it).
Since B-2a (2026-10-07) the region is committed page by page, so the
invalidate runs in the fault arm's commit ([[sub-kernel-fault]]), not at
create. *At publish* (`SYS_ICACHE_SYNC`): the maintenance runs on the
**direct map**, never the user VA — `dc cvau`/`ic ivau` can take translation
faults and a user VA is exactly what a caller can arrange to be unmapped. The
clean is exact through any alias (data caches behave as PIPT). The invalidate
by the direct-map VA is exact only on a **PIPT I-cache**: a VIPT one indexes
lines by the VA they were fetched through, so an `IC IVAU` of the direct-map VA
can miss the exec alias's lines. This dossier used to say `IC IVAU` was
"PIPT-exact across every alias of the PA"; B-2a corrected it.
`arch_icache_sync_range` now asks `hw_icache_aliasing()` (any CPU whose
`CTR_EL0.L1Ip` is not PIPT, recorded at bring-up --
[[sub-kernel-boot-sequence]]) and, when it is set, invalidates the whole
I-cache with `IC IALLUIS` after the clean, as Linux's `sync_icache_aliases`
does. Every direct-map sync in the tree (exec's eager paths, the FILE fault
arm, the code commit, `SYS_ICACHE_SYNC`) goes through this one routine, so all
of them are exact. `patch_sync_icache` (the kernel's own text patch) keeps the
by-VA invalidate: it invalidates by the canonical text VA, the one the kernel
fetches through, which is right on any I-cache. The cache
half is genuinely cross-PE (`IC IVAU` is Inner-Shareable *broadcast*); the
trailing `ISB` is **not** — it retires prefetch on the *calling* PE only, so a
peer PE that already executed at those exec-alias addresses must take a
context-synchronization event (any syscall or exception return is one) before
branching in. Nothing at v1.0 drives the exposed spin-wait case, but an
emit-on-one-thread / execute-on-a-worker mapper (ORC's `DualMapMemoryMapper`)
must honor the contract or make the syscall broadcast an ISB.

## Error paths

Argument validation returns `-1` without touching anything: null root,
misalignment, an address outside the user half, a malformed table descriptor
found mid-walk. Allocation failure during table growth returns `-1` and the
fault becomes a per-Proc termination.

The extinctions are for conditions that mean an assumption has already failed:
a translation fault while patching text, a writable and executable leaf at any
encoder, an executable mapping on a non-cacheable
index or an out-of-range MAIR index at the user encoder, vmalloc exhaustion, and the
a kernel stack range address outside its range, and a kernel stack unmap of a page
not mapped.

Unmapping is idempotent by design: an already-clear entry, or a missing
sub-table, both return success. There is nothing to undo.

## Performance

The unmap loop invalidates per page and waits each time — microseconds per page,
against ranges that may be a whole reservation since B-1a' (up to the burrow
window; the subtree walk below keeps the cost to the pages present) and are
typically a few tens of kilobytes. The
batching optimization is noted in the code and deliberately not taken: the
load-bearing property is that no stale translation is observable when the call
returns, and that holds either way.

## Prosecution

On any change here: that no PTE constructor can produce writable-and-executable
(add an assert with each new composite, and build every leaf through an
encoder -- a leaf composed by hand skips the W^X check); that the patcher's scratch stays execute-never and the canonical stays
read-only, with instruction-cache maintenance between the write and any fetch;
that nothing starts writing a direct-map leaf at runtime, which would need the
break-before-make safety #808 once gave, and that a kernel stack unmap's invalidate
completes before its pages or slot go back; that every user-PTE clear keeps its
broadcast invalidate; that table teardown continues to free only table pages and
to zero them; and that cross-Proc write keeps refusing read-only leaves.

Two more, both about arguments rather than code:

- **Table-walk coherence rests on the translation-control settings, not on cache
  maintenance.** Nothing cleans the tables and nothing needs to. A change that
  made the walks non-cacheable or non-shareable would silently require the
  maintenance that has never existed, and the failure would appear on a secondary
  as a walk of stale table memory.
- **A safety comment describing maintenance that is not performed is worse than
  no comment**, and this file carried one for a long time. When a mechanism is
  cited as the reason something is safe, check that it exists and that it does
  what its name says — the previous claim failed both tests and survived because
  the property it purported to guarantee was guaranteed by something else.

## Seams

- The leaf check holds by convention: a descriptor composed by hand
  (`pa | attrs` stored straight into a table) does not pass through it. Three
  did until vote 22 -- the direct map's 1 GiB blocks and the kernel GiB's 2 MiB
  blocks, from clean composites -- and now
  call `make_block_pte_l1` / `make_block_pte_l2`. Nothing but review stops a
  fourth.
- The direct map reaches 512 GiB, one table of the first level
  (`DIRECTMAP_REACH`). RAM above that is left out of use, by the map itself.
- Batched invalidation for large unmaps.

## Caveats

**`pte_violates_wxe` had no callers until 2026-10-27.** It was a correct W^X
predicate that nothing invoked -- not the install path, not a test, not a tool --
while five documents named it as enforcement, including the invariant table in
the architecture scripture and an error-path table describing what "callers" do.
An audit round once fixed a real bug *inside* it (it checked only the
kernel-execute bit, so a writable user-executable page read as clean) and
recorded "dormant; 0 callers" as a parenthetical without asking why. Its task
number was later reused, so for twelve weeks it had no owner. Operator vote 22
wired it into the encoders (Mechanism), which made those documents true. Full
chain in [[inv-i12]].

**An extinction with the MMU off executes no exclusive (2026-10-27).** With
stage 1 translation off every data access is Device-nGnRnE, and an exclusive
pair to Device memory is IMPLEMENTATION DEFINED. `extinction()` used to claim
the console with one (`ldaxr`/`stlxr` on `.bss`), and every console byte passed
another, so the first tables' own extinctions, and a composite edited past
its asserts (whose folded extinction runs there first), hung with no
`EXTINCTION:` line. Measured: the `extinction_mmu_off` fault variant printed
nothing under HVF on Apple silicon and under KVM on thyla-pi's Cortex-A72, where
the boot CPU spun at the claim's `stlxr` forever. With the MMU off,
`extinction()` now takes the console without an atomic ([[sub-kernel-halls]]),
and the variant prints the banner and the dump on both. A second provoker sits at
the same place for `vbar_pre_mmu`: an unaligned load (an Alignment fault, since
every access is to Device memory) that only the boot CPU's PA vectors, installed
before the first C call, turn into a line ([[sub-kernel-boot-sequence]]).

**The ASID argument is vestigial** on the install and uninstall paths and is
documented as such at each — the invalidates are all-ASID. It is retained for a
future address-targeted optimization.

**The space's lock (`AddrSpace.lock`, `Proc.vma_lock` until L-1) has existed since
#713.** Headers once described it as future work; none of the kernel or arm64
headers does now (searched 2026-11-15). Task #60.

## The range uninstall walks by subtree (2026-09-23; B-1a audit F2)

`mmu_uninstall_user_range` used to call `mmu_uninstall_user_pte` once per
page of the range, so a range with nothing under it still paid a four-level
table miss per page -- and B-1a's `SYS_BURROW_PROTECT` became the first caller
with no length cap, deliberately: a whole-region protect over a 4 GiB engine
reservation is the producer the chunk exists for, and the burrow window is
64 TiB. The range form now descends the tree once per subtree: an absent (or
malformed) L0 / L1 / L2 entry skips 512 GiB / 1 GiB / 2 MiB at once
(`uninstall_next_block`, clamped to the range end; `v < 2^47` and the shift is
at most 39, so the arithmetic cannot wrap), and inside a PRESENT L3 table only
the lines with a valid entry are read (`page->table_lines`, below). Its valid leaves are cleared, and then invalidated together
(`user_tlbi_set`, below). The load-bearing invariant is that no stale cached translation is
observable when the call returns, and no caller frees a page before that. The per-leaf cost is
bounded by the pages the address space has faulted in, which I-32 bounds, and by those of its
shared mappings. A
malformed intermediate entry is skipped like an absent one; the per-page walk
answered -1 for it and the range loop ignored that, so nothing changed there
either. `mmu_uninstall_pte_calls()` counts what the clears read to find their leaves and
`protect.uninstall_range_skips_absent_subtrees` pins the walk: a GiB with one
resident page costs 24 reads at most (a line of each table on the way, and the walks), an empty GiB
8, where the per-page loop cost 262144 each.

## One wait for a run of leaves (2026-12-22; B-4 audit round 1, B6)

A waterhole's mapping and its unmap write up to 32768 leaves under `as->lock`, and each used to
pay a `dsb ish`, which waits for every other CPU. The leaves of one L3 table that a call changed
are now a set (`struct l3_set`, a bit each), and `user_tlbi_set` drains the descriptor writes
once, issues one `tlbi vaae1is` for each leaf of the set, and waits once. The architecture asks
for no more: a TLBI needs its descriptor write observed, and is complete at the DSB after it.
Each leaf keeps its own invalidate, so no other program loses a translation, which a TLBI of a
whole ASID would not promise for the kernel's `vaae1` forms.

- `mmu_install_user_run(as, exempt, va, pa[], n, prot, mair)` installs consecutive leaves, one
  wait for each table it touches. It checks every argument before the first leaf. A refusal in
  the middle leaves the ones before it installed and invalidated, and the caller clears the range.
- `uninstall_range` waits once for each present table, before the table is reclaimed; for a
  caller that waits itself (`mmu_clear_user_range`, below) not even that.
- The single-leaf paths (`mmu_install_user_pte_attr`, `mmu_replace_user_pte_attr`) wait for
  each leaf. There is no single-leaf uninstall: every clear is a range's. `user_l3_grow` and `user_leaf_put` are their halves, shared with the run.

Tests: `waterhole.no_stale_page`, `waterhole.map_waits_by_the_run`, which counts the waits made
on one thread.

## A table that is paid for already (2026-12-26, S29-518)

`mmu_install_user_pte_attr` and `mmu_replace_user_pte_attr` take a `struct user_stock *` after the space
([[sub-kernel-mm-phys]]): a commit's pages, or NULL for every other caller. With a stock
`user_table_alloc` takes the table from it, where it lies charged, and only counts it
(`addrspace_table_from_stock`). An empty stock is a refusal like an empty pool's. The run
(`mmu_install_user_run`) and `mmu_install_user_pte` pass NULL.

`mmu_tables_lacking(as, vaddr, prev)` is how many tables an install at `vaddr` would add, less those that one at
`prev` would have added too (`~0` for none before it). Summed over a run of pages, each asked with the one before
it, that is what the run adds. It reads the tree and changes nothing; the caller holds `as->lock`.

## User page tables are charged and reclaimed (2026-09-23; B-1a' audit F1)

Until the B-1a' close every L1 / L2 / L3 table under a user L0 was allocated
uncharged by `mmu_install_user_pte`'s walk-and-grow and freed only by
`proc_pgtable_destroy` at death, on the argument that deciding emptiness meant
scanning 512 slots and the pages went free at death anyway. The round-1 audit
named the hole: with the reservation cap lifted to the window, an unprivileged
Proc that reserves 64 TiB, touches one page per 2 MiB and decommits it leaves
one uncharged, unreclaimable table page per iteration -- the buddy empty at a
charged count of three, the reserve a fiction (and without any decommit the
tables allocate 1:1 with charged pages, emptying the buddy at charged
~RAM/2). The tables predate the chunk; the chunk removed the last incidental
cost of the attack, and its scripture claim depended on them.

As built: `user_table_alloc(as, exempt)` charges the space
(`addrspace_charge_table`: `page_count` + the `pgtable_pages` telemetry,
under the I-32 cap) and takes the page from the user pool
(`alloc_user_pages(0, KP_ZERO, exempt)`, [[sub-kernel-mm-phys]]) BEFORE the
table is linked, exactly as a pagemap node is; a refused charge or an empty
buddy installs nothing, and a table this call linked but could not fill goes
back (`mmu_install_user_pte_attr` calls `user_tables_reclaim` on its -1 path,
which frees every table on the path whose occupancy is 0 -- only the ones
this call linked can be). The install's signature is `(as, exempt, vaddr,
pa, prot, ..)` and the uninstalls' `(as, ..)`; every caller passes
`proc_resource_exempt(p)` or its creator's `exempt` ([[sub-kernel-fault]],
[[sub-kernel-addrspace]], [[sub-kernel-vma]], [[sub-kernel-burrow]]).

**Occupancy lives in the table page's own `page->refcount`**, ESTABLISHED at
0 when the table is allocated (the buddy hands the head page over holding 1)
and never inherited -- the pagemap's rule and `page.h`'s `cow_share`
contract: an L3 counts its valid leaves, an L2 its L3 tables, an L1 its L2
tables; the L0 is uncounted and never reclaimed here (one page per address
space, bounded by the Proc axes like a kernel stack, freed by
`proc_pgtable_destroy`). The install increments the parent when it links a
new table and the L3 when it writes a leaf over an invalid entry; an
idempotent re-install (`existing == want`) changes nothing and returns 1
(since the round-2 close: a caller that charged for the leaf refunds it); a
mismatching valid leaf is -1 with nothing to unwind -- the one legitimate
mismatch, the copy-on-write break, has `mmu_replace_user_pte_attr` (below),
a third leaf writer that changes no count. Since round 3 the demand-page
path never asks for a mismatch: `mmu_user_pte_admits(as, va, write, exec)`
reads the leaf without growing (a VALID leaf, `AP[1]` set for a load or
store, AP[2] clear for a write, UXN clear for an instruction fetch) and a leaf
that admits the access answers the fault before any arm runs. The `AP[1]`
term is B-2b's: an execute-only leaf admits a fetch only, and a load's
permission fault on it -- a user load, or the kernel's `LDTR` copy
([[sub-kernel-uaccess]]) -- would otherwise read as already answered and
retry forever (B-1a' audit F13 -- the read
arm's read-only install over the writable leaf a sibling's break had left was
exactly such a mismatch, and it terminated the Proc; [[sub-kernel-fault]]). Each uninstall
(the range clear, per page inside a present L3) drops
the L3's count for each valid leaf it clears (`table_occupancy_drop`: 0 -> -1
is a miscount and extincts) and, when the L3 reaches 0, calls
`user_tables_reclaim(as, va)` -- leaf upward, stopping at the first occupied
table, since its ancestors are then occupied too.

`proc_pgtable_destroy` clears and frees one table for each 2 MiB in which the space
touched a page, about a microsecond each, as many as the page budget allows. It counts
the L3 tables and offers the CPU as it goes (`sched_loop_offer`, [[sub-kernel-sched]];
`long_loops.tables`): the tree is nobody's by then.

**`user_table_free` is a break-before-make on a TABLE descriptor**: the
parent entry is written invalid, `dsb ishst` orders that write before the
invalidate, `tlbi vaae1is` on one VA under the table drops any
translation-walk-cache entry holding the old descriptor (a by-VA invalidate
reaches every cached entry that could translate that VA, the intermediate
levels included, ARM ARM D5.10.1 -- and every leaf beneath was invalidated the
same way as it was cleared, so nothing under the table is cached), `dsb ish`
waits for every CPU, then the 512 entries are RE-READ and a live one extincts
(a table freed with a valid entry would be a translation walk through
recycled memory: the count is load-bearing and the scan is its witness, at
one page read per table freed), then `free_pages` (the pool takes the page
back) and `addrspace_uncharge_table`. Serialisation is the caller's: every
install, uninstall and reclaim of a tree runs under that address space's lock
(the fault path, the detach, the decommit, the protect, a fork's copy),
so the counts are plain increments and a parent-entry write never races a
peer's walk-and-grow.

What it costs and what it buys: a first touch in a fresh region charges its
data page and three tables (the tests' `pages_of(as) = page_count -
pgtable_pages` is the data view); a protect to none or a decommit reclaims
them, down to the L0 entry (a fork's clear keeps them, below); a
sole-holder COW break used to churn the table of a page alone in its L3
(uninstall-then-install), and a fork used to reclaim every table under every
COW range -- both gone since the round-2 close (below). `/proc/<pid>/status`
reports `tables:` beside `pages:` ([[sub-kernel-devproc]]). Witnesses:
`capacity.page_tables_charged_and_reclaimed` (the path grows and shrinks
table by table, the freed page back in the buddy, the range form reclaiming
as the single form does), `capacity.memory_bomb_leaves_the_reserve` (the
attack above refused within one touch's cost of the pool's room, the
physical footprint bounded by the room, a decommit returning everything, the
second round refused at the same point), and the REDs `notablecharge` /
`notablereclaim`, each reddening both.

## The COW break replaces its leaf in place, and a fork keeps the parent's tables (2026-09-23; B-1a' audit F9)

The copy-on-write write arm used to clear the leaf before deciding the break
-- `mmu_uninstall_user_pte` unconditionally, because the install refuses a
mismatching valid leaf and both break outcomes mismatch (the copy changes the
PA, the take-in-place the permission bits). With tables reclaimed on the
clear, that line freed the leaf's L3 (and any emptied ancestor) to the pool,
and the install that followed re-allocated the path through `pool_charge`,
which respects no lock the faulter holds: at the pool's edge a peer's
allocation takes the released pages and the Proc is terminated for writing a
page it already holds -- SMP-only, non-deterministic, the round-2 audit's F9.
And every sparse break paid a table free (TLBI + the verify scan) and an
allocation; `addrspace_clone` reclaimed every table under every COW
range, so a forked parent rebuilt all of them one fault at a time.

**`mmu_replace_user_pte_attr(as, exempt, va, pa, prot, mair)`** is the break's
install now (the write arm sets `cow_replace`; [[sub-kernel-fault]]). It walks
without growing; anything short of a valid leaf -- an absent level, an invalid
entry -- is the plain install (which grows and may refuse as before); an
identical leaf is 1; otherwise it is a break-before-make on the LEAF alone:
the entry written invalid, `dsb ishst`, `tlbi vaae1is` on the VA, `dsb ish`,
`isb`, the new entry written, the same drain and invalidate again (ARM ARM
D5.10.1: changing a valid descriptor's output address or permissions needs an
invalid write and a TLBI between the two valid states, or two translations
for one VA can coexist in a TLB). One valid leaf became one valid leaf, so the
table's occupancy is untouched and nothing is freed or allocated; a peer
thread's write between the two valid states faults and waits on `as->lock`,
which the faulter holds; a peer thread's READ between the two valid states,
or one queued behind the break, is answered by `mmu_user_pte_admits` (round
3's F13, above). `cow.break_sole_holder_takes_in_place` pins it: the pool
AND `pgtable_pages` unchanged across the break -- and, since round 3, both
break tests pin the L3 table's PA and `mmu_uninstall_pte_calls()` unchanged
across it, because a free-then-realloc of the table leaves every count equal
(round 3's F16: the count-only witness was satisfied by the defect it named).

**`mmu_leaves_end(as, lo, hi, &left)`** says where a piece of a range's leaves ends, and
clears nothing. `struct leaf_budget` has two limits: the leaves, and the steps that finding
them may take, an entry read that is not valid being one, and a walk from the root. So the walk
is as long as the budget and not as the range, however far the leaves are apart. A leaf table
with no leaf, as a fork leaves them, counts `MMU_EMPTY_TABLE_STEPS`; this walk does not read it, and a
range clear only if it gives the table back (`user_table_free` looks through all 512 entries first). It is how a call that sends its leaves ahead cuts its pieces
([[sub-kernel-burrow]], `leaves_ahead`).

**`page->table_lines`** says which cache lines of a user table, 8 entries each, hold a valid
entry: a bit for each of the 64, beside the count, in the word that is SLUB's free list in a
slab. An install sets the bit and a clear drops it with the line's last entry
(`table_entry_put`, `table_entries_gone`, under `as->lock` like the count); the root has
neither. `table_next` is the one search of the walks that clear, count or give back leaves and
tables, and it reads no line without an entry; the end of a space (`proc_pgtable_destroy`) reads all. Without it a program that keeps one leaf in each of many tables made every walk pass 511
entries of two tables for each of them, 33 million in the one hold of a fork or an unmap that
the pieces go ahead of (audit round 33, F1). `long_loops.hold_reads_lines` pins the reads of
that hold. `tools/test-user-tables.py` runs this file's table code on the host at every build,
with random installs and clears: count, lines, the leaves that are there, the invalidate and
the wait of each that went, and every piece's end against a second walk. It also keeps the
tables a CPU may have read the way to, and none may go back to the pool while one of them may.

**`mmu_clear_user_range` and `mmu_clear_end`** are the clear for a hold that others wait for:
one wait for the other CPUs at its end for the leaves of however many tables, and only so many
of the emptied tables given back in it. Each of those has a wait of its own (`user_table_free`), before
that end: an unmap's hold gives back at most 64 leaf tables with what they empty above them, so it
waits 129 times when each is alone in its GiB. The first that stays is named, and `mmu_reclaim_tables` gives those
back later, in pieces. An unmap's one hold uses them ([[sub-kernel-vma]]), and since 2026-12-26
every hold that takes leaves of several mappings: the pieces that go ahead, a protect's range, a
fork's copy. Those waited once for each mapping, up to 256 times in a hold.

**With `tables` 0 the same clear keeps every table** (a static `uninstall_range` sits behind both
public forms, which return the number of valid leaves cleared -- what a FILE
mapping's holder is refunded, [[sub-kernel-vma]]). A fork's copy uses it so, and an unmap for the
lent leaves it sends ahead:
every leaf it takes the parent re-faults, so the emptied tables stay linked --
charged, at occupancy 0 -- for the re-installs to find, as Linux keeps the
parent's tables across fork. An empty linked table is a state the install
already tolerated (it fills it: 0 -> 1) and the reclaim already handled (a
range clear over it finds nothing valid and frees it once its block is done;
death frees it with the rest); its parents' counts are untouched because
nothing was unlinked, so a kept L3 keeps its L2 occupied. What it costs: the
parent's `pgtable_pages` (and `tables:`) over-report by the kept tables until
its next range clear or its death -- telemetry, no policy reads it -- and a
range clear passes a kept table without reading it.
Witnesses: `capacity.fork_clone_charges_pages_and_nodes` and
`capacity.fork_costs_the_pool_only_its_nodes` (the parent's six and three
tables stay across the fork; the pool pays the child only its node mirror),
`protect.uninstall_range_skips_absent_subtrees` (the range form answers 1 for
its one leaf).

## The kernel stack range (2026-11-03; thread-model C10)

`l0_ttbr1[288]` holds a range of its own at `0xFFFF_9000_0000_0000`: `l1_kstack` and
sixteen `l2_kstack` tables, all wired at boot, 16 GiB of address space. The only tables
that come later are L3s: `kstack_l3_make` allocates one when the first stack in its
2 MiB does, zeroes it, `dsb`s, and publishes under a leaf lock, freeing its page if a
peer's creator got there first. No table is ever freed. A stack is 1/64 of one, so the
most a burst of threads can leave behind is 1/256 of the pages those stacks held, and
freeing one would mean invalidating walk caches for a table a peer may be about to fill.
Linux's vmalloc keeps its page tables for the same reason.

`mmu_kstack_map` writes `PTE_KERN_RW` leaves, invalid to valid, and invalidates nothing:
a faulting translation is never cached. A valid leaf under it is a double map and extincts;
it takes a caller's double free, so nothing tests it. `mmu_kstack_unmap` reads the pages back from the
leaves, clears them, and sends one `tlbi vaae1is` per page before it returns; the caller
frees the pages and the slot only then. The operand masks the TTL hint as the direct-map
path does. The range's addresses are fixed, as the direct map's are, and its low slots
are predictable; KASLR moves only the image (I-16).

## Provenance

P1-C built the tables and the W^X encoding; P1-H added the branch-target
guarding on kernel text; P3-Bb added the direct map and vmalloc; P3-Bca the
guard pages; P3-Bda the identity retirement; P3-Bcb/Db the per-Proc trees;
P3-Dc the user install; P6 hardening #2 the unmap-plus-invalidate that closed
the corruption bug; #808 the boot pre-demote, retired by thread-model C10; W1.5 the patcher; the debug
surface added cross-Proc access; I-42 the JIT's outward generalization of the
alias trick.

Re-read 2026-08-16: the real-silicon bring-up corrected a table-walk coherence
claim that named a maintenance operation the tree does not perform.
[[chg-2026-08-16-mmu-fictional-clean]].

Vote 22 (2026-10-27): the W^X check at every leaf encoder (`pte_wxe_checked`),
the L1 block encoder, the three hand-built block leaves routed through the
encoders, and asserts for the three composites that had none plus the `UXN` leg
of every writable one. The predicate became static in production.

B-2b (2026-10-07): the execute-only row of the user encoder, `AP[1]` in
`mmu_user_pte_admits`, and the debug reader's refusal of an execute-only leaf.

Re-read 2026-09-06 for Warp-6 V-2 (`7973f8dc`): `make_user_pte_l3` took a MAIR
index in place of the device bool (adding `NORMAL_NC` write-combining for
host-visible shared memory), its W^X extinction widened from execute-on-device
to execute-unless-`NORMAL_WB`, a MAIR-range extinction was added, and the bool
install API became a wrapper over the index-aware entry.
[[chg-2026-09-06-mmu-warp-v2-attr-index]].

## Tests

`jit.sealed_region` reads a sealed region's real leaf (`AP=10`, UXN clear,
PXN set), asks `mmu_user_pte_admits` for a fetch (yes), a load and a store
(no), and `mmu_cross_proc_read` for its bytes (none); `jit.exec_alias_stays_readable`
is its control, a pair's exec alias (`AP=11`) that both readers take.
`demand_page.*` covers install, its rejections, and idempotence (its charge
figures read the data view, `page_count - pgtable_pages`, since B-1a');
`capacity.page_tables_charged_and_reclaimed` and
`capacity.memory_bomb_leaves_the_reserve` the table charge and reclaim.
`mmu.wxe_predicate` tables the predicate over all sixteen AP x PXN x UXN
combinations (written out, not computed from the rule it checks), an invalid
descriptor, and every composite with and without its execute-never bits.
`tools/test-fault.sh`'s four `wxe_install_*` variants, one per encoder
(`kernel`, `block`, `gib`, `user`), have that encoder build a writable and
executable leaf, and pass only on its extinction body. `alternatives.*` covers the patcher (every patchable site applied, and the
patched instructions computing correctly). The guards and the direct map are
proven by boot: a stack overflow is caught and named, and the two `directmap.*` tests
above ask the hardware. `test_kstack.c` covers the kernel stack range.

## Referenced by

[[moc-kernel-memory]] · [[sub-kernel-vma]] · [[sub-kernel-fault]] ·
[[sub-kernel-asid]] · [[sub-kernel-mm-phys]] · [[inv-i12]] · [[inv-i13]] ·
[[inv-i16]] · [[inv-i31]] · [[inv-i39]]

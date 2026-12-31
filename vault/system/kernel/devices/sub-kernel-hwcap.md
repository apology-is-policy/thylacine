---
id: sub-kernel-hwcap
type: sub
parent: moc-kernel-devices
title: "Three ways to own a piece of hardware"
code:
  - kernel/mmio_handle.c
  - kernel/include/thylacine/mmio_handle.h
  - kernel/dma_handle.c
  - kernel/include/thylacine/dma_handle.h
  - kernel/pci_handle.c
  - arch/arm64/mmio.h
  - kernel/include/thylacine/pci_handle.h
  - kernel/test/test_mmio_handle.c
  - kernel/test/test_pci_handle.c
  - kernel/test/test_handle_hw.c
audit: hard
guarded-by: [inv-i5, inv-i32, inv-i34]
validated-by: [prose, gate-smp]
locks: []
abis: []
design:
  - "docs/ARCHITECTURE.md section 13"
  - "docs/VIRTIO-PCI-DESIGN.md"
created: 2026-08-02
updated: 2026-12-31
---
## A refused create says why (2026-12-14, operator votes M84, M89, M90)

`kobj_mmio_create(pa, size, err)`, `kobj_dma_create*(size, err)` and
`kobj_pci_claim(id, nth, err)` give a non-NULL `err` the cause of a NULL and 0
with an object, the convention of `srv_domain_create`. An MMIO claim answers
-T_E_INVAL for a bad, out-of-bound or RAM range, -T_E_BUSY for an overlap
(the kernel's reserved ranges are claims), -T_E_NOSPC for a full table and
-T_E_NOMEM for OOM. A DMA mint answers -T_E_INVAL for a size of 0 or past its
envelope and -T_E_NOMEM when its struct or a block's pages fail, or when the memory for devices is used up ([[sub-kernel-devmem]]). A PCI claim
answers -T_E_NODEV for no such function, -T_E_BUSY for a claimed one,
-T_E_NOSPC for a full claim table or a used-up BAR window, -T_E_NOMEM for OOM
or a control mapping that fails, and -T_E_IO for a function that fails its
setup: `pci_assign_one_bar` returns the cause (its 0 still means an absent
BAR; a claim of the BAR's range that answers -T_E_INVAL is -T_E_IO here, through
`pci_bar_claim_errno`, since the caller named a function and not a range; test
`pci.bar_claim_errno`), and the capability walk, the control map's geometry, the transport reset
and the MSI-X readback answer EIO. Before init each answers -T_E_NODEV. Every
refusal rolls back as before. Under KERNEL_TESTS an armed
`hw_create_fault_arm_for_test` fails the struct allocation (MMIO, PCI), the
first page block (DMA), the claim table's free slot or the transport reset, so
`handle_hw.<create>_answers_each_cause` reaches every cause; the MMIO table is
filled with real claims. The syscall answers: [[sub-kernel-syscall-dispatch]].

## Purpose

Lend a piece of hardware to a driver process, exclusively, and take it back when
the process dies. Three objects: a physical register range, a contiguous DMA
buffer, and a claimed bus function. Each is a handle whose whole content is *this
is mine and nobody else's*.

## Contract

Create one and you hold it until your last handle closes; nothing else in the
system can claim the same hardware while you do. The handle cannot be transferred
and cannot be duplicated ([[inv-i5]]) — so the creator is the owner, permanently
and singly.

Creation is gated twice: a capability that says this Proc may create hardware
handles at all, and — for a Proc whose authority has been narrowed — an allowance
naming exactly which ranges, interrupts, sizes and functions it may ask for
([[sub-kernel-allowance]]). Release is not a call anyone makes: it happens when
the handle table is torn down, which is what makes a driver's death sufficient to
free its hardware.

Since Warp-6 V-2, owning a bus-function claim confers one further authority:
mapping a subrange of one of its shared-memory BARs into a client's address
space (`SYS_BURROW_FROM_HOSTMEM`, yielding a `BURROW_TYPE_HOSTMEM` Burrow). That
map needs no additional capability — the handle is non-transferable ([[inv-i5]]),
so holding it already *is* the authority — and the subrange is bounded inside the
discovered window ([[inv-i45]]; the physical base never escapes the BAR).

## Mechanism

**The interesting fact about these three is that they enforce the same exclusivity
three completely different ways**, because they differ in where the address comes
from.

**A register range is external to the allocator, so it needs a table.** A
fixed-size array of live claims, scanned under one lock for overlap before
anything is allocated. A claim is refused before that scan if it shares a byte
with the machine's memory bank (`phys_range_touches_ram`) or reaches past the
physical address size a translation can output (`mmu_pa_bits`: the CPU's own
size where that is under the 40 bits the kernel programs). The first keeps a
holder of the broad allowance from mapping the kernel's memory as if it were a
device; the second keeps out a leaf whose first use is an address size fault,
which on a 36-bit CPU (an Apple core under its hypervisor) begins at 64 GiB
(both since 2026-11-10). The overlap predicate is the symmetric one — two ranges
overlap iff each starts before the other ends — which admits *adjacency*: a range
beginning exactly where another ends is contiguous but distinct, and is allowed.
Creation also rejects a range that is unaligned, zero-length, wrapping, or past
the address width the translation tables can hold. That last check exists to
convert a late failure into a refusal: without it the create would succeed and
the driver's first access would fault with no leaf to install, since the
mapping layer rejects the same address (the driver dies of `snare:segv`; a
kernel copy on its behalf fails). **Rejecting at the door turns a death on
first use into a clean failure return** — the same move the area makes
elsewhere.

**A DMA buffer comes from the allocator, so there is no table at all.** The page
allocator already hands out disjoint chunks; its partitioning *is* the exclusivity
mechanism, and the file says so where a claim table would otherwise be. This is
the batch's cleanest instance of an invariant enforced by an absence — there is no
code to inspect, and the property holds because of what allocation already means.
Buffers are zeroed on allocation, for two reasons that are stated separately: so a
driver bug cannot leak a previous user's bytes through descriptor padding, and so
a client's first view of a shared surface cannot be another surface's stale
pixels. A block that goes back is wiped as well, as every page is
(`free_pages_in_turns`, [[sub-kernel-mm-phys]]); one that is set aside for a device that may still write is not.
Once an address of the buffer was told (`addressed`, set by `kobj_dma_tell` before anything else it decides), its pages go back by
`free_device_pages` (2026-12-31): wiped, and without the word that they are clean. The kernel stops these devices when their
driver dies and not when it closes one buffer, so a write that comes late can still land there, and the clearing at the next
allocation is what keeps it from the next owner. A surface whose address nobody was told says that it is clean like any other page.

Where a board keeps memory for its devices, a plain buffer comes from there
(`dma_create_uncached`, [[sub-kernel-devmem]]) and the cursors of that region are the partition. It is one
piece, not cacheable, in no account, and `kobj_dma_retainee` gives it no pages. A surface or a GPU's
buffer stays ordinary memory, and the calls that tell an address tell none for it on such a board: a device that is sent
there might not reach it.

**Some buffers never go back to the allocator** (`aside`, 2026-12-28). `kobj_dma_tell` marks a buffer, of whatever kind, before an address
of it is told to a program (`SYS_DMA_MAP`, `SYS_DMA_SEGMENTS`): all of the region, and elsewhere when that program's device is one that the kernel cannot stop
(`allowance_outlived`, [[sub-kernel-allowance]]). The last reference then sets the pages aside (`pages_set_aside`)
and counts them under the name of the first that was told. Every way out of a program ends in `kobj_dma_free_internal`, so
there is one place for it. Whether there is an address to tell is asked before (`kobj_dma_has_address`): a surface or a GPU's buffer has none where devices have a part of the memory to
themselves, and none for a program without registers. `SYS_DMA_MAP` tells last, behind all that can fail, and takes its mapping back when the
mark is refused. The mark is made at the telling because at the end there may be nobody left to ask, and because before it no device can know the place. Elsewhere than in the region
the mark is refused past 64 MiB ([[sub-kernel-devmem]]), and the call then answers `-T_E_NOMEM`.

**Registers that go stop their device** (audit round 50). The last reference to a register range resets the virtio transports in it before the claim
ends (`kobj_mmio_free_internal`). Until then a driver that gave its registers back and lived on had an armed device that neither walk of a
dying Proc could find.

**A bus function is claimed by identity, and delegates.** The claim table here
holds bus/device/function triples rather than addresses; the register windows the
function decodes get their exclusivity by each becoming a *register-range claim*
in the first mechanism. So one object's exclusivity is built out of another's.

### The subtype the caller cannot get wrong

A DMA buffer carries a kernel-minted class — plain, a compositor's framebuffer
(device-*read*), or a GPU buffer object (device-*written*) — fixed at creation
and never rewritten. Each class carries its own size ceiling.

The classes are stored as **separate flag bits** but selected through a single
**enumerated** constructor argument, and the reason is stated where it is
enforced: with one boolean per class, a caller could pass both, and the struct
would hold a state with no meaning. With an enum it cannot be expressed at the
call. The bits remain independent in memory; only the door is narrow.

This is the third distinct place in the tree where **the shape of an interface
is the safety property** rather than a check inside it — alongside the charge
claim that returns pages instead of a record, and the share-drop that returns a
verdict instead of a count. In each, the wrong call is not rejected at runtime;
it cannot be written.

The cost is a coupling that neither end declares. A consumer in the network
dataplane maps a buffer's class to a binding kind with an ordered
if-else — framebuffer tested first, GPU buffer second, anything else refused —
which is unambiguous **only because both bits can never be set at once**. That
guarantee lives in this file, in a constructor; the reader is in another
subsystem, and its comment carefully justifies re-checking that the region is
admissible while saying nothing about why the ordering is safe. Verified: the
constructor is the sole writer of either bit in the whole kernel, so the
guarantee holds today. It is an argument, held at a distance, with no tripwire
between the two ends.

**Assignment, for a bus function, is done by us.** There is no firmware to have
done it, so the kernel sizes each window by the architectural dance — write all
ones with decoding off, read back which address bits are writable, invert and add
one — and hands out addresses from bump arenas seeded from the device tree. Two
details are load-bearing. The inversion is **width-correct**: a 32-bit window's
mask occupies only the low half, and inverting it at 64 bits would set the upper
half and yield a multi-exabyte size. And decoding stays off for the whole probe,
so the transient all-ones address a window briefly decodes is inert.

**Placement is a second width question, and it is not the same one.** There are
two arenas — the host bridge's low window, and a high one — because a GPU asked
to expose host memory presents a window of several gigabytes, which the low
window (well under a gigabyte on the reference machine) structurally cannot
hold. Routing picks by **size**, so a small window that merely *could* live high
still lands low and every existing driver keeps the addresses it had.

Size alone is not sufficient, though, and this is where it went wrong. A window
that is too large for the low arena but is *not* 64-bit-capable must fail rather
than move: only its low half is ever written back, so a high address would be
truncated on the way to the device — which would then decode a truncated address
somewhere inside RAM while the kernel's exclusivity claim sat on the untruncated
one. Two views of the same window, disagreeing, with the device's view pointing
at memory. So placement takes the capability bit as well as the size, and a
32-bit window that will not fit low fails honestly.

**The two width rules are about different things and neither implies the
other.** One governs *decoding a size*, the other *writing an address*. They live
in the same file, they are the same 32-versus-64 confusion, and having got the
first right is no evidence at all about the second.

A third bug sat in the same routing: the low arena's fit test compared the
request against the window's **total span** rather than what remained, so once
the arena was exhausted every later window failed there instead of falling
through to the high one. Capacity is not availability, and a full container that
reports its size still answers "yes, that fits."

**Then the capability list is walked** to find the transport's regions, and every
region is validated against the window it names: the index must exist, the window
must have been assigned, and the region must fit inside the size that was actually
decoded. The walk is bounded by the address window capabilities live in and by a
hop counter, so a device offering a circular list terminates. This is the one
place in the area that reads a structure a device controls, and it is written as
if the device were hostile.

The walk also collects **shared-memory regions**, whose extents are 64-bit and
split into halves across the capability — so the containment check is written in
its non-wrapping form: the start is compared against the window size, then the
length against what remains after the start. The naive sum of two hostile halves
overflows, and a wrapped sum compares as small. A device offering more of these
than there are slots has the surplus silently ignored, which is fail-safe (the
driver sees fewer regions, never a wrong one) but is a silent truncation and not
signalled anywhere.

Since Warp-6 V-2 these regions are not merely discovered but *mappable*:
`SYS_BURROW_FROM_HOSTMEM` hands a client a physical-backed `BURROW_TYPE_HOSTMEM`
Burrow over a subrange of one, resolved by the same non-wrapping containment
arithmetic so the physical base is pinned inside the discovered window
([[inv-i45]]). The Burrow carries no pages of its own and pins a reference to
this function object for as long as it lives.

**Ordering, on the claim path, is what makes rollback total.** The exclusivity
slot is installed *before* any device state is touched — so a double claim and a
full table are refused while nothing has been mutated — and after that point every
failure path is a single unreference, which releases the windows and the slot
together. Enabling the device to decode and master the bus happens last, after
every window has a real address.

**Teardown quiesces before it releases.** Decoding and bus-mastering are disabled
*first*, then the window claims are dropped — because those addresses may be
handed to someone else, and a device still mastering the bus would write into
them. The window's pages themselves can outlive the claim: a live user mapping
holds an independent reference, so the address is freed for reuse only once that
mapping is gone too.

A cross-Proc hostmem mapping complicates the *first* step. If the owner dies
while a client still holds a `BURROW_TYPE_HOSTMEM` mapping of one of its BARs,
disabling MEM-decode would yank a live mapping out from under another Proc. So
the death path counts live hostmem Burrows (`hostmem_burrows`, bumped at create,
dropped at free) and, for a claim carrying any, does a *DMA-only* quiesce —
bus-mastering cleared so the dead device stops writing, MEM-decode KEPT so the
client's BAR keeps answering. Full MEM-decode disable is deferred to the last
unreference, once the last hostmem Burrow (hence the last client mapping) is
gone.

**Who pays (MM-1, MM-2 step (f)).** `dma_create_body` charges the caller's account for the whole order of every buddy block, outside the capacity pool, and `free_pages` refunds each. A GPU buffer without a voucher is in the pool all the same, asked as for a program (S29-701, `skein.gpu_buffer_asks_the_pool`), because it is made for a client; and only when its blocks are to be had, or others would give their cache for one that is then refused (`blocks_to_be_had`, `phys.a_rest_holds_for_a_gpu_buffer`, [[sub-kernel-mm-phys]]). What the compositor makes for itself is a weave (S29-706). `kobj_dma_enter_pool` puts any other object there before a program maps it (SYS_WEFT_MAP), every block and once: it is charged and marked in one hold of the account tree's lock, and the reclaim runs between two tries, with no lock held (`weft.enters_the_pool_once`), and once more at the end, for another claim may have put it there with the last room (`weft.a_claim_beside_the_last_look_counts`). A block that names no account yet is a voucher's, in the call that allocates it, and its pages are in the pool with the voucher. Both charges offer the CPU between two steps of the reclaim (`capacity_search_on`, [[sub-kernel-mm-phys]]). `dma_create_body` asks the account for all of them at once (`account_admit` with `kobj_dma_plan_pages`), before the first is allocated and zeroed, and a limit on the account refuses the object with ENOMEM ([[sub-kernel-accounts]]). Idle program images and cached files give their pages back before a block is refused (`alloc_pages_reclaiming`, [[sub-kernel-mm-phys]]). A block that cannot be had gives back what no block carries yet. A limit can also refuse the handle, which is a claim on the buffer ([[sub-kernel-retention]]), and the caller then still has the buffer. A weave or a GPU buffer that a voucher pays for is made without a sponsor (`kobj_dma_create_funded`), and `kobj_dma_spend` puts its blocks on the payer once the handle stands ([[sub-kernel-voucher]]). `kobj_dma_plan_pages` says beforehand what an object will take; `dma_map.plan_is_what_an_object_takes` holds it to `dma_create_body`'s blocks.

**And who keeps it (MM-2).** The maker pays for the blocks; whoever can keep them alive also has a
claim on the object, `KObj_DMA.retain` ([[sub-kernel-retention]]): each handle, the maker's own
mapping, each mapping or binding through a wrapper Burrow. `kobj_dma_retainee` counts what the buddy
allocator gave, rounding included, and every wrapper of one object is one object to the accounts.

**The display, while the kernel draws on it** (2026-12-30, [[sub-kernel-fwscreen]]). `reserve_screen` holds the picture's memory and every register of every
kind in `fwscreen_display`, on or off, or, when the firmware may still write behind a lost question, the page of its mailbox. Nothing without a picture and without such a question. The display of a BCM2711 is about 20 pieces
beside the 11 that the kernel holds of that chip anyway, so the table has 64 places (32 before). `KOBJ_MMIO_MAX` is in the header: the suite's test that fills the table takes the number from there.

## Data structures

One object per lent thing, allocated zeroed, each with a magic value, an atomic
reference count, and its identifying fields set once at creation and never
rewritten. The register object holds an address and size; the buffer object holds
an address, size, page pointer, allocation order, and a create-immutable subtype
bit; the function object holds its triple, its per-window records, its resolved
regions, its interrupt number, and (since V-2) a count of the live hostmem
Burrows mapping its BARs.

Two claim tables, each a small fixed array under its own lock: thirty-two register
ranges, eight bus functions. The register table also holds the kernel's own
reservations, distinguished by a **sentinel owner value** rather than a separate
table — which works because the two operations that read the table want different
things: overlap-checking ignores ownership entirely, and owner-lookup is only ever
called with real object pointers, so it can never match the sentinel.

Two bump arenas for window addresses, low and high, each seeded lazily and
independently from the device tree; the high one is additionally marked *absent*
when the tree describes no such range, so the probe is not retried on every
allocation. Neither reclaims: a freed window's address is never handed out
again, and the argument is headroom — the low window alone is large enough for
tens of thousands of claims against a handful of live ones. Note that the
exclusivity table *does* reclaim, so a re-claim of the same hardware succeeds
and simply receives a fresh address.

The function object also carries a small fixed set of shared-memory region
records — identifier, window index, offset, length — filled from the capability
walk.

## Concurrency

Two locks, each guarding its own table, and **never nested**. The bus-function
lock is explicitly released before the register claim it needs is created, so the
two are taken in sequence rather than one inside the other. Both are taken
interrupt-safe because creation can run from kernel-context test code and release
runs from handle teardown in process context.

Reference counts are atomic, with release-acquire ordering on the decrement, and
only the caller that observes the one-to-zero edge frees. Every entry point
validates the magic value first, and every free clobbers it before returning the
memory, so a stale pointer dereferenced between the free and the allocator's
reuse of the slot stops on the magic check rather than reading plausible garbage.

The boot-time reservation path deliberately skips the lock, on the stated grounds
that it runs single-CPU before any other claim path is alive.

## Invariants enforced

**[[inv-i5]]** — this is the invariant's home. Non-transferability and
non-duplicability come from the kinds' membership in the hardware partition, which
is checked at compile time in [[sub-kernel-handle]]; exclusivity comes from the
three mechanisms above; the kernel's own hardware is protected by the pre-claimed
reservations.

**[[inv-i34]]** — the allowance is the second axis on every create here: the
capability says *may you*, the allowance says *over what*. The two-step create
this file performs (check, then install under the revoke's lock) is that
invariant's central mechanism.

**[[inv-i32]]** — partially, and with a gap that is deliberate. A buffer's pages
are **not** charged to the creating Proc's page budget; the bound is the
allowance's per-buffer ceiling instead. That shape is not an oversight here but
a consequence of [[inv-i34]]'s data model, which carries a single maximum size
and so has nowhere to express a sum. Until a cumulative budget exists, the
per-Proc page accounting does not see DMA at all.

Mapping a window into a Proc belongs to the memory-object layer, and inherits its
rules — read-write only, never executable. That layer is not yet swept.

## Error paths

Refusing with a null return: not initialized; zero size; a misaligned or wrapping
range; a range past the translation width; an overlapping range; a full table; an
allocation failure; a size over the subtype's ceiling; an unknown or
already-claimed bus function; a malformed window or capability list.

Ending the world: initializing twice; referencing or releasing a corrupted object;
releasing below zero; freeing with references outstanding; freeing an object whose
claim slot has vanished; and filling the register table with kernel reservations
at boot, which is treated as a sizing error worth stopping for.

The asymmetry in the create path is deliberate and annotated: the two failures
before the slot is installed free the object directly instead of unreferencing it,
because there is no slot to release and no other holder — and the annotation warns
that any future state added before the slot is wired must be torn down there too,
since the unreference path expects a slot to exist.

## Performance

Linear scans of a thirty-two entry and an eight entry table under a lock; constant
time at this scale. Everything else is a handful of allocations. Claiming a bus
function is one-shot at driver startup.

## Prosecution

- The three exclusivity mechanisms are **different code for the same property**.
  A change to one proves nothing about the others, and the DMA one has no code to
  change — it holds because allocation partitions, which a future allocator
  sharing chunks would silently break.
- The reservation set must cover every range the running kernel touches. A new
  kernel-driven device that forgets to reserve is claimable by a capability
  holder.
- The sentinel owner works only while overlap-checking ignores ownership and
  owner-lookup is called with real pointers. A future scan that compares owners
  generically would match it.
- Ordering on the claim path: slot before device mutation, quiesce before
  release, enable last. Each is load-bearing and none is enforced by anything but
  reading.
- The live-hostmem-Burrow count decides which quiesce death runs, so it must
  track reality exactly: an undercount disables a BAR under a live client mapping
  (the V-2 F1 hazard), an overcount pins the BAR forever. It is bumped at
  hostmem-Burrow create and dropped at free, and the release-time MEM-decode
  disable rides the last unreference — so the count and the reference must fall
  together.
- The two locks must stay unnested; the sequence, not the nesting, is what makes
  the order acyclic.
- **The two width rules are independent.** The size inversion must stay
  width-correct, *and* placement must keep refusing to put a 32-bit window in the
  high arena. Getting either right proves nothing about the other: one decodes a
  size, the other writes an address, and only the second can leave the device and
  the kernel decoding different memory.
- **Arena selection must test what remains, not what the window holds.** The
  fall-through to the high arena is reachable only if the low one reports itself
  full rather than merely large enough in principle.
- **Only the constructor may decide a buffer's class.** The mutual exclusivity of
  the class bits is enforced by the enumerated argument and nothing else; a
  consumer elsewhere disambiguates them by test order, so adding a class as
  another boolean, or a buffer that is legitimately two classes, silently
  re-kinds it there.
- `uncached` is a plain buffer's alone; `aside` may be any kind's. A piece of the region that reached
  `dma_free_blocks` would put pages into the buddy that it never had.
- The capability walk must stay bounded and must keep validating regions against
  the decoded size — it is the only device-controlled structure in the area.
- The buffer allocator's rounding is computed by a **local copy** of the page-order
  helper, deliberately not shared. That is harmless while DMA is uncharged; it
  becomes a drift hazard the moment a cumulative budget lands, because the charge
  and the allocation would then be two independently-maintained answers to the
  same question — which is the failure the page-accounting elsewhere was fixed to
  avoid.

## Seams

The cumulative per-driver DMA budget does not exist; the per-buffer ceiling is the
only bound — and there are now three ceilings rather than one, so the missing sum
spans more classes than when the gap was recorded. Neither bump arena reclaims.
The virtio transport slots are deliberately unreserved under a trust-boundary
argument with a stated expiry — see [[inv-i5]].

GPU buffer objects are allocated **at runtime, per client request**, where
framebuffers are minted once at startup — so they meet long-uptime allocator
fragmentation in a way the earlier class never did, at a ceiling that needs a
large contiguous run. The contiguity is this object's constraint and not the
device's: the hardware interface accepts a scattered list. Recorded in the header
as the follow-on if it bites.

## Caveats

- **Every counter in these three files is read only by tests.** There are six
  accessors — created and live counts for each object — and across the whole
  kernel and architecture trees not one non-test caller exists. Three of them
  (two created-counts and the reservation count) have **no caller at all**. This
  is the area's organizing habit at its limit: where failure has no observer, the
  code counts things so that something can see them, and here the only thing that
  ever does is an assertion.
- Creating an interrupt handle does not require the right that waiting on it
  needs, so a caller can mint a handle that can never be waited on and only
  discover it at the first wait. Documented in the absorbed reference as
  deliberate — the model is treated as authoritative over the convenience.
- The register table is global rather than per-Proc; exclusivity is a system-wide
  property, so lookups scan every claim in the machine.
- One handle kind sits in the hardware partition with no implementation behind it,
  inheriting the partition's protections for an object that cannot yet be made.

## Provenance

Read from `kernel/mmio_handle.c` (471 lines), `kernel/dma_handle.c` (198),
`kernel/pci_handle.c` (469) and their headers, 2026-08-02, at `263650cd`.
Cross-checked: the handle-partition masks and their assertions, the capability
list, the struct size assertion, the allowance gates in the create handlers, the
counter call sites across the whole tree, and the thirty registered tests.

Re-read 2026-08-16 at `efd83109` — `dma_handle.c` now 213, `pci_handle.c` now
561, `mmio_handle.c` unchanged. The GPU work landed the high arena, the placement
width rule, the arena availability test, the shared-memory capability, and the
buffer class enum. Cross-checked this pass: every writer of either class bit
across the kernel and architecture trees (one, the constructor), the class
readers in the network dataplane, and the shared-memory containment arithmetic.
[[chg-2026-08-16-hwcap-widths]].

Re-read 2026-09-06 at `6cb931d8` for Warp-6 V-2 (`7973f8dc`, 2026-08-19):
`pci_handle.c` gained `kobj_pci_quiesce_dma_only` and the `hostmem_burrows`
counter for the host-visible BAR-mapping path (`SYS_BURROW_FROM_HOSTMEM` ->
`BURROW_TYPE_HOSTMEM`). Cross-checked: the counter's create/free call sites, the
DMA-only-vs-full quiesce split on the owner-death path, and that the map
subrange is contained inside the discovered shared-memory window (I-45).
[[chg-2026-09-06-hwcap-warp-v2-hostmem]].

Absorbed `docs/reference/39-hw-handles.md` and `docs/reference/115-pci-claim.md`.

## PCI interrupt domains

A function-bound endpoint retains its KObj_PCI and composes with its terminal
quiesce/refcount lifecycle. Shared INTx is implemented in [[sub-kernel-pci-irq]];
MSI-X delivery remains in progress under `docs/PCI-INTERRUPTS-DESIGN.md`.

### Protected PCI mappings (implementation in progress, 2026-09-17)

The approved interrupt design now has its mapping foundation. Capability walking
rejects loops and truncated capabilities, parses MSI-X table/PBA bounds and
rejects essential transport registers sharing their pages. The union of routing
pages is unavailable through either whole-BAR, range, or host-memory mappings.
The query returns the remaining page-aligned windows, at most eight across six
BARs. A routing-only BAR legitimately returns no windows. PCI MMIO Burrows retain
the function claim as well as the parent MMIO claim, preventing reassignment
while a register mapping survives handle close. [[abi-pci-windows]] owns the ABI.

Electrical quiescence and shared-INTx endpoints are implemented and pass boot
and Instrument regressions. MSI-X delivery and the full interrupt verification
matrix remain unfinished. Layout, alias and function-retention tests pass.

Since 2026-12-28 the reservation has all registers of every node of a kind that the kernel drives,
those that are off as well (`reserve_compat`): before, a driver could claim a GICv2's two virtual
interfaces, since the kernel does not use them. `mmio_handle.kernel_holds_every_frame` asks each
frame's first page and last. A tuple that the tree does not place is held by nobody, and a line of
the boot says so ("not held, for the device tree does not place them"): a node on a bus without
`ranges` is such a one, and no error. The interrupt controller in use never comes that far, since
[[sub-kernel-gic]] refuses it. The kernel's own mappings of such registers go through
`kobj_mmio_map_kernel`, which refuses what the CPU cannot reach and what shares a page with memory.
All of them do: the transports, the root complex, the MSI controllers, and a PCI function's common
registers and MSI-X table, neither of which need begin a page. Those two are mapped at the
function's first claim, on whatever CPU that runs, so the window has a lock ([[sub-kernel-mmu]]).
Kernel MMIO reservation includes DTB-translated GICv2m and ITS frames, even
when unreferenced by PCI or disabled, or when their node lacks what an MSI controller's has to say:
they are held by their kind, as all others are. Overlapping kernel regions are merged as
a union; overlap alone is not full coverage. Overflow and non-kernel collisions
fail closed. The guest regression covers extending tails, transitive unions and
rejection without losing prior protection.

**What a Raspberry Pi adds to them (2026-12-28).** The AUX UART and the block that has its switch
([[sub-kernel-uart]]), the random number generator, and the power block, whose holder could end the machine
without `CAP_POWER` ([[sub-kernel-power]]), and the block beside the CPUs (`brcm,bcm2836-l1-intc`),
which divides the counter that they all tell the time by.

## Quiescent PCI claims and config serialization (2026-09-17)

Enumeration now disables supported unclaimed functions' INTx and bus mastering;
claims begin POLLED with MSI-X disabled. [[lock-pci-config]] serializes runtime
Command controls, using 16-bit writes, readback and a device barrier. Quiescence
publishes a terminal revoke before revoking [[sub-kernel-pci-irq]] endpoints, so
concurrent ARM/COMPLETE cannot restore delivery. Function routing reads the
actual Interrupt Pin, rather than assuming INTA. GICv2m and ITS/LPI MSI-X backends are implemented.


PCI BAR aperture placement is retained per immutable enumerated function, not
per KObj_PCI lifetime. Repeated claims recheck BAR geometry and reacquire fresh
exclusive KObj_MMIO claims at that placement. An unexpected geometry change
fails; live PCI mappings/endpoints still retain the old function claim and
prevent reassignment. This bounds aperture consumption across driver restarts
and supplies stable addresses for kernel-owned MSI routing/reset mappings.


Kernel common-register and MSI-X table mappings are cached in the function's
hardware backing, so driver restarts do not consume more permanent MMIO VA.
Claims reset the virtio transport with bus mastering disabled, initialize and
verify every table entry as masked with zero routing, then enable mastering.
Terminal quiesce masks function delivery, stops mastering, performs a bounded
status-zero reset, revokes endpoints and drains retired routes before releasing
BAR claims. A failed reset cannot authorize vector reuse.

`arch/arm64/mmio.h` pins device accesses to fixed-form ARM instructions. The
compiler's post-indexed store in a table-clearing loop reproduced QEMU/HVF's
ISV assertion; disassembly records the failing instruction and its removal.
The corrected HVF run passes the real MSI-X RNG test and boot gate.

Every kernel file that maps device memory reaches it through this header. The
interrupt controller, the console UART, the clock and the virtio-mmio transport
were the last to move ([[sub-kernel-gic]] has the mechanism and the access that
proved it). `tools/check-mmio-forms.py`, fatal in the build, refuses a
dereference of a cast to a volatile integer pointer outside two named uses on
ordinary memory, a file that calls the mapper without including the header, and
an accessor whose template is no longer one base-only load or store. It is a
gate on the idiom: a device pointer dereferenced through a typed variable would
pass it, and for that the witness is a boot under a trapping hypervisor.

The claim's `irq_faulted` state is distinct from revocation. A live routing
readback failure masks MSI-X and INTx without waiting for device reset in IRQ
context; IRQ creation/arm then fails until a fresh claim/reset. Common control
register mappings require eight-byte alignment. Kernel-test-only one-shot
readback failures exercise rollback and peer-vector fault containment.

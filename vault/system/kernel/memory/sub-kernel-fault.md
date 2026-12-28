---
id: sub-kernel-fault
type: sub
parent: moc-kernel-memory
title: "The fault dispatcher — classification, demand paging, eight backing arms, and the COW break"
code: [arch/arm64/fault.c, arch/arm64/fault.h]
audit: hard
guarded-by: [inv-i12, inv-i32, inv-i7, inv-i36, inv-i44]
validated-by: [spec-cow, spec-capacity, spec-payer, prose, gate-smp]
locks: []
hazards: []
abis: []
design: ["docs/ARCHITECTURE.md", "docs/EXEC-LOAD-DESIGN.md"]
created: 2026-08-03
updated: 2026-12-28
---
## Purpose

Every translation and permission fault in the system arrives here. The
dispatcher decides whether the fault is a bug (extinct), a dying Proc's problem
(terminate it), or the normal way memory gets populated (resolve it and resume).

At v1.0 the third case is the common one: user memory is not mapped when it is
created, it is mapped when it is first touched. This file is where "first
touch" becomes a page table entry.

## Contract

`fault_info_decode` turns the three exception registers into a struct: the
faulting address, the PC, the class, and five booleans — from-user,
instruction-vs-data, write-vs-read, translation-vs-permission-vs-access-flag.
Pure; it reads no kernel state.

`arch_fault_handle` classifies and dispatches. `userland_demand_page` resolves
a user fault. Four outcomes:

| result | meaning |
|---|---|
| `FAULT_HANDLED` | resolved; the return-from-exception re-runs the faulting instruction |
| `FAULT_UNHANDLED_USER` | bad address or denied permission — the caller terminates the Proc with `snare:segv` |
| `FAULT_USER_BUS` | a **valid** mapping whose backing store failed, or an abort no page install can resolve — an alignment fault or a synchronous external abort on a mapped page (B-1a' round 4, F17) — `snare:bus` |
| `FAULT_USER_DYING` | a user fault left unresolved while the faulting thread's death was pending (`thread_die_pending`, read once, after the page-in) — the death is its disposition: no `user fault:` line, no `snare:*` of its own (EL0 handling: [[sub-kernel-exception]]) |
| `FAULT_FATAL` | reserved; fatal kernel paths extinct in place |

The `FAULT_USER_BUS` / `FAULT_UNHANDLED_USER` distinction is the substance, not
bookkeeping. A bad address is the program's fault. A file-backed text page that
could not be read is the *filesystem's* fault, and conflating them would report
a wedged FS server as a segfault in the victim.

## Mechanism

**Kernel-side classification runs first, in a fixed order**, and every branch
extincts: stack-guard hit, W^X violation in the kernel image, translation
fault, permission fault, access-flag fault, alignment fault, catch-all. The order encodes
specificity — a guard-page hit is a stack overflow, and saying so is worth more
than "unhandled translation fault at 0xffff…".

Three details in that path are scar tissue and should be read as such:

*The re-entrancy guard.* The handler itself can fault — it dereferences the
current thread to name which stack overflowed, so a corrupted thread pointer
faults *inside* the handler. Unguarded that recurses one exception frame per
fault until the boot stack crosses its own guard, and **the real bug
masquerades as a stack overflow**. The per-CPU flag is never cleared: a kernel
fault is fatal either way, and the flag only has to outlive the recursion.

*The guard-page message names its flavour.* Boot stack, secondary stack,
boot-CPU idle stack, current thread's kstack — four distinct messages, because a
wild stack pointer landing in the wrong guard reads as an overflow of a stack
that provably could not have overflowed, and that ambiguity cost a debugging
session.

*A low address has a kernel name only while the first map stands* (`in_first_map`, 2026-12-28).
Until the last CPU is up the image is mapped at its own place in memory too, and a fault there is
the guard's or the image's. Later such an address is a program's or a NULL with an offset; on a
board with memory from 0 on the image lies at 0x80000, where these fall, and they were called a
stack overflow or a W^X violation. `fault.low_addresses_are_not_the_kernels` holds it.

*A wild CPU index is clamped to 0 rather than skipped*, so the guard stays live
under exactly the corruption it exists for instead of disabling itself.

**The user path** is `vma_lookup` → permission check → resolve backing PA →
install the PTE, all under `as->lock`, with one arm that cannot run under a
spinlock.

Two properties of that install are load-bearing and invisible. The offset is
**bounded**: `burrow_byte_off = vma->burrow_offset + (page_va - vma->vaddr_start)`
is rejected if `>= burrow->size`, so a mapping can never resolve past its
backing. And the install into a not-present leaf needs **no TLB invalidation** —
invalid→valid requires no flush (ARM ARM B2.7.1). The demand-page path never
overwrites a *valid* leaf: `mmu_install_user_pte` refuses a mismatching install
over one (the COW break does its own uninstall-first dance instead), so the fast
path issues no TLBI at all.

**Who pays (MM-1).** A file page is charged to the static system cache account on both the single and the cluster path, through `alloc_user_pages_for`, so a shared binary is not whoever faulted it first. Other fault pages charge the faulting Proc's account: [[sub-kernel-accounts]].

## Data structures

`struct fault_info` — decoded, pure data, no kernel pointers, which is what
lets tests drive the whole path with a synthetic fault instead of arranging a
real one.

`struct file_fault_req` — the file-backed miss request. It exists because that
one arm must sleep: it carries the pinned Burrow, the backing channel, the file
offset, the target address, the slot index, and whether the mapping is
executable.

## Concurrency

**The whole fast path runs under `AddrSpace.lock`** — lookup, resolve and
install as one atomic sequence. This is the #713 fix. Before it, the walker
raced a sibling thread's detach and could install a leaf PTE aliasing a page
already recycled into kernel memory: a wild kernel pointer appearing inside a
user address space. The same lock serializes two concurrent faults that would
otherwise race sub-table construction and orphan one.

Lock order is `as->lock → burrow lock → buddy`, matching the attach path, so
there is no inversion.

**The ordinary arms take no Burrow reference.** A demand-paged anonymous or lazy
page is just a PA installed into the VMA's *already-mapped* Burrow, whose
`mapping_count` is the liveness guarantee — so `NoUseAfterFree` holds by
construction without a fresh ref. Only the file arm, which drops the lock to
sleep, needs its own pin, exactly because it lets go of the lock that keeps the
mapping (and therefore the Burrow) alive.

**The file arm breaks the lock deliberately**, and the protocol is the
interesting part of this file:

1. Under `as->lock`, observe the slot is not resident. Take a Burrow
   **reference** and record the request. The VMA holds a mapping ref, so the
   Burrow is alive *now*, which is what makes taking the ref safe.
2. Drop the lock. Read from the backing file — a 9P round trip that blocks, and
   that a dying Proc unwinds out of by inheritance from the read itself, with
   no new wait/wake machinery.
3. Re-take the lock. **Re-look up the VMA and re-validate the GEOMETRY** — not
   just that it still maps the same pinned Burrow (a sibling may have torn it
   down), but that `freq->page_va` is still inside `[vaddr_start, vaddr_end)` AND
   `slot_now == freq->slot`. On a mismatch, BAIL: free the read page, return
   `FAULT_UNHANDLED_USER`, and let a re-fault re-resolve against the new geometry.
4. Install-once through `pagemap_install` (B-1a'), which takes the Burrow
   lock itself and allocates the map's missing nodes OUTSIDE it (uncharged
   for a cached image; a private image's go through its payer record,
   `burrow_record_install`, vote 124): if a sibling filled the slot, keep
   theirs and free ours; if the nodes could not be had, free ours and refuse
   the fault. The cluster path
   installs each slot the same way, and a node OOM midway leaves the earlier
   slots adopted (the bytes are the Burrow's) and the rest in `clpages` for
   the caller to free; the faulting slot decides the verdict as a lost race
   would.

**Step 3 verifies geometry because DISTRO D-3 retired the premise that once let
it check only identity (#190).** The R-5 audit's F2 justified trusting the cached
`freq->slot` on "a FILE Burrow is created only by exec, mapped once at offset 0,
never re-mapped" — so it had ONE fixed VMA and `page_va -> slot` was stable. D-3
is exactly the future that premise excluded, on every count: it creates FILE
Burrows from EL0, a MAP_FIXED replace SPLITS a FILE VMA (so a tail carries a
non-zero `burrow_offset`), and one Image-cached Burrow is reachable from several
address spaces at once. "Same Burrow?" answers yes to a split over that same
Burrow, so identity no longer suffices. And F2's *prescribed* remedy — "recompute
the slot from `vma->burrow_offset`" — is WRONG: `freq->file_offset` was ALSO
derived from the pre-sleep geometry and the read page already holds the bytes read
at it, so recomputing only the index files stale bytes under a fresh slot number
(a correctly-indexed slot holding the wrong page — the same corruption, tidier
address). The bytes and the index must agree, and only the mapping still being in
place guarantees that. Verify and bail; never recompute. Both the single and the
cluster path carry the identical check.

**Every fill of an exec-class Burrow is I-cache synced (audit round 32 F2).**
The page came in through the data path, and instruction fetch is not coherent
with it on ARMv8, so a page an executable mapping can reach is cleaned to PoU
and the I-cache invalidated before any leaf names it. `freq->exec` is the
Burrow's class (`file_exec`), never the faulting mapping's prot: a protect can
cut an RX mapping down to R, and a page the R piece fills (the cluster fills
by slot, across mapping boundaries) is then executed by the RX piece -- or by
another Proc's cached text mapping -- through the resident hit, which syncs
nothing. A Burrow outside the class skips the sync because `vma_args_ok`
refuses any executable mapping of it. `demand_page.file_exec_class_syncs_every_fill`
counts the syncs (`g_file_fill_syncs_for_test`) through an R piece cut from an
RX mapping, with a non-exec-class Burrow as the control.

The pin is what makes step 3 safe against both use-after-free and address
reuse: the Burrow cannot be freed *or* have its allocator slot recycled under
us. It is dropped exactly once, outside `as->lock`, because the last reference
may sleep.

That drop can also be long. An unmap leaves the pages of an image resident, so a sibling
that unmaps the last piece of a private one during the read leaves the fault to free all of
them, and a fault from EL0 runs with interrupts masked. So the drop runs as a syscall body
does (`sched_body_begin`, [[sub-kernel-sched]]): interrupts served, and the free offers the
CPU as it goes. Regression: `long_loops.drop_by_a_fault` (audit round 31, F1).

**Nothing past the EXITING commit sleeps (thread-model C3).** The FILE miss is
the one fault arm that sleeps (the backing read, and the pin's last unref), so
it refuses a current thread that is not RUNNING before it pins the Burrow. The
exit's clear-child-tid store runs after the commit; a fault it takes there fails
the store as on an unmapped page. No store reaches the arm today -- FILE
mappings are never writable -- and the first writable private FILE mapping must
revisit it, since a refused store loses the joiner's wake
([[seam-exiting-tails-never-sleep]]). Regression:
`demand_page.file_miss_refuses_exiting_thread`.

**Nothing holding a counted lock sleeps here either.** `sched()` extincts on a held
plain spinlock, and a kernel load under a lock can reach the FILE miss whatever its
caller pre-faulted: a peer's `MAP_FIXED` can replace the mapping in between, which is
how `torpor_wait`'s load under its bucket lock got there. So `demand_page_one` samples
`preempt_count` before `as->lock` adds to it, and the miss refuses before it pins. The
access takes its uaccess fixup and its caller decides. An EL0 fault holds no lock, so
this never fires for one. A future arm that sleeps must honour the same flag. Regression:
`demand_page.file_miss_under_a_lock_refuses`.

## Invariants enforced

[[inv-i12]] — every install passes `vma->prot` through unchanged. The
dispatcher makes no permission decision of its own; that is why the gate can
live in one place ([[sub-kernel-vma]]).

[[inv-i36]] — this dossier holds conditions 5 and 6, the two that were
genuinely new work: the page-in is death-interruptible, and an I/O error
terminates the Proc rather than installing zeros where instructions should be.
The other five live in [[sub-kernel-exec]], [[sub-kernel-image]] and Stratum.
DISTRO D-3 GENERALIZED I-36 from exec text to phenotype mmap-time library maps —
the same seven conditions now gate a userspace read-only/exec file map — and this
arm's two conditions are unchanged by that generalization; the one fail-mode it
added is the #194 past-EOF `FAULT_USER_BUS` (Error paths).

The page-in is death-interruptible and, since 2026-09-29, never
caught-note-interruptible. `userland_demand_page` is now a wrapper that clears
the thread's `note_interruptible` around `demand_page_one` and restores it
after, as Linux's `filemap_fault` waits killable. Without it a caught note
landing mid page-in failed the file read, which is `FAULT_USER_BUS` at EL0 and
an `EFAULT` from inside an interruptible read's copy-out. It restores rather
than clears because the fault may sit inside a syscall that is itself
interruptible. Witness: `demand_page.file_pagein_not_note_interruptible`
([[dec-2026-09-29-caught-signal-slow-calls]]).

**A page-in a death abandoned is that death** (groupstatus, I-24). Since only a
death can unwind the page-in's read, a fault that fails while
`thread_die_pending` reads true is answered `FAULT_USER_DYING`, not the
`FAULT_USER_BUS` of an I/O error. Measured before the change: jsc's clean exit
abandoned a peer JIT thread's 9P text read (`9p: op abandoned (tag 0, death)`),
the pager answered `snare:bus`, and the console printed a user fault that
never happened; that thread's `exits()`, when it was the last out, recorded
status 1 over the group's claim ([[sub-kernel-death]]). Pending is read once,
after the page-in. A read that gave up for a terminate latch committed the death
where it read it (ARCH 8.8.2, [[sub-kernel-notes]]), so a handler a peer installs
while the read unwinds revokes nothing: the fault still answers DYING, and the EL0
arm dies of the committed note. Until vote 35 the predicate was also sampled before
the page-in, because a revoked latch left only that sample true and the arm then
re-executed. Witnesses: `demand_page.file_read_error_dying_is_death` (control: the
same failed read with no death pending is BUS),
`demand_page.file_read_revoked_latch_is_dying` (the stub read gives up for the
death, as dev9p's does, then registers a handler: DYING, and the death is the
interrupt's).

The note did not exist when this dossier was written, deliberately: half its
enforcement was unswept, and an invariant written from half its enforcement is
the error this arc keeps finding. It was minted once exec and the image cache
were read.

[[inv-i32]] — the lazy-anonymous arm charges the page budget **before** the
allocation, so the count equals true resident-set size and a cap hit frees
nothing. Over-budget fails the fault, which terminates one Proc — never the box.
B-1a': the miss charges the DATA page first (`proc_page_charge(p, 1)`), then
`pagemap_install` charges the map's missing nodes to `p->as` (under
`proc_resource_exempt(p)`) before allocating them; a refused node charge, or a
node OOM, installs nothing, the data page is freed and uncharged, and the fault
answers `FAULT_UNHANDLED_USER` exactly as a refused page does -- so
`page_count` reads as data plus the nodes that index it ([[sub-kernel-pagemap]];
`capacity.pagemap_nodes_charged_and_reclaimed`, and `test_exec.c`'s charge
assertions read data + nodes). Since the round-1 close every page an arm
mints comes from `alloc_user_pages(0, .., proc_resource_exempt(p))` -- the
demand-zero page, the COW private copy, the FILE page-in's pages -- so the
machine-wide bound is decided at the allocation ([[sub-kernel-mm-phys]]: a
non-exempt Proc refused when the pool is full, the TCB never), and the PTE
install (`mmu_install_user_pte[_attr](p->as, proc_resource_exempt(p), ..)`)
charges the hardware tables it grows ([[sub-kernel-mmu]]); a refused table --
the cap or the pool -- returns -1 and every arm answers
`FAULT_UNHANDLED_USER` with the data page already resident and charged in
its slot, which the dying Proc's drain releases. The FILE arm installs a
cached image's slot with `as = NULL`: an Image-cached page is shared and
charged to no address space, and so are its nodes -- but both are pool pages,
counted. A private image's nodes are its payer's (vote 124, below).

## The backing arms

**Eight** since shared anonymous memory added its arm (2026-11-14); seven since
Warp-6 V-2 added the HOSTMEM arm. It read five until 2026-08-16
(a miscount against a table in the same block, the second of that shape in one
sweep — the notes dossier said "four families" over five rows), was corrected to
six, then seven. A count no argument rests on is invisible to every reader,
its author included — which is exactly why it keeps drifting here, three times
now.

| type | resolution | notes |
|---|---|---|
| anonymous | contiguous chunk; offset arithmetic | the ordinary case |
| **code** | *identical to lazy-anonymous* (B-2a; identical to anonymous before) | I-42/JIT: two aliases of one region, each installing at **its own** VMA prot; the commit invalidates the I-cache over the new page first. A sealed region (B-2b) has one alias, EXEC alone, and its pages are resident from creation: step 2 refuses a load or store of it, and a fetch hits the resident page and installs an execute-only leaf with no sync |
| MMIO | device PA + offset, device attributes | |
| DMA | every page resolved through `kobj_dma_pa_at` (a weave is a SKEIN of blocks since 2026-09-09; `Burrow.pa` is 0 for a DMA Burrow, deliberately), cacheable, or `NORMAL_NC` for a buffer from the memory that a board keeps for its devices (`KObj_DMA.uncached`, [[sub-kernel-devmem]]) | coherent on the virtio transports; that region's devices do not see the caches |
| **HOSTMEM** | PCI BAR PA + offset, **host-dictated** MAIR attr | Warp-6 V-2: a hostmem subrange; `kobj_pci` non-NULL is the liveness guard |
| file-backed | sparse per-slot pages in the pagemap, demand-read | the arm that sleeps; a cached image's nodes are uncharged (`as = NULL`), a private image's go through its payer record with its pages (vote 124); each LEAF it installs is charged to the holder unless the mapping is the payer's (`addrspace_charge_file`; the round-2 close) |
| lazy-anonymous | allocate + zero + install-once under the lock; the map's nodes charged and allocated by the install outside `v->lock` | no backing read, so no slow path |
| **shared anonymous** | allocate + zero + install-once like lazy-anonymous, but the mint, and the nodes its slot's path lacks, are charged to the Burrow's payer record (`burrow_record_install`, vote 121) | never COW; the install's loser branch is live (sharers in other spaces fault the slot under their own locks); a leaf is charged one page unless the mapping is the payer's (below) |

**The install attribute widened from a bool to a MAIR index for HOSTMEM (V-2).**
Every arm used to hand `mmu_install_user_pte` a `device_memory` bool — a two-way
Device-vs-Normal-WB choice. HOSTMEM broke that: a hostmem BAR subrange carries a
**create-time host-dictated** attribute (NORMAL_WB for a CACHED mapping,
NORMAL_NC for WC), honoured exactly rather than guessed. So the arms now carry a
`mair_idx` and install through `mmu_install_user_pte_attr`; the other six pass a
fixed index (NORMAL_WB or DEVICE) and are byte-identical to the bool they
replaced.

The code arm shares the lazy-anonymous arm **because it must**: a JIT region is
mapped twice, writable at one address and executable at another, and both
aliases fault through here. The first touch through EITHER alias commits the
page -- charged once -- and the other alias's first touch finds it resident and
maps it uncharged. Each installs at its own VMA's prot, so no code-specific PTE
path exists that could drift away from W^X. A code VMA is never
`VMA_FLAG_COW` (`addrspace_clone` refuses CODE), so the copy-on-write branch
stays ANON_LAZY's.

**The commit invalidates the I-cache first (B-2a).** A code page's commit runs
`arch_icache_sync_range` over the fresh page before `pagemap_install`, while
the page is private to the fault, so it precedes both aliases' leaves. Zeroing
does not touch the I-cache and nothing on the free path does, so without it an
exec-alias fetch of a page the Proc never published could run a previous
owner's stale lines instead of the `UDF #0` the zeroes promise. This is the
CL-7k-3 F1 invalidate, moved from create (which no longer allocates) to the
commit ([[sub-kernel-mmu]]).

**The arm's comment used to overstate where the safety comes from** (task #59).
It said the W^X decision "stays entirely in `make_user_pte_l3`." The decision is
`vma_alloc`'s, which refuses to create such a VMA, and B-2a rewrote the comment
to name it as the guard. Since operator vote 22 (2026-10-27) the encoder also
extincts on a writable and executable leaf ([[sub-kernel-mmu]]) -- a backstop
beneath the guard, not the guard -- and the comment says so.

## The COW break — a different axis, not a seventh row

The table above is indexed by **backing type** and answers a **translation**
fault: nothing is mapped here, what should be? The copy-on-write break answers
a **permission** fault on a page that is already mapped and readable, and it is
keyed on a **VMA flag** rather than a Burrow type. Adding it as a row would be
the category error; it is a second question asked at a different fault class.

**The decision is one step under a global leaf lock.** Two sharers of one page
hold *different* Burrow locks, so no per-Burrow lock can serialise "is my share
the last one?". The model says the decide happens under the Burrow lock; its
actual requirement is that drop-decide-act be **one step**, which a global leaf
lock satisfies — and Plan 9 serialises its page refcount under the allocator
lock for exactly this reason. Worth reading as the correct way to depart from a
spec: the letter differs, the obligation is met, and the departure is argued at
the site rather than discovered later.

The share-drop primitive returns the **free verdict**, never the count. A
caller that read a count and then acted would be racing precisely the way the
buggy configuration describes, so the API shape *is* the safety property.

**Two outcomes, and both change the PTE:** copy into a fresh private page, or —
when this sharer is the last — take the page in place and re-install it
writable.

### The defect found by reading, not by testing

**Closed, at the site, in the code as it stands -- and re-closed differently
by the round-2 audit.** `mmu_install_user_pte` **refuses** a mismatching
install over a valid leaf -- it returns failure rather than overwriting.
**Both break outcomes mismatch**: the copy path changes the physical address,
and take-in-place changes the permission bits. Since a *read* of a COW page
installs a read-only PTE, the first **write after a read** would fail its
install and kill the Proc if nothing dealt with the stale leaf -- which is
exactly what makes the step read as redundant to anyone who does not know the
install primitive's refusal contract.

The first close *uninstalled* the stale leaf before the break, unconditionally.
The round-2 audit (F9) prosecuted that line under the round-1 close's table
reclaim: the clear freed the leaf's (now empty) tables to the pool, and the
install that followed re-allocated them through `pool_charge`, which respects
no lock the faulter holds -- so at the pool's edge a peer's allocation could
take the released pages and the Proc was terminated for writing a page it
already held; and every sparse break paid a table free and an allocation. The
write arm now sets `cow_replace`, and step 5 calls
`mmu_replace_user_pte_attr` instead of the install: a break-before-make on the
LEAF alone (invalid, TLBI, the new entry, TLBI; [[sub-kernel-mmu]]), the
tables untouched, 1 if the leaf is already what is asked (a sibling thread
broke it first), the plain install when nothing is mapped (the first touch
after a fork, whose copy took the leaf and kept its table).
`cow.break_sole_holder_takes_in_place` pins the pool and `pgtable_pages`
unchanged across the break.

It is worth noting how the first defect was found. Not by a test -- a test
would have caught it only if some case did read-then-write on a COW page --
but by **reading the contract of the primitive being called**. The same shape
as the through-a-file gate in [[sub-kernel-stalk]], where the answer was
already a field on the object and nobody had asked it. And the second was
found by reading the first fix against a mechanism that landed later: a line
that was load-bearing under one allocator became a hazard under the next.

### Three properties that look like details and are not

**The break's retained share is the model's pin.** The copy path holds its own
share across the allocate and the copy, releasing only once the copy is done.
The model carries a separate `pin` variable; realising it with a held share is
**strictly stronger** — a held share also keeps the count off zero — so this
refines the model rather than deviating from it.

**The parent is modified by the fork, and must be.** Its already-installed
writable PTEs for every COW range are uninstalled, so its next touch re-faults
read-only -- the leaves only: the tables stay linked for the re-faults to find
(the round-2 close; [[sub-kernel-mmu]]). Leaving them is the [[inv-i44]] violation directly: the parent
writing through a stale writable translation into a page the child now shares.
The flag that routes the parent's writes to the break is set on **success only**, so a
refused fork leaves the parent as it was found but for the leaves.

**A fault waits for a fork that copies the space** (2026-12-26; ARCH 6.5,
[[sub-kernel-addrspace]]). `demand_page_one` finds `AddrSpace.copying` set under the lock it took
to look, and sleeps until the copy has ended (`addrspace_await_copy`). With its page in it asks for
a rest (`addrspace_rest_from_copies`), in which no copy begins and the instruction can run. In the middle of a copy no
mapping is flagged yet, so a fault that went on would put a writable leaf on a page the child
has: [[spec-fork-copy]], bug 1, `ChildIsAlone`. No note cuts the wait short, a fatal one
neither: the tail judges it in its turn (`sleep_brief`, [[sub-kernel-rendez]]). A faulter that holds a counted lock is refused, as it is for a page-in,
and one whose death is decided does not wait. `fork_copy.who_waits`, `.who_does_not_wait`,
`.dying_waiter`.

**The COW flag is never cleared.** The flag is *routing*; the per-page count is
the *truth*. A VMA whose pages have all been taken in place costs one extra
fault per page — clearing it would require a scan proving no page in the range
is still shared, which is a worse trade than the fault.

### The charge is taken at the fork, not the break

Each address space maps the shared page, so each counts it — the Linux RSS
reading. That **over-counts physical memory between fork and break,
deliberately, in the safe direction**: the fork fails up front where the
failure can be reported, rather than the break running out later where there is
nowhere good to put it. The break itself takes no charge, since one mapped page
becomes one mapped page. See [[sub-kernel-burrow]] for the attribution half.

### The copy keeps its share until the leaf is replaced, and a queued fault is answered by the leaf that is there (2026-09-23; B-1a' audit F12 / F13)

Round 3 prosecuted the replace and found the argument it had voided. Under
the first close the write arm cleared the stale leaf BEFORE the decide, so
during a break no thread of the space could reach the page without faulting
and waiting on `as->lock`; the replace moved the only invalidation to the END
of the fault, and the copy branch still put its share of the original right
after the slot swap. In that window the space's own read-only leaf (the read
that preceded the write installed it) still translated to the original, a
sibling thread read through it without faulting, and the other holder -- now
sole -- was free to take the page in place and write into what this space
could still see (I-44), or to exit and free it under a live leaf (I-13). F12
is a regression of the F9 fix, and the fix is the order Linux's
`wp_page_copy` keeps: `cow_release` carries the original past step 5 and the
put (with the free on the last share) runs after the replace, on the
failed-replace path too. A tests-only probe (`g_cow_copy_probe_for_test`,
`KERNEL_TESTS`) fires between the swap and the replace, and
`cow.break_copy_pins_the_original_until_replaced` asserts the control (the
stale leaf still names the original at the probe -- the window is real) and
the pin (the share is still two there).

F13 is older than the replace and lives in the same lines: two threads touch
one page after a fork, the writer wins `as->lock` and its break leaves a
WRITABLE leaf; the reader's fault, decoded while the leaf was invalid, then
runs the read arm, which asks for a READ-ONLY install over it -- the one arm
that narrows -- and `mmu_install_user_pte_attr` refuses the mismatch, so the
Proc was terminated for reading a page it holds. The same shape reaches a
read that faulted inside the replace's break-before-make gap. The answer is
the one Linux gives (the fault re-checks the PTE under the lock): step 2b,
after the prot admission and before any arm, asks `mmu_user_pte_admits(as,
va, write, exec)` ([[sub-kernel-mmu]]) and returns `FAULT_HANDLED` when a
valid leaf already admits the access -- nothing charged, nothing installed,
the instruction retried -- for every arm, so no arm can narrow itself into a
refusal. `cow.read_queued_behind_break_is_handled` drives both break shapes;
`cow.break_read_then_write_copies` and `cow.break_sole_holder_takes_in_place`
each end with the queued read.

### The pager refuses the abort classes it cannot resolve, and the probe fires at the leaf write (2026-09-23; B-1a' audit F17 / F20)

Round 4 prosecuted the pre-check and found a class it answered that no arm
should: an EL0 abort that is neither a translation, an access-flag nor a
permission fault. An ALIGNMENT fault (FSC 0x21 -- an exclusive, an ordered
load or store, or a Device access at an address the instruction cannot take;
ARM ARM D5.10.3, regardless of `SCTLR.A`) or a synchronous EXTERNAL abort
(0x10, 0x14-0x17) is raised on a MAPPED page by the instruction itself.
`fault_info_decode` classified only the three resolvable classes and nothing
consumed a fourth, `arch_fault_handle` dispatched on `from_user` alone, and
the pager answered the fault `FAULT_HANDLED` -- since round 3 through step 2b
(the leaf admits the access), before it through the idempotent install's 1 --
so the ERET re-executed the instruction into the same abort, forever: a
livelock, preemptible and killable only because the return tail delivers
notes, where the Proc owes a `snare:bus` death (Linux's `do_alignment_fault`
/ `do_sea` deliver SIGBUS). Pre-existing since P3-Dc; the pre-check made it
the one site every arm passes through, so it is where the class is refused.
As built: `fault_info` decodes `is_alignment` / `is_external`, and the top of
`userland_demand_page`, before `as->lock` and any lookup, returns
`FAULT_USER_BUS` when none of `is_translation` / `is_access_flag` /
`is_permission` holds -- the class decides, not the page. The kernel-mode
uaccess entry (`arch/arm64/exception.c`) already admitted only the three
classes, so a kernel-side alignment fault through a user pointer still
extincts as the kernel bug it is. (Since 2026-11-10 that entry also sends a
synchronous external abort on the access itself to the uaccess fixup: a user's
device window whose device refused the access fails the copy instead of
reaching this file's catch-all. The predicate is `fault_is_user_access_bus`,
here beside the decoder: DFSC 0x10 on a data abort, and a user address wherever
the abort reports one (`ESR.FnV` clear). [[sub-kernel-exception]].)
Witnesses:
`demand_page.alignment_abort_is_bus_not_handled` (a synthetic 0x21 and a 0x10
on a mapped, admitting page -> `FAULT_USER_BUS`; CONTROL: a translation fault
on the same VA -> `FAULT_HANDLED`) and `/bus-probe-child` from EL0 (joey: a
4-byte load-exclusive from offset 14 of a touched page must die via
`snare:bus`, not hang the boot). The first draft of that child did `ldar` from
`va + 1` and SURVIVED on the Apple core under HVF: FEAT_LSE2 with
`SCTLR_EL1.nAA = 0` (the kernel never sets it) permits a misaligned ORDERED
access inside one 16-byte quantity and faults only across a boundary, while
exclusives keep their natural alignment under every rule -- so the witness is
an `ldxr` at an offset that is both misaligned and crossing.

F20 moved the F12 probe: it fired right after `cow_release` was set, so
"share == 2 at the probe" bounded the put only to "after the probe", and a
put reintroduced between the probe and the replace would have passed. The
probe now fires at step 5, immediately before the replace (nothing runs
between the probe and the leaf write), and two witnesses cover the paths the
first one could not: `cow.break_copy_releases_the_share_on_a_failed_replace`
(a child with no tables under the page and the pool parked to one free page:
the copy's page is served, the install's first table refused,
`FAULT_UNHANDLED_USER`, the share released -- no leak -- the slot holding the
copy, no leaf) and `cow.break_copy_last_share_frees_after_the_replace` (the
probe drains the other holder's mapping, so the copy's own share is the last
and is held through the drain; after the replace the original returns to the
buddy exactly once).

### A file page is the cache's; its mapping is the holder's (2026-09-23; B-1a' audit F8)

A FILE page-in takes a pool page (`alloc_user_pages`) and installs it into the
Burrow's map with `as = NULL` -- the page and the map's nodes are the Image
cache's, shared by every space that maps the file. Until the round-2 close
that was the whole story, and the round-2 audit named what it left: a
toucher's text pages counted against no space (a confined Proc never saw its
own text on its cap), and outlived the toucher as an idle cache entry that
held the physical pool with nothing to reclaim it. The mapping is charged
now, per leaf, like a COW-shared page: every FILE leaf install is preceded by
`addrspace_charge_file(p->as, exempt)` -- the resident-hit fast path through
step 5's `file_charge` flag, and both slow-path install tails -- and the charge
goes back when the install returns 1 (the leaf was already there: a sibling
paid) or refuses; a range clear refunds per leaf it removes
(`vma_uninstall_range_in`, [[sub-kernel-vma]]; the drain refunds nothing, the
space dies). `page_count` is the holder count -- data, file pages, nodes,
tables -- with `tables:` and `file:` beside it ([[sub-kernel-devproc]]). The
pages themselves stay the cache's, which is what the pool's reclaim strips
under pressure ([[sub-kernel-image]]). `demand_page.file_pages_charge_the_holder`
is the witness.

### A private image's pages are its payer's (2026-11-13; operator vote 118)

The posture above is a cached image's. A private image (vote 114) has one
natural payer, the space that created the mapping ([[sub-kernel-image]]), and
both fills charge every page they mint to it through the Burrow's payer record
([[sub-kernel-burrow]]), whoever faulted. Every page is charged
right before it is installed, under the faulting space's `as->lock`, and never
across the read. The single fill charges its one page in `file_install_locked`,
after the geometry checks and before `pagemap_install`, and refunds it when the
slot went to a sibling or the node allocation failed. The cluster SIZES its
window before the read by the payer's headroom, charging nothing
(`burrow_mint_headroom`): a window cut short restarts at the faulting slot,
one cut to a page takes the single fill, and with no headroom at all the fault
answers `FAULT_UNHANDLED_USER`, as a refused leaf does. Its install then goes
slot by slot (`file_cluster_install_slot`): the faulting slot first, so a payer
short of headroom refuses the fault and not a read-ahead page; a resident slot
is charged nothing; a read-ahead page is charged only while the payer can pay,
and the read-ahead stops at the first it cannot. The first build charged the
whole window before the read, resident slots included, and held it across the
9P sleep, so the payer's own concurrent allocations were refused, and its Proc
killed, while true usage fit (audit round 34 F1).

The leaf rule moved with it. In the space that pays for the Burrow (`pays` in its
stake, [[sub-kernel-vma]]) a leaf is installed uncharged, because the mint paid: in
the resident-hit path and in both install tails, which all ask `vma_leaf_charge_in`.
Every other holder's leaves are charged exactly as above.
Each path runs `payer_adopt_if_due` before it decides a leaf, and the
fills run it right after the charge that may have made a hand-over, before
anything can bail. The cluster runs it twice: after the faulting slot, and
again after its read-ahead, because a read-ahead mint can make the hand-over
too -- the payer's space may die on another CPU between the faulting slot and
the read-ahead, and the first read-ahead charge then makes this space the payer
(audit round 35 F2; `demand_page.file_private_readahead_hand_over_adopts` lands
the lapse there through `g_cluster_readahead_probe_for_test`). A space that has just become the payer by minting into a
lapsed record (its payer died) gets back what it had paid for single leaves of the image in
that same hold of its lock, and the leaves stay.

The nodes moved with the pages (2026-11-14; operator vote 124). The pagemap
nodes a private image's slot's path lacks are charged through the same record,
all of them or none (`burrow_record_install`), in both fills: a payer with
room for the page but not its node is refused the fault, and the page's charge
is refunded. The single fill runs `payer_adopt_if_due` once, after the install
and before any exit, because either charge can make the hand-over: the page's,
or the node's when the payer's space died after the page's
(`demand_page.file_private_node_hand_over_adopts` lapses it there through
`g_file_mint_probe_for_test`; an adoption between the two charges would be
redundant, audit round 38 F3). A fill that loses its slot to a racer between
its page charge and its install serves the fault with the winner's page and
refunds its own mint, in the single fill and at a cluster slot alike
(`demand_page.file_private_single_fill_loser_refunds` and
`demand_page.file_private_cluster_loser_refunds`: the probe, which fires after
the page charge in both fills, installs the slot first; audit round 38 F2). In
the cluster only the
faulting slot can lack a node: the window lies inside one aligned
`REVENANT_READAHEAD_PAGES` cluster, which divides a leaf's 512 slots (a
`_Static_assert` pins it), and the faulting slot installs first; a refusal on a
read-ahead slot would end the read-ahead, never the fault. The record's free
refunds the nodes with the pages, and no path strips a private image's slots
(it is never cached, so the image-cache strip never reaches it).
`demand_page.file_private_single_fill_pays_its_node` is the all-or-none
witness (refused with room for one, served and paid with room for two); the
vote 118 witnesses below count the node too.
Witnesses: `demand_page.file_private_single_fill_charges`,
`demand_page.file_private_charges_its_payer`,
`demand_page.file_private_readahead_clamps_to_headroom` (an unaligned fault, so
the restart at the faulting slot shows, then a window over partly resident
slots), `demand_page.file_private_read_holds_no_charge` (the stub read charges
the payer one page while it sleeps, under a three-page window: it lands),
`demand_page.file_private_holder_pays_leaves`,
`demand_page.file_private_payer_death_hands_over`, and the control
`demand_page.file_cached_image_takes_no_payer`.

### Shared anonymous memory: the payer pays the mint, a sharer pays its leaf (2026-11-14; operator votes 117 + 119)

An eager block, a device's window, a DMA buffer, host memory and a waterhole share one arm, which asks
`burrow_pages_there` ([[sub-kernel-burrow]]) for the page and its attribute. Their leaves are there from the map on
(`burrow_fill`), so the peer probe answers whatever the prot admits, and what reaches the arm is a page that exec mapped
or a leaf that a protect or an unmap took out.

The `BURROW_TYPE_ANON_SHARED` arm is demand-zero like lazy-anonymous and runs
entirely under the held `as->lock` (no slow path), with three differences.
It is never COW: a fork maps the Burrow itself ([[sub-kernel-addrspace]]), no
shared VMA carries `VMA_FLAG_COW`, and a write lands in the page every sharer
sees. Its page is paid by the Burrow's payer record, not the faulter: the miss
runs `burrow_mint_charge(v, p->as, exempt, 1)` BEFORE allocating (a cap hit
allocates nothing), then `payer_adopt_if_due` (a hand-over this charge made is
adopted before anything can bail, the FILE fill's order), then the zeroed
page from the requesting account's pool, then `burrow_record_install`, which
charges the nodes the slot's path lacks through the record as well (operator
vote 121) -- the map outlives any one sharer, so its payer holds them -- and
then `payer_adopt_if_due` once more, before any exit: that node charge can
make the hand-over too, if the payer's space died on another CPU after the
mint's charge. And the install's loser branch is live: a sharer in ANOTHER
space can fault the same slot under its own `as->lock`, so rc 1 frees our
page and `burrow_mint_refund`s the mint to whoever pays now; a refused node
install frees and refunds the same way. A hit reads the slot under `v->lock`,
uses the page outside it -- a shared page lives until the Burrow does
([[inv-i7]]), and the faulter's mapping holds the Burrow -- and runs
`payer_adopt_if_due` first.

The leaf follows vote 118's rule with anon accounting: unless the space pays for
the Burrow, step 5 charges one page (`vma_leaf_charge_in`) before the install and
takes it back on any nonzero rc (`vma_leaves_refund_in`; a sibling thread's leaf
already there was paid by its install). The refund at an uninstall is `vma_uninstall_one_in`'s
([[sub-kernel-vma]]). A tests-only probe, `g_shared_mint_probe_for_test`,
fires between the charge and the install: `shared_anon.install_loser_refunds`
runs the rival space's whole fault there, so the loser path is driven, not
assumed; `shared_anon.refused_mint_refunds` parks the pool before the page and,
through the same probe, before the map's first node, then caps the payer one
page short of the node, so every refund after the charge is driven too;
`shared_anon.nodes_paid_by_record` reads the record and both counts across a
two-level map (the child pays only its leaf), and
`shared_anon.node_charge_hand_over_adopts` lapses the payer through the probe
so the node charge makes the hand-over ([[sub-kernel-burrow]] lists the set;
the law is [[spec-payer]]).

## The permission a fault is checked against can now change (B-1a, 2026-09-23)

Step 2 -- `vma->prot` against the access, before any Burrow is resolved -- did
not change, but the value it reads became mutable: `SYS_BURROW_PROTECT`
([[sub-kernel-burrow]], [[sub-kernel-vma]]) moves a mapping's `prot` among
{none, R, RW} under its mint-time ceiling. Three consequences land here, and
the dispatcher's own code changed for none of them.

**A range at none is a guard, and this dispatcher is what makes it one.** A
touch of a page whose mapping is `none` fails the permission check at step 2
and returns `FAULT_UNHANDLED_USER` -> `snare:segv` with no Burrow consulted --
the path a Burrow-less guard VMA already took. That is the whole of Linux's
`PROT_NONE` guard semantics, and `/protect-guard-child` witnesses it on every
boot: a page sealed at none, written through, dies; joey's expect-fault census
requires the death ([[sub-kernel-protect-witness]]).

**A protect uninstalls the range's PTEs, and the re-fault installs at the NEW
prot.** `burrow_protect_in` clears the leaf PTEs before it changes any `prot`
(the D-3b rule), on a lowering AND on a raise -- `mmu_install_user_pte` refuses
a mismatching install over a valid leaf, so a raise that left the old
read-only leaf in place would have this dispatcher's install fail on the next
write. So every arm above re-runs for a resident page after a protect and
installs at `vma->prot` as it now reads: refused at none, read-only at R,
writable at RW (`protect.pte_uninstalled_then_reinstalled_at_prot`). This is
`cow.tla`'s `Reinstall` action; `BUGGY_PROTECT_KEEPS_PTE` is the shape with the
uninstall skipped, and the `nouninstall` sabotage fails exactly the two
assertions that look through the page table.

**The COW break still keys on the flag and installs from `vma->prot`.** A cut
piece of a forked mapping keeps its COW bit and its ceiling, so a write into
one piece breaks that page alone and the parent's page is untouched
(`protect.cow_split_then_break`); the read arm's `vma->prot & ~WRITE` install
is unaffected. `Fault` in the model is guarded on `prot = "rw"`:
`BUGGY_FAULT_IGNORES_PROT` is a break arm that would fire on a mapping
protected below RW, and `BreakOnlyWhenWritable` is its witness.

The property that made all three possible is the one this dossier already
states: every install passes `vma->prot` through unchanged, and nothing
downstream re-derives a permission.

**The FILE slow path is the one arm whose admission and install span an
unlock, and it re-runs the admission after the sleep (the holotype audit's
F1, P1, fixed in the close).** Step 2 admits a FILE read at the prot of that
moment; the page-in then drops `as->lock` and sleeps on the 9P read; a sibling
thread's `SYS_BURROW_PROTECT` to none (sealed or not) lands in that window --
the precheck admits FILE, and a whole-mapping protect leaves the geometry the
re-lookup verifies exactly as it was. Installing at the CURRENT `vma->prot`
then encoded none as a user-READABLE RO leaf (`make_user_pte_l3` had no
"no access" encoding until B-2b, whose execute-only row gives none one too):
a guard that did not guard, with no fault ever running step 2 again for that
page. `file_fault_still_admitted` now re-checks the
recorded fault type against the prot as it reads after the sleep, in BOTH
install paths (each carries its own copy, as each carries the geometry check);
a refusal installs nothing and answers `FAULT_UNHANDLED_USER`, which is what
the retry would answer, and the page-in is KEPT in the slot -- the bytes are
the Burrow's, prot-independent, and the geometry check proved they belong
there. `protect.file_pagein_racing_protect_bails_{single,cluster}` interpose
the protect from inside the stub `dev->read` (the same stand-in the #190
geometry-shift pair uses) and assert no PTE, the slot resident, and a raise
back to R resolving with no second read.

## A touch whose page is paid for (2026-12-26, S29-518)

The arms are `demand_vma_locked(p, vma, fi, freq, stock)`; `demand_page_locked` looks the mapping up and calls it with no
stock. A commit ([[sub-kernel-burrow]]) calls it through `userland_put_in(p, vma, vaddr, stock)`, as a
write to that page. The three places that take a page for the space then take it from the stock: the page of a
demand-zero touch or the copy of a shared one (`touch_page_new`), a node of the map, a page
table. A page that a sibling made unnecessary goes back with `touch_page_back`, and must still be zero. A page
taken from a stock is charged nowhere, for it has its charges already.

## Error paths

Kernel faults extinct with the faulting address and a message naming the class.
User faults return a result the caller turns into a per-Proc termination with
the matching `snare:*` note. A read failure in the file arm is **fail-closed**:
`FAULT_USER_BUS`, never a silent zero-fill of executable text — filling text
with zeros on an I/O error would execute them. A failure while the faulting
thread's death is pending is `FAULT_USER_DYING` instead: no page is installed
either way.

**A node OOM, a refused node charge, a refused pool allocation or a refused
table charge refuses the fault** (B-1a'): `FAULT_UNHANDLED_USER` from the
ANON_LAZY miss (the data page freed and uncharged first), the ANON_SHARED
miss (the page freed and the mint refunded to the record's payer), the two FILE
install paths and the PTE install of every arm -- the same per-Proc OOM
policy as a refused page, never an extinction; a refused table install
leaves the slot resident and charged for the drain, a refused node install
nothing.

**An abort no page install can resolve is `FAULT_USER_BUS` too** (B-1a' round
4, F17): an alignment fault or a synchronous external abort on a mapped page
is refused on its class at the top of `userland_demand_page`, before any
lookup -- answered `FAULT_HANDLED`, the ERET would raise it again forever.

**A fault WHOLLY past the file's last page is `FAULT_USER_BUS`, not a zero-fill
(#194).** Demand-zeroing it would mint real memory the I-32 page axis never sees
— anonymous in effect, accounted as FILE, i.e. not at all (the R-5 uncharged
posture is justified by SHARED FILE BYTES, which a past-EOF page is not). The
refusal comes BEFORE any allocation, so nothing is minted and nothing needs
charging; the file's final PARTIAL page still zero-fills past EOF (the read-short
path), matching Linux. `file_limit` is creation-time (close-to-open); an UNKNOWN
limit — only the immutable baked ramfs — keeps the pre-#194 behaviour. Read-ahead
carries the same bound: the cluster never PRE-READS a neighbour past the limit,
because a past-EOF resident zero page would then be installed by the fast path
with no check — the uncharged mint sneaking back in through read-ahead.

## Performance

The read-ahead cluster is the one performance mechanism here, and it exists
because of an amplification measured downstream: a 4 KiB demand read lands in a
multi-megabyte encrypted extent that the filesystem decrypts and verifies
*whole*. Paging a toolchain that way is thousands of round trips against
thousands of whole-extent decrypts.

So the **fill** batches — one read for a 64-page cluster — while the **install**
stays per-fault: a cluster-mate's later touch hits the resident fast path and
installs its own PTE with no read. It is byte-identical to N sequential
single-page reads, and **best-effort by construction**: any allocation shortfall
or a degenerate one-page cluster degrades to the single-page path. Read-ahead
can never fail a fault.

Each cluster page is instruction-cache-synced *before* any PTE can back it,
because the page was filled through the data path and instruction fetch is not
coherent with it — a stale line from the recycled page's previous occupant
would be executed.

## Prosecution

On any change here: that the file arm's four-step protocol keeps its pin across
the sleep and its re-validation after it; that install-once stays install-once
on both the single and cluster paths, with the loser's page freed outside the
Burrow lock; that the lazy arm charges before allocating and uncharges on every
failure, the node charge included (a refused pagemap install must leave the
data page uncharged too, and the install itself must reach the buddy only
with `v->lock` dropped); that every page an arm mints comes from
`alloc_user_pages` with the faulting Proc's exemption and is freed through
`free_pages` on every losing path, so the pool never drifts; that read-ahead stays byte-identical to sequential reads and stays
degradable; that no arm invents a permission (they must all pass `vma->prot`);
and that the fail-closed posture on read errors is never relaxed into a
zero-fill.

## Seams

- The header's stale claim that this path is single-threaded and needs a future
  lock — the body documents the fix in detail directly below it (task #60).
- DISTRO D-3 REALIZED what was once a seam here: it maps file-backed Burrows at
  chosen offsets (userspace mmap, MAP_FIXED split, cross-AddrSpace Image share),
  which invalidates the cached slot the slow path carries across its sleep. The
  #190 verify-and-bail (Concurrency, above) closes it in both paths, so the seam
  is discharged, not open.

## Caveats

Instruction aborts report as reads, which is correct — a fetch *is* a read — and
falls out of the encoding rather than being special-cased.

**The WnR write/not-read bit was decoded from the wrong `ISS` position for the
whole life of the fault path, and nothing failed until the COW break needed it
(#137).** `is_write` is `ESR.ISS` bit 6; the decoder read bit 9, which is `EA` —
zero for every normal abort — so `is_write` was **always false**, tree-wide. It
survived because no arm branched on it for *correctness*: demand-zero and the
`FILE` arm install at `vma->prot` whichever way it reads, so first touch works
either way, and a store to genuinely read-only memory is a program bug nobody
ran. The COW break's write arm was the first real consumer, and with the wrong
bit that arm is simply unreachable — the store re-installs read-only, re-faults,
and loops, so the symptom is a **hang with no fault logged**, not anything shaped
like a memory bug. The seam that hid it is the reusable part: the decode's own
unit test **mirrored the constant** — it set bit 9 and asserted the decoder read
bit 9, so it agreed with the *code* instead of the *hardware* and could not have
failed however wrong both were, while every test on the consuming side assigns
`is_write` directly and never runs the decode. The fix pins the test's bit as an
independent literal with an ARM ARM citation, deliberately **not** `#include`d
from the kernel header — sharing the constant would restore the tautology.

The access-flag arm is defensive: this kernel sets the access flag eagerly, so
those faults should not occur. Classifying them anyway means the day one appears
it is named rather than landing in the catch-all.

The alignment arm (2026-10-27) names the fault a pre-MMU read takes: before the
MMU every access is to Device memory, where an unaligned access always takes an
Alignment fault, and since the boot CPU's vectors are installed before its first
C call ([[sub-kernel-boot-entry]]) such a fault reaches this handler instead of
wedging. It extincts `unhandled kernel alignment fault` with the address; the
catch-all printed the ESR instead. That body is tooling ABI: `tools/test-fault.sh`'s
`vbar_pre_reloc` and `vbar_pre_mmu` match it ([[abi-boot-banner]]). A
synchronous external abort from the kernel still reaches the catch-all, which
prints the ESR: no variant can provoke one on every host.

## Provenance

P3-C built the classifier; P3-Dc added demand paging; P6 #713 added the lock
coverage; REVENANT added the file-backed arm and later its read-ahead; the
overcommit model added the lazy-anonymous arm; I-42 added the code arm.

DISTRO D-3a generalized the file arm to userspace mmap — retiring the R-5 F2
one-fixed-VMA premise, which the #190 verify-and-bail replaces — D-3c added the
#194 past-EOF `FAULT_USER_BUS`, and Warp-6 V-2 added the HOSTMEM arm (the
`device_memory` bool widened to a MAIR index). [[chg-2026-09-06-fault-distro-hostmem]].

[[chg-2026-09-06-fork-doc-absorb]] folds the #137 WnR-decode caveat absorbed from
docs/reference/148: `is_write` was decoded from the wrong `ISS` bit for the life
of the path, unreachable-until-COW, hidden by a constant-mirroring unit test.

## Tests

`demand_page.*` drives the path with synthetic faults and manufactured Procs —
including the read-ahead cluster's per-slot byte map, its boundedness, its
one-batched-read property, an interior short read, and the fail-closed arm. The
production path is exercised by every EL0 first touch on every boot.

B-2b: `jit.sealed_region` drives a fetch (admitted, no sync), a load and a
store (refused at step 2) and a load of a page with no leaf (refused, nothing
mapped) against a sealed region.

B-1a: `protect.pte_uninstalled_then_reinstalled_at_prot`,
`protect.raise_and_write_keeps_contents` and `protect.cow_split_then_break`
(`kernel/test/test_protect.c`) drive `arch_fault_handle` on synthetic faults
after a protect; `/protect-guard-child` is the EL0 witness of the step-2
refusal.

B-1a' (2026-09-23): `capacity.pagemap_nodes_charged_and_reclaimed` drives this
arm's misses on a 1 GiB map and watches the nodes appear in `page_count` as
touched (root + leaf, then a second leaf) and go as decommitted; `test_exec.c`'s
`exec_writable_segment_is_sparse` / `exec_stack_is_sparse` read the charge as
data + exactly the nodes the two maps hold ([[sub-kernel-pagemap]]).

B-1a' round 3 (2026-09-23): `cow.break_copy_pins_the_original_until_replaced`
(the probe between the swap and the replace: the stale leaf as the control,
the share as the claim), `cow.read_queued_behind_break_is_handled` (a read
decoded before a peer's break, run after it, for the copy and the
take-in-place), and the read legs at the end of the two older break tests.

B-1a' round 4 (2026-09-23): `demand_page.alignment_abort_is_bus_not_handled`
(a synthetic alignment fault and a synthetic external abort on a mapped,
admitting page are `FAULT_USER_BUS`; the control is a translation fault on the
same VA, `FAULT_HANDLED`), `cow.break_copy_releases_the_share_on_a_failed_replace`
and `cow.break_copy_last_share_frees_after_the_replace` (the probe at step
5, the two exits the F12 witness could not see); `/bus-probe-child` is the
EL0 witness of the class gate.

## Referenced by

[[moc-kernel-memory]] · [[sub-kernel-vma]] · [[sub-kernel-mmu]] ·
[[sub-kernel-burrow]] · [[inv-i12]] · [[inv-i32]]

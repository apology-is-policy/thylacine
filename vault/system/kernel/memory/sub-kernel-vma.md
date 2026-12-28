---
id: sub-kernel-vma
type: sub
parent: moc-kernel-memory
title: "VMAs — the per-Proc address-space description, and where W^X is actually decided"
code: [kernel/vma.c, kernel/include/thylacine/vma.h, kernel/test/test_anon_merge.c]
audit: hard
guarded-by: [inv-i12, inv-i7, inv-i32, inv-i44]
validated-by: [spec-cow, spec-capacity, spec-payer, prose, gate-smp]
locks: [lock-vma]
hazards: []
abis: []
design: ["docs/ARCHITECTURE.md"]
created: 2026-08-03
updated: 2026-12-28
---
## Purpose

A VMA says "this range of user addresses is backed by that memory object, with
these permissions." The sorted list of them hanging off an address space *is* its
description — the thing a page fault is dispatched against, and the thing
`exec` builds when it lays out a binary.

It is a small file. It matters out of proportion to its size because
`vma_alloc` is where [[inv-i12]] is actually decided for userspace, and because
the list is the structure a fault handler walks while a sibling thread may be
tearing it down.

## Contract

`vma_alloc(start, end, prot, burrow, offset)` mints a descriptor and takes a
**mapping** reference on the Burrow. `vma_free` drops it. `vma_insert_in` links
into an address space's sorted list or rejects an overlap (-1) or the VMA cap (`-T_E_NOMEM`, B-1a'
round 4, F18); `vma_remove_in` unlinks, and extincts on a VMA its list does not
hold (`vma_linked_in`, exact for a VMA in that list or in none); `vma_insert_in`
and `vma_remove_in` keep the space's list `keyed` (mappings whose Burrow has a `futex_id`,
[[sub-kernel-torpor]]; `vma_keyed_at_in` searches it alone) and its `shared_maps` count of shared anonymous
mappings (votes 120 + 122; the only two places a mapping is linked or unlinked,
and a linked VMA's Burrow never changes, so the count is exact), and before the
count drops `vma_remove_in` folds the share family's taint into the space's
`guards_ever`, so a taint taken through another member outlives this space's
mapping, and then lowers the count with a release store; the image join reads
the count (acquire), the family and `guards_ever` without this lock (audit round
37 P2-1: others hold it for long walks), so it sees the mapping or the
fold, never neither (an `mprotect` split shrinks the original and inserts the
pieces, a merge removes a piece beside its counted survivor, so the count never
passes through zero while the bytes stay mapped; a `MAP_FIXED` replace of the
last shared piece is an unmap, then a map). The fold sees every stamp that
covers bytes this space read: a debugger writes a target only while holding it
stopped, a stop needs the debug owner, and the attach stamps the family first;
a full fence ahead of the fold orders this CPU's earlier user loads before its
family and taint reads (audit round 38 F4 -- the range's uninstall, a broadcast
TLBI and DSB, gives the same order, but the fence keeps the fold from relying
on its caller);
`vma_lookup` finds the VMA covering an address; `vma_find_gap` finds somewhere
to put a new one; `vma_drain_in` tears the whole list down when the address
space's last owner drops it.

DISTRO D-3 added three operations for file-backed phenotype mmap.
`vma_replace_range_in` is the **MAP_FIXED replace** primitive -- since B-1a' the
range detach followed by an insert (Mechanism, below). `vma_next_overlap_in(lo,
hi)` returns the lowest VMA overlapping a range — the point-probe `vma_lookup`
is blind to a VMA lying strictly inside one, which every range operation here
(the detach, the reprotect, the decommit) scans from. `vma_range_is_mapped_in(as,
lo, hi)` (B-1b) answers whether a range is covered end to end -- one scan from
`vma_next_overlap_in` then successors; a gap or an empty range is false -- for
the phenotype `madvise` row: a hint is 0 on a mapped range and ENOMEM on a
hole, and a release outside the burrow window is ENOMEM for a hole, ENOSYS for
memory the core declines to release. And `vma_free_deferred` is a `vma_free` that hands the caller the Burrow still
owing a physical free instead of freeing it inline — the discipline a
FILE-backed Burrow forces (Concurrency, below). It can also be a live one, an image the cache should let
go, with a handle reference of its own ([[sub-kernel-burrow]]). `vma_free_settled_deferred` is
the same with the eager charge record settled inside the mapping drop (AS-R9);
`vma_free_deferred` is its no-payer wrapper.

B-1a (2026-09-23) added the **permission ceiling** and the **multi-mapping
reprotect**. `vma_prot_max(v)` / `vma_set_prot_max(v, prot)` read and write the
ceiling held in `flags` bits 8..10 (`VMA_FLAG_MAX_SHIFT` / `VMA_FLAG_MAX_MASK`);
`vma_alloc` sets it to the mint prot. `vma_reprotect_precheck_in(as, vaddr,
length, prot)` decides EVERY refusal of a protect over `[vaddr, vaddr+length)`
without mutating anything, and `vma_reprotect_range_in(as, exempt, vaddr,
length, prot, seal)` runs the precheck again, cuts the first and last mapping
where the range crosses them, changes every interior mapping in place, and
merges equal neighbours (Mechanism, below). `vma_find_gap_aligned(p, length,
align, window_start, window_end, out)` is `vma_find_gap` with the candidate
rounded up to a power-of-two `align` (`vma_find_gap` is now the `align = 0`
wrapper). `VMA_FLAG_STATE_MASK` names the STATE bits (`SHARED_IN | COW | PRIVATE_RING | PAYER |
WHOLE`) so a state test reads only those (the range detach copies `flags` whole to its
tail piece and refuses only a CUT `SHARED_IN`). `vma_shared_in_pages` is what such a mapping
was counted for and its teardown gives back, at all three places: its length, or for a
waterhole the whole object ([[sub-kernel-waterhole]]).

B-1a' (2026-09-23) added the **range detach**. `vma_detach_range_in(as, exempt,
payer, vaddr, length, extra_vmas, &dead)` removes `[vaddr, vaddr+length)` from
the address space whatever it cuts -- the Linux `munmap` shape -- and is the one
primitive both detach syscalls and the MAP_FIXED replace are built from: a
mapping wholly inside the range goes, one the range cuts at an end is trimmed in
place, one the range lies strictly inside is cut into a head (the original
struct, shrunk) and a tail piece (the ONE allocation), holes are fine, and a
range that maps nothing answers 0. `payer` names the Proc whose eager charges
may be refunded (NULL settles none); `extra_vmas` reserves I-32 headroom for
mappings the caller will insert itself; `*dead` (mandatory, a `struct vma_dead`)
receives the Burrows whose last mapping went and the claims that ended, for
`vma_dead_finish` AFTER the unlock. It speaks errno (`-T_E_INVAL` /
`ACCES` / `NOMEM`); `vma_replace_range_in` gained the same `payer` and returns
its detach's errno; and `vma_drain_in` finishes everything it removed in one call.

`vma_args_ok` answers the rejections below without allocating, so a caller can
tell a refused shape from a slab shortfall, `vma_alloc`'s other NULL. `burrow_map_in`
does.

**Six rejections at `vma_alloc`**, and the order they are written in is not
the order they matter in:

| rejected | why |
|---|---|
| `WRITE \| EXEC` | [[inv-i12]] — **the single user-side W^X gate** |
| `EXEC` over a FILE Burrow outside the exec class (`!file_exec`) | [[inv-i36]] -- the fault arm syncs a FILE page by its Burrow's class, so an executable mapping of any other Burrow would fetch pages no fill synced; a protect never adds X, so this constructor is the one gate (audit round 32 F2) |
| `WRITE` without `READ` | AArch64 has no write-only AP encoding, so a W-only request would silently map *readable*. Rejecting keeps the VMA's prot and the PTE's meaning identical |
| `start >= end`, misalignment | a range that is not a range |
| null Burrow | a mapping with nothing behind it (except a guard — below) |
| past the Burrow's end (`burrow_offset > page_count << 12`, or a length past the span) | the mapping would name slots its pagemap does not have, and the range release walks the mapping's own slot bound (B-1a' audit F3: `burrow_map_in` never checked the length); written so neither term can overflow |

**One promotion** follows the rejections (B-2b, 2026-10-07): `EXEC` without
`READ` mints as `READ | EXEC` unless the Burrow is a code Burrow. The user PTE
encoder gives EXEC-alone a real meaning since B-2b -- an execute-only leaf, no
EL0 load or store ([[sub-kernel-mmu]]) -- and only a sealed JIT region
(`SYS_JIT_CREATE_SEALED`) asks for that. A Linux `PROT_EXEC` mapping through
Vivarium or an ELF segment flagged `PF_X` alone always mapped readable here,
as Linux maps them, and a caller of those never expects its own loads of the
page to fault; promoting at the one constructor keeps them so. The ceiling
(`prot_max`) is the promoted prot.

A **guard VMA** is the deliberate exception to the last: `prot == 0`, no
Burrow, existing only to occupy address space. Two things follow from prot 0
and both are wanted — `vma_insert_in`'s overlap rejection keeps anything else out
of the range, and the fault handler's permission check fails for read, write
*and* instruction alike, so it returns before it can dereference the null
Burrow. That is the unmapped page below the user stack: an overflow faults
rather than quietly landing in whatever is mapped beneath.

## Mechanism

A sorted doubly-linked list, ascending by start address. O(N) everything, which
is correct at this scale — a Proc has a handful of segments and a stack, and an
interval tree would be more machinery than the problem has.

The sortedness buys three things beyond insertion order. `vma_lookup` can stop
early: once a node starts above the target, no later node can contain it.
`vma_insert_in` finds its slot and detects overlap in the same single pass.
`vma_insert_after_in` is the same insert for a caller that already knows the
slot -- right after a cursor mapping in the list, or at the head for NULL: it
compares only the cursor and its successor, which is exact because every
mapping before the cursor ends before it starts and every one after the
successor starts after it, and refuses with -1 when the span does not fit
there. Both share one link half (`vma_link_in`: the I-32 VMA charge, the link,
the shared-map count, the merge bias), so the cap and the count cannot drift
between them. The fork builds its child through the cursor form, in the
parent's order, which makes a clone linear in the parent's mappings
([[sub-kernel-addrspace]] Performance); before it each child mapping was a walk
from the head, quadratic in the region count.
`vma_find_gap` is a single forward sweep carrying a candidate base that jumps
past each blocking VMA — first-fit, lowest gap, one pass.

Overlap is **half-open**: `ranges_overlap(a, b, c, d) = a < d && c < b`, so two
ranges that merely touch at a boundary — `[a, b)` and `[b, c)` — are *adjacent*,
not overlapping, and both insert. This is the right rule for a page-aligned
address space where one mapping ends exactly where the next begins, and it is
what `vma.insert_overlap_rejected` pins against a partial-overlap regression.

`vma_find_gap` is written to never form the sum `cand + length`. Every
comparison is a subtraction guarded by an ordering test, so the arithmetic
cannot overflow for any window in the 47-bit user space. That is a deliberate
choice against a class of bug rather than a response to one.

**The range detach** (`vma_detach_range_in`, B-1a'; ARCH 6.5 "Range detach")
is three phases under one `as->lock` hold, and the order of the last two is the
accounting law of [[spec-capacity]].

What a range holds is the program's choice: 256 MiB of touched memory took 32 ms
under that hold on the Pi (2026-12-25), and a syscall body is not preempted. So there
are two forms over one body (`detach_in`). `vma_detach_range_in` releases everything in
the hold, for a caller that knows its range to be short: weft, Loom, a hardware window.
`vma_unmap_in` is for a program's own range ([[sub-kernel-burrow]], `burrow_detach_range`).
It decides and re-shapes the same way but releases 256 pages at most
(`SCHED_LOOP_STRIDE`), a mapping that holds none counting for one.

A mapping past that *leaves*. It goes out of `as->vmas` as it is, onto
`struct vma_gone.leaving`, and keeps its pages, its charge and its hold on the Burrow; a
mapping that the range only cuts leaves in part, as a mapping of its own. No address names
it any more. `vma_leaving_piece_in` gives it back, 256 pages at each call, and a page that
is leaving counts as mapped for `NoOrphan` ([[spec-capacity]], `Unmap` and `ReleaseLeft`).
With no struct for a part, that part is released in the hold (`long_loops.no_struct`). Lent
memory leaves as any other since 2026-12-26: its lender's teardown looks for the mapping by its
address, and one that is in no list has no leaf left either; it counts in `shared_map_pages` to
its end. A device window never leaves, whose claim another call may ask for next (`may_leave`).
A waterhole leaves too, and a program can have one page mapped as often as it may have mappings
(`PROC_VMA_MAX`), if its page budget is as large (`long_loops.waterholes_leave`).

One hold for the whole range is what makes a refused call change nothing and a sibling find the
range mapped whole or not at all, so that hold is as long as the range has mappings, 65,536 at
most (`PROC_VMA_MAX`). What each costs in it is kept to one look. The walk that decides
(`detach_decide_in`) also finds whether a mapping counts its leaves, and the last that goes
whole. With none that counts them the leaves go in one walk of the tables and not in a walk
from the root for each mapping. And past the first 256 the mappings leave in one step, linked to
each other as they were (`vma_run_leaves_in`), if each may leave and the list is all that knows
it (`vma_in_list_alone`): shared anonymous memory is in `shared_maps` too and a waterhole in
`keyed`, and one of those in the range has each mapping taken out by itself
(`long_loops.a_run_leaves`). The walk asks all of it by the Burrow's type, for each further
cache line is a miss for each mapping: `leaves_cost` asks the stake only of a type whose leaves
can be counted, and `futex_id`, which says who is in `keyed`, is not read, so `vma_keyed_link`
stops the kernel at a type that has one and is not named in `vma_in_list_alone`.

*Phase 1 decides every refusal and mutates nothing.* The shape first
(`-T_E_INVAL`: a zero length, an unaligned base or length, a wrap, an end above
`USER_VA_TOP`); then ONE scan from `vma_next_overlap_in` and successors (the
list is sorted; the B-1a audit's F2 shape) over every mapping the range
touches: a Burrow with a bad magic or a `BURROW_TYPE_CODE` alias anywhere in the
range refuses the whole call (`-T_E_ACCES` -- the I-42 pair is one charge and
two aliases, this path has no concept of the pair, and the JIT syscalls own
that lifetime), and so does a `SHARED_IN` mapping the range would CUT (its
exact span is what the sharer's teardown matches; a whole one is fine). What
the call adds is one mapping for a range strictly inside ONE mapping (its tail)
and the caller's `extra_vmas`; when that is not zero, the I-32 headroom is
`vma_count - whole_n + adding > PROC_VMA_MAX` -> `-T_E_NOMEM`, computed against
the count AFTER the removals the range will make (exempt address spaces skip
it). Only then does a range that meets no mapping answer 0: free space is where
nothing goes to make room for what the caller inserts next. The
tail piece is allocated here (`-T_E_NOMEM` on a slab shortfall), carrying its
parent's `prot`, its `flags` WHOLE -- the ceiling and the COW routing bit,
since the per-page share counts are per page and a cut is sound for a forked
mapping -- and the parent's `(burrow, offset)` relation, so every surviving VA
keeps its byte identity (`burrow_offset + (va - vaddr_start)` is invariant
across the cut, which is also what keeps the file-fault arm's post-sleep
geometry check, the #190 verify-and-bail, correct against a concurrent cut);
a guard's tail is a guard (`vma_alloc_guard`). A refusal therefore changes
nothing, not even a PTE.

*Phase 2 uninstalls the range's leaf PTEs* (`mmu_clear_user_range`, then one
`mmu_clear_end`: the range clear mapping by mapping, with one wait for the other CPUs for all the
leaves, beside one for each table it gives back, so a FILE mapping's leaves refund the
holder's charge -- the round-2 close, `addrspace_uncharge_file` -- and a
non-payer's shared anonymous leaves refund the sharer's -- by subtree,
reclaiming the tables it empties, but past `GONE_TABLES` only after the hold, in
`burrow_gone_end` (`vma_gone.tables`) -- [[sub-kernel-mmu]]) BEFORE any page is freed or any
mapping changes: hardware resolves a PTE without `as->lock`, so a stale PTE or TLB
entry would alias a recycled page.

*Phase 3 releases, then re-shapes*, mapping by mapping, the successor read
before a whole mapping is freed. THE RELEASE COMES FIRST: a plain `ANON_LAZY`
mapping's overlap has its resident slots freed (COW-aware), its emptied nodes
reclaimed and `page_count` uncharged for both through
`burrow_release_lazy_range_in` ([[sub-kernel-burrow]]) while the mapping still
names the slots -- because the only refund paths walk mappings and the
Burrow's own free is Proc-agnostic, so a slot that stopped being mapped while
still resident would be charged for the rest of the address space's life
(`capacity.tla`'s `NoOrphan`; the B-1a audit's F5, and the piece-detach bug
before it). An `ANON_SHARED` mapping's overlap is never released
(`lazy_release_admits` names `ANON_LAZY` alone): another space may still map
those slots, and the pages go with the Burrow, refunded through its payer
record ([[spec-payer]]'s `NoFreedLeaf`; [[sub-kernel-burrow]]). Then the shape. A WHOLE mapping goes through `vma_remove_in` +
`vma_free_settled_deferred`, its Burrow chained onto `*out_dead` if that drop
was the last, with a NULL `settle_as` (settle nothing: the form
`vma_free_deferred` spells) unless it is the eager case below; a `SHARED_IN`
whole mapping uncharges the shared-in budget for its span; an eager `ANON`
whole mapping, when the caller opted in with a `payer`, settles the charge
record of the space it leaves (`as`, the space refunded) INSIDE the drop --
`vma_free_settled_deferred` -> `burrow_release_mapping_settled_deferred`,
which claims iff the drop freed the pages or was this space's last mapping of a region that
survives elsewhere, in another space and under no handle, or shared out, and otherwise leaves the
record for the drop that does end it (#130/#131; AS-R9 moved the decision from three separate lock acquisitions in
this function into the drop's own critical section, because a sibling holder's
final drop between the non-final drop and the restore left this path writing
through freed storage -- see [[sub-kernel-burrow]]). The refund is applied to
`page_count` after the drop returns: outside the Burrow's leaf lock, still under
`as->lock` -- so an eager
region's block and its charge go with its LAST piece (the ring, below, [[sub-kernel-burrow]]), and a
trimmed eager
mapping refunds nothing (its pages are still allocated: an eager Burrow is one
buddy block and cannot be split physically, stated rather than discovered). A
head cut moves `vaddr_start` and `burrow_offset` by the same delta; a tail cut
moves `vaddr_end`; a middle cut shrinks the head in place and inserts the
pre-allocated tail into the space the shrink vacated -- infallible by
construction (no overlap; the headroom cleared), so a refusal there extincts
rather than leaving the tail's bytes unreachable.

**The MAP_FIXED replace** (`vma_replace_range_in`, D-3b as rebuilt at B-1a')
is the primitive musl's `map_library` needs -- it reserves a whole-span mapping
and overlays each PT_LOAD onto a sub-range -- and it is now the range detach
followed by an insert: the new mapping is allocated FIRST (a slab shortfall
changes nothing; it holds its mapping ref on the new Burrow across the
detach), the window is detached with `extra_vmas = 1`, and the insert into the
range just vacated cannot fail (no overlap; the headroom reserved) and
extincts if it does. (`vma_replace_gone_in` is the same over the `vma_unmap_in` form,
for a program's `MAP_FIXED`; weft's replace keeps this one.) So every shape the detach serves is served here -- free
space (Linux MAP_FIXED does not require the target mapped; refusing it
answered `ENOMEM`, which an allocator reads as OOM, #196), a window wholly
inside one mapping, a span across several, a cut at either end -- and the
replaced window's resident pages are released BEFORE the swap, which closes
the orphan-slot over-charge by construction (`capacity.tla`'s `Replace`; the
B-1a audit's F5). A refused detach frees the new mapping the deferred way and
returns the detach's errno. What the old surgery refused and this one serves:
a COW survivor (the piece carries the COW bit; `protect.cow_split_then_break`
is the argument), a partial overlap, a straddle. What it still refuses, now as
`-T_E_ACCES`: a CODE alias (the F8 parity guard) and a cut shared-in mapping.

**The permission ceiling** (B-1a; ARCH 6.5). Every VMA carries, in `flags`
bits 8..10, the `VMA_PROT_*` set its `prot` may never be raised past. The
ceiling is fixed at the mint and only ever lowered (`seal`); nothing raises it.
`vma_alloc` sets it to the MINT prot, which is the safe default rather than the
lazy one: the vDSO clock page is a kernel-owned eager anon Burrow mapped
read-only into every address space (`exec_map_vdso`), and a default of RW would
let any Proc raise that mapping and write the kernel's clock. The mints that
reserve now and commit later -- `SYS_BURROW_RESERVE`, the phenotype anon-mmap
arm, the fixed-anon arm -- raise the ceiling to RW explicitly under the same
lock hold, before anything can observe the mapping
([[sub-kernel-syscall-dispatch]]). A guard's ceiling is none. A split piece
carries its parent's; a fork's child carries the parent's
([[sub-kernel-addrspace]]).

**The multi-mapping reprotect** (`vma_reprotect_*`, B-1a). A protect moves
every page of a range to a `prot` in {none, R, RW}. **X is never a target**,
refused twice: at the syscall boundary before any lookup
(`burrow_prot_word_check`, [[sub-kernel-syscall-dispatch]]) and again in
`vma_reprotect_precheck_in`, so no in-kernel caller can reach an RX target by a
path the boundary did not see. The precheck is the whole refusal set, decided
BEFORE the first mutation: a malformed range or word (`-T_E_INVAL`); a hole, a
guard, or no room for the split pieces (`-T_E_NOMEM`); a shared-in mapping, a
CODE alias, a hardware mapping (MMIO / DMA / HOSTMEM -- `reprotect_admits`
admits only ANON, ANON_LAZY, ANON_SHARED and FILE), or a `prot` above the ceiling
(`-T_E_ACCES`). A refusal leaves every mapping exactly as it was, which is
STRONGER than Linux, where a failed `mprotect` may have changed part of the
range.

The range may span SEVERAL mappings, all-or-nothing. This is the one place the
build departed from the ratified letter ("within ONE mapping; refused at v1, no
producer"), and ARCH 6.5 is amended AS BUILT with the reasoning: the merge pass
makes an engine's grow / shrink ladder over a reservation exactly two mappings
-- the committed prefix and the `none` tail -- so a whole-region protect over a
partially committed reservation IS a two-mapping range, and Linux serves it.
Only the first and the last mapping can be cut, so at most two new pieces
exist, allocated BEFORE the list is touched (the D-3b shape) and each carrying
its parent's `flags` whole -- the ceiling AND the COW routing bit, since the
per-page share counts are per page and a cut is sound for a forked mapping. The
I-32 headroom for those pieces is checked before the mutation, so a cap hit
changes nothing. The ORIGINAL structs survive as the in-range pieces, shrunk in
place (`vaddr_start` and `burrow_offset` move by the same delta on a left cut;
only `vaddr_end` on a right cut), so an interior mapping is never reallocated
and no mapping ref ever drops -- the MAP_FIXED split's identity rule again: for
every VA a piece still covers, `burrow_offset + (va - vaddr_start)` is
unchanged. Then the APPLY loop sets `v->prot = prot` (and the ceiling too, on
`seal`) on every overlapping VMA, and `reprotect_merge_in` coalesces each pair
that involves an affected piece -- the left neighbour with the first piece, the
pieces among themselves, the last piece with the right neighbour -- wherever
`reprotect_mergeable` holds: same Burrow, adjacent, same `prot` and `flags`
(so the same ceiling and the same COW bit), contiguous `burrow_offset`, and
never a `SHARED_IN` mapping (its exact geometry is what the sharer's detach
matches), nor two with a claim each. The merge drops the absorbed VMA through
`vma_free_deferred` with a record of its own; its neighbour still maps the same
Burrow under the same claim, so that drop can never be the last of either, and
anything left in the record is an extinction rather than a leak.

**The PTE uninstall is the caller's half of the contract, and it runs FIRST.**
`burrow_protect_in` ([[sub-kernel-burrow]]) is precheck ->
`vma_uninstall_range_in` over the range -> `vma_reprotect_range_in`, one
locked step. The order is the D-3b rule and `addrspace_clone`'s
argument: hardware resolves a PTE without taking `as->lock`, so a writable PTE
must be gone before the prot that justified it is
(`cow.tla::BUGGY_PROTECT_KEEPS_PTE`). The uninstall runs on a raise too,
because `mmu_install_user_pte` refuses a mismatching install over a valid leaf
-- the next fault after a raise must find the slot empty so it can install at
the NEW prot ([[sub-kernel-fault]] step 2: refused at none, read-only at R,
writable at RW). A resident page costs one re-fault and nothing else: its slot
and its charge stay, as Linux keeps a PROT_NONE mapping's contents;
`SYS_BURROW_DECOMMIT` is how pages are returned.

### A space that pays for the pages pays no leaf (2026-11-13; operator vote 118; votes 117 + 119 on 2026-11-14)

A record-paid Burrow is a private image ([[sub-kernel-image]]) or shared anonymous memory
([[sub-kernel-burrow]]). One space pays for its pages, and `pays` in that space's stake
(`struct Stake`, below) says so. Its leaves are installed uncharged. In every other space a
fault pays one page for each leaf it installs (`vma_leaf_charge_in`, [[sub-kernel-fault]]),
the stake counts it, and the clear of the leaf gives it back (`vma_leaves_refund_in`, from
`vma_uninstall_one_in`): a FILE leaf through `addrspace_uncharge_file` and an ANON_SHARED leaf
through `addrspace_uncharge_pages`. More given back than was counted is an extinction. A
cached image has no record and no stake, and its leaves are charged and given back the same
way, uncounted. `pays` is set in two places, and never taken back while the space lives:

- `vma_payer_mark_fresh`, for a just-allocated mapping, which holds no leaf, when the payer
  is the space being mapped into. `burrow_map_in` and both forms of the MAP_FIXED replace call it
  after `vma_alloc`.
- `vma_payer_adopt_in`, under `as->lock`, when a space has become the payer by a hand-over.
  It gives back what the stake counts. The leaves stay where they are.

A fault makes that hand-over with interrupts masked, so it must not depend on what the
program has built, and it does not: it reads one number (`shared_anon.hand_over_in_one_step`).
It took two rounds of audit to get there. Until 2026-12-25 each mapping carried the fact as a
flag. The hand-over took the leaves out and looked for each mapping from the list's head: for a
sharer that has cut its view into 65,533 pieces the walks alone take 5.3 s in a host program
(round 29, F1). Then it counted the leaves where they were, in one walk of the list; but a view with
one page in each GiB still cost 512 steps for each, 100 ms for 64 TiB (round 30, F1).

The pieces of a cut mapping have one stake, so a cut and a merge change nothing in it.
`clone_one_vma` gives the child one of its own, so a fork's child is a holder and not the
payer.

### A mapping that keeps somebody's memory has a claim (MM-2, 2026-12-24)

Some memory is not paid for by the page count of the space that maps it: a shared-in object, a
waterhole, the Proc's own DMA buffer. Such a mapping has a claim on its Proc's account, a hold
([[sub-kernel-retention]]) kept in its descriptor, `StakeVma.hold`. `vma_retain_in` alone puts it
there, in the hold of `as->lock` that made the mapping, with a claim the caller took before the
lock. That order is also how `vma_alloc` knows to use the wide descriptor: the Burrow has been
claimed. A piece that a cut leaves behind the hole shares the hold (`vma_alloc_piece`, which makes
every cut's piece), and two mappings with different holds never merge. A fork refuses every kind that
has one. No kind that a protect admits has a claim today, so nothing reaches either rule through a
call; `vma.pieces_share_a_claim` maps eager anonymous memory twice, with a claim each, and asks both:
a cut that is refused its second piece gives the first one's share back, and the two stay two.

**What a removal leaves.** An account may not be touched under `as->lock`, and a Burrow's free may
sleep. So a removal adds both to a `struct vma_dead` of its caller's: the Burrows that lost their
last mapping, and the holds that did. `vma_dead_finish`, after the unlock, frees the Burrows and
then settles the claims, so the account pays until the pages have gone. The record is on the
caller's stack and no other removal sees it. An unmap of a long range has one in its
`struct vma_gone` for the mappings that go in the hold, and whoever releases a later piece
(`vma_leaving_piece_in`) brings its own. So a claim is always in one hand with the Burrow that died
with its mapping. Lent memory that leaves late keeps its claim until the
piece it goes in. A claim whose Burrow lived on is in the hand of whoever took that mapping, and may
be settled while another frees the Burrow: the mapping that let the Burrow go had a claim of the
same account's, which is settled after the free. A free inline (`vma_free`) is for a mapping that has no claim,
and stops the machine at one that ends there.

Every removal adds to the record and none begins it anew, so a caller may give one to several under
one hold. `vma.removals_share_a_list` has two of each kind do so (a range detach, a replace,
`burrow_unmap_dead_in`): nothing is freed in the hold, and one finish ends both objects and both
claims. The orphan sweep ([[sub-kernel-weft]]) is the only caller that gives one record to several: a
batch's refills and unmaps. The bindings' pins keep the objects past the hold there, but each mapping
has a claim of its own, and one that a later refill dropped from the record would be paid for ever.
`long_loops.kinds_that_leave` looks, while a long unmap lets others run, that no device window
is among the mappings that left the list, and that lent memory is.

## Data structures

A mapping whose Burrow has a `futex_id` has a larger descriptor, `struct KeyedVma`: a `struct
StakeVma` (below) first, then the two links of the space's `keyed` list, from a cache of its own. `vma_alloc`
chooses by the Burrow, whose `futex_id` is set before anything can map it and never changes. But a Burrow
can be claimed after it was mapped, so which descriptor a mapping has is asked of the slab
(`kmem_cache_of`, [[sub-kernel-mm-slub]]): by a free, and by `vma_hold_at`, which answers NULL for
the small one, that has no room for a claim. The links are in the
descriptor because such a mapping can be cut in two where nothing may fail.

`struct Vma` is 64 bytes, pinned by `_Static_assert`, with `magic` at offset 0
— the SLUB freelist-clobber defence every long-lived kernel struct in this tree
carries. The fields: the half-open range, `prot`, `flags`, the backing Burrow
and byte offset into it, and the two list pointers.

`flags` was the alignment pad until G-2 needed `VMA_FLAG_SHARED_IN` — the
marker that this VMA's Burrow is *another Proc's* memory (a network flow ring
or a compositor weave) mapped in cross-Proc. It exists to make one accounting
statement exact: the shared-mapping budget must equal the summed pages
of flagged VMAs, so the flag is read at both teardown paths to uncharge exactly
once per charge.

**Bits 8..10 of `flags` are the permission ceiling** (B-1a), read by
`vma_prot_max` and written by `vma_set_prot_max` -- placed in `flags` so the
struct stays at its pinned 64 bytes. Everything below bit 8 is the mapping's
STATE (`VMA_FLAG_STATE_MASK`), and the two are kept apart so that a "has no flags"
test reads the state bits only and does not meet the ceiling, which is zero only for a
guard and for a page sealed at no access.

**`struct Stake`: what a space has in one Burrow that it may have to pay for** (2026-12-25). A
mapping of an eager block (`BURROW_TYPE_ANON`) or of a Burrow with a payer record has a
descriptor of its own kind, `struct StakeVma`: a `struct Vma` first, then a pointer to the
stake and one to the mapping's claim (above; a claimed Burrow of another kind has this descriptor
too, with no stake). The kernel maps such a Burrow into a space once, and a detach or a protect may cut that mapping
(`vma_alloc_piece`): all its pieces have the one stake. (The exception, a space that claims its own share, is
`SHARED_IN` and is never cut; it has a stake apart, and two mappings with a stake each never merge.) So
three questions are answered in one look, however many pieces there are:

- `pieces` says, when a mapping goes whole, whether it is the space's last of a block
  (`vma_last_piece`), which gives back what the space paid for it;
- `twin`, the child's stake while `addrspace_clone` makes it (`vma_alloc_clone`), says whether
  a clone is at the first piece of a block (`vma_clone_first`), for which the child pays. The
  clone's last walk forgets it on every outcome (`vma_clone_done`);
- `leaves` and `pays` are the record's side, above.

All of it is under `as->lock`, and nothing is written on the Burrow, which other spaces map: until
2026-12-24 a detach and a clone left a number on it and took it off again, and a child that forked in a
loop could take a parent's refund away for good. For a day the pieces of a block stood in a ring, by
two more links in each descriptor; the stake answers the same questions with a count.

The second flag marks a mapping as participating in **copy-on-write**, and three
things about it are worth stating because each would be natural to get wrong.

**It is routing, not truth.** The per-*page* share count is what decides an
individual break; the flag only says "a write here must go through the break
path rather than straight to the page". So a mapping whose pages have all been
taken in place costs one extra fault per page and nothing else.

**It is never cleared, deliberately.** Clearing it would require a scan proving
no page in the range is still shared — strictly more work than the extra faults
it would save, and a scan that could race the very sharing it is checking for.

**The permissions deliberately disagree with the hardware.** `prot` keeps its
write bit and the *page table entry* is what goes read-only. That inversion is
load-bearing: the fault handler's permission check reads `prot`, so a mapping
that dropped write would turn every copy-on-write write into a fatal fault
instead of a break. The entry is the enforcement; the mapping's permission is
the statement of what the program is *allowed* to do, and during copy-on-write
those are different questions.

That divergence does not touch [[inv-i12]], and the reason is worth being
explicit about rather than assumed: a copy-on-write mapping is writable and not
executable, so the rejected combination never arises. W^X is decided on the pair
at allocation, and nothing here can turn a write-only mapping into a
write-and-execute one afterward. B-1a's reprotect keeps that true by
construction rather than by a second check: its targets are {none, R, RW}, so
no protect can add EXEC to anything (Invariants, below).

## Concurrency

**The list no longer hangs off the Proc.** Since the address-space extraction it
belongs to a `struct AddrSpace`, and the operations gained parallel forms that
take one directly — which is what lets `exec` populate a *detached* address space
it is still building, and what lets two Procs sharing one address space see one
list rather than two views of it. [[lock-vma]] moved with it.

**That lock serializes this list**, and every mutator holds it: the
attach and share paths, the detach and share-teardown paths, and — since G-3 —
`vma_drain_in` itself, which retired its lockless exemption when the weft reaper
gained a cross-Proc reclaim that holds a *target's* lock across a
multi-millisecond unmap loop. The reaper is why draining now takes a lock it is
otherwise uncontended on.

The move is more than a rename, and [[inv-i1]] is why it had to be one: two Procs
sharing an address space must contend on **the same** lock, not each on its own.
The old no-cycle argument was "a Proc never takes another Proc's list lock" —
disjointness. That argument is gone; what carries the property now is the
ordering, since two sharers take one lock rather than two.

The fault handler is a **reader** that holds the same lock, which is the whole
of the #713 fix: before it, an unlocked walker could follow a half-unlinked
list into a freed VMA and install a leaf PTE aliasing a page already recycled
into kernel memory.

**`vma_free`'s teardown clears the PTEs before it frees the pages, and that
order is the corruption boundary.** It calls `vma_uninstall_range_in` over the
VMA's range — clearing the leaf PTEs and broadcasting `tlbi vaae1is` — *before*
the backing pages return to the buddy. Freeing first would leave live PTEs and
cached TLB entries pointing at pages the allocator has since handed to someone
else: the stale-mapping class suspected behind the AEGIS-256/mallocng
corruption. The clear is idempotent on never-faulted-in pages, so it runs
unconditionally over the range.

**A FILE-backed Burrow's free may SLEEP, so it cannot happen under the lock
(D-3c F1/F5).** Freeing a 9P-backed FILE Burrow reaches `spoor_clunk`, which may
sleep — and every VMA mutator holds `as->lock`, a spinlock, so an inline free is
the lock-across-sleep extinction. `vma_free_deferred` splits the two halves: it
drops the mapping ref UNDER the lock -- its settled form,
`vma_free_settled_deferred`, takes the eager I-32 charge record inside that same
drop (`burrow_release_mapping_settled_deferred`; neither form frees) -- but hands
the caller the
Burrow that still owes a physical free, in the caller's `struct vma_dead`, to
finish with `vma_dead_finish` AFTER the unlock. `vma_drain_in` finishes its own
past `spin_unlock`; `vma_detach_range_in` and `vma_replace_range_in` add what a
range drops to a MANDATORY `dead` (a NULL would LEAK it — the slab slot, the
pagemap, the pinned Spoor — which F7 judged strictly worse than the
inline-free-under-lock it replaced, so both fail loud).
The same hazard surfaced at a fourth site: F1 deferred the three teardown paths,
F5 caught the split's replace-free. It is latent today only because `/bin` execs
come from the non-sleeping devramfs; it becomes live for a 9P-paged exec text
Burrow (D-4/D-5).

A space can hold 65,536 mappings, so the drain lets go of the lock every 256 of them,
frees what they left dead and offers the CPU (`sched_loop_offer`,
[[sub-kernel-sched]]). Nobody adds a mapping to a space without an owner, and the list
is whole at each of these points for the weft reaper and for a reader of
`/proc/<pid>/maps`, which pins the space: the two callers that can come in (`long_loops.drain_of_mappings`).

**The header does not say this, and the gap has widened.** `vma_insert_in`'s
docblock still reads "Phase 5+ multi-thread Procs need a per-Proc lock around the
list; documented as a trip-hazard when added" — while `vma_find_gap`'s docblock,
twenty-five lines below it in the same file, instructs the caller to hold the lock
across the find and the insert. The `.c` is correct throughout; the `.h`
contradicts itself and is what a caller reads.

It is now wrong twice over: the lock exists, **and** it is no longer per-Proc.
A reader following that docblock would add a lock to the wrong structure, and the
resulting code would look right and serialize nothing between two Procs sharing
one address space. Task #60, and the extraction made it more expensive to leave.

**A protect holds `as->lock` across the precheck, the uninstall and the cut,
and takes no other lock.** `vma_uninstall_range_in` allocates nothing and
cannot fail (it may FREE: the tables a clear empties go back to the buddy
under the hold, a leaf below `as->lock`); the two pieces are allocated before the list is touched; the merge
drops through `vma_free_deferred`, whose drop can never be a Burrow's last here.
So nothing under the hold can sleep and nothing after the uninstall can fail
except a piece allocation, which leaves every `prot` unchanged. A peer thread
storing through an already-installed writable PTE is the one actor the lock
cannot reach, and the uninstall-first order is what reaches it.

## Invariants enforced

[[inv-i12]] — the `WRITE|EXEC` rejection, the sole gate through which every
user mapping in the system passes. The MAP_FIXED split/replace does not add a
second gate: it mints its new piece through `vma_alloc`, so the pair check runs
there, and it never mutates an existing VMA's `prot` (a split remainder keeps the
prot it already passed). B-1a's reprotect is the SECOND path that writes a
VMA's `prot`, and it adds no second W^X gate for the same reason: EXEC is
outside its target set entirely, refused by `vma_reprotect_precheck_in` before
any other test (and by the syscall boundary before that). The ceiling adds a
third statement, stronger than the gate: an RX mapping -- image text -- can
only descend to R or none and never returns, because nothing raises a
ceiling and a raise back to X is refused regardless. So "no page W and X" still
has exactly one place where W and X are decided together (`vma_alloc`), and the
one way bytes a Proc wrote become executable is still `CAP_JIT`'s dual map.

[[inv-i7]] — `vma_alloc` acquires a mapping reference, `vma_free` releases it.
The VMA's existence in a list *is* the mapping the Burrow's second refcount
counts. A guard VMA takes none, and `vma_free` is null-Burrow-safe, so the pair
stays balanced across both shapes.

**The release now reports whether it was the drop that freed the pages.** That
exists because "the mapping went away" and "the pages went away" are different
events the moment a region has a second owner — a ring, a registered buffer, a
cross-Proc share — and which drop is last cannot be predicted from the mapping's
type nor from a count sampled beforehand. Only the drop itself knows, so it
answers. The accounting sites pair their refund to that answer rather than to the
unmap.

[[inv-i32]] — the live-VMA count is charged at insert and uncharged at remove.
The charge sits deliberately **after** the overlap walk (a rejected overlap
must not consume budget) and **before** the list mutation (a cap hit must
install nothing), so neither failure path needs a rollback. It bounds the DoS a
free lazy reservation would otherwise open: the reservation itself costs no
pages, so without a VMA cap a Proc could exhaust the descriptor slab. The
reprotect keeps the same shape: `cnt > PROC_VMA_MAX - adding` is checked
before the mutation for the (at most two) pieces a cut adds, the inserts then
charge as usual, and the merge uncharges through `vma_remove_in`. The merge is
also what keeps the count meaningful under an engine's ladder: `PROC_VMA_MAX`
is 65536, and a 4 GiB Wasm reservation grown in 64 KiB pages would reach it
without the coalesce (`protect.grow_ladder_stays_two_vmas`). The range detach
keeps the shape too: the count it checks is the one AFTER the removals the
range will make, plus the tail piece and the caller's `extra_vmas`, so a head
or tail trim needs no headroom at the cap and a middle cut needs exactly one
slot (`detach.range_refusals_change_nothing`). And it adds the accounting
half: the release before the reshape (Mechanism, phase 3) is what keeps
`page_count` refundable -- [[spec-capacity]]'s `NoOrphan`, pinned at runtime by
`detach.range_across_burrows_and_holes` and
`capacity.replace_window_releases_orphans`.

[[inv-i44]] — a cut on a COW mapping copies the COW bit and the ceiling to
the pieces, and the per-page share counts are per page, so the pieces break
independently and soundly (`protect.cow_split_then_break`). The fork's side of
that -- one clone per source Burrow rather than one per piece -- is
[[sub-kernel-addrspace]]'s, and the reason it had to change is this file's
split. The range detach's tail piece carries `flags` whole for the same reason,
so a detach inside a forked mapping leaves two pieces that break independently;
the MAP_FIXED replace no longer refuses a COW survivor.

## Error paths

Every rejection is a `NULL` or `-1` return with nothing allocated and nothing
linked — there is no partial state to unwind. The extinctions are reserved for
conditions that mean memory is already corrupt: a bad magic, freeing a VMA
still in a list, inserting one already linked (the sole mapping included, which
only the list head shows), removing one the list does not hold, or finding a
corrupted entry mid-walk. Those are not error handling; they are the structure declaring it can
no longer be trusted.

The reprotect family is the first in this file to speak errno rather than
`-1`: `-T_E_INVAL` / `-T_E_NOMEM` / `-T_E_ACCES`, the table in `vma.h`.
Its callers are the two errno-returning syscalls and the phenotype `mprotect`
row, which hands the values to a Linux guest as Linux's own.

## Performance

A lookup, an insert and a first-fit walk the sorted list, so each costs what the space has
mappings; the index under Seams is the cure.

An unmap's one hold, for 32,768 mappings of one page each, two in every GiB, on the Pi (KVM, one
boot, 2026-12-26, 066a0d360; `measure5` in microseconds):

| Whose memory | The hold | Deciding | Leaves and tables | Longest piece before it |
|---|---|---|---|---|
| the program's own, a page at a time | 4,684 | 3,163 | 97 | 1,735 |
| the same, never touched | 3,201 | 2,168 | 2 | 882 |
| the program's own, whole blocks | 3,950 | 2,576 | 77 | 1,777 |
| half of it lent by another program | 3,696 | 2,319 | 104 | 1,778 |
| half of it a waterhole's | 18,638 | 1,772 | 12,639 | 980 |

With three walks instead of one the first row was 12,607. The last row is the longest hold known:
16,384 mappings of one waterhole, each in a page table of its own, and each table keeps a leaf
until the hold ([[sub-kernel-waterhole]]). In five more boots that day it was 19.2 to 21.3 ms, and
the same 16,384 side by side, with nothing between them, 4.9 to 5.5. Before the long calls gave way
(dfe6c7492) the two were 30.1 and 18.5.

The longest hold is a mapping of two pages of a waterhole that lies across the border of two
tables, since each table keeps a leaf, with a mapping of the program's own behind each to hold them apart. On the
Pi (KVM, one boot, 2026-12-28, S29-704): 11.6 ms for 8,192 such pairs, 22.8 for 16,384, which were all that 128 MiB of
others' memory let a program have. Since that constant went (MM-4) the space's page budget and `PROC_VMA_MAX` bound
their number, so there can be 32,768 pairs: about 45 ms by the same line, not measured. A program
takes minutes to make that many, because each mapping looks for its place from the start (50 s for the 16,384).
A cure would take whole tables out of the level above in the hold, and their leaves after it. A table
that no other memory uses must keep its leaf too: a sibling may map and unmap beside it between
two pieces, and that unmap gives an empty table back.

## Prosecution

The things to re-examine when this file changes: that `vma_alloc` remains the
only way a user mapping is born (the moment a second path exists, [[inv-i12]]
has two gates and one of them will drift); that the charge/uncharge pairing
stays exact across every path including the flagged cross-Proc shape; that
`vma_find_gap` keeps its overflow-free arithmetic; that `vma_detach_range_in`
holds every survivor's `burrow_offset + (va - vaddr_start)` invariant across a
cut and decides every refusal in phase 1 (a refusal after the uninstall costs a
re-fault; one after a release costs an orphan); that any path freeing a Burrow under
`as->lock` routes through the deferred free (a FILE Burrow's `spoor_clunk`
sleeps) and never drops the `gone` it is handed; and that every new mutator
takes `as->lock` — the header will not tell you to.

Since B-1a, five more: that `vma_reprotect_precheck_in` refuses exactly the
set `vma_reprotect_range_in` cannot handle (the second runs the first, so a
precheck that admits what the cut cannot take is the hazard); that EXEC stays
outside the target set at BOTH refusal sites; that the cut copies `flags`
WHOLE -- a piece that dropped the COW bit would route a write on a shared page
straight to the page (an [[inv-i44]] alias), and one that dropped the ceiling
would default a reserve minted at none to un-raisable; that `reprotect_mergeable`
compares `flags` whole (merging a sealed piece with an unsealed neighbour would
give the merged mapping one ceiling for both); and that the uninstall in
`burrow_protect_in` stays ahead of the first `prot` write, on a raise as much
as on a lowering.

Since B-1a', four more: that the RELEASE precedes the reshape in phase 3 for
every plain lazy overlap -- a trim or removal that ran first would orphan the
overlap's resident slots, charged for the address space's life
([[spec-capacity]], `BUGGY_DETACH_NO_REFUND`); that an eager whole mapping's
charge is settled BY the drop (AS-R9), leaving the record in place when the
region survives on this Proc's own claim, another piece of it first of all, and that a TRIMMED
eager mapping refunds nothing; that every cut copies `VMA_FLAG_WHOLE`, which says that the space
paid for the block its mapping names although no record does; that the
headroom formula counts the removals the range makes before the piece it adds
(and the caller's `extra_vmas`), so `vma_replace_range_in`'s insert stays
infallible; and that no caller loops the exact-match removers (`vma_remove_in` /
`burrow_unmap`) over a range -- they remain whole-mapping removers for the
paths that own a whole mapping, and the range core is the only cutter.

A separate rule governs the geometry-driven *removers* rather than this file's
own arithmetic: **`vma_detach_range_in` removes by geometry alone (as
`vma_remove_in` / `burrow_unmap` match by it), so any syscall that hands it a
user-supplied `(vaddr, length)` must decide that the caller is entitled to
unmap what lies THERE before the range runs.**
`SYS_BURROW_DETACH` decides it by **identity** (ARCH 6.5, operator-ratified
2026-09-16), in `kernel/syscall.c`'s three halves:
- `detach_shape_check`: a non-zero length, a page-aligned base, and a span
  inside `USER_VA_TOP`.
- `detach_in_window`: the burrow-attach window `[EXEC_USER_BURROW_BASE,
  EXEC_USER_BURROW_TOP)`, the P6-pouch-mem-a F1 bound, with the length bounded
  by `BURROW_RESERVE_MAX` = the window itself since B-1a' (a `_Static_assert`
  in `kernel/syscall.c` pins the two equal; the old `BURROW_ATTACH_MAX` bound
  stranded every lazy region over 256 MiB). It is still the whole rule for the
  phenotype `munmap` range, which declines (`-T_E_NOSYS`) below it;
  `detach_args_check` went with the exact-match form.
- `detach_is_hw_map_locked`: outside the window, ONLY a VMA backed by a DMA or
  MMIO Burrow, read under the same `as->lock` hold that removes it, with exact
  geometry.

Without a rule, a caller could pass the coordinates of its own ELF-segment,
stack or stack-guard VMA and have it dismantled; the stack-guard case silently
retires a security-relevant page. None of those is ever DMA- or MMIO-backed:
- ELF segments are FILE or ANON;
- the stack is ANON;
- the guard is a Burrow-less VMA (`vma_alloc_guard`);
- the vDSO is a kernel ANON Burrow;
- a CODE alias is refused on its own.

The two hardware types reach an address space only through `SYS_DMA_MAP` /
`SYS_MMIO_MAP` / `SYS_PCI_MAP_BAR`, or through the weft share, which places
inside the window. `addrspace_clone` refuses to fork them.

**Why the window alone was wrong.** It protected by LOCATION, a proxy that also
covered every hardware map a driver placed below 4 GiB, so `SYS_DMA_MAP` accepted
placements `SYS_BURROW_DETACH` could never remove. tapestryd mapped every weave,
GPU buffer and ring at `0x0240_0000`+ from G-3a on, and every release returned -1
into a discarded result. A kernel probe measured it: objects created minus objects
live held at exactly 46 across a whole session while 415 accumulated, until a weave
create failed mid-drag ([[sub-tapestryd]]). The identity form is Plan 9's:
`syssegdetach` refuses the initial stack by `s == up->seg[SSEG]` and detaches any
other segment, device segments at caller-chosen addresses included.

**The lazy-piece refund (B-1a) became the range core's release (B-1a').** Once
a lazy Burrow has several VMAs -- a D-3b window, or the pieces a protect leaves
-- the detach path's refund could no longer be the WHOLE Burrow's resident
count per piece: that under-counted I-32 once per piece, and B-1a's
`detach_one_locked` refunded the piece's own range through `burrow_decommit` on
the exact match. B-1a' deleted `detach_one_locked` and `detach_args_check` with
the exact-match form: the refund is phase 3's release, per mapping and per
overlap, once, for every caller ([[sub-kernel-syscall-dispatch]] is now a
shape check, a window-or-identity test and one call) -- and it reaches the
orphaned slots the piece refund could not (the B-1a audit's F5, closed by the
replace being a detach). The pieces a protect leaves detach one by one or in
one range: `/protect-probe`'s last leg still does the former, `/capacity-probe`
the latter ([[sub-kernel-protect-witness]]).

## Seams

- The header's stale lock commentary (task #60) is documentation, but it is the
  documentation a future multi-thread change would be read against.
- An index over the list: a balanced tree keyed by `vaddr_start` with a
  max-gap annotation, so a fault's lookup and a reservation's first-fit are
  both O(log n) (OPEN-BUGS 19:56Z, scheduled after B-3). libxml2's 65536
  one-page heap groups showed the list's cost before the merge removed most
  of them; a mapping-heavy workload (guard pages, a JIT's protect ladder,
  many files) still walks it.
- A sealed piece can never merge back into an unsealed neighbour (the merge
  compares `flags` whole), so a protect-then-seal ladder leaves permanent
  pieces; the range detach removes them in one call but does not merge them.
- The holotype audit of the range detach is owed ([[arc-boosty]]); the two
  defects the chunk's own tests found are on [[sub-kernel-pagemap]] and
  [[sub-kernel-addrspace]], as is the one this documentation pass found (the
  fork clone's nodes are not charged to the child).

## Caveats

`vma_lookup` takes an unaligned address deliberately — it is answering "which
VMA contains this faulting address", and a fault address is not page-aligned.
Callers wanting the page do the masking themselves.

## Provenance

P3-Da built the list; P6 #713 added the lock coverage that made it
multi-thread-safe; G-2 added the cross-Proc share flag; G-3 made `vma_drain`
take the lock. The I-32 charge arrived with the overcommit model.

B-2b (2026-10-07): the EXEC-only promotion off code Burrows.

Re-read 2026-08-16: the LINEAGE arc moved the list onto the address space and
added the copy-on-write flag; the attribution work made the release report
whether it freed. [[chg-2026-08-16-vma-cow-flag]].

DISTRO D-3 added the file-backed-mmap surface: D-3b the MAP_FIXED split/replace
(`vma_replace_range_in`), D-3c the FILE-backed VMA arm and the
sleeping-free-under-lock deferral (`vma_free_deferred`, F1/F5 — four sites) plus
`vma_next_overlap_in` (#199). [[chg-2026-09-06-vma-mapfixed-file-arm]].

[[chg-2026-09-06-sys-burrow-doc-absorb]] folds the P6-pouch-mem-a F1 finding
absorbed from docs/reference/79: `SYS_BURROW_DETACH` must bound its user-supplied
vaddr to the burrow-attach window before `burrow_unmap`, because the remover
matches by geometry alone — else EL0 dismantles its own ELF/stack/stack-guard VMA
(the guard case silently retiring a security page).

2026-09-16: the detach admission became identity-scoped (ARCH 6.5; scripture
`0fbeaf3c`). The window bound stays; a DMA- or MMIO-backed VMA is admitted outside
it. Tests `sys_burrow.detach_dma_map_by_identity` and
`sys_burrow.detach_mmio_map_by_identity` (a >256 MiB BAR-shaped map; the claim is
released) fail on the window-only rule. `sys_burrow.detach_window_confined` now
also installs a guard VMA, and is the control that an identity arm admitting ANON
fails. All three were sabotage-measured.

## Tests

`kernel/test/test_vma.c` — twelve unit tests exercising this file directly: the four `vma_find_gap` tests (`vma.find_gap_smoke`, `_no_fit`, `_constraints`, `_straddle`), and
`vma.alloc_free_smoke` (alloc/free; the `vma_total_allocated`/`_freed` counters
advance), `vma.alloc_constraints` (the rejections — zero-length, reversed,
unaligned, `WRITE|EXEC`, null Burrow — each return NULL),
`vma.insert_lookup_smoke` (three non-overlapping VMAs; lookup hits every covered
address and misses the gaps), `vma.insert_overlap_rejected` (exact and partial
overlaps return -1; an adjacent range touching at a boundary is accepted — the
half-open semantic), `vma.insert_sorted_invariant` (insert in mixed order, walk
ascending), `vma.drain_releases_all` (insert four, drain, assert
`burrow_mapping_count` returns to baseline — the `vma_alloc` <-> `burrow_map`
symmetry), `vma.linked_in_tracks_the_list` (the predicate the remove guard
asks, over a never-inserted, sole, head, interior and tail VMA, each removed
shape, and a forged predecessor and successor), and
`vma.insert_after_checks_neighbours` (the cursor insert: the cursor check
refuses an overlap and a span that belongs before the cursor, the successor check
an overlap and a span that belongs PAST the successor while overlapping nothing --
the leg a mere overlap test would pass (audit round 39 F2) -- each refused span
then fits at its own cursor, a span touching its neighbour's end fits, the list
ends sorted with every back link right, and no insert walks --
`g_vma_insert_steps_for_test`, which counts every node `vma_insert_in`'s walk
visits on the thread named in `g_vma_insert_steps_owner_for_test`, so no other
Proc's insert moves a witness's count). `vma.range_is_mapped` (`test_capacity.c`, B-1b): a four-page
reservation answers whole / part true and past / below / empty false; with the
middle two pages detached, across the hole false and each remnant true; and
the decommit core over the same shape -- across the hole `T_E_NOMEM`, a
remnant 0, unaligned `T_E_INVAL`, the stack (below the window) `T_E_NOSYS`,
the native form -1. `jit.xonly_promoted_off_code` (`test_jit.c`, B-2b) maps an
anon page EXEC-only and reads back `READ | EXEC`; `jit.sealed_region` is the
other arm, a code Burrow that keeps EXEC alone. Beyond the suite, `vma_alloc`'s rejections and the list walk are
exercised indirectly by every demand-page and attach/detach test through the
fault path.

`kernel/test/test_protect.c` (B-1a; [[sub-kernel-protect-witness]]) drives the
reprotect through the `_for_proc` inners on fresh Procs: `protect.reserve_mints_exactly`,
`reserve_refusals`, `raise_and_write_keeps_contents`, `x_refused_before_lookup`
(EACCES over an unmapped range where R answers ENOMEM), `ceiling_bounds_raise`
(an eager mapping minted R cannot be raised; RX descends and never returns),
`seal_lowers_ceiling`, `split_three_way_then_merge` (three pieces of one
Burrow with every surviving byte's identity unchanged, merged back into ONE;
pages and Vma structs return to their counts), `grow_ladder_stays_two_vmas`,
`refusals_change_nothing` (a guard, a shared-in mapping, a CODE alias, an
unaligned address, unknown flags, a zero length -- each its errno, the mapping
byte-identical after), `multi_vma_and_hole` (two Burrows both change and do not
merge; a leading, interior or trailing hole changes nothing),
`pte_uninstalled_then_reinstalled_at_prot`, and `cow_split_then_break`. Four
sabotages were measured against them (the uninstall skipped, both X refusals
dropped, the ceiling compare skipped, a clone per VMA), each failing exactly its
own assertions and nothing else.

The holotype audit's regressions (the close commit): `protect.range_walk_is_linear`
(1024 adjacent mappings; the protect's and the phenotype munmap's scans stay
under 64 x k by the `vma_scan_steps` counter, where a re-scan per mapping cost
k(k+1)/2 per pass), `protect.uninstall_range_skips_absent_subtrees`, and
`protect.noop_protect_needs_no_headroom` (at `vma_count = PROC_VMA_MAX - 1` a
same-prot protect answers 0 and uninstalls nothing; the same sub-range at a
new prot is the ENOMEM control). A combined RED (every fix reverted, the
diagnostics and tests kept) fails exactly the six new tests.

B-1a' (`kernel/test/test_capacity.c`, listed on [[sub-kernel-pagemap]]): the
six `detach.*` tests drive `sys_burrow_detach_for_proc` and
`sys_munmap_range_for_proc` through the core -- head / tail / middle cuts, a
range across two Burrows and two holes, the refusals changing nothing, the
eager last-piece rule, a 512 MiB detach, the 4 GiB round trip. Re-expressed in
`test_sys_burrow.c`: `sys_burrow.detach_rejects` (an empty range and a
repeated detach answer 0, a range longer than the mapping removes it),
`burrow.map_fixed_refusals` (a cut `SHARED_IN` is `-T_E_ACCES`, a COW survivor
is served, a window overrunning the mapping's end is served), `burrow.map_fixed_into_free_space`
(a straddle is served with the survivor's byte identity kept),
`burrow.munmap_range_partial_trims` (was `_partial_refused`: the straddled
mapping is trimmed and the interior one goes, in one pass) and
`burrow.map_fixed_refuses_code_alias` (`-T_E_ACCES`). In `test_protect.c`,
`sys_burrow.detach_piece_frees_only_its_pages`'s "wrong-length detach is
refused" became "a partial detach trims exactly the cut page", and
`sys_mmap.fixed_anon_w_alone_maps_rw` moved its address into the burrow
window. No RED has been recorded against the new tests yet.

## The holotype audit's corrections (2026-09-23)

**Four quadratic passes under a non-preemptible lock (F2, P2).**
`vma_next_overlap_in` restarts from the LIST HEAD on every call, and the
precheck, the first/last scan and the apply loop each iterated a range with it
-- Sigma(i + j) ~ k x i + k^2 / 2 node visits per pass over k mappings at
list position i, four passes per protect, all under `as->lock`, whose holder
is non-preemptible (`spinlock.h`). An unprivileged Proc can make k = 65535
adjacent single-page reserves and protect them in one call: ~8.6e9 dependent
pointer chases, seconds to tens of seconds with a CPU held and every sibling
that needs the lock spinning non-preemptibly too. The phenotype `munmap`'s
two loops had the same shape ([[sub-kernel-syscall-dispatch]]). Every range
walk is now ONE scan from the head and then `v = v->next` while
`v->vaddr_start < end` -- the list is sorted and the precheck has proven
contiguity -- with the magic check kept per node. `vma_scan_steps()` counts
the nodes `vma_next_overlap_in` visits, so the bound is pinned by a count,
never by the clock. The uninstall leg of the same finding is
[[sub-kernel-mmu]]'s.

**A no-op protect needed headroom (F6, P3).** A sub-range protect to the prot
it already had still cut two pieces (the cut is geometric) and demanded their
I-32 slots before the merge folded them back, so at `PROC_VMA_MAX - 1` a
no-op answered ENOMEM where Linux succeeds. `vma_reprotect_is_noop_in` (every
mapping already at `prot`; with `seal`, every ceiling too) is consulted by
`burrow_protect_in` before the uninstall and by `vma_reprotect_range_in`
before the cut; a no-op costs the range nothing, not even a re-fault. The
same test's control -- "the ENOMEM refusal changed nothing" -- was false on
its first run, because the I-32 headroom for the pieces was decided in
`vma_reprotect_range_in`, AFTER `burrow_protect_in`'s uninstall, so a cap hit
refused with the range's PTEs already gone (the documented re-fault cost).
`vma_reprotect_headroom_in` now decides it in `burrow_protect_in` after the
no-op short-circuit and before the uninstall; `vma_reprotect_range_in` keeps
its own check under the same lock hold. The only refusal that can follow the
uninstall is a slab shortfall for a piece.

**A fixed mapping into free space did not ask for its slot (S29-462, P0,
2026-12-24).** The answer for a range that meets no mapping came before the
headroom check, the only reader of `extra_vmas`. `vma_replace_range_in` took
the 0 as a slot reserved, its insert was refused at `PROC_VMA_MAX`, and the
insert that cannot fail is an extinction: any program could stop the machine
with single pages at two prots in turn and one MAP_FIXED. The check now comes
first, and is asked only of a call that adds something, so a removal is never
refused for a count that is already at or past the cap.
`detach.range_refusals_change_nothing` has both ways to meet it (a range all
free, and one that begins free and ends in a mapping's head) beside the last
free slot, a replacement at the cap and a removal of nothing.

## The round-2 close: the range clear per mapping (2026-09-23; B-1a' audit F8)

`vma_uninstall_range_in(as, lo, hi)` is the range clear of
`burrow_protect`, `burrow_unmap` and `burrow_decommit` -- and it exists so a leaf's refund lands on the right
counter. It walks the mappings overlapping `[lo, hi)` (`vma_next_overlap_in`
and successors) and clears each one's share of the range with `vma_clear_one_in`, which the
pieces that go ahead, `vma_uninstall_one_in` and, where a mapping in the range counts its leaves, the
detach's phase 2 use as well. The wait for
the other CPUs is one for the whole range (`mmu_clear_end`, [[sub-kernel-mmu]]); a FILE mapping's count is refunded to the space
(`addrspace_uncharge_file`: the Image cache's pages are charged to each holder
per leaf the fault installs, [[sub-kernel-fault]]), as is an ANON_SHARED
mapping's that is not the payer's (`addrspace_uncharge_pages`, since
2026-11-14); every other type's pages settle with their own release. Tables the range empties are reclaimed as
before; guards and holes cost nothing; the caller holds `as->lock`. The
refund can never exceed the charge because every FILE leaf install charges
first and refunds itself when the leaf was already there, and no other path
clears a FILE leaf (the fork's keep-tables clear covers COW mappings, which
are lazy-anonymous only). Witness: `demand_page.file_pages_charge_the_holder`.

## The linkage guard (2026-10-08)

A second `vma_remove_in` of the same VMA used to wipe the list. The first
remove leaves both links NULL, so the second takes the no-predecessor arm and
writes `as->vmas = v->next`, which is NULL, and `addrspace_uncharge_vma`,
clamp-safe, says nothing. No path reaches it today: the five call sites (the
detach walk, the reprotect merge and its rollback, the drain, `burrow_unmap`)
each remove once and then free. Corona found it while reading the B-2b hunks,
and B-2b's code-alias count, whose underflow extinction would have made a double
remove loud, left with [[chg-2026-10-08-image-holder-record]]. The remove now
asks `vma_linked_in` first and extincts on a VMA the list does not hold, the
posture of Linux's list hardening (`__list_del_entry_valid`), which checks that
both neighbours point back.

The links alone cannot tell the sole mapping from an unlinked VMA (both have
two NULL links), so the predicate also asks whether the VMA is the list head.
The insert's already-linked check had the same blind spot: inserting the sole
mapping a second time would have been refused as an overlap with itself, and
the caller would then have freed a VMA the head still pointed at. It now
extincts there too. Both extinctions run only in the double-call case, which
no suite test can survive: the suite pins the remove's predicate, and the
insert's head clause has no suite witness, only the one-off boots recorded at
the land.

The predicate is exact for a VMA in this space's list or in none. A VMA
interior to ANOTHER space's list reads linked, because only the head clause
consults the space. So a caller names the space it found the VMA in, never a
Proc's current one: the audit of this guard found the weft reaper doing the
latter across an exec swap ([[sub-kernel-weft]]).

## Adjacent anonymous mappings merge (2026-10-19, B-3e vote 2)

A Pouch heap topped out near 256 MiB: mallocng maps each small-object group
as its own one-page reservation, every reservation was one VMA, and the
address space's cap is `PROC_VMA_MAX` (65536); libxml2's `testHugePush` met it
at exactly 65536 on the device. The operator's vote (2026-10-18,
[[dec-2026-10-18-anon-mapping-merge]]; ARCH 6.5) is FreeBSD's
`vm_object_coalesce` over the Plan 9 object: a fresh lazy reservation that
abuts a qualifying mapping EXTENDS that mapping's Burrow instead of minting a
Burrow and a VMA. Placement does not change (the same first-fit gap); only
the representation does.

`vma_extend_anon_in(as, exempt, vaddr, length, prot, win_lo, win_hi)` runs
under `as->lock` after the caller placed the range
([[sub-kernel-syscall-dispatch]]'s `lazy_reserve_core`, the one core of
`SYS_BURROW_RESERVE`, the phenotype's anonymous `mmap` and
`SYS_BURROW_ATTACH_LAZY`). A neighbour qualifies (`extend_admits`) only if a
reservation could have made it: an `ANON_LAZY` Burrow, the same `prot`, a
flags word that is EXACTLY the RW ceiling -- no seal below it, no COW routing
(a fork's mappings never extend), not shared in -- and wholly inside the
window. The predecessor that ends at `vaddr` grows forward over the offsets
after its own; the successor that starts at the range's end grows backward
only into offset room it already has (`burrow_offset >= length`, left by a
trim of its head), because growing a Burrow at its front would re-index every
slot. Either way [[sub-kernel-burrow]]'s `burrow_lazy_extend` checks the slots
and grows the pagemap first, and `reprotect_merge_in` then folds a hole
refill: the piece on the other side, if it maps the same Burrow contiguously,
joins. A refusal changes nothing, and the caller mints as before. A
`MAP_FIXED` anonymous map (the loader's bss tails) is a replace at the
caller's address and is never served by an extension; a later reservation the
kernel places beside it may extend it, like any lazy mapping in the window.
Both arms pass `burrow_lazy_extend` the Burrow's mappings in this space
(`mappings_here`, one walk of the list under the same hold), which it holds
against the Burrow's `mapping_count`: a Burrow another space maps is never
extended (`anon_merge.another_space_is_never_extended`), nor one of which an unmap still
has something to give back (`long_loops.mapped_where_it_leaves`).

What makes "the addresses are free" imply "no mapping covers those offsets" is
the ONE BIAS rule: every mapping of an `ANON_LAZY` Burrow sits at one
`va0 = vaddr_start - burrow_offset`. `vma_insert_in` stamps it when the
Burrow's first mapping is linked and compares every later one
(`burrow_lazy_bind_va0`). A split, a trim and a clone keep it and there is no
mremap, so only a kernel caller that maps one lazy Burrow twice makes a
second bias; that marks the Burrow `lazy_multi_bias`, and such a Burrow is
never extended. The stamp is taken at the insert, not at `vma_alloc`: lease 4's
first suite extincted in `burrow.map_fixed_refusals`, where a fixed map
refused after its `vma_alloc` had stamped the bias of a mapping that never
existed, and a later map of the same Burrow then read as a second bias (the
first design extincted on one). Without the rule an extension could reuse an offset
another mapping still covers: one physical page at two addresses, freed by one
detach under the other's PTE ([[spec-capacity]]'s `NoAlias`, and its buggy cfg
`capacity_buggy_extend_alias`).

I-32: a merge charges no VMA, and a growth charges its nodes as a fault does.
`PROC_VMA_MAX` now bounds distinct runs, as Linux's `max_map_count` does. The
list is still O(n) per fault and per placement (OPEN-BUGS 19:56Z; the vote
says enqueue it, not drop it).

Tests (`kernel/test/test_anon_merge.c`): `pagemap.grow_keeps_every_page` and
ten `anon_merge.*`. Two adjacent reserves share one mapping; 600 one-page
reserves cross every pagemap shape (inline, inline to radix, one level to two)
with each page's contents surviving every growth; a hole refill joins the
pieces; a successor extends into its offset room; nothing merges across a
seal, a COW-routed neighbour, an eager Burrow, the window's edge, or a Burrow a
handle names; a refused growth falls back to a fresh mapping; a fork clones the
merged Burrow; an exact unmap releases a lazy mapping's slots. Three older
tests assumed that two neighbours with the same `prot` stay apart, and now
give them different ones, which keeps what each tested:
`protect.multi_vma_and_hole`, `protect.range_walk_is_linear`
([[sub-kernel-protect-witness]]) and `capacity.fork_clone_charges_pages_and_nodes`
([[sub-kernel-pagemap]]). `anon_merge.second_bias_is_never_extended` maps one
lazy Burrow at two addresses and finds no merge, against the same layout
mapped once, which merges; `anon_merge.another_space_is_never_extended` maps
one into two address spaces at one address and finds no merge, against the
same Burrow in one space, which merges.

## Referenced by

[[moc-kernel-memory]] · [[sub-kernel-fault]] · [[sub-kernel-mmu]] ·
[[sub-kernel-burrow]] · [[inv-i12]] · [[inv-i7]] · [[inv-i32]]

## Private ring sharing and fork exclusion

VMA_FLAG_PRIVATE_RING is kernel-only state, preserved by protect and splitting.
COW clone omits every tagged piece before its ordinary kind dispatch, including
read-only aliases. Ordinary registered I/O buffers must never receive this tag;
they keep existing clone semantics. No user mapping flag or permission ceiling
is added. Native split/clone tests and two intended source mutations distinguish
private omission from accidentally omitting ordinary lazy buffers.


---
id: sub-kernel-retention
type: sub
title: "Retention -- what keeps backing alive, and what pays for it today"
parent: moc-kernel-memory
code: [kernel/retain.c, kernel/include/thylacine/retain.h, kernel/test/test_retain.c, kernel/test/test_mm0_holders.c]
audit: hard
guarded-by: [inv-i7, inv-i32]
validated-by: [prose]
locks: []
hazards: []
abis: []
design: ["docs/SHARED-MEMORY-ACCOUNTING.md"]
created: 2026-11-03
updated: 2026-12-28
---
## Purpose

Memory has one owner on paper and several holders in fact. A client's mapping, a
handle, a Loom registered buffer and a Weft share can each keep a page alive after
whoever allocated it has gone. This note says what is true of that today, so the
memory accounts in `docs/SHARED-MEMORY-ACCOUNTING.md` have a measured starting point
and every behaviour they change is changed on purpose.

The accounts are [[sub-kernel-accounts]]. `kernel/retain.c` is the claim, section 16 of the design:
every holder in that section's table takes one, and one past a limit is refused. Memory that a fork
shares takes none, because a fork keeps its account. Today's limits, which the pins below describe,
stand beside the claims until the activation gates of section 10 have passed.

## Contract

The holder table and the allocation classes are section 12 of the design document,
read from the code. Its last column in each table is a proposal, not a decision.

`kernel/test/test_mm0_holders.c` pins four behaviours as they are, none of them
claimed to be right:

- `mm0.today_alias_charges_each_mapping`: two shared-in mappings of one object charge
  `shared_map_pages` twice and the capacity pool once.
- `mm0.today_partial_map_retains_the_whole`: a DMA map cut down to one page still
  holds the whole `KObj_DMA`, charging nothing, and each map's wrapper Burrow is its
  own reference to one allocation.
- `mm0.today_orphan_pin_charges_no_proc`: once the sharer detaches, a client's mapping
  keeps the backing in the pool and on nobody's `page_count`.
- `mm0.today_dma_bypasses_the_pool`: plain and weave backing are raw pages, with
  anonymous backing beside them as the control that moves the pool. A GPU buffer was the
  third until December 28: made without a voucher it now asks the pool, since it is a
  client's whoever makes it (S29-701).

A red in one of these means the behaviour moved. The commit that moves it changes the
test and says why.

The claim (`retain.h`), written December 24 and not yet booted:

- An account pays `CLASS_RETAIN` for an object once, however many handles or mappings it has,
  and an ancestor pays once for what several below it hold.
- `retain_take` runs before the reference can be reached. `retain_prepare` has set the records
  aside, and is the one step that can want for memory; a take can only want for room.
- Letting go is `retain_name`, then the reference, then `retain_settle`. The account pays until
  the last, so there is no instant in which the pages are held and nobody is charged.
- A claim that an account on the chain has no room for is refused, with nothing changed. An account
  that pays for the object already is not asked, whatever its limit has come to.
- A settle nobody took is counted in `account_unpaired`, which reddens the test it happens under.
- `retain_from` makes a claim from somebody else's name, for a caller that may not hold the object
  yet and so cannot ask it. The object and the claim that was named may both be gone. False, with
  nothing named, for want of memory.
- An object with a claim keeps its size. A take that finds another stops the machine.
- A hold (`retain_hold_new`) is one claim that several references share and the last settles. Where
  a reference ends under a lock, `retain_hold_drop` adds a hold that lost its last to a list of the
  caller's, and `retain_settle_owed` settles that list after the unlock, giving the CPU away as it
  goes: 32,768 shared-in mappings unmapped by one call are one list (`long_loops.claims`). A mapping keeps its hold in
  its descriptor, and what a removal owes travels with the Burrows it must free ([[sub-kernel-vma]]).

## Mechanism

A unit is the record of one object and has one membership for each account on the chain of
any holder. A take adds one to each membership from the holder's account to the root and
charges an account whose membership is new; a settle takes one from each and refunds an account
whose membership is empty. The parent's figure is then the union without being computed.

The unit is not part of the object. The last reference frees the object before its claim is
settled, so the unit has a count of its own: the object's, one for each membership, one for each
named claim. It is made at the first claim, so memory nobody shares costs nothing.

Vouchers, step (c) of the same section, are [[sub-kernel-voucher]].

**Who takes one.** A handle to a DMA buffer, one for each slot; an open file with memory, one for
each handle table, however many of its slots and offers name the file ([[sub-kernel-handle]]); a
shared-in, waterhole or own DMA mapping, a hold in its descriptor ([[sub-kernel-vma]]); a Weft share until its claimant has its own, and the claimant's binding
([[sub-kernel-weft]]); a Loom ring's registered buffer, a hold that its operations share
([[sub-kernel-loom]], [[sub-kernel-loom-pools]]). An offer's claimer pays before the maker stops
([[sub-kernel-mycelium]]), and a child before it can run. What an object is, and how large, is the
object's to say: `burrow_retainee`, `kobj_dma_retainee`, `Dev.held`.

What one space maps is bounded beside this by its page budget, each mapping whole
([[sub-kernel-addrspace]]); the pool by what exists ([[sub-kernel-pagemap]]). The 128 MiB constant that
stood here before the accounts went with MM-4.

## Data structures

`struct retain_unit` (count, pages, list of memberships) and `struct retain_member` (account,
with a reference; claims, never 0 in a list), both private to `retain.c`. The object holds a
pointer to its unit, NULL until the first claim. `struct retain_spares` and
`struct retain_claim` live on the caller's stack.

A claim that a limit refuses raises that account's generation of memory pressure (`account_retain_refused`), so
whoever polls an account that reads the limit hears of it, and so does the account that claimed
([[sub-kernel-accounts]]).

## Concurrency

Everything is under the account tree lock (`account_tree_lock`), a leaf with IRQs masked. It
allocates and frees nothing inside: records come from the spares, and emptied memberships are
freed after the unlock, because an account's last reference takes the slab's and the pool's
locks. Callers hold no Burrow, VMA, handle-table or driver lock at a take or a settle.

A unit's count is atomic, so naming a claim and freeing the object take no lock and may run under
any: a name because the object, held by the caller, keeps its unit; `retain_from` because the name
does; the free because nobody else
can reach the object's pointer any more. A list of owed holds is its caller's alone.

The pins' tests run one at a time on the kernel test thread, and read
`capacity_pool_charged` before and after, as `test_capacity.c` does.

## Invariants enforced

None new. [[inv-i7]] says pages live until the last handle and the last mapping go;
the pins show who is charged while they do. [[inv-i32]] is the floor this design
replaces, not removes.

## Error paths

`retain_prepare` answers false with nothing set aside. A take without enough spares is a
caller's bug and stops the kernel; a broken pairing is counted and does not, while nothing
decides on the figure.

## Performance

A take or a settle walks the unit's list once and finds the whole chain in it by depth, under one
lock for the machine. The list is as long as the accounts that hold the object and their
ancestors. Not measured.

## Prosecution

Round 1 (2026-12-24, steps (a) and (b), read only) found one P0, one P2 and six P3: a narrowed
driver's handle commit reached an install that refuses claimed memory, a merge's doing; removing a
mapping searched a list; and smaller ones of order and of tests. All are answered, and the mapping's
side was rebuilt for it. Round 2 (the same day, on the rebuilt side, with the real `vma.c` under a
fuzzer on the host) found nothing wrong with a claim, and a stop of the machine beside it that is
older than claims ([[sub-kernel-vma]]). It asked for the tests below.

**The refund comes after the pages, and a test reads it there.** The figures before a call and after
it are the same in either order, so no comparison of them can see one that is wrong.
`retain_watch_for_test(read)` calls `read` at each refund the thread makes and answers the highest
reading. `dma_map.retention_ends_last` asks it of a close, a detach and both halves of a Proc's end;
`weft.retention_ends_last` of a share that is withdrawn, a dead owner's, a map refused for want of
memory or by the client's limit, a binding's pin and a mapping that outlives its binding;
`weft.reap_settles_retention` of the reaper; `loom.buffer_pays_retention` and its private twin of a
table that is cleared.

On the host the claim, the accountant and `test_retain.c` run under ASan and UBSan with a lock that
refuses nesting, allocation and freeing inside; 300 random runs over 14 accounts and 5 objects
agree with a direct count of the union (4.2 million comparisons), and 43 planted faults are all
seen. One processor only. Two CPUs on one unit is `retain.siblings_pay_once_above`: two siblings claim one
object at once, where their parent has room for it once, and neither may be refused.

## Seams

The queued backend command, CPU composition borrow and display or GPU pin of the
design's section 6 have no kernel type: each reaches the kernel as a DMA handle or a
shared-in mapping held by a userspace service, lictor or tapestryd. Section 12 says
which, and what it has not yet read. A claim
has no ABI of its own; what an account may keep is a class of `SYS_ACCOUNT`'s limits
([[sub-kernel-accounts]]).

## Caveats

A shared-in map cannot be cut, so a client always pays for the whole object it maps.
Only an owner's own DMA map placed inside the burrow window can be cut; outside the
window a hardware map detaches whole. So the partial-retention pin describes a
CAP_HW_CREATE holder, not an ordinary client.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

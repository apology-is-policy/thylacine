---
id: sub-kernel-addrspace
type: sub
title: "The shared address space and the copy-on-write break"
parent: moc-kernel-memory
code: ["kernel/addrspace.c", "kernel/include/thylacine/addrspace.h", "kernel/cow.c", "kernel/include/thylacine/cow.h", "kernel/test/test_fork_copy.c", "kernel/test/test_proc_pgtable.c", "tools/test-addrspace-lifetime.py", "tools/host-tests/addrspace-lifetime.c"]
audit: hard
guarded-by: [inv-i44, inv-i32]
validated-by: [spec-cow, spec-fork-copy, spec-capacity, spec-payer, gate-smp]
locks: [lock-vma, lock-cow]
design: ["docs/LINEAGE.md", "docs/ARCHITECTURE.md"]
created: 2026-08-06
updated: 2026-12-26
---

## Shared retention design review

addrspace_charge_shared_map still enforces PROC_SHARED_MAP_MAX_PAGES per
address space; it is separate from the capacity-derived private-page budget.
The approved replacement is docs/SHARED-MEMORY-ACCOUNTING.md, reviewed with the
async prerequisite in docs/ASYNC-MEMORY-DESIGN-REVIEW.md. No replacement account,
pressure API or relaxed mapping admission is implemented by those drafts.

## Purpose

"Two Procs, one address space" was **unrepresentable** until L-1, because
the address space was six inline fields of `struct Proc`. Both
`rfork(RFPROC|RFMEM)` and copy-on-write `fork` need it, and they block on
the *same* extraction — which is why `struct AddrSpace` is the arc's stage
zero rather than a COW implementation detail.

This dossier owns that object's lifecycle, the clone that makes a fork,
and the per-page share count the break decides against. What lives *in*
the address space — the VMA list's own operations, the fault dispatch, the
Burrow — belongs to [[sub-kernel-vma]], [[sub-kernel-fault]] and
[[sub-kernel-burrow]].

The membership test for the struct is one question: **does this describe
the TRANSLATION, or the PROCESS?** The page table, the ASID, the VMA list,
the lock, and the three I-32 counters describe the translation. Identity,
handles, territory, notes and the process tree describe the process and
stay on `Proc`.

## Contract

| Entry | Effect |
|---|---|
| `addrspace_alloc(page_budget)` | fresh L0 table, `ref = owners = 1`; **NULL on a 0 budget** |
| `addrspace_ref(as)` (tests build only; production takes `addrspace_try_ref`) | +1 owner and total lifetime; requires a live owner |
| `addrspace_unref(as)` | -1 owner; last owner drains VMAs while retaining its total reference, then releases that reference |
| `addrspace_pin/unpin(as)` | kernel descriptor lifetime only, taken while a live owner or pin exists and cannot go across the call (the caller's own, or a linked Proc naming the space under `g_proc_table_lock`); final total drop destroys page tables and descriptor, never drains VMAs, so an unpin is never under `as->lock`. Production callers: the `/proc/<pid>/maps` render ([[sub-kernel-devproc]]), which pins under `g_proc_table_lock` and renders after it; the `/proc/<pid>/mem` copy ([[sub-kernel-devproc]]), which pins a space whose lock it found busy there, waits for that lock after it and unpins outside every lock (operator vote 132); and the weft orphan reaper ([[sub-kernel-weft]]), which pins there and unmaps after it, dropping the pin outside every lock |
| `addrspace_clone(src, exempt)` | the COW fork; a fresh space, or NULL having freed everything |
| `addrspace_owner_count(as)` | constructor/Proc ownership snapshot for sharing and last-driver predicates; not a lock |
| `addrspace_ref_count(as)` | total lifetime including kernel pins; diagnostic only, not a mapping count |
| `addrspace_charge_*` / `uncharge_*` | the six I-32 counter operations, per address space only: the machine-wide bound is physical and lives with the allocator ([[sub-kernel-mm-phys]]; B-1a' round-1 close) |
| `addrspace_charge_table(as, exempt)` / `addrspace_uncharge_table(as)` | one hardware page table charged to the space (`page_count` + the `pgtable_pages` telemetry) or returned; the MMU calls them around `alloc_user_pages` / `free_pages` ([[sub-kernel-mmu]]; B-1a' audit F1) |
| `addrspace_charge_file(as, exempt)` / `addrspace_uncharge_file(as, n)` | one mapped FILE page charged to the space (`page_count` + the `file_pages` telemetry) per leaf the fault installs; `n` returned per leaf a range clear removes ([[sub-kernel-fault]], [[sub-kernel-vma]]; B-1a' audit F8) |
| `cow_page_set_sole(pg)` | establish `cow_share = 1` — **overwrites** |
| `cow_page_get/put(pg)` | +1 / -1; `put` returns "you were the last, you own the free" |
| `cow_page_break_is_sole(pg)` | the break's decide, as one atomic step |

`as == NULL` **means kernel-only.** kproc is built by a direct zeroing
alloc and never calls `addrspace_alloc`, so its `as` stays NULL for free —
exactly the equivalence the old `pgtable_root == 0` test encoded, now held
in one pointer. A NULL deref on a kernel-only path is deliberately a
**loud** failure, the opposite of the silent-miss class where a
half-converted predicate quietly treats a live user address space as a
kernel Proc.

**The conversion stopped at the mmu API on purpose.** `mmu_install_user_pte`
and its family keep taking a bare `paddr_t pgtable_root`, not an
`AddrSpace *` — that layer has no business knowing what a Proc is, and its own
`pgtable_root == 0` rejects are *parameter validation*, not the kernel-Proc
test. So the `pgtable_root == 0` sites split by what they actually meant: the
ones encoding the kernel-Proc question became `as == NULL`; the ones that were
parameter checks stayed as they were. A reader who "finishes" the conversion by
threading `AddrSpace` down into the mmu layer would be converting checks that
were never about a Proc.

`page_budget == 0` is refused rather than read as "unlimited", because an
uncapped address space is precisely the DoS hole [[inv-i32]] exists to
close.

**The user pool is physical, and lives with the allocator** (B-1a' round-1
close, 2026-09-23; ARCH 6.5 "Capacity, and the I-32 default";
[[sub-kernel-mm-phys]] "The user pool"). As first built the pool was a counter
above `page_count`, charged by `addrspace_charge_pages` before the space's own
cap -- and that shape refused a fork of a Proc holding more than half the
pool's room while free memory existed (the round-1 audit's F5: a COW-shared
page charged to both sharers is one physical page), and had no return path
for the hardware page tables the audit's F1 made chargeable. So the pool
moved: `alloc_user_pages(order, flags, exempt)` in `mm/phys.c` charges it at
ALLOCATION and tags the head page `PG_USER`, and `free_pages` -- the one place
a page can leave -- returns the charge, whoever frees it. This file's counters
keep the HOLDER reading under the space's cap: `addrspace_charge_pages` and
`_uncharge_pages` are per-space only (the CAS loops and the clamp unchanged), a
COW-shared page is charged to both sharers and a fork is bounded by the cap
(an executable segment, one eager block that parent and child map, as well: `clone_one_vma`
charges the child for the whole block, with the first of its pieces, but for the kernel's own
clock page, refuses a block that a share's guest or an I/O ring writes past the mapping, and marks the mapping `VMA_FLAG_WHOLE`: detaching the last of them gives the block back, [[sub-kernel-burrow]]),
which is the Linux memcg shape; and `addrspace_charge_table` /
`addrspace_uncharge_table` are the same pair for a page table, with
`pgtable_pages` beside `page_count` as telemetry, and `addrspace_charge_file`
/ `_uncharge_file` the same pair for a FILE page this space MAPS (the page is
the Image cache's; the mapping is the holder's -- charged per leaf installed,
refunded per leaf cleared; `file_pages`; the round-2 audit's F8)
(`/proc/<pid>/status` `tables:` and `file:`; the capacity probe's data census
is `pages:` minus both).

**Every uncharge floors its count at zero, and counts the refund it could
not cover.** A refund past zero is a broken pairing -- a double refund, or a
refund to the wrong space -- and the floor alone made it read as a smaller
number wherever the count sat low, which is how a mutant that refunded a
payer's leaves twice stayed green. So each of the five (`page_count`,
`vma_count`, `shared_map_pages`, `file_pages`, `pgtable_pages`) still floors,
and I-32 still fails clean, but the refund is also added to one global count,
`addrspace_overrefunds`: `/ctl/memory`'s `overrefund:` line
([[sub-kernel-devctl]]), and a per-test check in the suite's runner
([[sub-substrate-kernel-suite]]), which reads and clears it in one exchange, while a
test that refunds past zero on purpose takes back exactly the counts it made, floored
(`addrspace_overrefunds_forgive_for_test`) -- the memory accounts' `unpaired` shape
([[sub-kernel-accounts]]) for the space's own counts. `file_pages` and
`pgtable_pages` refund `page_count` first, so one short refund can count
twice; `addrspace.overrefund_is_counted` isolates each of the five, with an
exact refund as its control.

The
address space carries a `u64 id` from a global counter at `addrspace_alloc`
-- never reused, unlike a pid -- because the eager charge record
([[sub-kernel-burrow]]) must name the space that PAID: a non-CLOEXEC Loom that
outlives its exec would otherwise refund against the successor's space (the
round-1 audit's F4).

**A dying address space returns nothing to the pool, because its frees
already do.** WIP 3 of the chunk had `addrspace_unref` read `page_count` after
the drain and uncharge it from the counter-shaped pool: `vma_drain_in` frees
Proc-agnostically (`burrow_free_internal` refunds nothing) and the count used
to die with the space, which was fine while it was the only bound and a leak
of every dead Proc's RSS once a machine-wide bound sat above it
(`capacity.death_returns_charges_to_pool` found it in the chunk's first
build). With the pool physical that return would DOUBLE-return what the
drain's `free_pages` calls return page by page, so it is gone; the test still
stands, now asserting the pool exact after the death, tables included, and
`proc_pgtable_destroy` frees the tables the drain's reclaim left (the L0, and
any table under a leaf the drain did not clear) through the same `free_pages`
([[sub-kernel-mmu]]). The counter dies with the space, as it always did; the
model's one address space never dies ([[spec-capacity]]), and now there is
nothing for it to miss.

## Mechanism

**The refcount was atomic from the first commit, when nothing shared.** An
`int` that is "always 1 today" and becomes contended two chunks later is
the latent-P1 shape, and the cost of getting it right immediately was one
line.

**The drain moved to the last owner reference (L-3), and that is a fix rather
than a tidy-up.** It used to run in `proc_free` and in
`proc_exec_replace`, which was correct only while `ref` could never exceed
1: draining at *a death* and draining at *the last reference* are the same
event exactly when there is one reference. Under RFMEM they separate, and
the old placement would have had the first sharer to die free a VMA list
the survivor was still translating through. Both callers existed — the
second reached by a vfork child execing, which is the `posix_spawn` shape
exactly — so this is one fix at the right layer rather than a gate
repeated at each site.

**The last reference also stops the devices the space maps** (2026-10-08,
execquiesce). Before `vma_drain_in`, `addrspace_unref` runs
`addrspace_quiesce_mapped_devices`: every device a `BURROW_TYPE_MMIO` mapping in
the space claims is reset (a PCI function quiesced) before the drain frees the
DMA buffers it was handed (RW-7 R3-F1). A dying holder also checks, but reads the
count at its exit close and drops its reference later, so
two holders leaving at once can each read the other's and both skip; the last
reference is the one point that cannot be skipped -- the same argument that moved
the drain here. The walk is a no-op on a space with no device mapping (a failed
exec's space, the COW rollback). `addrspace_unref` is now `addrspace_release`
(drop one reference; true when it was the last) followed by `addrspace_destroy`,
and exec calls the two halves itself so that its handle-table device walk runs
exactly when its drop is the last, between the two. [[sub-kernel-death]] owns the
reset itself.

**No TLB flush at teardown**, the Linux model. What makes it sound is the
**ASID tag**, not any earlier invalidation: every user PTE is non-global,
so a stale entry is reachable only under this address space's own ASID,
and the rollover's per-CPU flush runs before that value can go live again
([[sub-kernel-asid]]). Each caller separately owes only "no CPU translates
under this ASID *now*" — `proc_free` by running only after every thread has
switched out for the last time and been freed ([[inv-i48]]), `proc_exec_replace` by writing the new TTBR0 (a *different*
ASID) and `isb`-ing first. `vma_drain_in` issues **no TLBI at all**, measured
at L-2; an earlier claim that it did was fiction.

**The copy goes in pieces, and the space stands still meanwhile** (2026-12-26,
[[dec-2026-12-26-standstill]]; ARCH 6.5; [[spec-fork-copy]]). A hold of `src->lock` copies
256 things at most, a mapping, a page and a node of an index each counting for one
(`copy_room`, `copy_took`). Between two holds the lock is free and the CPU is offered. Until
then the copy was one hold, as long as the program's mappings were many. On the Pi the longest hold
went from 68 ms to 0.49 for 32,768 mappings with a page in half of them, and from 7.8 ms to 0.13 for
256 MiB in one mapping; the forks as a whole take 66 to 99 ms and 17. A store that faults while a
copy runs waits for its end, so for as long as the rest of that fork takes. The store can meet the
next copy too, which may take the leaf out again before the store has run once more. As it is now it
met one copy at most beside 1, 3 and 8 threads that fork without a pause, 8.5 ms (one boot,
2026-12-26). When a copy did not wait for who had been woken it met 1, 5 and 19, and 62 ms.
An access that needs two pages is worse off, for a copy may take the first while it waits for
the second (audit round 37, F2). The next paragraph is the cure of both. With it such an access
met one copy at most too, 9.4 ms; without it, beside 3 and 8 such threads, 7 and 15 copies, 21 and
51 ms (one boot each, 2026-12-26).

**After a page fault that waited, the space rests** (`addrspace_rest_from_copies`,
`copy_rest_until`): no copy begins for a quarter of a tick, counted from the moment its page is
in. For the fault is not what the thread wants; the instruction has still to run, and may need a
second page. A fork on another CPU could be at the lock before it does, and take the page back
(audit round 38, F1; `fork_copy.a_rest_after_a_fault`). A tick wakes the fork that sleeps the rest
out, up to a millisecond later. Only who waited for a copy brings a rest about, so there is one to a
copy at most, and forks go on. It is time and no promise: a thread that does not get its CPU
within it can lose the page once more.

**Forks take turns** ([[spec-fork-turns]]). A fork joins a ring (`struct copy_turn` on its stack,
`copy_turns`) behind all that have asked; only the first may copy, and it keeps its turn to
the copy's end. The others sleep, each on its own rendezvous, and whoever leaves the front calls the
next in the same hold (`turn_leave`), so a copy's end wakes one fork and not all. While
somebody holds copies off, or the space rests, the first looks again at a tick, asleep between
two looks. **The end of a hold wakes no fork**, on purpose: such a wake took the CPU from the
thread whose wait had just ended, before the instruction it waited for had run. With a third
thread that computed on the same CPU the rest went by meanwhile, and a store was not made for as long
as anybody looked (audit round 39, F1; `fork_copy.a_store_among_forks`). It costs a fork up to
a tick for each look that finds a hold (Caveats). Without turns a fork that slept a rest out was passed by those that asked
later, hundreds of times (F2; `fork_copy.forks_take_turns`). With them each of 8 threads that fork
without a pause waited for the 7 others and no more (one boot). A fork that is stopped in its sleep
gives its turn back, parks, and asks again when it goes on, for the next one may be another
Proc's; one that is to die, or is refused, gives it back too (`fork_copy.a_stopped_fork`). The wait
for a turn is not a brief one, and a terminate latch ends it: the first of the forks helps with
what others unmap, and they may unmap for as long as they like.

`copy_begin` sets `AddrSpace.copying` to the thread that forks, in a hold that found all of
this: it is this fork's turn, so no other copy runs; nothing of the space is leaving, or a page on its way out would be
the child's for life (`burrow_leaving_finish`, [[sub-kernel-burrow]]; asked again after each sleep,
`fork_copy.looks_again_at_what_leaves`); nobody holds copies
off; it does not rest; and it maps no memory that another program lent, which no fork copies.
`copy_end` clears it, calls the next fork, and wakes `copy_waiters`. In between:

- **Whoever would change the space waits, asleep.** `addrspace_lock_change` is the lock for a
  call that changes the mappings, takes their pages, or changes what a block is to a fork (a
  share over the weft, memory registered with a ring). The sleep is a brief one
  ([[sub-kernel-rendez]]): no note ends it, and to the choice of who takes one the thread is as good
  as running. False: a death is decided, and the thread does not have the lock. So the list cannot change, and the copy keeps its place in it.
  `addrspace_check_change`, wherever the list or a mapping in it changes, stops the kernel at a
  change by anybody but the forking thread. A change that even a dying thread has to make takes
  `addrspace_lock_to_finish`, a sleep that no death ends (`Thread.death_held`,
  [[sub-kernel-death]]; ARCH 7.9.1): the fork may be another Proc's on this space, as long as
  its memory, but it waits for nothing but a CPU (`fork_copy.exit_waits_when_killed`).
- **A page fault waits too** ([[sub-kernel-fault]]). It would put a writable leaf back on a page
  that the child has already. Under a counted lock it is refused, as a page-in is there. One
  whose page-in from a file began before the copy ends in the middle of it: its leaf is
  read-only, on a page of a Burrow that parent and child share.
- **Who waits holds copies off**, from the start of its wait until it has had the lock
  (`addrspace_await_copy`), so the next copy begins after everybody that the last one woke. A
  stop is the exception. A stopped thread parks for as long as its debugger or its shell likes,
  and another Proc may fork the same space. So a stop ends the wait (`stop_unwinds`,
  [[sub-kernel-rendez]]), and the thread parks holding nothing off; when it goes on it looks
  again, and waits as any other if a copy runs (audit round 37, F1; `fork_copy.a_resumed_waiter`).
- **Nobody waits awake** for a copy or for its beginning. Two threads that did, in the
  INTERACTIVE band, would keep the thread they wait for from their CPU for good (audit round
  37, F3; `fork_copy.waits_for_who_holds`, which also looks that the end of a hold leaves the
  fork asleep).
- **A store through a leaf that is still there goes on.** No lock could stop it. The page has
  not been copied, and the child will have the store.
- **Three accesses can neither wait nor be refused**, so they hold copies off for their length
  (`addrspace_hold_copies`, `addrspace_let_copies`): an exiting thread's store to its
  thread-id word ([[sub-kernel-death]]), the frame of a note, which is written under the
  queue's lock ([[sub-kernel-notes]]; `addrspace_try_hold_copies`, for one that holds a lock and
  may not wait, and `addrspace_wait_hold_copies` when that one was refused), and the unmap in the clunk of a weft binding ([[sub-kernel-ninep-dev9p]]). The
  futex wait's load under its bucket's lock is refused, and that is a spurious return.

A piece takes the parent's leaves of its pages out and shares the pages, in one hold
(`burrow_clone_some`). Holding the lock is no substitute for taking the leaves out: a peer that
has a writable leaf stores in hardware, with no fault and no lock (#134), and one that kept it
past the fork would write into the child's memory, the [[inv-i44]] violation. The tables stay
(B-1a' audit F9): the parent puts every leaf back at its next touch, and rebuilding the path
could be refused at the pool's edge. One wait for the other CPUs, at the end of the hold, covers
all its leaves (`mmu_clear_end`, [[sub-kernel-mmu]]). A store that some CPU still makes before
that lands in the frame the child has too, which is what the parent has when the copy ends.

So the child has the parent's memory and mappings as they were at one instant, the end of the
copy.

**The last walk** is made whatever became of the copy, also by a thread that is to die. It takes
away what the copy parked in the parent, the cursors and the twins of the stakes. And if the
child lives, it flags the parent's mappings `VMA_FLAG_COW`. That flag is never cleared, so a
fork that failed sets none: the parent pays some faults and never learns of it. The failed
child is discarded after the copy has ended, so until then a page of the parent can count two
holders and have a writable leaf: the second is a child in which nothing ever runs. Nobody can miss
a flag before that, for a fault waits. The walk goes in pieces as well.

Tests: `fork_copy.*` (a sibling thread in the middle of a copy: who waits, who does not, the
order of its stores, a failure at each piece, an exit, two forks, one fork after another, a
waiter that dies, one that is stopped, one that goes on after a stop, notes beside forks on other CPUs,
a store in EL0 beside two forks on its own CPU),
`long_loops.fork_pieces`, `.fork_of_far_pages`, `.fork_of_many_mappings`, `.dying_fork`,
`.beside_what_leaves`. On the host `tools/test-burrow-ranges.py`, where siblings call anything
at each pause and the child is held against the parent's memory at the end.

**What each VMA kind becomes**, and the one where writability decides:

| Kind | Becomes | Why |
|---|---|---|
| `ANON_LAZY` | **cloned ONCE per source Burrow**, both sides flagged COW | per-page ownership exists to break; the pieces a protect left all map the one clone (the cursor, below) |
| `FILE` | **shared** | read-only by construction; sharing is the point of the I-36 Image cache |
| `WATERHOLE` | refused, as every SHARED_IN mapping | its count would double for a Proc that never asked |
| `ANON_SHARED` | **shared, writable** (2026-11-14, votes 117 + 119) | sharing is the point: `MAP_SHARED` memory, the first writable share across a fork. The child's VMA names the parent's Burrow with the ceiling as its only flags -- no `VMA_FLAG_COW` (so `vma_is_cow` leaves the parent's writable leaves in place) and a stake of its own that does not pay (`struct Stake`, [[sub-kernel-vma]]: the child is a sharer, paying its own leaves; [[sub-kernel-burrow]]'s payer record pays the pages). Nothing is charged at the fork |
| `ANON` with a read-only CEILING | **shared** | one indivisible buddy block that nothing can EVER write -- the ceiling, not the current prot (B-1a) |
| `ANON` with WRITE in its ceiling | **refused** | no per-page ownership for a break to take, and a raise could make it writable again |
| guard | reproduced as a guard | dropping it silently deletes the child's stack guard page |
| MMIO / DMA / SHARED_IN | **refused** | a device window is an *authority transfer*, not a copy — at any prot |

The read-only `ANON` arm is not a corner case, it is **every Proc**: the
vDSO clock page is a kernel-owned eager-anon page mapped read-only into
every address space, so without that arm no real fork clones at all and
the tests pass on synthetic spaces only.

Since B-1a the test is on `vma_prot_max`, never on `prot`. `SYS_BURROW_PROTECT`
means "read-only now" is no longer "read-only forever": a mapping minted RW
and protected down to R can be raised back by either side, and a share of it
would be one address space's writes landing in another's -- the [[inv-i44]]
violation, and the second of the three findings the protect made live. The
vDSO's ceiling is R (a mint's ceiling is its mint prot), so it still shares;
an eager attach protected down to R is refused
(`cow.clone_refuses_eager_anon_with_writable_ceiling`). The child's VMA copies
the parent's ceiling bits -- `nv->flags = flags | (src_vma->flags &
VMA_FLAG_MAX_MASK)` -- so a child can raise exactly what its parent could and
nothing more.

**One clone per source Burrow, not per VMA** (the third finding). Until B-1a one
lazy Burrow had one VMA, and the clone took a share of every page of the Burrow. A
protect (or a D-3b window) splits a lazy
mapping into pieces that all name one Burrow, and such a clone per piece leaves
the child holding k shares of every page while being one holder -- the child
charged k x the resident count, the parent never able to take a page in place
until the child died. That is `cow.tla::BUGGY_CLONE_PER_PIECE`, where
`ShareIsHolderCount` fails in the INITIAL state, because the fork itself is
the bug. `clone_lazy` dedupes through `struct Burrow.clone_cursor`: the first piece makes
the clone, empty (`burrow_clone_empty`), and parks it on the source; every piece maps that
clone and shares into it the pages of its own addresses. A slot the clone has already is
passed over, so a Burrow mapped at two addresses is shared once, and each mapping's leaves go
at its turn. The last walk clears every cursor, on every outcome, before the next copy can
begin; a first piece that could not be mapped clears its own, for the clone is gone with it.
`cow.clone_dedupes_split_pieces` counts it: every page has exactly TWO
holders, and the child is charged the resident count once. The child is charged piece by
piece (`clone_charge`): the pages it was given and the index nodes made for them, which is
exactly what its own takes will refund
(`capacity.fork_clone_charges_pages_and_nodes`). At its cap the fork fails, not a break.

**The COW count lives on the page, not the slot**, and the reasoning is
worth keeping because a slot-indexed count *almost* works. A break makes
my slot and the page the count describes diverge, so a later fork bumps an
entry covering two different pages. Take-in-place survives that (the entry
is the sum over the groups sharing it, so `== 1` still implies a sole
holder) — but the **free decision corrupts**: one group drives the entry
to zero and frees its page, leaving another group's page at zero to leak
or underflow. Freeing a shared page requires knowing how many holders
remain, and that is a fact about the *page*. A fork therefore clones the
Burrow per address space — same size, its own slots, the same page
pointers — which is Plan 9's `dupseg`.

**The break's decide is one step, and the copy path deliberately does not
drop.** Sole holder → take in place, no copy, no count change (leaving the
count at 1 is what stops anything freeing the page underneath). Otherwise
→ pin, copy, *then* drop. The retained share **is** the pin: the page
cannot reach zero holders while a breaker is still reading it. Both halves
have a buggy cfg in [[spec-cow]].

## Data structures

`struct AddrSpace` — 168 bytes, asserted (a drift alarm, not an ABI).
`ref` / `lock` / `pgtable_root` / `context_id` / `vmas` / `page_count` /
`vma_count` / `shared_map_pages` / `page_budget` / `page_peak` /
`pgtable_pages` (B-1a' audit F1: the hardware tables inside `page_count`,
telemetry) / `file_pages` (audit F8: the mapped FILE pages inside it,
telemetry) / `guards_ever` and `caps_ever` (2026-10-08,
[[dec-2026-10-08-image-holder-record]]: the image's record of the Procs that have
left it -- their `NODUMP` / `NOTRACE` / `DEBUG_TAINTED` bits and their caps,
ORed in at each departure and never cleared; the I-39 image join weighs them,
[[sub-kernel-proc]]; they replaced B-2b audit r2's `code_vmas`; since vote 120
`guards_ever` also takes the family's taint when the space unmaps shared anonymous memory,
[[sub-kernel-vma]]) / `family` and `shared_maps` (votes 120 + 122,
DEBUG-FS-DESIGN 3.4: the space's share family, a refcounted `struct ShareFamily`
record of the `caps` and `guards` of every Proc that has held a member image,
NULL until the space's first sharing fork; `addrspace_clone` gives a child that
maps shared anonymous memory the parent's family or a new one
(`share_family_new`; OOM fails the fork), the publication sets the parent's
under `g_proc_table_lock` alone with a release store (the clone, under `lock`,
reads it with acquire and is sound on either value: NULL gives its child a new
family that its publication moves onto the parent's; audit round 37 P2-1); a
second fork's clone takes the family's reference (`share_family_get`); never
cleared on a published space; the
final lifetime put drops the reference (`share_family_put`). `shared_maps`
counts the space's shared anonymous mappings, kept by `vma_insert_in` /
`vma_remove_in` under `lock` and read by the join without it, [[sub-kernel-vma]];
the family joins the image only while it is nonzero, [[sub-kernel-proc]]) / `id` (a u64
from a global counter, never reused; the eager charge record's key, audit F4)
/ `owners` (AS-2a: process/constructor owners, excluding kernel descriptor pins) /
`quiesced` (set under `lock` by `addrspace_quiesce_mapped_devices` before its
lock-free walk, never cleared: from then the list is the death path's, and the
weft reaper, which reads it under `lock`, unmaps nothing more here;
[[sub-kernel-death]]) /
`paid_burrows` (the record-paid Burrows whose payer record names this space --
private images since vote 118, shared anonymous memory since vote 119 -- under
`g_payer_lock`, never `as->lock`; [[sub-kernel-burrow]]).
`keyed` is the head of the list of mappings whose futexes are named by their Burrow, kept under
`lock` in the same two places and tested against NULL without it ([[sub-kernel-vma]],
[[sub-kernel-torpor]]). `leaving` links, under `lock`, what each unmap in progress has taken
and not yet given back ([[sub-kernel-vma]], `struct vma_gone`); the final drop asserts that it
is empty. `copying` is the thread whose fork copies the space, or NULL, `copy_holds` counts the
stretches that hold copies off and those who wait for the end, `copy_waiters` has who waits for
the end, `copy_turns` the forks in the order they asked, the one that copies first, and
`copy_rest_until` is the time before which no copy begins, all under `lock`. The claims that mappings have on the account of the space's Proc are not here but in
the mappings (MM-2, [[sub-kernel-vma]], [[sub-kernel-retention]]); an account may not be touched
under `lock`, so a removal hands them to its caller. `addrspace_destroy` calls
`burrow_payers_lapse` after `vma_drain_in`: the record-paid Burrows only this
space held were freed by the drain (refunding a count that dies with the
space), and every record left -- an image or a shared region surviving in a
fork's child -- lapses before a kernel pin could let the descriptor outlive
its owners. `page_count` includes the pages such a record charges this space.

`context_id` lives here because **the ASID names a translation table**,
which is what the allocator always semantically meant. Two Procs sharing
an address space share one ASID: correct, and cheaper than two. The
inverse — two tables, one ASID — is the [[inv-i31]] corruption the ASID
arc exists to prevent, and holding the field here makes it *structurally
unrepresentable*.

`page_budget` is the enforced cap and sits **beside the count it bounds**,
which is I-32 shape (A). Sharing an address space means sharing the pages,
so it must mean sharing the cap; a low-budget Proc that RFMEMs into a
high-budget space acquires the high cap, and that is **not** an escalation
because RFMEM already means the two can write each other's memory — they
are mutually trusting by construction. The rejected alternative (count
here, cap on the Proc) would let two RFMEM siblings return *different*
verdicts on one shared counter, making the effective bound depend on which
sibling faulted. **A resource bound whose value depends on scheduling is
not a bound.**

`page_peak` is pure telemetry and lives here rather than on `Proc` because
it mirrors `page_count` — a high-water mark separated from the counter it
tracks is how a merge nearly shipped a silently-reverted CL-5. A Proc that leaves its
space at its exit takes the figure with it (`Proc.left_peak`), so a zombie still says it.

`page.cow_share` — the per-page count, taking a previously-free pad word,
so `sizeof(struct page)` is unchanged. Its contract is stated at both
declaration sites: **meaningful only while the page sits in an anon
Burrow's slot, and ESTABLISHED, NEVER INHERITED.** A page recycled through
the buddy carries whatever its last owner left, so every site that puts
one into such a slot calls `cow_page_set_sole` — the closed set is the
lazy populate, the demand-zero fault install, and the break's private
page.

## Concurrency

[[lock-vma]] (`AddrSpace.lock`) serializes every `vmas` mutation, the
demand-page reader, and the clone's whole three-phase walk. Order is
unchanged by the extraction: `as->lock -> burrow v->lock -> buddy
zone->lock`.

[[lock-cow]] is a **global leaf**, and being global is the point: two
sharers of one page hold *different* Burrow locks, so no per-Burrow lock
could serialise the decide. Held across the decide only — never across the
copy or the allocation. Plan 9 serialises `Page.ref` under the global
`palloc.lock` for the same reason.

**The child's counters are guarded by unreachability, not by its lock.**
`dst` is unpublished for the whole clone: no Proc points at it, so no
other CPU can reach it to charge, fault, or drain. The page charge a few
lines down *does* take `dst->lock`, redundantly and deliberately — it
costs an uncontended acquire on a lock nobody can hold, and it keeps every
charge call site uniform, so the rule stays "these run under `as->lock`"
with exactly one documented exception rather than two shapes to remember.
**Anything that publishes `dst` earlier invalidates this**, and
`vma_insert_in` would then need a lock supplied (it does not take one; it
*requires* one).

**The six counter operations are CAS loops and are correct with no lock
held.** They were plain load-decide-store pairs until the uncharge moved
to where the pages actually *free*: a Loom's ring pages are released by
`loom_free`, reached from `handle_close`/`handle_table_free`, which hold
no address-space lock — so a sibling thread's `SYS_BURROW_ATTACH` can
interleave between the load and the store and lose one of the two updates.
A multi-threaded Proc closing a Loom while another thread attaches is the
ordinary Go shape, not a corner. L-1 made it worse, not better: the
counters now live on the *shared* AddrSpace, so under RFMEM the
interleaving is between **Procs**, not merely between threads of one.

A lost update announces itself in neither direction. A lost charge
deflates the counter and the space escapes its cap; a lost uncharge
inflates it and the space can never allocate again, permanently, with no
error anywhere naming the cause.

Two properties every loop must keep: **re-decide, don't re-store** (a
failed CAS writes the observed value into `cur`, and the next iteration
must re-run the *cap decision* against it — a loop that retries only the
store lets a raced charge land over cap), and **recompute the uncharge
clamp inside the loop** (hoisting it lets the CAS succeed writing a value
derived from a stale read — the same lost update wearing a CAS).

**What the CAS does not buy, deliberately: the cap decision may still
overshoot.** Two concurrent charges from outside the lock can both pass
and both land, bounded by the smaller. That is the documented I-32
tolerance — *a floor, not an exact accountant* — and reaching for a lock
to make it exact is what produced the stale comments this dossier's
Caveats record. **No update is ever lost**, which is the property an
accounting bound cannot do without; exactness is not.

## Invariants enforced

- [[inv-i44]] — a fork's address spaces diverge on the first write. The
  parent's PTE uninstall closes the aliasing window; the single-step
  decide stops two breakers both taking the page in place; the retained
  share stops a concurrent exit freeing it mid-copy.
- [[inv-i32]] — the three resource axes, per address space rather than per
  Proc, with the page cap beside its count. The uncharges clamp at 0
  rather than wrapping: every uncharge pairs with a charge, so a wrap
  means the pairing is already broken and a silent 4-billion-page counter
  would hide it. B-1a' added the machine-wide half, and its round-1 close made it
  physical: the user pool is charged where a page is ALLOCATED and returned
  where it is freed ([[sub-kernel-mm-phys]]), exempt allocations counted but
  never refused, so this file's counters are per-space holder counts under a
  cap that IS the pool by default (`proc_default_page_budget`,
  [[sub-kernel-proc]]) -- the cap a parent's narrowing, the pool the everyday
  bound -- and the hardware page tables and the mapped file pages are inside
  them (`addrspace_charge_table`, `addrspace_charge_file`;
  `demand_page.file_pages_charge_the_holder`, `capacity.pool_refuses_users_keeps_tcb`,
  `capacity.page_tables_charged_and_reclaimed`,
  `capacity.fork_costs_the_pool_only_its_nodes`,
  `capacity.death_returns_charges_to_pool`).
- [[inv-i31]] — by construction: one address space, one `context_id`.
- [[inv-i12]] / [[inv-i44]] — the eager-`ANON` share is sound only because
  the CEILING is permanent. `SYS_BURROW_PROTECT` exists since B-1a, so
  "read-only now" no longer means "read-only forever"; the share keys on
  `vma_prot_max`, which nothing raises. EXEC is never a protect target, so a
  shared read-only mapping cannot become executable through a raise either.
- [[inv-i44]], second half (B-1a) — one clone per source Burrow, so the
  per-page share count equals the number of address spaces holding the page
  (`ShareIsHolderCount`); the cursor is cleared before the source lock drops on
  every outcome.
- [[inv-i5]] and [[inv-i34]] — MMIO and DMA VMAs are refused by the fork
  at any prot, so a child never inherits a second mapping of a device
  window.

## Error paths

Allocation failures return NULL having freed what they got, and callers
roll back exactly as they did for the old page-table create. The clone
discards a partial child **wholesale**: the last unref drains its VMA
list, which drops every mapping ref, which frees every Burrow the call
cloned, which puts back every COW share it took — which is why every
failure inside simply returns `false` with no bespoke unwind.

Charging failures are `-ENOMEM` to the caller. Resident shared pages are
charged to the child *as well as* the parent — each address space maps
them, so each counts them, the Linux RSS reading. That over-counts
physical memory between the fork and the break, **in the safe direction**:
the fork fails up front rather than the break OOMing later, when there is
nowhere good to put the failure.

The COW layer **extincts rather than guesses**: a zero count in `get`,
`put` or `break_is_sole` means some site put a page into an anon slot
without establishing it, and continuing would compute a free decision from
a previous owner's value. `cow_page_get`'s overflow check is a drift alarm
— it needs 2^32 address spaces sharing one page, which `PROC_CHILD_MAX`
and the I-32 axes bound far below.

## Performance

`alloc`/`ref`/`unref` are O(1) plus a page-table create/destroy. The clone's build
inserts each child mapping after the last one built (`vma_insert_after_in` through a
tail cursor), so the whole clone is linear in region count, plus the resident pages each
Burrow clone shares. It was not linear before 2026-11-14: each child
mapping was a `vma_insert_in` walk from the head of the child's list, so a
clone of N regions visited about N^2/2 nodes -- some 2x10^9 at
`PROC_VMA_MAX` (65536), an estimate never measured -- while every thread
asking for the parent's lock waited (audit round 37 P2-1; OPEN-BUGS
2026-11-14T17:55:58Z). `cow.clone_builds_in_order` pins the build at zero
walk steps. The parent's lock is held for 256 mappings, pages or index nodes at a time
(2026-12-26; times under "The copy goes in pieces").

The counter CAS loops are uncontended in the common case. The COW lock is
held for a single compare; contention exists only between concurrent
breaks.

`addrspace_table_from_stock` counts a page table in `pgtable_pages` and leaves `page_count` alone: the table is one of a
commit's pages, whose charge the space made before (2026-12-26, [[sub-kernel-mm-phys]]).

## Prosecution

What a change must re-establish:

- **the clone's phase order** — uninstall before share, flag after
  success. Reordering either is silent cross-address-space corruption;
- **that the two passes agree on `vma_is_cow`.** Pass 1 uninstalls and
  pass 3 flags; a predicate that drifts between them leaves a range
  flagged but not uninstalled, or the reverse. The test is written once
  for exactly this reason;
- **the unpublished-`dst` argument**, if anything publishes the child
  earlier;
- **the CAS loops' two properties** (re-decide, and the clamp inside);
- **the ESTABLISHED-NEVER-INHERITED contract** — a new site that puts a
  page into an anon slot without `cow_page_set_sole` extincts at the next
  break, which is the intended loud failure, but the fix belongs at the
  new site;
- **the drop-after-copy ordering.** Dropping first and taking no pin is
  `BUGGY_TEARDOWN_NO_PIN` and is a use-after-free.
- **that the pool is decided at the allocation, never here** (B-1a' round-1
  close). A user page minted by a bare `alloc_pages` instead of
  `alloc_user_pages`, or a `PG_USER` page freed at another order than it was
  allocated, drifts the machine-wide count in the loosening or the tightening
  direction respectively; both are silent ([[sub-kernel-mm-phys]]
  Prosecution). This file's counters bound one space; they never touch the
  pool.
- **that no death return comes back.** `addrspace_unref` returns nothing to
  the pool; the drain's `free_pages` calls do. A return added here would
  double-return (the pool drifting below what is held, the loosening
  direction) -- `capacity.death_returns_charges_to_pool` asserts the pool
  exact after a death, tables included.
- **that the table pair stays symmetric with the MMU.**
  `addrspace_charge_table` runs before `alloc_user_pages` and
  `addrspace_uncharge_table` after `free_pages` ([[sub-kernel-mmu]]
  `user_table_alloc` / `user_table_free`); a table freed by any other path
  (`proc_pgtable_destroy` at death) returns its pool charge through
  `free_pages` and leaves `page_count` to die with the space, which is what
  every other page does.
- **that `id` is never reused and never 0.** The charge record's claim
  compares it; a recycled id would let a successor space claim a predecessor's
  refund -- the pid bug (audit F4) in a new coat.

## Seams

- **Readers wait on the space's lock with interrupts off.** Two /proc readers take it while
  holding `g_proc_table_lock` (`format_maps`, the mem copy). A fork's copy made them wait for as
  long as it was, until it went in pieces; what is left is the longest hold any call has.
- **A per-page hashed lock array** for [[lock-cow]], recorded and
  deliberately not taken now: contention is only between concurrent
  breaks, each holding the lock for a single compare.
- **Writable eager-anon cannot be forked.** The refusal is correct rather
  than provisional — one indivisible buddy block has no per-page ownership
  — but it is a real reach limit, and the fix is to make eager anon
  page-granular rather than to weaken the check.
- **The fork clone's nodes were uncharged** (B-1a'; found by the chunk's
  self-audit and, independently, by the documentation pass; FIXED in the
  chunk; since 2026-12-26 the copy charges each piece as it makes it). The child was charged the
  resident count, and its later takes refunded the nodes anyway, so its
  `page_count` and the pool dropped below what is held -- the loosening
  direction, by the node count of each touched lazy Burrow per fork. One call
  (`burrow_lazy_footprint` for `burrow_lazy_resident_count`) closed it;
  `capacity.fork_clone_charges_pages_and_nodes` counts the nodes across a
  fork and its RED (`noclonefootprint`) is the bug itself
  ([[sub-kernel-pagemap]]).
- **The pool's counters are u32 pages** (16 TiB), clamped at
  `capacity_init`; a machine above that reads a smaller pool than it has.

## Caveats

- **Nothing bounds how long a fork waits for a moment without a hold.** The first in turn looks
  once a tick, and no hold tells it that it ends. Threads that take caught notes one after
  another on other CPUs, or exit with a thread-id word, each hold copies off for a few
  microseconds; a look that falls into one costs a tick more, and the forks behind wait
  too. Before 2026-12-26 the last hold's end woke the fork, so it tried at each. Two things make
  this bearable: the holds are the program's own, and a hold is short beside a tick
  (audit round 40, F4).
- **A fork whose thread gets no CPU holds up every other fork of the space**, those of another Proc on it
  too, whether it copies already or is only the first in turn. Two threads of the INTERACTIVE
  band that compute on its CPU can bring that about for a NORMAL one; it is what the bands
  do to any lock that sleeps.
- **The header states a lock precondition the implementation explicitly
  documents as corrected — three times, and the correction sits three
  lines below one of them.** `addrspace.h` says the lock "guards the three
  I-32 counters below so they stay EXACT", that all three "are
  charged/uncharged under `lock` so they are exact", and — at the
  declaration of the six operations — "**PRECONDITION: caller holds
  as->lock**, which is what makes each cap EXACT". `addrspace.c` opens the
  same six functions with "All six are CAS loops, so they are correct with
  **no lock held**", names the live call site that holds none, and states
  the resulting property is a floor. `burrow.c` repeats the header's
  version at its own call site, and `proc.c` carries **both**: a block
  comment saying the precondition "is unchanged and still belongs to the
  caller", immediately above a function whose own comment says
  charge/uncharge "cannot assume a lock". The declaration site is where a
  new charge site's author and an I-32 auditor both read, and the drift
  makes the review criterion wrong in *both* directions — a lock-free site
  looks like a violation, and the overshoot the implementation documents
  looks impossible. Tracked as task #165.
- **`proc_page_charge` — the wrapper the header calls "what ordinary code
  calls" — takes no lock.** So most real charge sites do not satisfy the
  stated precondition, correctly.
- **The three counter axes are not three per-space caps.** `page_count` is
  bounded by the per-space `page_budget`; `vma_count` and
  `shared_map_pages` are bounded by the *global* `PROC_VMA_MAX` and
  `PROC_SHARED_MAP_MAX_PAGES` constants. Only the page axis got shape (A), and
  on the shared-in axis a waterhole's mapping alone, which must also fit the
  space's `page_budget` (`addrspace_charge_waterhole_map`, B-4 audit round 1:
  a Proc can make that memory itself, map it and close it),
  so a reader who generalises "the cap lives beside the count" to all
  three will not find the other two.
- **`addrspace_ref_count` is answerable only by a caller that can argue no
  new reference can appear.** A dying Proc can argue that; a live one
  cannot. Using it to decide whether a concurrent sharer may appear is a
  race, and the header says so.
- **The `FILE`-writable refusal is fail-closed on a shape that cannot
  occur.** REVENANT's dispatch gate admits only non-writable segments, so
  the check guards against a future loader rather than a present path —
  a different guarantee from one this file enforces today.
- **Do not rename the `AddrSpace` fields by grep.** Two of the seven names
  are overloaded elsewhere in the tree — `page_count` is also a `struct Burrow`
  field and `context_id` is also a `psci_cpu_on` parameter — so a blind rename
  hits unrelated code. The L-1 field-move was done compiler-driven instead:
  delete the fields from `struct Proc` first and let every now-broken reference
  surface (measured at the time as 239 sites, all genuinely on `struct Proc`,
  zero false positives).

## Tests

`kernel/test/test_addrspace.c` — `addrspace.a_block_goes_back_with_the_last_mapping` (a sealed block in three pieces, its
payer, four children and a grandchild: who gets what back and when) and
`addrspace.a_region_shared_out_is_paid_for_to_the_last`; `addrspace.alloc_shape` (a fresh space has
`ref == 1` and an empty VMA list), `addrspace.refcount` (ref/unref arithmetic;
the last drop frees), `addrspace.kproc_has_none` (kproc's `as` stays NULL),
`addrspace.charge_helpers_refuse_without_as` (the six I-32 operations fail
closed on a kernel-only Proc), `addrspace.proc_alloc_in_shares` (an
`RFPROC|RFMEM` child shares the parent's space), and
`addrspace.share_drains_at_last_ref` (the VMA drain runs at the last unref, not
the first death — the L-3 fix). `kernel/test/test_proc_pgtable.c` has the tables of a Proc from
its making to its end; `proc.ttbr0_swap_smoke` compares the roots and the ASIDs of two children, and
holds each until the other has recorded: a Proc gives its tables back as it ends, and the next one may
get the very page. `cow.clone_builds_in_order` (`test_cow.c`):
a parent of 64 alternating lazy and guard mappings clones to a child whose
list is the parent's, in order, with every back link right, and the clone's
inserts walk no node; the control is an ordinary insert above the child's
mappings, whose walk visits every one of them. The COW break's two arms are pinned by
[[spec-cow]]'s buggy cfgs and exercised at runtime through the fork path.

B-1a (`kernel/test/test_protect.c`, [[sub-kernel-protect-witness]]):
`cow.clone_dedupes_split_pieces` (a Burrow split into pieces is cloned ONCE
per fork; every page has exactly two holders; the child is charged once),
`cow.clone_refuses_eager_anon_with_writable_ceiling` (an eager mapping
protected down to R is NOT shared; one whose ceiling is R is), and
`protect.cow_split_then_break` (a protect on a forked mapping cuts it soundly:
the child's break on a page in one piece copies, the parent's page is
untouched). The `nodedupe` sabotage -- a clone per VMA again -- fails exactly
"each page has exactly TWO holders, not one per piece". The three new
counterexample cfgs are [[spec-cow]]'s.

B-1a' (`kernel/test/test_capacity.c`, [[sub-kernel-pagemap]]):
`capacity.default_is_free_ram_minus_reserve` (the reserve and pool formulas; the
default budget and the hard maximum are the pool; a fresh Proc and its space
carry it), `capacity.pool_refuses_users_keeps_tcb` (with the pool parked at K
pages a user Proc far below its own budget is refused at exactly K, the TCB is
not, every charge returns), `capacity.death_returns_charges_to_pool` (a Proc
dying with pages, nodes and an eager region returns all of it) and
`capacity.replace_window_releases_orphans` (through `burrow_map_fixed`).
`test_resource.c`'s cap tests run on a NARROWED budget (`proc_alloc_in(NULL,
4096)`) because the default is now a figure every live space draws on, and its
spawn-resolve test exercises the raise from a narrowed parent -- the only
parent a raise can matter to when the default is already the maximum.

## Kernel descriptor pins (AS-2a)

Kernel pins retain the exact account and page-table storage, not arbitrary VMAs.
Only the last owner runs the potentially sleeping FILE-mapping drain, before
releasing its total reference. Concurrent unpins cannot free that reference out
from under the drain. A single final-total atomic transition controls destruction;
no independent pair of zero tests can free twice. Pins cannot create an owner
from an ownerless descriptor, install TTBR0 or translate user addresses.
Independent Burrow references keep registered I/O buffers alive. The existing
no-CPU-under-old-ASID requirement remains at final owner teardown.

Proc authority-image join/stamping and last-driver quiescence, plus spawn budget
stamping, count owners. Retirement is not another process sharing authority.
The current accounting cap stays in force; this prerequisite is not the approved
replacement shared-memory account hierarchy. Ownerless legacy counters may retain
non-admitting residue until final descriptor destruction.

The host fixture (`tools/test-addrspace-lifetime.py`) compiles the actual
declaration and lifecycle, the release/destroy pair with it, and the actual
`addrspace_quiesce_mapped_devices`; allocator, VMA drain, page-table destruction
and the device resets are host doubles, and its VMA list is real nodes the walk
can follow. The drain double has the kernel's external linkage, so a mutant
that removes destroy's only drain still compiles and meets its assertion; so
does the double for `burrow_payers_lapse`, which refuses a lapse after
the last lifetime drop (it compares the space against the last pointer the
`kfree` double freed, and so refuses before it would read freed memory); the
cases count one lapse to each destroy and, after their own drain checks, see
it stamped after the drain. Three mutants are
the lapse's: none, before the drain, after the lifetime drop; the missing one
also runs on the release/destroy case alone. Its mutants carry the last-owner/last-pin counterexamples onto the
split: a release that drains while another owner remains, a destroy without its
drain or with its lifetime drop first, a last-owner release that drops the
lifetime destroy still needs, a release that calls itself last one owner early.
Two more are the devices': no quiesce, and quiesce after the drain. A direct
case drives `addrspace_release` and `addrspace_destroy` apart and observes the
interval between them: the space ownerless and still held by the last owner's
lifetime reference, its mappings and devices untouched, a pin dropped inside
the interval freeing nothing, then destroy stopping the device before the drain
and freeing once. Its controls: a release that tears down early (the device
quiesce moved into release), which only this case can see; and, run on this
case alone, a last release that drops its lifetime and a lifetime drop that
frees under a live reference (the kernel's own drain-before-free extinction).
Each mutant is killed by its named assertion, ordinary and under ASan/UBSan. Native
process/device/refund tests are recorded in ASYNC-SERVICE-SELF-REVIEW.md. Source
extraction excludes clone/MMU code; existing COW/capacity models do not model
this descriptor-pin distinction.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

## Private ring sharing and fork exclusion

Private-ring admission and addrspace_try_ref serialize under the AS lock.
Only one process owner may start a guard; any outstanding guard refuses another
owner. Each guard owns a kernel descriptor pin until local retirement, including
after last-owner mapping drain. proc_alloc_in handles refusal through ordinary
unpublished rollback. The count uses former padding: sizeof AddrSpace remains80.
Native Proc/COW tests and actual-source ASan/UBSan concurrency/mutations qualify
the helpers; private runtime consumers remain pending.

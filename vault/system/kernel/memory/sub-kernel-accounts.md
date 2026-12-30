---
id: sub-kernel-accounts
type: sub
title: "Memory accounts -- the durable tree and its physical ledger"
parent: moc-kernel-memory
code: [kernel/account.c, kernel/include/thylacine/memaccount.h, kernel/pressure.c, kernel/include/thylacine/pressure.h, kernel/test/test_account.c, kernel/test/test_account_own.c, kernel/test/test_pressure.c]
audit: hard
guarded-by: [inv-i7, inv-i32]
validated-by: [prose, spec-pressure]
locks: []
hazards: []
abis: []
design: ["docs/SHARED-MEMORY-ACCOUNTING.md"]
created: 2026-11-03
updated: 2026-12-29
---
## Purpose

Say who paid for every page a user induced, in a tree that outlives the Procs that
used it, and refuse what would go past a limit that somebody set in that tree. The 128 MiB
limit on shared mappings can only be replaced once this is known to be exact.

## Contract

MM-1 and MM-2's steps (a) to (e) booted; step (f), `account_admit`, and `account_within` have not yet. `docs/SHARED-MEMORY-ACCOUNTING.md`
section 14 is the as-built statement; sections 3 and 4 are the design it serves.

- Every buddy block the capacity pool counts, and every DMA block, carries a sponsor on
  its head page from allocation to free. The sponsor is never NULL. A buffer that a voucher pays for has
  none until its handle stands, inside the one call that makes it. The memory that a board keeps for its
  devices is in no block and on no account ([[sub-kernel-devmem]]): nobody who paid for a piece could ever be
  paid back. On such a board the tests here ask a surface (`test_paid_buffer`). Pages that are set aside,
  since a device may still write there, leave their account and stay taken; those of the pool are
  counted by `capacity_pool_aside`.
- A charge is the whole block, including the buddy's rounding.
- `account_pool_share()` equals `capacity_pool_charged()` except while a block is landing
  or leaving. `account.ledger_reconciles_with_the_pool` checks that at three instants,
  `account.the_ledger_is_the_pool_at_the_end` after all other tests, and
  `capacity-probe` on the live machine, where every class of page is held. Pages of the pool that are
  set aside are on no account and in the pool for good, so the share has them added. Without that the two
  stayed apart from the first such buffer on (S29-778), and only the probe saw it.
- ALLOC is the sponsored blocks that exist, and the pool is the PG_USER blocks plus thread
  pages: `account.blocks_that_exist_are_the_ledger` walks the frames to say so.
- A block freed at the wrong order refunds its own order to the ledger and the caller's to
  the pool. Giving both the caller's would leave them equal and the fault invisible.
- An account lives until the last of its Procs, threads and blocks has gone, so an
  orphan stays charged to its ancestors. Its parent never changes.
- A Proc's account never changes, and a fork inherits it, so no fork resets anything.
- `account_query_fill` reports bytes and decides nothing. `SYS_ACCOUNT`'s query and
  `/proc/<pid>/account` both render it, so they differ only by when they read.
- An account's control is a `KOBJ_ACCOUNT` handle in the Proc that made it, and it goes
  nowhere else ([[sub-kernel-handle]]), and an exec closes it whatever its flag says. A spawn
  tail names the handle and the incarnation, as an operation's record does; an incarnation
  that is another account's answers `-ESTALE` in both (operator vote 76), and 0 on a handle
  `-EINVAL` ([[abi-memory-account]]). `SET_LIMITS` needs the handle, so nobody adjusts the
  account they are charged to.
- `account_set_limits` replaces every class or none, and refuses a figure above any
  ancestor's. A limit refuses a voucher ([[sub-kernel-voucher]]) and a claim ([[sub-kernel-retention]])
  past it, and what a program allocates for itself: `account_admit`, from `alloc_user_pages_for`,
  `dma_create_body` without a voucher, `thread_new` and `account_child_as`. The caller sees what it sees
  when the pool is full. Where none was set nothing is refused, whatever the query shows there.
- A limit does not bind the pages of files, which are the system cache's whoever faulted them in, nor what
  a user's 9P session caches ([[sub-kernel-larder]]), which is the system cache's too. It binds the
  session itself (`p9_session_charge`). What the session's tables grow by is counted on the account and no
  limit is asked (`alloc_user_bytes`): they grow under the client's lock ([[sub-kernel-ninep-session]]).
- Whoever holds an account's control cannot be debugged: `sys_account_child_for_proc` seals the caller
  `NOTRACE` before the handle stands, because a program born under the child has its principal and
  may have its capabilities, and would have the limit lifted.
- `account_within(a, top)` says whether `a` is `top` or below it, by the chain that never changes, with no
  lock. The debug gate's owner axis asks it, so a program debugs nobody beside or above its own account
  (I-39, [[sub-kernel-devproc]]).
- A limit has a level, NORMAL, WARNING or CRITICAL, and an account reads the levels of the limits that bound
  it. The query's `level`, `limiting`, `headroom` and `reclaim_target` speak of one of them: the highest
  level, and among equals the least room; the pool speaks as ALLOC. `generation` is the account's own count of
  the looks that found one of those levels changed, a refusal it hears of, or a limit come or gone. It is never
  0, rises by one, and never comes back to an earlier value.
- `account_poll` is POLLIN while the generation is not the one that the last query through the same
  handle returned (`account_seen` on its `struct account_reader`) and that query is 10 ms old. A poll that is too early names the time
  (`poll_waiter_due`) and ends then, so a watcher makes at most one turn of poll and query in 10 ms, whatever the
  account it watches does. A change that lands before or while the poller goes to sleep wakes it.
- **A program watches its own account** (`ACCOUNT_WATCH`, vote 5 of 2026-12-26). `struct account_watch` is the object of a
  `KOBJ_ACCOUNT_WATCH`: a reference to the account and a reader of its own, so programs charged to one account, and
  login with the control, each hear of a change however the others read. The kind is what keeps it from being control:
  the operations and the spawn tail that want control ask for `KOBJ_ACCOUNT`. It costs a `CLASS_META` page as a child does
  (`meta_new`, `meta_free`), and seals nobody. `pressure.a_program_watches_its_own_account` makes two through the call,
  beside the control, and asks each of them.
- `account_query3_fill` adds the room of each class, `struct tightest`'s `each`: the figure `look` reads for the levels, and
  for a class that reaches the pool never more than the pool has left. `account.query_v3_has_the_room_of_each_class`.
  A driver's DMA is on the ledger and not in the pool (`account_unpooled`; what a program claims of it goes into the pool,
  `account_block_pooled_locked`), and where no limit is set `look` asks the pool alone for `CLASS_ALLOC`, so it takes nothing
  off anybody's room: `account.room_is_not_less_by_what_no_pool_pays` (S29-628; until 2026-12-26 `room` and `headroom`
  were too small by all of it, 8.6 MiB in a graphical session, and Halcyon refused images there was memory for).
- A child costs its parent one `CLASS_META` page and the pool one page, until its last
  reference goes.

## Mechanism

`alloc_user_pages` sponsors a block to the current thread's Proc's account;
`alloc_user_pages_for` names one. `free_pages` is the one way off, as it is for the
pool: `account_release_block` refunds the chain and drops the block's reference, before
PG_USER is cleared, because the ledger reads that flag to tell pool pages from raw ones.

File pages take the static system cache account, on both the single and the cluster
fault paths, so a shared binary's text is not whoever faulted it first. A thread's pool
pages are `CLASS_META`, recorded on the thread with a reference, because the thread's
reaper can run long after the charge. kproc's threads cost nobody, as they cost the pool
nothing.

A Proc is placed under an account only at birth: `rfork_spawn_under` sets `child->account`
before the child is published ([[sub-kernel-proc]]), from a handle named in the spawn's
`SPAWN_EXT_ACCOUNT` tail ([[sub-kernel-syscall-dispatch]]). Login makes the session's account
([[sub-stratum-session]]) and joey the resident services' ([[sub-stratum-boot]]).

Beside its classes an account counts 9P fid slots in `fids`: its own and every
descendant's, in slots, outside the pool and the four classes (SHARED-MEMORY-ACCOUNTING
section 15). `account_fid_charge` and `account_fid_refund` move one slot up the chain and
pair as a page charge does, so a refund past zero and an account dying with slots counted
go to `account_unpaired`. Section 15 charges every walk with a Proc, an exempt Proc's too
(vote M96), and the count refuses nothing before FT-3b. `ACCOUNT_QUERY` version 2 shows it
(vote M97): `account_query2_fill` is the version-1 fill followed by the triple, `used` the
subtree's slots, `reserved` 0 and `limit` `ACCOUNT_LIMIT_NONE`. `account_record_version`
gives the version each operation's record size carries and `account_rec_hdr_ok` holds a
header to it, so a version-1 caller still gets exactly its 168 bytes ([[abi-memory-account]]).

**Levels (MM-3a, `kernel/pressure.c`).** `look` judges each class at its nearest limit, and the pool where a
RAM class met none. It adds up those levels' counters and the account's `refused`, and compares the sum and
`reads`, which names the levels, with what the last look left: if either differs the generation rises by one.
Each counter only rises, so an equal sum over the same levels is an equal every one. It runs in a query and in
each pass of a poll.
`account_set_limits`, `account_reserve`, `account_unreserve` and `account_sponsor_reserved` judge too, since
they move the limit or what is reserved. `pressure_judge` sets the level by section 8's fractions and leaves
two thresholds, `rise` and `fall`, in terms of `used` alone, and then reads `used` once more against them.
The pool's level is judged by `capacity_judge` ([[sub-kernel-mm-phys]]), for its charged pages less those that a
cache gives back, both of which are in one word (`pressure_less_spare`), and `look` answers the pool's room and `reclaim_target` by the same difference (S29-747,
2026-12-28). The spare pages are on the root's ledger too, which bounded an account without limits until 2026-12-30: `look` took
them off there, and since the ledger and the pool move a step apart it could answer too few pages (review TTTT). Each page of the
ledger is in the pool or no pool paid for it, and `account_reserve` charges the pool too, so for `CLASS_ALLOC` the pool's own room is
all there is to ask (`account.room_is_not_less_by_what_a_cache_holds`, `account.query_reports_bytes_up_the_chain`). A program is told of no shortage that its next request would end.
`charge`, `account_refund` and the two retention halves compare what they leave with one threshold a level.
Whoever crosses takes it down by compare-and-swap (0 is down) and sets `g_due`, and `pressure_deliver` calls
the teller, a kproc thread, which clears `g_due`, walks the one list of all who poll an account, and rests 10 ms.
So an unwatched level is told of once, and nothing is told while a threshold is down.

A limit's refusal is counted at the level that refused, for everybody who reads it, and in the asker's own
`refused`, since a nearer limit may hide that level from it (`limit_refused`), in `chain_fits` here and
`unit_claim` in [[sub-kernel-retention]]. `account_refused` counts in the asker's `refused` alone, for the pool's
refusals and the buddy's: `alloc_user_pages_for`, `account_reserve`, `thread_new`, `account_child_as`,
`dma_create_body` and `sys_allocate_funded_for_proc`. So no account above, beside or below hears of those. A limit
that comes or goes counts at its level too, and is told.

## Data structures

`struct MemoryAccount`: incarnation, parent, refs, depth, `used[ACCOUNT_CLASSES]` in
pages, `limit[ACCOUNT_CLASSES]` in bytes with `ACCOUNT_LIMIT_NONE` for unset, `fids` in
slots, a `struct pressure` (level, counter, two thresholds) for each class, `refused`, `generation` with the
`heard` and `reads` of the last look, and `control`, a `struct account_reader`: the generation last read through the
control handle, and when. Each level's `used` and `fids` include its descendants'. The root and the system cache are
static, with incarnations 1 and 2, and start with a reference nothing drops.

`struct page` keeps its 48 bytes. `holder` is a union of `slab_cache` and `sponsor`, and
the flags say which: PG_SLAB or PG_SPONSORED. A slab comes from `alloc_pages` and is
never sponsored. `struct Proc` gained `account`, and `struct Thread` `pool_sponsor`.

**Reserved (MM-2c).** `reserved[]` is what vouchers have set aside ([[sub-kernel-voucher]]), on the
account and each ancestor, and it is no room for anybody: `account_reserve` counts it with `used`
against every limit that somebody set on the chain, and the query's `headroom` leaves it out. An unset
limit is not asked, and the pool's size does not stand in for it, because `used` has device blocks that
never came out of the pool. The pool is charged beside it (`capacity_charge`, so it reclaims and refuses
as for any other page) and holds the charge until the pages are given back or their block is freed:
`account_sponsor_reserved` takes a block's pages from reserved to used in one hold of the tree lock and
marks the block `PG_USER`. The limits are asked before the pool, so while a full pool reclaims for one
reservation another under the same limit can be refused for room that nobody takes in the end. `account_pool_share` counts what is reserved, so the ledger still equals the pool. An account that dies with
pages reserved is counted in `account_unpaired`.

## Concurrency

A charge on a chain where nobody set a limit takes no lock. The walk up needs nothing, for
`incarnation`, `parent` and `depth` are immutable once the account can be reached, and depth bounds it. `refused` is
counted with no lock and before it is told; `generation`, `heard` and `reads` change under the tree lock alone. `used` is sequentially consistent since MM-3a, as are the thresholds: a charge writes `used` and
reads a threshold, a judgement writes the threshold and reads `used`, and one of the two has to see the other. That
second look is the last line of `pressure_judge`, which reads the count itself, so no judgement can be without it.
Whoever moves a count compares what his own step left, never what he read before it
([[spec-pressure]], `pressure.a_charge_beside_a_judgement_is_not_missed`).

`level` is under the tree lock, which stays a leaf: what is told under it is delivered by
`account_tree_unlock`. `pressure_deliver` is a `wakeup`, so any lock may be held but a run queue's. That matters
because a refund comes from any caller of `free_pages`; the resume path that frees a dead thread has dropped
the run queue's lock before (`sched_resume_tail`).

A charge on a chain with a limit is made under the tree lock, in one hold with the question, and so is
a reservation: neither can take room that the other saw. It lands under whatever the allocator's caller
holds, `as->lock` in a fault, and that is the one lock the tree lock may be taken under (section 6's
exception, operator 2026-12-25). A caller that holds any other lock has `account_admit_unlimited`, which takes
none and refuses where a limit is set (a 9P session's tables, [[sub-kernel-ninep-session]]). One that can do
without the memory has `account_admit_quiet`, which asks the same and tells nobody of a refusal. `account_has_room` asks and
charges nothing, for a caller with something slow to do between the question and the charge (`user_pages_pay`, [[sub-kernel-mm-phys]]). The first is also how
`account_admit` charges a chain with no limit: with
preemption off and this CPU's count in `g_admitting` odd, it looks for a limit (`bounded`, a bit a class) and
charges. `account_set_limits` announces a class's first limit in `bounded`, drops the lock, waits until no CPU
is still in a charge that it was in at the announcement (`await_admitting`), and only then sets it. A full
fence on each side orders count against announcement. Whoever takes an announcement away counts it in
`withdrawn`, and the waiter announces again (`account.a_late_limit_counts_what_was_on_its_way`). So a charge
without a limit changes no level, and the word that it passes on is another's. Until
2026-12-25 a late charge was taken back instead, and could refuse another that fitted. A refund takes no
lock: it can only make room. Two programs with an account each under one limited parent, drawing on its room in all
three ways from two CPUs, is `account.siblings_share_one_limit`.

`g_account_tree_lock` guards `limit`, `reserved` and the levels, and the records of [[sub-kernel-retention]], which takes it
through `account_tree_lock`: `account_set_limits` and `account_query_fill`
take it, a leaf with IRQs masked, and `format_account` reaches it under `g_proc_table_lock`.
Holding it across every class and every ancestor is what orders a limit with an ancestor
lowered at the same moment.

A reader of the ledger and the pool can see them a moment apart, because `free_pages`
returns the two in sequence. The reconcile test retries until the pool holds still.

## Invariants enforced

[[inv-i32]]'s bound on a subtree of Procs, where somebody set one. Everywhere else the pool and the
budgets enforce it. [[inv-i7]] decides when a page can go; the ledger only follows.

## Error paths

`account_child` answers NULL past `ACCOUNT_MAX_DEPTH`, when a limit on `CLASS_META` or the pool refuses or when
memory is short, with no reference kept and no charge left. An allocation that fails charges nothing and keeps no reference. A
refund past zero is counted in `account_unpaired` and goes no further up; an account dying
charged and a block freed at the wrong order are counted there too. None stops the kernel:
a figure that is too low lets an account have more than it should, which harms no memory. The
test runner reddens the test during which one happened.

## Performance

Two relaxed atomics per level per allocation, with a tree at most 16 deep, beside a page
zero, and since step (f) one relaxed load per level before them, which is not measured. MM-3a makes the
counter's update sequentially consistent and adds an acquiring load per level; not measured either. A chain with a
limit adds one hold of the tree lock. The page struct does not grow. `cpubench faults` measured MM-1a and MM-1b on HVF, medians
of 12 sets: +7.2% one thread, +10.8% threads of one space, +4.1% separate spaces, with a
tree of one level. A session's chain is one level deeper, and that is not measured.

## Prosecution

Round owed; see the row in `docs/AUDIT-TRIGGERS.md`. Questions for it: a block freed at
another order than it was allocated at; `flags` overwritten between alloc and free; a
page reaching `free_pages` after its sponsor died; a kthread working for a Proc charging
the root; and whether `account_unref`'s free is safe under every lock a `free_pages`
caller can hold, which MM-1c makes a production path.

A test of two CPUs against each other must not count on their taking turns: a hypervisor with one real
CPU for both stops one of them wherever it waits, also with the page in its hand (S29-531, red once).
`account.one_page_has_one_owner` goes by rounds in which each has the page, and
`account.siblings_share_one_limit` begins with a page for each. The first runs at most a second and says so
when that was fewer than its 20000 rounds, since a fault that wants many is then not found. The second
says so when the two never had a turn beside each other.

## Seams

`kernel/test/test_mm0_holders.c` still pins today's limits: [[sub-kernel-retention]].
`CLASS_RETAIN` is charged by `account_retain_charge`, one level at a time under the tree lock,
because the claim walks the chain itself. Its holders are listed in [[sub-kernel-retention]].

## Caveats

1. A page table is sponsored by whoever faulted it, which is right: it dies with that
   space. A FILE Burrow's map nodes are the system cache's, through `pm.node_sponsor`.
2. A kernel thread's Proc is kproc, whose account is the root, so user pages that one took for a
   program without naming that program's account would pass its limits by. None does today: the
   console manager, the 9P poll pump, the Weft reaper, the Loom retirer, the 9P closers, a ring's
   poll thread and a private ring's executor were read on 2026-12-25 and reach no caller of
   `alloc_user_pages*`. In a test kernel `account_current` counts a kernel thread that asks (the
   boot thread and the suite's own threads aside), and the runner fails the test it happened in
   (`ACCOUNT-UNNAMED`; the control is `account.a_kernel_thread_names_the_payer`). What these
   threads take with `kmalloc` is on nobody's account: caveat 3.
3. `kstack_alloc`, `proc_pgtable_create` and slabs are not sponsored. The thread's stack
   is in the ledger through its pool pages; the rest are section 12's metadata rows.

4. A class's `limit` reads its nearest limit, the account's own or an ancestor's, and `headroom`
   reads each class up to that limit, and the pool only for a RAM class that
   met none (vote 65). No account has a limit today, so what the rest of the machine holds
   shows in every query. An account with a limit in each RAM class sees only itself, and then
   its room can exceed what its ancestors or the pool have left. What a diorama Proc reaches
   is still to be measured (vote 59).
5. If an account's creator exits, nobody can change its limits. They stay as they are.
6. `headroom` can read high, by caveat 4. MM-2 must not admit on it, and its refusal has to
   read every ancestor and the pool.
7. A DMA create that fails part way releases its blocks' charges through `dma_free_blocks` and the
   rest itself. `HW_FAULT_OOM_LATER` refuses its second block, and
   `account.own_device_memory_is_asked_whole` reads the ledger after it.

## Provenance

MM-1a and MM-1b, operator votes 47 and 48 for the interface they serve. Written while the
mac was queued, on top of an unbooted AS-4. MM-1c, votes 58, 59 and 65.

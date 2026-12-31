---
id: sub-kernel-mm-phys
type: sub
parent: moc-kernel-memory
title: "The page allocator — phys bootstrap, buddy, per-CPU magazines"
code: ["mm/phys.c", "mm/phys.h", "mm/rammap.c", "mm/rammap.h", "mm/ramtree.c", "mm/ramtree.h", "mm/buddy.c", "mm/buddy.h", "mm/magazines.c", "mm/magazines.h", "kernel/include/thylacine/page.h", "kernel/test/test_phys.c", "tools/test-ram-map.py", "tools/host-tests/ram-map.c", "tools/test-board-ram.py", "tools/test-ram-trees.py", "tools/host-tests/board-ram.c"]
audit: hard
guarded-by: [inv-i32]
validated-by: [gate-smp, spec-capacity, spec-pool-counts, gate-magazines-tsan]
locks: [lock-buddy-zone, lock-magazine-set]
created: 2026-08-01
updated: 2026-12-31
---

## Shared-memory accounting review

The user-pool charge applies to alloc_user_pages/PG_USER backing. The current
DMA weave/GPU BO constructor dma_create_body uses raw alloc_pages, so those
buffers are not included by that tag path. The proposed durable-account and
reserve-classification replacement is in docs/SHARED-MEMORY-ACCOUNTING.md;
it is an approved design, not installed enforcement. Existing pool semantics and
the separate shared-map floor remain in force.

## Purpose

Every physical 4 KiB frame that is not the kernel image, the
struct-page array, the DTB blob, the initrd, or low firmware. Three
layers in one subsystem: `phys.c` is the DTB-driven bootstrap and the
public API (`alloc_pages`/`free_pages`/`kpage_alloc`), `buddy.c` is
the canonical Knuth split/merge machinery, `magazines.c` is the
per-CPU hot path in front of it. No numbered §28 invariant names this
layer; its obligations — allocation correctness and SMP soundness —
are the un-numbered floor everything above stands on, and the audit
table lists it as a trigger surface in its own right.

## Contract

- `alloc_pages(order, flags)` → `struct page *` or NULL (OOM /
  order > `MAX_ORDER` = 18). Magazine first (a single page, order 0, only),
  buddy fallback, and before a refusal one last try with every CPU's
  magazines back in the buddy, unless the caller said `KP_NOWAIT`: it can
  do without. `KP_ZERO` zeroes via the direct map what is not clean
  (`PG_CLEAN`, below) and then
  `dsb ish` (F5) so a second CPU mapping the same PA through a
  different VA sees zeroes. `KP_ZERO_LATER` is for a caller that zeroes the
  block itself, in pieces, by `pages_zero`, and writes to none of it before
  that (`burrow_create_anon`): the pages go on saying what they are. No flag asks for memory that a device can reach:
  `KP_DMA` promised it, nobody read it, and it is gone (2026-12-28). Pages come
  from anywhere below 16 GiB behind the first bank. Where a board's devices do
  not reach all of it, a driver's buffers do not come from here at all, but
  from [[sub-kernel-devmem]].
- `pages_set_aside(p, order)` — for pages that nobody may have again, since a
  device could still go there: whoever paid for them pays no longer, and
  they stay taken. They are not zeroed and never come back.
  A block of the user pool stays in the pool's count: the pool has no other
  pages to put in their place (`devmem.its_pages_go_to_nobody_again`).
  `capacity_pool_aside` counts these blocks, for the accounts have them no
  longer and are still held against the pool ([[sub-kernel-accounts]]).
- `alloc_pages_reclaiming(order, flags)` is the same for a caller that may have
  others' idle memory taken for it: when there is no such block the reclaim steps
  run, 256 pages at a time and 32 times at most, until there is one or they
  have nothing left. It charges nothing. An order above 9 (2 MiB) and `KP_NOWAIT`
  reclaim nothing, nor does an order whose search rests (below). A block of the user pool (`user_block`) and `dma_create_body`
  allocate by it.
- `free_pages(p, order)` — wipes the block (below), then magazine first (`mag_free`
  returns false for any order but 0), buddy fallback. NULL is a no-op. A `PG_USER`
  page returns its user-pool charge here first (B-1a'; below).
- `free_pages_in_turns(p, order)` — the same for a large block and a caller that holds no
  spin lock: 256 pages at a time, the CPU offered in between ([[sub-kernel-sched]]).
- `free_device_pages(p, order)` — the same for a block whose address a device was told: wiped, and it does
  not say that it is clean. A KObj_DMA that `kobj_dma_tell` has marked, the kernel's own virtqueues and its RNG's page.
- `free_pages_unwritten(p, order)` — without the wipe, for a block that has had nothing but
  zeros written to it since it was allocated. Three callers: an eager Burrow whose maker is
  to die half way, a kernel stack that could not be made whole, and a Larder table that is
  given back under its lock because the next one was refused.
- `alloc_user_pages(order, flags, exempt)` — the user pool's allocation
  (B-1a' round-1 close, 2026-09-23; "The user pool" below): charge the
  pool, `alloc_pages`, tag the head page `PG_USER`; NULL with nothing
  changed on a refusal or OOM. `capacity_init()` sizes the pool once, right
  before `proc_init`; `capacity_pool_pages()` / `capacity_reserve_pages()` /
  `capacity_pool_charged()` read it; `capacity_pool_park_for_test` /
  `_unpark_for_test` shrink it for a witness, and the runner releases whatever a
  test left parked after every test (`capacity_pool_unpark_all_for_test`),
  reddening a test that passed while leaking it -- a failing assertion in a
  parking test otherwise left the pool full for the rest of the boot. A test compares by
  `test_pool_own()` (kernel/test/test.c), the total at its first call and the steps of its own
  thread since (`capacity_pool_own_steps_for_test`): the whole total also moves by what another
  CPU does. Counted with them are the steps of each thread that said `test_pool_helps()`, and the
  pages of a thread that one of these made: when it ends, whoever runs next on its CPU gives
  them back, so `thread_new` and `thread_reap_dead` say whose they are
  (`capacity_pool_thread_made_for_test`, `_freed_for_test`; test builds only). A test that fills
  the pool parks `test_pool_room()`, what the whole pool has left there and then.
  `capacity_set_reclaim(fn)` registers one more reclaim step the allocator tries before refusing, in the order
  of the calls and one at a time, the next only when the one before has nothing (the Image cache's
  `image_cache_reclaim`, at most 256 pages a step, then the Larder's
  `larder_reclaim`; two at most, and a third is an extinction at boot; the round-2
  close, below).
- `capacity_within_size()` — whether the pool is within its size with everything charged to it, after the same reclaim.
  `SYS_WEFT_MAP` asks it for a program that is about to keep pages an exempt caller took (S29-701).
- `capacity_charge_in_turns(npages)` — a program's charge for a caller that holds no lock (`dma_handle.c`, and
  `account_reserve` for a voucher, which may ask for as much as the pool: S29-719). It and
  `capacity_within_size` offer the CPU after each step of the reclaim, which may give one page, and stop there for a thread
  that is to die (`capacity_search_on`, S29-710; `weft.reclaim_stops_for_a_death`). `capacity_charge_now(npages)` is one try
  that reclaims nothing, for a caller that holds the account tree's lock, whose release tells of the pressure.
- `alloc_user_pages_at_hand(order, flags)` (until 2026-12-28 `_spare`, a word that means something else now) — the same for a cache that can do
  without: never exempt, and a refusal reclaims nothing, so the caller may hold a
  spinlock ([[sub-kernel-larder]], a user's session).
- `alloc_user_cache_page(sponsor)` — one such page that the cache gives back when the pool asks. It is
  counted as spare from its first moment to its free ("What a cache gives back" below). There is none while anybody
  searches for room.
- `capacity_pool_taken()` (charged less spare), `capacity_pool_counts(&charged, &spare)` (both of one moment;
  `capacity_pool_spare()` alone is for tests), `capacity_judge()` (the pool's level afresh, under the account tree's lock) and `capacity_spare_moved(was, now)`, for pages that become spare, or
  stop being so, with nothing allocated or freed ([[sub-kernel-burrow]]). The last may tell of the pressure, so
  any lock may be held but a run queue's and the tree's.
- `capacity_charge(npages, exempt)` / `capacity_uncharge(npages)` -- the
  pool's charge alone, for user-owned kernel memory that is not a user page
  (thread-model C6: a non-kproc thread's stack block and slot,
  `THREAD_POOL_PAGES`, [[sub-kernel-thread]]). The same bound, the same
  exempt rule and the same reclaim-then-refuse as `alloc_user_pages`, which
  now calls it; false with nothing charged on a refusal. The owner keeps the
  count and returns it exactly once. Same calling context as
  `alloc_user_pages`.
- `kpage_alloc`/`kpage_free` — single-page convenience returning a
  **direct-map KVA** (P3-Bb; `pa_to_kva`/`kva_to_pa` round-trip).
- `phys_discover(boot, &fault)` — make the map of the board's memory, or say what is wrong with
  it (Mechanism). `boot` has what the loader placed; the caller ends the boot.
- `phys_init()` — have the direct map built, lay out the frames, give every
  free run to the buddy, init magazines. Nothing writes a direct-map leaf
  after that ([[sub-kernel-mmu]]).
- Diagnostics: total/free/reserved pages, and the tests' `phys_zone_bounds`.
- `phys_pa_is_ram(pa)`: whether an address lies in the zone, the RAM the
  allocator manages, reservations included. Every page the allocator hands out
  is in the zone and has a writable direct-map alias (the blocks are never
  demoted or re-permissioned); the reservations are in the zone too, and of
  those the kernel image's text and read-only data are mapped read-only and its
  guard pages not at all. The cross-Proc copy asks it before making a kernel
  pointer from a user leaf's address, because a device's registers are outside
  the zone and have no alias ([[sub-kernel-mmu]]).
- `phys_range_touches_ram(pa, size)`: whether a range has a byte in a page with
  any RAM in it, used by us or not, or in anything held. `kobj_mmio_create` asks
  it, so that no device window lies over memory ([[sub-kernel-hwcap]]).

## Mechanism

**One map of a board's memory** (`mm/rammap.c`, 2026-12-28; `docs/BOARD-MEMORY-DESIGN.md`).
A real board has more than one bank, holes between them and pages that its firmware keeps,
and until now the allocator, the direct map and the claims of hardware registers each had
an idea of their own where RAM is. `struct ram_map` is there to be asked by all of them; the allocator and the refusal of
claims over RAM do, and the direct map is made from it ([[sub-kernel-mmu]]). It has
four sorted lists of whole pages in which no two ranges touch: every page with a byte of
RAM in it, the banks (the pages that lie whole in one tuple), what is held, and the part of
it that nobody may map. Only the claims of hardware ask the first: a page that a bank fills
in part is of no use to us, and no device's either. A hold counts with every page it touches. An addition that wraps or finds the
list of 32 full is refused, and the boot has to stop on it: a map that is short of
something would give out a page that is somebody's.

One number, `top`, says how much of the RAM is used. The reach of the direct map, the
span from the first bank (which decides how many frames there are) and the sum each lower
it. RAM above it stays in the lists, so that no hardware claim can have it. One walk,
"the banks below `top` less a list", gives the free runs with one list and the mapped
runs with the other.

The file knows no device tree and no register. `tools/test-ram-map.py` holds it against
one flag for each of 96 pages, over 120,000 random maps at address 0, at 1 GiB and at the
last address there is, and asks it for the frames' place; 57 planted faults, all seen.

**From the tree to the map** (`mm/ramtree.c`). `phys_discover` runs once, with the MMU still off
([[sub-kernel-boot-entry]]). In go the banks (one whose node is not on is held and never
mapped), the limits, and what firmware keeps: the
header's table, every `/reserved-memory` with a place, and the page of each word that
releases a CPU, a disabled one's too, for it waits there. No such word lies on a byte of
the kernel, the tree or the file system. Then what the loader placed is
asked against that. The kernel, the tree and the initial file system each lie in one bank
of the memory in use, on nothing that may not be mapped, and not on each other; the
kernel not on anything that firmware keeps either. Firmware may name the tree in its own
table. Last come our own holds: page 0 where it is RAM, the kernel from the start of its
2 MiB on, the tree, the file system. Whatever contradicts itself ends the boot with a
line that has the name, the reason and the range. `known` in the fault says whether the banks and
all that firmware keeps were on the map by then; only then can the console be looked for against
it, and the image, the tree and the file system are held for that question first. A request for room (`size` without
`reg`) is no place and is passed over.

`tools/test-board-ram.py` takes 94 boards from their trees to the pages given out, with
the real reader, map and buddy: the uConsole's and QEMU's layouts written down by hand,
and what is said when something lies over something. Every page comes from the buddy once
and is a free one, and no merged block lies over a hole. It asks each board for its console as well
([[sub-kernel-uart]]). 52 planted faults.

`tools/test-ram-trees.py` (2026-12-28; the review's, taken over) makes 600 boards up, among them ones
whose first bank begins beside a boundary, and works out from the text, page by page, what each means:
the banks, what is held and not mapped, the places of the direct map's tables and of the frames, the
free runs, or that the boot is refused. The real reader, map, table count and buddy have to say the
same; the pages go back to the buddy in no order. A few boards have a bank with a whole GiB in it, which
one block of the direct map covers. 14 planted faults in the map, the buddy and the direct map.

**The devices' region** (`ram_place_for_devices`, 2026-12-28). A bus that is on and has a `dma-ranges` that
is not empty reaches a part of memory only ([[sub-kernel-dtb]]). Where there is one, 64 MiB on a multiple
of 4 MiB are held that lie in one window of each such bus. The search starts at 0. Each bus moves the place on to the
first one in its reach, then the map to the first free run; whenever somebody has moved it, all are asked
again, and nobody moves it back, so it ends at the lowest place that suits all, or with no room.
`phys_devices` has the answer: no such bus, a place, no room, or a tree that contradicts itself. The last
two do not end the boot, which says so on a `ram:` line, and no driver gets a buffer
([[sub-kernel-devmem]]). It is done before the direct map's tables and the frames get their place.

**The frames** lie in the lowest free run that has room for them (`ram_place_frames`), one
for each page from the first bank to the last page in use. Those of a hole or of a held
page stay `PG_RESERVED`, so no block grows over them. On QEMU that place is the old one,
right behind the kernel.

**The reach of the direct map** (512 GiB, `DIRECTMAP_REACH`) is the first limit, as an
absolute address: `KP_ZERO` writes through `pa_to_kva(pa)`, and past it that is an unhandled
fault. `phys_init` has the direct map built (`mmu_map_ram`) before anything else, so every
page that is given out afterwards is in it. Until 2026-12-28 the cap was relative to the
bank's start and right for a bank at 1 GiB alone ([[fnd-808-f2]],
[[seam-mm-directmap-cap-absolute]]).

**Buddy** (`g_zone0`, single zone): sentinel-headed doubly-linked
free list per order 0..18; buddy of PFN p at order k is
`p ^ (1<<k)`; alloc pops the smallest sufficient order and splits
down (right buddies pushed back); free merges upward while the buddy
is `PG_FREE` at the same order, anchoring on the lower PFN.
`buddy_free` rejects `order > MAX_ORDER` with an extinction (F37 —
a corrupted `page->order` would walk past the free-list array).
`buddy_free_region` chops a range greedily at
`min(alignment, remaining, MAX_ORDER)`.

**Magazines** (#807, [[chg-2026-05-31-807-magazines]]): one 16-entry
stack of single pages for each CPU, half-fill hysteresis
(refill/drain to 8). A larger block has none: it is the buddy's as soon
as it is freed ([[dec-2026-12-25-one-page-stock]]). The fast path is IRQ-masked, then takes the
magazine's own lock ([[lock-magazine-set]], since 2026-10-21): the mask
pins the CPU identity across `my_cpu()` → pop/push and makes the magazine
non-reentrant (IRQ-context allocs can't re-enter; preemption is
IRQ-driven so no mid-op migration); the lock excludes a peer CPU
draining it, which the mask cannot. Pre-#807 `NCPUS` was 1 — every
CPU shared one set and raced the non-atomic `count` RMW, the SMP
double-alloc. The count-corruption `ASSERT_OR_DIE` is the loud
regression guard. `my_cpu()` is `MPIDR_EL1.Aff0` clamped to range —
the kernel-wide dense-Aff0 assumption ([[fnd-807-f1]],
[[seam-sparse-mpidr]]: a clustered SoC folds two CPUs onto one slot;
the set's lock keeps that correct but contended, and sched/gic/fault/
halls have no such lock, so the Lazarus canonical map is still the
fix, uniformly).

Refill and drain call `buddy_alloc`/`buddy_free` **once per page** —
the buddy lock is taken 8 times per boundary crossing, not once per
batch. The bulk-op under one hold is the named lift
([[seam-buddy-bulk-op]]).

`magazines_drain_all` drains every CPU's set, each under its own lock,
so it is safe while peers allocate. It does not give a stable global
count: a peer may refill its set the moment the drain lets go.

**What is parked is free memory** (2026-12-24). A CPU keeps up to 16 single pages. The
user pool counts them as returned, but the buddy cannot merge them, so one parked page keeps
the block around it apart, however large. (Until 2026-12-25 a CPU also kept up to 16 blocks of
2 MiB: on eight CPUs 256 MiB, the whole least reserve.) So before it refuses, `alloc_pages` makes a last try
(`mag_alloc_last`): it raises `g_mag_short`, drains every set and asks the buddy. While
the count is up nothing is parked: a refill takes the one page its caller wants, and a
free goes past the magazine. A set's owner reads the count under the set's lock, and the
drain takes that lock after the count rose, so no set it has emptied fills again. A refusal
therefore says that no free memory made a block of that order, however many allocators run
short together. Asking the buddy again only when the caller's own drain had moved something
was not enough: of two that drain at once, the second finds the sets empty and the blocks in
the buddy, and was refused (audit round 10, F5).

The last try costs up to 16 frees for each CPU, and the peers their fast path while it
lasts. A caller that has another way does not ask for it (`KP_NOWAIT`): a Larder's fills
([[sub-kernel-larder]]), the staging buffer of a file fault, which falls back to a page
at a time, and in [[sub-kernel-ninep-dev9p]] the write-behind buffer (asked for under its
spinlock) and a cached open's snapshot, and the bounce buffer of a read or write that may be
shortened ([[sub-kernel-syscall-dispatch]]). One on a hypha may not, so its buffer is worth the
last try: there a refusal is the program's `ENOMEM`.
A kernel thread preempted inside its last try leaves every magazine off until it runs again,
which costs speed alone. Witnesses: `phys.parked_pages_come_back` for this CPU's stock,
`phys.a_peers_stock_is_free` for another's, and for the race the host model
([[gate-magazines-tsan]]), whose zone has no page more than its owners can hold. That a larger
block is never parked, for every order the machine has a block of: `phys.big_blocks_are_never_parked`.

**Room in the pool and no block** (2026-12-26). The pool counts pages and the buddy gives blocks, so
a charge can land and the allocation behind it fail while an idle image or a session's cache holds
the pages. The reclaim steps ran for a full pool alone. They run for a missing block too
(`alloc_pages_reclaiming`), 1 MiB at a time, because what they give back lies anywhere and seldom
makes the block at once. Two bounds stand on it, for what is taken is others' cache and the caller
may hold `as->lock`. A block above 2 MiB takes nothing: scattered pages do not make one, and a
confined program could strip every idle image by asking for 64 MiB again and again, refused each time
with its charges returned (audit round 8, S29-548). That held for the block and not for the room: the pool was asked
first, so where it was full of cached pages the same request emptied every cache all the same. `user_block` looks for
such a block before it asks the pool (`blocks_to_be_had`, by `mag_finds_last`: in the buddy, and once more with the CPUs' single pages back
in it; review RRRR, 2026-12-30). And a call asks 32 times at most, 32 MiB, so
it ends whatever peers put back meanwhile. The TCB's block reclaims as a user's does: its charge is never
refused, its block can be. Witnesses: `phys.idle_memory_goes_for_a_block`, for a program, the TCB and
device memory, and that a cache's page, `KP_NOWAIT` and an impossible order ask for nothing;
`phys.a_block_that_cannot_be_made_is_given_up` for both bounds, and that a full pool gives nothing for a block that is
not there.

*Behind a search in vain the kernel rests* (operator vote, 2026-12-31). The two bounds hold for a call, and nothing said
how often one may come: on a host with the kernel's files one call every 10 ms, 1 % of a CPU, kept a reader of a file
from ever finding a page of it, and cost the caller nothing that it keeps (review RRRR). It takes a machine that has no
free block of that size. So behind a search in vain there is none for that order for 100 ms, behind the next one for
200, and so on to a minute; one that finds a block ends that. `g_block_rest` has a word for each order: until when, by
`timer_now_ns`, and in its low four bits how many were in vain. The word is exchanged for the one that was read before
the search, so of CPUs that search side by side the first to end in vain counts, and none does once one of them has found
a block: that one writes the time, a rest that is over, for with the 0 of none so far the other would count. Nothing is
written where a block is had without a search, and time alone does not shorten the next rest.
Meanwhile `alloc_pages_reclaiming` is `alloc_pages`, the CPUs' own pages included, and `user_block` looks for the block
before it asks the pool, as for one above 2 MiB: the room for a block that is not there cost others as many pages a call.
A GPU buffer without a voucher does the same for all of its blocks together (`dma_create_body`): its room is up to 64 MiB,
and until review EEEEE it was made first (2026-12-31). A voucher's room is asked for by itself, before anybody knows of blocks.
Order 0 never rests, since whatever is given back is a page. The cost: for up to a minute a program, a driver or a
session's table is refused a block that a new search might have made, and who asks again until there is one (a 9P
request that waits for room, each 100 ms) waits as long. Three things it does not do. A program that gives a block of its
own back while another of its threads searches has that search find one, so it never rests; it takes no more from others
than one that takes and gives back ordinary memory within its limit (side by side on a host: 1.7 million pages of a reader
in 4 s against 3.0). A search for which nobody had anything idle counts too: not to count it would need to know what the
room in the pool took just before. And each size rests by itself, though none above a size that is in vain can be made:
orders 5 to 9 in turn are five searches a rest. Witnesses: `phys.a_search_in_vain_rests` (when it searches and
when not, to 16 ns, thirteen rests long; and the room), `phys.a_block_that_is_found_ends_the_rest`,
`phys.a_rest_is_for_one_size`, `phys.who_search_side_by_side_count_once`, `phys.a_rest_ends_by_the_timer`,
`phys.a_rest_holds_for_a_gpu_buffer` (none, one and both of its blocks free, and a shorter last one). A test that
searches again behind a search in vain says `block_search_anew_for_test` between them; the runner does between tests.

**What a cache gives back** (S29-747, 2026-12-28; one word since 2026-12-30). `g_user_pool` is two counts of 32 bits in one word. The low
half has every user page, those too that the reclaim steps would return. The high half counts these: a Larder's pages
by `PG_SPARE` on the page, an idle image's by `Burrow.spare`. The pool's level, its thresholds and the room that a query answers go by the
difference (`pressure_less_spare`, `capacity_pool_taken`); what the pool admits still goes by the charged pages, after a reclaim.

A cache's page comes and goes in both halves with one compare-and-swap (`pool_take` and `pool_uncharge` with `spare`), so the
difference never moves for it. An image's first or last user moves the high half alone (`capacity_spare_moved`), by a sum that
wraps around within it. Whoever moves the word compares with the thresholds what his own step left. The steps
have one order, so the later of two that cross a threshold together meets it.

They were two words at first, each moved after the other, and a page was between them for a moment. A look answered then a page too many or
too few: of 487 million looks beside three CPUs whose cached pages came and went, with this file on a host, 23.6 million found
too much taken and 35.3 million too little, and with the one word none of 696 million. And a request could be refused with a page on its way back
([[spec-pool-counts]]).

Witnesses: `phys.a_caches_page_is_never_taken` (what each step of the thread's own adds to what is taken, with a program's page as the
control, and with a machine that has no page), `phys.a_look_is_of_one_moment` (a cache's page that comes behind a look's first read),
`phys.a_charge_past_32_bits_is_refused` (it would carry from the one half into the other),
`phys.a_return_too_many_takes_none_of_the_other` (nor is anything borrowed: asked of `pool_word_less` alone),
`pressure.a_judgement_is_of_one_moment` (the same of the judge's look, beside either threshold),
`pressure.what_a_cache_holds_is_not_taken` (48 pages, 24 short of a WARNING, with a program's 48
as the control), `pressure.a_caches_page_tells_nobody` (to the page beside both thresholds, and the refusal),
`pressure.pages_that_become_spare_are_told`, and `account.blocks_that_exist_are_the_ledger`, which walks every
frame and every idle image and compares their number with the count.

**What is free holds nothing** (operator vote 2026-12-29). Until then `free_pages` gave a block back as
it was, and only an allocation zeroed. No program could read another's bytes, but the memory of the
machine kept them: 24 s behind a logout 64.7 MB of 64 MB of a home's text were in free pages (`ramsee.py`
over the whole of the guest's memory), nearly all of it the Larder's. The wipe is `pages_wipe`, which
`pages_zero` shares: `DC ZVA`, which clears a block of the CPU's cache without reading it, by the smallest size
that any CPU's `DCZID_EL0` says (`hw_zva_block`, [[sub-kernel-boot-sequence]]), and words where one prohibits it.
The smallest, because a wipe that is preempted can go on on another CPU, and steps of a larger block would leave gaps
there. An order past `MAX_ORDER` stops the machine before the wipe, not behind it: `kfree` frees by the
order in the frame, and a corrupted one would clear whatever lies behind the block. It runs before the charge goes back, so the pool
has no room for the next while it lasts. It needs no barrier: the block becomes free under a lock that
its next owner takes. Objects are wiped by their cache ([[sub-kernel-mm-slub]]), a stack by its poison
([[sub-kernel-thread]]). Blocks that `pages_set_aside` keeps are not wiped, for a device may still
write there, nor is a board's memory for devices ([[sub-kernel-devmem]]).
Witnesses: `phys.what_comes_back_is_wiped` (every way back, by a mark in each word),
`phys.a_wipe_is_exact` (both means, and nothing beside the pages asked for),
`long_loops.a_block_is_wiped` (the CPU is offered). `phys_wipes_watch_for_test` counts, for one thread, the
pages that its frees wiped and the most spin locks it held at one: none for a refused attach of 256 MiB
(`long_loops.a_refused_attach_is_wiped_unlocked`), one for a reclaim.

**A clean page is not cleared again** (`PG_CLEAN`; the third point of the same vote, for when the cost is felt). At first the allocation cleared for
`KP_ZERO` whatever it gave, so memory that comes and goes was cleared twice. On a Raspberry Pi with 25 pictures of 1 MB a second that
was 6.4 GB in 30 s, 3.65 s of processor time, and with the wipe 18 to 20 % fewer pictures (S29-827).
The bit is a page's own and not its block's. It says: this page holds nothing but zeros. `pages_leave` sets it on every page
behind its wipe, and that is the one place. The buddy and the magazines change a page's state by `page_becomes`,
which leaves the bit as it is, so a split and a merge decide nothing and a clean page keeps its word beside one that is not.
A buffer whose address a device was told does not say it (`free_device_pages`): the kernel stops a device when its driver dies, and
not when the driver lets one buffer go, so a write that comes late can land in a page that is free. Before the bit the clearing at the next
allocation hid every such write that came before it. It still does, for those pages.
It goes before anybody writes: `alloc_pages` takes it off every page that it gives out, or for `KP_ZERO_LATER` `pages_zero` does.
A frame of the board has never been wiped, so none says it at the start (`buddy_zone_init`), and `free_pages_unwritten` sets nothing, for its
caller may have had the block without asking for zeros. With the bit wrong one program reads another's memory. So while the kernel's suite
runs each page that says it is clean is read through before that is believed, and a lie stops the machine (`phys_doubt_clean_for_test`). Behind
the suite the reading would cost what the bit saves, and there the drivers and the programs begin: `THYLACINE_DOUBT_CLEAN=1` with
`tools/run-vm.sh` keeps it on for the whole run, for a gate that asks whether anybody writes to memory that is free. In every kernel a page
that comes back and still says that it is clean stops the machine: it is free already, or whoever took it for `KP_ZERO_LATER` left it out.
Witnesses: `phys.a_page_keeps_its_word_through_blocks` (a zone of its own, 16 pages, any order of splits and merges),
`phys.a_clean_page_is_not_cleared_again` (each way back, and the block that somebody had without zeros),
`phys.a_block_in_pieces_is_not_cleared_again` (and a program's memory, which is taken so), `phys.what_a_device_knows_is_never_clean`,
`phys.whoever_says_it_is_clean_is` (near the end of the suite every such page of the machine is read), `phys.a_doubt_sees_the_last_word`; that a CPU's
magazine keeps it, `tools/test-magazines.py`; that no frame of a board says it, `tools/test-ram-trees.py`.

**Kernel data that a user pays for.** `alloc_user_bytes(sponsor, bytes, flags, at_hand, exempt)`
and `free_user_bytes` give a block of the pool by its size in bytes and its address in the direct
map, on the account named: a Larder's tables on the system cache account
([[sub-kernel-larder]], `at_hand`; they do not count as spare, its pages come by `alloc_user_cache_page`), and a 9P session's tables on the account of whoever makes them grow
([[sub-kernel-ninep-session]], which may reclaim first, and for the TCB's
requests are charged and never refused, `exempt`). Both callers hold a spinlock, under which no limit can
be asked, so where one is set, on the account or above it, they get nothing
(`account_admit_unlimited`). `alloc_user_bytes_asking` asks it, for a caller that has let its lock go. Until
2026-12-26 such a block was counted on the account and could take it past its limit (S29-546). An `at_hand`
request that is refused counts as no refusal on its account: its caller does without, or asks again.

`alloc_user_pages` with `KP_NOWAIT` is the third way: it asks the limits, but takes only what is
free. Nothing is reclaimed for it, by the pool or by the buddy, and no account is told of its
refusal (`account_admit_quiet`). Until 2026-12-26 the flag reached the buddy alone (S29-553 F4).
`stalk.path_calls_at_a_memory_limit`, `capacity.a_stage_is_the_budgets_then_the_pools`.

**The account ledger (MM-1, MM-2 step (f)).** `alloc_user_pages` sponsors its block to the current account and `alloc_user_pages_for` to a named one. The account is asked and charged first (`account_admit`), so a request past a limit reclaims nothing, and the charge goes back when the pool or the buddy refuses, which `account_refused` tells the account. `free_pages` refunds it before clearing PG_USER, since the ledger reads that flag. `struct page` stays 48 bytes: `holder` is a union of `slab_cache` and `sponsor`, told apart by PG_SLAB and PG_SPONSORED. [[sub-kernel-accounts]]. `phys_block_pages_for_test` walks every frame so a test can hold the ledger to the blocks that exist, and `holder` is the one overlay in `struct page`, its flags saying which member it is.

`ram_meets_ram` says whether a range has a byte in any bank, used or not, and nothing of what is held: the firmware's own memory may have pages in it that the tree keeps, and none of
the banks' ([[sub-kernel-fwscreen]]).

## Data structures

`struct page` — **48 bytes, `_Static_assert`-pinned** (P1-I F35;
the array scales with RAM — 24 MiB at 2 GiB — so silent growth is a
BSS tax): `next`/`prev` (free-list), `order`, `flags`
(`PG_FREE`/`PG_RESERVED`/`PG_KERNEL`/`PG_SLAB`/`PG_USER` — the last on
a user allocation's HEAD page, B-1a'; `PG_CLEAN` alone is of every page of a block), `refcount`,
**`cow_share`**, plus the two SLUB fields (`slab_freelist`,
`slab_cache` — valid only under `PG_SLAB`).

`slab_freelist` is a union with `table_lines`: in a table of a user address space, which is
never a slab's, the word says which cache lines of the table hold a valid entry
([[sub-kernel-mmu]]). Set to 0 when the table is made, and left as it is when the page goes.

**The pad is spent.** `cow_share` took the former 4-byte alignment
slack, so the struct is still 48 bytes and the per-RAM reservation did
not move — the static assertion would have failed the build otherwise,
and did not. The consequence is that **the next field here costs 8
bytes of struct and a proportional slice of BSS at every RAM size**;
there is no free slot left to absorb one quietly.

**The refcount trap**, pinned in project memory and repeated here on
purpose: `page.refcount` LOOKS like the COW/BURROW share count and is
NOT — buddy and magazines set it 1 at alloc and 0 at free (an alloc
marker); SLUB repurposes it as the slab inuse count; the BURROW
refcount lives in `struct Burrow` (the #847 dual count), not here.
`page.h`'s own comment says "placeholder". A lineage/COW design that
reads it as a share count is wrong on arrival.

**That prediction was tested and held.** The copy-on-write arc needed
exactly such a count and did not take `refcount`, on two *measured*
grounds rather than on the general warning: the buddy writes it **per
block head**, so every tail page of an order>0 block carries a stale
value; and SLUB double-books it as a slab inuse count observed reaching
85. Neither reaches the new field, because no allocator path touches
it.

**`cow_share` is ESTABLISHED, NEVER INHERITED, and that contract is the
whole of its correctness.** A page recycled through the buddy carries
whatever its last owner left, so a stale count is a premature free or a
leak. Every site that puts a page into an anon Burrow slot sets it to
one rather than assuming — a **closed, enumerated set of three** (lazy
populate, the demand-zero fault install, the break). Every other writer
of those slots is file-backed text, shared read-only and never broken,
and deliberately does not participate. The operations extinct on a zero
count rather than guess, because zero means a site skipped the
establish.

The allocator's own initialization zeroes it **for a clean initial state
only**. That is not maintenance: nothing in this layer keeps the field,
and nothing may read it on a page that is not currently in an anon
Burrow slot. The distinction matters because a field the allocator
*zeroes* looks like a field the allocator *owns*, which is precisely how
`refcount` became the trap above — **"a field whose name states a
contract nothing keeps."**

Magazine pages in the stack carry no flag but `PG_CLEAN` — deliberately NOT
`PG_FREE` (magazine ownership is not free-list membership).

## Concurrency

`zone->lock` ([[lock-buddy-zone]]) is irqsave and a deep leaf — held
across split/merge only, never across anything that allocates or
sleeps. Order: a CPU's magazine lock → zone ([[lock-magazine-set]]), kmem-cache →
those two (SLUB slab ops), `as->lock` → zone (demand paging), larder leaf
→ buddy (page-buffer frees). `phys_init` runs before `smp_init` under a
full mask and writes the zone bounds once, so `phys_pa_is_ram` reads them
without a lock.

The user pool's word (`g_user_pool`, B-1a'; its low half is what is charged) is under no lock
at all: `pool_charge` is a CAS that re-decides on failure (a non-exempt
charge that would pass the pool, or any charge that would overflow the
u32, is refused with nothing changed) and `pool_uncharge` a CAS that
clamps at 0 rather than wrapping. The allocation and the free of one
page may run on different CPUs under different locks (a fault under one
address space's lock, a Loom close under another's, a reap under none),
which is why the charge rides the PAGE (`PG_USER`) and not a caller's
counter. Since MM-3a both CASes are sequentially consistent, and what each leaves is compared with a
threshold of the pool's level (`capacity_pressure`), which [[sub-kernel-accounts]] judges and tells of.
`capacity_judge` gives the judgement the word, and it reads both counts of it in one load, as it reads an
account's one. `pool_take` never lets what is charged past what a u32 holds, and the spare pages are among those, so neither
half runs into the other.

## Invariants enforced

None numbered — deliberately recorded as such (the honest analog of
[[inv-i17]]'s prose strength). The nearest obligations: the F5
`dsb ish` underwrites the cross-CPU zero-visibility that the I-13
kernel/user info-leak arguments assume (no inv-i13 note exists yet —
that surface is unswept). The direct map is no longer this subsystem's
to change: kernel stacks live in a range of their own and their guards are
never direct-map leaves ([[sub-kernel-mmu]]). Validated by the boot smoke
(alloc/free/drain round-trip to an exact free count), the suite under
UBSan, and the multi-boot SMP gate.

Since B-1a' the user pool is a numbered obligation's floor: [[inv-i32]]'s
machine-wide bound is `alloc_user_pages`' refusal, and the memory bar's
second half (memory relinquished returns) is `free_pages`' return -- one
site for every path that frees a user page (a detach, a decommit, a COW
put, a pagemap take, a table reclaim, `proc_pgtable_destroy`, a failed
install's unwind), so no caller can forget it. Validated by the sixteen
`test_capacity` tests and the REDs `nopool` / `nofreereturn`
([[spec-capacity]] for what the model sees of it: nothing).

## Error paths

`extinction`: DTB missing/no memory node, reservation outside RAM,
reservation overlap, order > MAX_ORDER at free, magazine count
corrupt. NULL: OOM at any order (caller policy — the allocator never
panics on OOM), order > MAX_ORDER at alloc.

## Performance

Hot path is a masked stack pop (~a dozen instructions); miss cost is
8 buddy-lock round-trips (the seam); `KP_ZERO` is the dominant cost
of a zeroed alloc whose pages are not clean (page-sized store loop + one `dsb ish`).

The wipe of what comes back costs a small Go build 0.9 % (216 ms without, 218 ms with it; 95 % of
resamples 0.0 to +1.6), and ten builds in a row 1.5 % (+0.1 to +3.0): eight runs in turn of two kernels
that differ in it alone, 2026-12-30.

## The user pool (B-1a', 2026-09-23; physical since the round-1 close)

The memory bar (ARCH 6.5 "Capacity, and the I-32 default") says a program
is never refused memory while free memory exists and the TCB keeps running
under a memory bomb, so the I-32 DEFAULT budget is the whole machine but a
reserve, and a per-address-space budget alone cannot keep the second half:
N spaces each within the default would together take the reserve. The pool
is the machine-wide bound. `capacity_init` reads `phys_free_pages()` once,
right before the first Proc ([[sub-kernel-boot-sequence]]),
and fixes `reserve = max(CAPACITY_RESERVE_MIN_PAGES (65536 = 256 MiB),
total / 8)` clamped to `free / 2` (a tiny guest keeps a pool) and `pool =
free - reserve`, both u32 pages (clamped at 16 TiB); a second call, or a
machine that leaves no pool, extincts; until it runs the pool reads 0 and
refuses every non-exempt charge -- the fail-closed reading of "not sized
yet". 256 MiB is the TCB's measured ceiling with headroom: the Larder
caches at most 128 MiB, the DMA envelope 64 MiB, then the slabs, kproc's
kernel stacks and the stack cache (512 KiB), and the kernel stack range's L3
tables, which a burst of threads leaves behind at one per 64 stacks, so at most
1/320 of the pool, until reboot; the direct map's tables are taken at boot, before
the reserve is counted; the Image cache is NOT in it -- its
pages are pool memory, reclaimed under pressure (below).

**What is free, not what there is** (2026-12-26, S29-543). `total` was all RAM, so whatever
the boot had taken for good came out of the reserve: 151 MiB in a 2 GiB guest, 118 of them
the initrd. On a whole boot an order-0 allocation was refused with no page free anywhere
while the pool stood at 439051 of its 458752 pages, and the program that lost was the console's
renderer. The count is taken as late as it can be, after everything the kernel sets up before its
first Proc; until then the pool reads 0. The 2 GiB CI guest has a reserve of 65536, and
the pool follows the size of the image. `capacity.default_is_free_ram_minus_reserve` asserts facts a
wrong formula would break, not the formula itself (the round-1 audit's F7): pool + reserve is less
than what was free when the allocator came up, by less than 8 MiB, the pool is no smaller than the
reserve, and the reserve is an eighth of RAM and 256 MiB at least where there is room.

**The pool counts PHYSICAL user pages** (the round-1 close: the audit's F5,
and the return path its F1 needed). Every page that exists because of an
address space -- a demand-zero page, a COW copy, a FILE page-in, a pagemap
node, an eager `ANON` chunk, a demand-zero `CODE` page (B-2a), the Loom ring, the vDSO page, a
hardware page table -- comes from `alloc_user_pages(order, flags, exempt)`:
`pool_charge(1 << order, exempt)` refuses a NON-exempt charge that would
take the count past the pool (and any charge that would overflow the
counter) before the buddy is entered, then `alloc_pages`, then `PG_USER`
on the head page (a failed `alloc_pages` uncharges first). `free_pages` of
a `PG_USER` page clears the tag and returns `1 << order` before the page
reaches a magazine or the buddy -- the ONE return site, whoever the freer
is. What the shape buys: a COW-shared page is one physical page and one
charge, so a fork costs the pool only its node mirror
(`capacity.fork_costs_the_pool_only_its_nodes`: served with room for four
pages where a holder-counted pool refused eight); a dying address space
returns nothing by itself, because the drain's frees return page by page
(`capacity.death_returns_charges_to_pool`, tables included); a page freed
by whoever holds it last returns exactly once. The per-address-space
`page_count` keeps the HOLDER reading under its cap
([[sub-kernel-addrspace]]): both sharers charged, a fork bounded by the
cap. That is the Linux memcg shape -- the charge on the page, the cap on
the holder -- chosen over the counter-shaped first build because the bar
says free memory is never refused and a holder count refused a fork with
half the pool free. `PRINCIPAL_SYSTEM` allocations are COUNTED but never
refused: the TCB's pages are as real as anyone's and the reserve is what
its unrefusable charges spend; a later non-exempt charge sees them. There
is no OOM victim selection: a refused allocation fails the syscall or the
fault (`FAULT_UNHANDLED_USER` -> `snare:segv`) of the Proc that asked,
never a bystander. `/ctl/memory` publishes `reserve` / `pool` / `charged`
([[sub-kernel-devctl]]).

**What the pool does not count**: kproc's kernel stacks and the stacks cached
between threads (at most 32, 1 MiB, [[sub-kernel-thread]]), slabs, the direct-map
tables, DMA buffers ([[inv-i34]]'s allowance), the per-space L0 root
(bounded by the Proc axes) -- the kernel memory the reserve exists for. A user
Proc's thread is NOT reserve memory since thread-model C6: its stack block and
slot are charged through `capacity_charge` at create and returned at its
reaper or its free (ARCH 7.3.5), so a thread bomb meets the pool's bound, not
the reserve's; an exempt Proc's threads are counted and never refused, as
its pages are. The Image cache's FILE pages ARE counted (they are user
memory), and since the round-2 close they are also CHARGED -- to each
address space that maps them, per leaf installed (`addrspace_charge_file`,
[[sub-kernel-fault]]; refunded per leaf cleared, [[sub-kernel-vma]]), so a
confined Proc's text counts against its cap like its data. The map's nodes
stay the cache's.

**The pool reclaims before it refuses** (the round-2 audit's F8: a dead
Proc's cached text held the pool -- pool-charged, counted against no space,
evicted only when 120 more distinct images pushed it out of the table -- so
every later user allocation was refused while free-able memory existed).
`capacity_set_reclaim(fn)` registers one step more (`capacity_reclaim_only_for_test` puts one function, or none, in the place of all of them until `capacity_reclaim_restore_for_test`, and without the lock below, since a test's may do what a step may not; `capacity_reclaim_step_for_test` puts one there as a step); `alloc_user_pages` asks
them in order for the charge's SHORTFALL -- the pages that have to leave the pool for
the charge to land, never 0 (`pool_shortfall`; the round-4 audit's F19: an
exempt overshoot used to cost one full scan of the cache per PAGE, each under
the faulter's `as->lock`, and is folded into the one request) -- each time
`pool_charge` refuses a NON-exempt charge, and asks the pool again, giving up
only when nothing is registered or nothing was reclaimable. The Image cache registers `image_cache_reclaim`
([[sub-kernel-image]]): it strips the least recently
used IDLE entries -- one handle (the cache's), no mapping, resident pages --
of their pages (`burrow_image_strip`, [[sub-kernel-burrow]]) and leaves
them cached and empty for the next mapper to page in again: Plan 9's
`imagereclaim` when the page pool runs low, Linux's page cache giving way
to anonymous demand. It gives at most 256 pages in one step, the nodes over them among them (`demand_page.a_strip_counts_the_nodes`),
for each is wiped, and is asked again as long as it gives any. What is still missing then comes out of the pages that users' 9P
sessions cache (`larder_reclaim`, [[sub-kernel-larder]]: `g_pooled_lock` -> one
`l->lock` -> the allocator's own locks). A thread create reaches it too, through
`capacity_charge`, holding no lock. It runs in the allocating context, under whatever that
holds (`as->lock` for a fault), takes `g_image_lock` -> the
victim's `v->lock`, then behind both the buddy's, and allocates nothing; no allocator caller
holds any of those (the pagemap allocates its nodes outside `v->lock`; the
cache creates outside its own lock). An exempt charge never refuses, so the
TCB never reclaims and never waits on a strip.

**Who finds nothing waits, and asks again** (2026-12-29, reviews CCCC and DDDD; 2026-12-30, reviews PPPP and QQQQ). What a step takes off is on its way
until it is wiped and back, so another CPU that found the caches empty meanwhile was refused although 512 KiB were
coming; and before that, although they had come, since it had asked the pool before the step. Steps run side by side,
each on one CPU to its end, its frees too, and `g_step_on` has a number for each CPU that is odd meanwhile. A step that
gives nothing waits until every number that was odd has changed, one step's time at the most, as no step waits for
another. (One lock around the steps, the first cure, made a fault wait for the wipes of all CPUs before it, with
interrupts masked.) So a step that gives nothing says that nothing is on its way either.

To ask once more behind it was not enough. While one CPU waited for a step, a file read on another took each page as it
came back, charged it and had it counted as spare again, in a session that the first had looked at before: its program
was refused with all of the pool's room spare (37,652 of 9.5 million questions, with this file, the Larder and the image
cache built for a host whose threads are the CPUs, and a reader that asks no server; rarer in a kernel, but the order is
the same). So whoever is refused searches (`struct capacity_search`, `search_goes_on`), and all five who ask the pool do
it alike: `capacity_charge`, `capacity_charge_in_turns`, `capacity_within_size`, `user_pages_pay` and
`kobj_dma_enter_pool`. A search is a look, which is a step and the wait for those under way, and the question again.
From before the look until the question it is in `g_searches`, and meanwhile `alloc_user_cache_page` gives no page: a
cache goes on with those it has, and a read that is not cached is served all the same. A cache is looked at under the
lock it takes pages under, so a page it took before the count went up is found. What can become spare behind a look is
then only an image that a program lets go of.

*It ends by what is taken.* `give_back_helps` asks whether `n` more would fit without all that is spare
(`capacity_pool_taken`), and before the first look too: a request that no give-back can help costs no cache a page. A
page on its way out is spare until it has left the pool, so it is asked once. While the counts were two words it was asked again
behind the steps under way, and even then two pages, each between its two counts at one of the two moments, could make a no of
it: played by hand, and not met in 193 million questions. In the first form a search ended when nothing was spare. Then a program could be told no with three pages
free: they went from spare to free, off by somebody who wanted more and got none, between its question and that count.
Where something is spare in each count and in no look, as an image that programs take up and let go of can be, eight
looks in vain in a row (`SEARCH_LOOKS`) are the end, for the caller may hold `as->lock`.

*It is on only while its thread runs*, a program's in a system call or a fault. Before each further look the CPU is offered, which a caller with a lock turns into
nothing ([[sub-kernel-sched]]), and the count is down then. In the first form it stayed up over the whole search: a
program that asked for as much as the pool is large, which nobody is charged for, put its thread behind twenty others in
the middle of one, and no session of any user had a page more until its turn. Two such threads kept a reader of a file at
50 pages in a millisecond instead of 30,000 (run on a host with the kernel's files and a run queue made of sleeps). A
kernel thread the tick can switch out between the look and the question. The one that asks the pool so is a polled
ring's, for its session's tables, and the caches then take no page until its next turn.

*A search for a block keeps nobody off*, though it takes what they have. `alloc_pages_reclaiming` is asked by those the
pool has said yes to, and for device memory outside it; it is the machine that has no block of that size. It makes at most 32 turns while each gives something, asks after each, also after
one that gave nothing, and is not in `g_searches`. Behind one in vain the next rests (above).

*A cache's tables* are asked for as a whole before the first is taken (`capacity_cache_fits`), and not while anybody
searches: what is taken and given back for want of the next is missing meanwhile, and no look finds it. The pool has to
have the room and the buddy the blocks (`buddy_has`, for all of them at one moment). With the room alone a session read
a page and took 128 pages and gave them back, each time, for as long as there was no free block of 2 MiB for the array;
of 10 million questions beside three such readers 427,486 were refused with 637 pages free or spare.

With the kernel's files on a host whose threads are the CPUs, 83 million questions in eight runs beside readers, programs
from files and sessions that end: none refused. Without the count of who searches and with one look only it was 866 of
5.6 million; with either of the two left out alone none was seen.
Witnesses: `phys.whoever_is_refused_asks_once_more`, `phys.a_search_looks_again` (how often, that no cache has a page
in a look, and that one has afterwards), `phys.who_waits_for_a_turn_keeps_no_cache_off`,
`phys.a_page_on_its_way_out_is_had`, `larder.what_cannot_be_had_takes_nothing`,
`larder.a_table_that_does_not_fit_is_not_begun`, `larder.a_fill_leaves_a_search_alone`,
`phys.a_block_that_came_back_is_had`, `phys.who_finds_nothing_waits`, `phys.a_long_search_offers_the_cpu`.

**A cache that gives back of itself does so in the same steps** (2026-12-30, review OOOO). A session that ends has cached
pages, and so has an image that leaves the cache. They count as spare until they are free, no reclaim had them, and
nobody waited for them: a program was refused while the account said that there was room. `capacity_step_begin` and
`capacity_step_end` are what `capacity_reclaim` puts around its own step, for `larder_destroy` ([[sub-kernel-larder]])
and `leaver_empty` ([[sub-kernel-image]]): the CPU's number odd and preemption off, as much as one call of the reclaim
gives taken off and freed, and the number even again. Pages with `PG_SPARE` go in no other way, and until a step takes
them the reclaim has to find them. Where they are taken off (`burrow_image_strip`, a session's `pages_give_back_locked`)
`capacity_spare_taken` stops the machine outside a step: a step that begins behind that is one that nobody waits for,
and no test that looks at the frees alone can tell. `phys_wipes_loose_for_test` counts, for the thread that is watched,
those that were freed outside a step or under a lock.

Witnesses: `demand_page.reclaim_asks_for_the_shortfall` (the pool parked ONE
PAST full, a two-page idle image: one reclaim call frees both pages and the
charge lands at the edge); `demand_page.idle_image_reclaimed_under_pressure` (the pool
parked full, an idle image with two resident pages, one user allocation
served by one reclaim that freed exactly those two, the image still cached
and hit by the next lookup), `demand_page.file_pages_charge_the_holder`
(two leaves charge two, a re-fault nothing, the range detach refunds both
with the pages still resident), `capacity.pool_refuses_users_keeps_tcb` (the pool parked to K
pages; a user Proc far under its cap refused at exactly K -- pages, nodes
and tables; the TCB not; every page back),
`capacity.memory_bomb_leaves_the_reserve` (the round-1 attack: one page per
2 MiB of a large reservation, refused within one touch's cost of the room,
tables counted, the physical footprint bounded by the room, a decommit
returning everything, the second round refused at the same point), and
the REDs `nopool` (the refusal skipped) and `nofreereturn` (the return
skipped).

### Pages paid for together (2026-12-26, S29-518)

`user_pages_pay(sponsor, n, exempt)` is the account's and the pool's yes to `n` single pages, or neither's. It looks for room first:
in the limits (`account_has_room`, which tells whom a limit refuses, as a charge does), then in the pool, which reclaims until it has it
or nothing is left (the account is told). Its caller holds no lock, so the CPU is offered between two steps of the reclaim
(`sched_loop_pause`), and a thread that is to die gets `-T_E_IO`. Then both are charged. While the pool reclaims nobody is charged, so a request that is
refused took no page from anybody for that time. When somebody takes the room between the look and the charge,
the account's charge goes back and it looks again. `alloc_user_page_paid` then takes one of
them: it is the sponsor's as any other is, so `free_pages` returns the charge. `user_pages_unpay` returns
what was paid for and not taken. A page that is paid for and that the machine has not got is NULL and stays
paid for.

`struct user_stock` is a list of such pages on their way into an address space, with the number of charges the space
has made for pages that are not in it yet. It belongs to one thread, on whose stack it lies, and it is
handed down as a parameter to whoever takes a page for the space. `user_stock_take(s, own)` and
`user_stock_put(s, pg, own)` move one page; `own` says that a charge of the space goes with it, as for all but the
copy of a page that a fork shares.

## Prosecution

- `pa_to_kva` is good for a page that the allocator gave out, and for what the
  map calls mapped (`phys_pa_is_ram`); of any other address it faults. A caller
  with an address from elsewhere (firmware, a device) asks first.
- The magazine fast path's soundness is the mask PLUS the set's lock:
  the mask pins the CPU and excludes same-CPU IRQ re-entry, the lock
  excludes a peer. Any path that touches `g_percpu` holds that set's
  lock; a peer-CPU touch under the mask alone is the October 21 defect
  (below).
- `mag_alloc`/`mag_free` init page fields OUTSIDE the critical
  section — correct only while the page is private to the caller;
  a future shared-magazine design loses that.
- Anything reading `page.refcount` as a share count.
- **`cow_share` is not this layer's field.** It is zeroed at init for a
  clean start and otherwise untouched; no allocator path may read,
  write, or preserve it. A future allocator that "helpfully" maintains
  it recreates the refcount trap at the next field along.
- **A new `struct page` field is now a real BSS cost.** The slack is
  gone, so the next one grows the struct and the whole per-RAM array
  with it. The static assertion is the gate; do not raise it to make a
  field fit.

### The instrument trap: `phys_free_pages()` was blind to order-0

Since 2026-12-26 it counts what the CPUs keep parked as well (`magazines_held_pages`, each
set under its own lock). Until then `/ctl/memory` lost 16 MiB whenever one CPU refilled its
2 MiB blocks, and a scenario took that for a leak. The buddy and the sets are read one after the
other, so a page that a peer moves between them is counted twice or not at all, and an exact round
trip still needs `test_free_pages_settled`. What follows is how the blindness was met.

Worth its own heading because it produced a red that reads exactly like
a broken mechanism.

**An order-0 free does not reach the buddy at all.** `mag_free` pushes
it onto the current CPU's magazine, so the buddy's free count never
moves. A test that sampled `phys_free_pages()` across an order-0
teardown therefore measured **zero delta whether the free happened or
not** — the instrument is blind to both arms equally, which is
indistinguishable from the code under test doing nothing.

That is the failure mode to fear: a blind instrument does not report
"cannot measure", it reports the number that means "broken". The copy-on-write
teardown test hit it, and the only reason a working mechanism did not get
"fixed" around it was a temporary diagnostic rather than reasoning from
theory.

`magazines_drain_all()` before each sample makes the figure a true total
again, provided no peer refills a set between the drain and the sample (the
drain is safe at any time, but it is not a measurement; see October 21). Measured with the drain in place: the private teardown returns one
page, the shared teardown returns zero.

**It reads short too.** A refill moves 8 pages out of the buddy, so an exact round
trip with no drain reads 8 short on a kernel with no leak when the test's CPU starts
with an empty magazine: forcing that gave `free_before=487439 free_after=487431`, with
the leak test's message. One boot's suite likely died this way (2026-11-02; that boot
printed no numbers). The kernel tests' exact round trips use `test_free_pages_settled`,
which drains and reads until two reads agree, so a peer's refill during a walk does not
count and a real leak still reads short. A peer holding a page across a test still does;
only stopping the peers would remove that. `test_burrow` keeps its raw read and a stated slop.

**The earlier draft of the same test was worse — it passed.** It asserted
on `PG_FREE`, which is unusable here because the buddy's coalesce anchors
on the **lower-pfn** buddy: a freed page that merges rightward never gets
the flag set on its own `struct page`, so the assertion succeeded
vacuously. A vacuous pass and a blind zero are the same defect at
different signs.

The surviving form asserts the **difference between two otherwise
identical runs**, so the incidental allocations on the path cancel
instead of having to be reasoned about individually.

The pool's questions (B-1a'): that every user-page allocation site is
`alloc_user_pages`, never a bare `alloc_pages` (a page the pool never saw
is a hole in the bound); that every `PG_USER` page is freed through
`free_pages` at the ORDER it was allocated (only the head page carries the
tag, so an order>0 block freed page by page returns one page of 2^k -- the
tightening drift -- and a block freed at a larger order returns more than
it charged -- the loosening one); that no path splits or coalesces a
`PG_USER` block while allocated; that `alloc_pages` hands over a clear
`PG_USER` (a stale tag on a recycled page would return a charge nobody
made); and that the exempt path only ever ADDS to the count.

`PG_CLEAN`'s questions: that nothing but `pages_leave` sets it, behind the wipe and for the pages wiped; that a new way out of the
allocator takes it off all pages of the block and not off its head; that whoever says `KP_ZERO_LATER` writes nothing before `pages_zero`
has been over it, on its way out too; that no path writes to memory that is free (a device behind its buffer's end, which the clearing at the
next allocation used to hide); and that a flag set with `=` on a page that is free is `page_becomes`; and that whoever gives a device an address has its pages freed by `free_device_pages`.

## Seams

[[seam-buddy-bulk-op]] · [[seam-mm-directmap-cap-absolute]] ·
[[seam-sparse-mpidr]] (the magazines leg).

## Caveats

- `docs/reference/06-allocator.md` (absorbed) was frozen at P1-D with
  one current #807 paragraph stitched in: `struct page` given as
  32 bytes throughout (and the array as 16 MiB with it), three
  reservations not five, no F3 cap, no #808, SLUB listed as "not yet
  implemented" — and its head claimed refill amortizes "each
  acquisition covers 8 pages" while the appended #807 paragraph
  correctly describes per-page acquisition: the assert-and-opposite
  shape, in the doc the magazines.c header explicitly corrects.
- `mm/phys.h`'s own file comment is frozen at P1-D ("kpage_alloc
  returns a void* that's a cast load PA — TTBR0 identity-maps…";
  "returns PA-as-void*") while phys.c documents the P3-Bb KVA
  correctly — header-vs-body partial update in code.

## Provenance

[[chg-2026-05-04-p1d-phys-allocator]] →
[[chg-2026-05-05-p1id-closing-audit]] (F29/F34/F37 among them) →
P3-Bb direct map / P3-Bda / P4-E initrd →
[[chg-2026-05-26-16bg-hardening-f3f4f5]] (the cap + the barriers) →
[[chg-2026-05-31-807-magazines]] →
[[chg-2026-05-31-808-directmap-pagemap]] →
[[chg-2026-08-16-page-cow-share]] (the pad spent, and the
order-0 instrument trap) →
[[chg-2026-09-23-b1a-prime-capacity]] (the user pool, physical:
`alloc_user_pages`, `PG_USER`, the return at `free_pages`) →
thread-model C6, 2026-10-27 (`capacity_charge` / `capacity_uncharge`: user
threads' kernel memory joins the pool).

## October 21: each CPU's magazine set gets its own lock (Corona)

Until now the fast path's only exclusion was the IRQ mask, and
`magazines_drain_all` was documented quiescent-only. The in-kernel suite
did not honour that: 21 test call sites drain after `smp_init`, with
kthreads runnable on peer CPUs. A host model of the real bodies under
ThreadSanitizer (2026-10-07, `work/oct5-as-r9/mag-double`) produced 7575
silent double allocations with the #807 count guard never firing, because
the count stays in range while a drain and a push or pop interleave.

The operator chose a per-CPU lock (vote, 2026-10-21) over an IPI-per-CPU
drain and over a test-only stop-the-world. `struct percpu_data` carries a
spinlock. `mag_alloc` and `mag_free` mask IRQs, pick the local set with
`my_cpu()`, then take its lock. `magazines_drain_all` takes each set's
lock in turn, irqsave. Lock order: magazine lock, then zone lock; no
path holds two magazine locks ([[lock-magazine-set]]). This is the
heritage design: illumos kmem's per-CPU cache takes `cc_lock` on every
alloc and free, and Linux's per-CPU page lists gained a per-CPU spinlock
in 2022 for remote draining. ARCH 6.3 now says the hot path takes no
SHARED lock, instead of "lock-freedom".

The witness is `tools/test-magazines.py`: the actual bodies and structs,
extracted, under TSan, with three CPUs churning their own sets and a
fourth draining. Clean: no race report, no page handed to two owners,
every page back in the zone exactly once. Three mutants each drop one
side's lock (the drain's, the alloc's, the free's) and must draw a race
report, and the same model on the pre-lock `magazines.c` (pinned at
b057de8eb) must fail; `--mutants` runs all five legs ([[gate-magazines-tsan]]).
Its guest twin, `phys.drain_meets_live_owners`, drains while three kthreads
churn their own sets, each stamping every page it holds and checking the
stamps before freeing them; a drain that freed a page its owner was popping
would let a second owner overwrite the stamp. Each owner is placed on one
of the drainer's peers with `ready_on` and woken by IPI: in-kernel tests
send no idle-peer IPIs, and `sched()` steals only onto an empty tree, so a
`ready()`d owner runs on the drainer's own CPU. Its first run did exactly
that and never met its premise, a drain while an owner reports another
CPU, which the test asserts before the stamps. The owners churn until the
drainer releases them, which it does once 64 of its drains have each begun
while at least one owner last reported a CPU other than the drainer's. A fixed iteration count is not enough,
because nothing orders one kthread's first instruction before another's
last: the owners can finish before the first drain. An owner's floor is
4000 iterations; one never released ends five seconds after its first run,
by the clock and not by a count, so a drainer that never comes fails the
test (`the drainer never drained`) inside the boot's timeout on any
emulator instead of hanging it. A failure prints how long after the owners
were placed the first drain came (with no drain, how long the drainer
waited) and how many context switches the placing CPU made meanwhile; both
origins are read before the first owner can run. With one CPU there is nothing to hold: an
owner runs only when the drainer yields, after its first drain.

The evidence of 2026-10-22, at 7062e8926, is for the test as it stood before
its release gate and its owners' clock. On each of the three sabotaged trees
(the pre-lock bodies, the drain unlocked, the alloc unlocked) the twin died
before any stamp was checked: a page freed into the buddy twice is still
linked after its first pop clears its links, so a later refill's pop in
`buddy_alloc`, under an owner's `mag_alloc`, writes through NULL. On the
locked tree it passed in every gate leg (CONTROL, CONTROL-Q and UBSan
1901/1901; SMP five configurations of ten boots each). The kill is evidence
only beside that pass, since the criterion admitting a fault was widened
after the first run that showed one.

The drain is now safe, not a measurement: the Loom private fixture's
unpinned-reap release witness stays removed, because it needs a stable
global count, which a production counter would give and a drain cannot.

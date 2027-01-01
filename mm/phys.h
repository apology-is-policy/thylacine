// Physical allocator coordinator. Wires the buddy zone and per-CPU
// magazines together, performs DTB-driven bootstrap, and exposes the
// public allocation API per ARCHITECTURE.md §6.3.
//
// kpage_alloc returns an address in the direct map (arch/arm64/directmap.h).

#ifndef THYLACINE_MM_PHYS_H
#define THYLACINE_MM_PHYS_H

#include <thylacine/page.h>
#include <thylacine/types.h>

#include "rammap.h"
#include "ramtree.h"

// Ask the device tree what memory the board has and who has what of it already
// (ramtree.h). After dtb_init, once, with the MMU off. When it answers false the boot must
// not go on, and *f says why.
bool phys_discover(const struct ram_boot *b, struct ram_fault *f);
// Whether this board's devices have memory of their own, in phys_map()->devices (ramtree.h).
enum ram_devices phys_devices(void);
#ifdef KERNEL_TESTS
enum ram_devices phys_devices_for_test(enum ram_devices d);     // answers so from now on; returns what it was
#endif

// What it found. Read only.
const struct ram_map *phys_map(void);

// Bring up the physical allocator on that map: place the page frames, give the free runs
// to the buddy, reset the magazines. Returns true; whatever does not fit extincts.
bool phys_init(void);

// Diagnostic accessors used by the boot banner.
u64 phys_total_pages(void);     // pages of RAM in use, over all banks
u64 phys_free_pages(void);      // free pages, the buddy's and what the CPUs keep in stock
u64 phys_reserved_pages(void);  // total - free, computed at init

// True iff `pa` lies in RAM that is in use and that firmware lets us map, reservations
// included. Every page the allocator hands out is such a one and has a writable
// direct-map alias; a device's registers are not and have no alias at all.
bool phys_pa_is_ram(paddr_t pa);

// True iff [pa, pa + size) shares a byte with any RAM, also what is not in use, or with
// anything that is held: no device has its registers there. A range that wraps does.
bool phys_range_touches_ram(paddr_t pa, u64 size);

#ifdef KERNEL_TESTS
// The pages that have a frame, [base, end): from the first bank to the last page in use.
// NULL args are skipped. Used by the direct-map sweep test.
void phys_zone_bounds(paddr_t *base, paddr_t *end);
// The end of the last bank, in use or not.
paddr_t phys_ram_end(void);
#endif // KERNEL_TESTS

// =============================================================================
// B-1a' (ARCH 6.5 "Capacity, and the I-32 default"): the user pool.
// =============================================================================
//
// The memory bar: a program is never refused memory while free memory exists.
// So the I-32 default budget is all that is free when the first Proc is made but
// a reserve -- the TCB's working set (the Larder page cache, DMA, the slabs; NOT the Image
// cache, which is pool memory) -- and that same figure is every Proc's hard
// maximum. A per-Proc
// budget alone cannot keep the bar's other half (the TCB keeps running under a
// memory bomb): N Procs each within the default would together take the
// reserve. The POOL is the machine-wide bound, and it is PHYSICAL: it counts
// the pages allocated for users -- data pages, pagemap nodes, page tables --
// charged here at allocation (alloc_user_pages) and returned at the ONE place
// a page can leave (free_pages), so a page that lives is counted and a page
// that is freed is not, whoever frees it and under whatever counter it was
// held. A NON-exempt allocation is refused when it would take the pool past
// its size; an exempt one (the TCB) is counted but never refused,
// which is what the reserve is for. There is no OOM victim selection: a
// refused allocation fails the syscall or the fault (proc_fault_terminate) of
// the Proc that asked, never a bystander.
//
// The per-address-space count (AddrSpace.page_count) keeps the HOLDER reading
// -- every space that maps a page counts it, so a COW-shared page is charged
// to both sharers and a fork is bounded by the cap -- while the pool counts
// the page once, as the buddy does. That is the Linux memcg shape, and it is
// what keeps a fork of a large process from being refused while free memory
// exists: the clone costs the pool only its node mirror (audit F5).
//
// The reserve is max(CAPACITY_RESERVE_MIN_PAGES, total / 8), clamped to half
// of what is free so a tiny guest still boots with a usable pool. The pool is
// the rest of what is FREE there, not of all RAM: the kernel's image, the page
// array and the initrd (118 MiB of a 2 GiB guest) never come back, and while the
// pool was counted from all RAM, programs could take the last page there was with
// the pool 77 MiB short of its bound. 256 MiB is the
// TCB's measured ceiling with headroom: the Larder of a session with the system at both
// ends caches at most 128 MiB (LARDER_PAGE_ENTRIES; any other's is user memory, and so are
// the session's own buffers when a user attached it), the DMA envelope 64 MiB, the slabs,
// the L0 root (one
// per address space -- the child axis), kproc's kernel stacks plus at most
// THREAD_KSTACK_CACHE_MAX stacks cached between threads (512 KiB), DMA buffers
// (the warden's allowance, I-34), the kernel stack range's L3 tables. A user
// Proc's thread is NOT reserve memory: its kernel stack and slot are charged to
// the pool (THREAD_POOL_PAGES, capacity_charge), so a thread bomb runs into the
// pool's bound, never the reserve's (ARCH 7.3.5). What it leaves behind is one
// table per 64 stacks, and a table is never freed, so the tables are bounded by
// pool / (64 * THREAD_POOL_PAGES) pages, 1/320 of the pool, and stay until
// reboot. The direct map asks the reserve for nothing: its tables are in the
// image. Nor is the Image cache
// reserve memory: a cached file's pages are user pages,
// charged to the pool like every other, and they are what the pool reclaims
// under pressure -- an idle image (cached, mapped by no one) is stripped of
// its pages before a user allocation is refused, the way Plan 9's imagereclaim
// runs when the page pool runs low and Linux's page cache gives way to
// anonymous demand (capacity_set_reclaim, image_cache_reclaim), and after it the
// pages that users' 9P sessions cache (larder_reclaim). The counters are u32 pages
// (16 TiB), like page_count.
#define CAPACITY_RESERVE_MIN_PAGES  65536u    // 256 MiB at 4 KiB

void capacity_init(void);           // right before the first Proc; until then only an exempt charge lands
u32  capacity_pool_pages(void);     // free there, minus the reserve: the default budget and the hard max
u32  capacity_pool_charged(void);   // user pages allocated and not yet freed, exempt included
u64  capacity_pool_aside(void);     // of those, what pages_set_aside took off its account for good
struct pressure;
struct pressure *capacity_pressure(void);   // the pool's level; judged under the account tree's lock

// Of the charged pages, those that a cache holds and gives back when the pool asks
// (capacity_set_reclaim): what users' 9P sessions have cached, and the images that no program
// maps. They are charged, and in nobody's way. What a program may still have, and how near the
// pool is to its end, goes by the others: capacity_pool_taken. Both counts are one word, and a
// cache's page comes and goes in both at once: at no moment is it taken.
void capacity_pool_counts(u32 *charged, u32 *spare);      // both as they are at one moment
u32  capacity_pool_taken(void);
void capacity_judge(void);                  // the pool's level afresh, under the account tree's lock
// Some that were `was` are `now`, with no page allocated or freed. Any lock may be held but a run
// queue's and the account tree's.
void capacity_spare_moved(u32 was, u32 now);
u32  capacity_reserve_pages(void);  // the TCB reserve

// A user allocation: charged to the pool (refused past it unless `exempt`),
// then allocated like alloc_pages, then tagged PG_USER so free_pages returns
// the charge. NULL, with nothing charged, when the pool or the buddy refuses. A
// buddy without such a block reclaims like a full pool (alloc_pages_reclaiming); for one
// above 2 MiB, which that cannot make, neither does, nor while the search for its size rests.
struct page *alloc_user_pages(unsigned order, unsigned flags, bool exempt);
// The same with the account named: alloc_user_pages charges the caller's own.
struct MemoryAccount;
struct page *alloc_user_pages_for(struct MemoryAccount *sponsor, unsigned order,
                                  unsigned flags, bool exempt);

// The same from what is free now, for a cache: never exempt, and a refusal reclaims
// nothing and counts as none on `sponsor`. A caller may hold a spinlock, so no limit is
// asked: where one is set, on `sponsor` or above it, there is nothing to have.
struct page *alloc_user_pages_at_hand(struct MemoryAccount *sponsor, unsigned order, unsigned flags);
// One page of those, for a cache that gives it back when the pool asks: spare from its first
// moment to its free. The caller holds the lock under which the cache is looked at for the pool
// (capacity_set_reclaim) until the page can be found there. There is none while somebody has looked for
// room and not asked the pool again.
struct page *alloc_user_cache_page(struct MemoryAccount *sponsor);
// Whether a cache may take blocks of these sizes for its tables, all of them, asked before the first:
// the pool has the room and the machine has the blocks.
// Those that it takes and gives back for want of the next are missing for whoever searches meanwhile,
// and no look finds them.
bool capacity_cache_fits(const size_t *bytes, unsigned n);

// Single pages for a caller that must have all of them or none: `n` are asked of the
// sponsor's limits and of the pool in one step, and then taken one by one. Refused, nobody
// was charged, not even while the pool reclaimed (but for a moment, when others took the room
// between the look and the charge). A page taken is
// the sponsor's like any other, and free_pages returns its charge; what was paid for and is
// not taken goes back by user_pages_unpay. `flags` as alloc_pages'. NULL: the machine has no
// page, and that one stays paid for.
// The caller holds no lock: between two steps of the reclaim the CPU is offered. 0, -T_E_NOMEM,
// or -T_E_IO for a thread that is to die.
int user_pages_pay(struct MemoryAccount *sponsor, u32 n, bool exempt);
void user_pages_unpay(struct MemoryAccount *sponsor, u32 n);
struct page *alloc_user_page_paid(struct MemoryAccount *sponsor, unsigned flags);

// Such pages, zeroed, on their way into an address space (burrow_commit). One thread's: it
// lies on that thread's stack and is handed to whoever takes a page for it. `own` is a page
// that the space pays for, one that it did not map before, a node of a map or a table. The
// copy of a page that a fork shares is not: the space's count has the shared one already.
struct user_stock {
    struct page *head;      // linked by page->next
    u32          pages;     // on the list
    u32          charged;   // charged to the space for pages that are not in it yet
};

static inline struct page *user_stock_take(struct user_stock *s, bool own) {
    struct page *pg = s->head;
    if (!pg || (own && s->charged == 0)) return NULL;
    s->head = pg->next;
    pg->next = NULL;
    s->pages--;
    if (own) s->charged--;
    return pg;
}

static inline void user_stock_put(struct user_stock *s, struct page *pg, bool own) {
    pg->next = s->head;
    s->head = pg;
    s->pages++;
    if (own) s->charged++;
}

// Kernel data that a user pays for: `bytes` rounded up to 2^n pages of the pool, on
// `sponsor`. The first for a caller that may hold a spinlock: NULL where a limit is set, as
// above. The second asks the limits, and its caller holds no lock that account_admit's may
// not. `at_hand`: from what is free now, as above; else a refusal reclaims first, and `exempt`
// is never refused by the pool. None sleeps. free_user_bytes takes the same `bytes`; NULL is
// nothing.
void *alloc_user_bytes(struct MemoryAccount *sponsor, size_t bytes, unsigned flags,
                       bool at_hand, bool exempt);
void *alloc_user_bytes_asking(struct MemoryAccount *sponsor, size_t bytes, unsigned flags, bool exempt);
void free_user_bytes(void *at, size_t bytes);
void free_user_bytes_unwritten(void *at, size_t bytes);  // as free_pages_unwritten

// The kernel memory a user Proc's existence costs that is not a user page (a
// thread's kernel stack and slot, ARCH 7.3.5): charged to the same pool, with
// the same bound and the same reclaim under pressure, by its owner, who keeps
// the count and returns it exactly once. false, with nothing charged, when the
// pool refuses. Same calling context as alloc_user_pages.
bool capacity_charge(u32 npages, bool exempt);
// A program's charge if the pool has room as it is, for a caller that holds a lock: nothing is
// reclaimed, and pressure_deliver is owed once the lock is dropped (account_tree_unlock calls it).
bool capacity_charge_now(u32 npages);
// The same search for a caller with a question of its own, which holds no lock: it asks, and while it
// is refused, takes one step of the reclaim toward `npages` and asks again. There are as many steps
// as the caches are large, so the CPU is offered before each but the first. False: the last answer
// holds, since `npages` more would not fit though all that is spare were given, or since several looks
// in a row found nothing, or the thread is to die (`dead`). A question that others can turn into a yes
// without room is asked once more then. As long as each look finds something it goes on: whoever
// makes room is the first to ask for it, but others may take it.
struct capacity_search { u32 vain; bool looked, on, dead; };     // all 0 at first
bool capacity_search_on(struct capacity_search *s, u32 npages);
void capacity_search_end(struct capacity_search *s);
// capacity_charge for a program and a caller that holds no lock: by those steps.
bool capacity_charge_in_turns(u32 npages);
void capacity_uncharge(u32 npages);
// Whether the pool is within its size with all that is charged to it, after the same reclaim.
// For a program that is about to keep pages which an exempt caller took: they are counted, and
// may have come out of the reserve, where they cannot stay for a program. The caller holds no lock.
bool capacity_within_size(void);

// The reclaim step under pressure (B-1a' audit F8): when a NON-exempt
// allocation would take the pool past its bound, alloc_user_pages calls the
// registered functions, in the order they were added, with the pages still
// missing, until one has freed some, and retries the charge; it gives up (NULL) when
// nothing was reclaimable. A function may free less than was asked for, and is asked
// again before the next one is. The Image cache adds image_cache_reclaim at init,
// then the Larder larder_reclaim. Runs in
// the allocating context, under whatever that holds (as->lock for a fault), and on several
// CPUs at once: the function must take no lock an allocator's caller can hold,
// must allocate nothing, and returns when what it took off is back in the pool, never on its
// way. Before it says that it has nothing it has looked at each of its caches under the lock that
// the cache takes pages under (alloc_user_cache_page).
// It gives SCHED_LOOP_STRIDE pages at most, for each is wiped. alloc_pages_reclaiming runs the
// same steps.
typedef u32 (*capacity_reclaim_fn)(u32 npages);
void capacity_set_reclaim(capacity_reclaim_fn fn);   // one function more; at boot, before the first Proc

// Around what a cache gives back of itself, since a session or a file ends: as much as the function
// above gives in a call, taken off, freed, and then the end. Spare pages go in no other way. Until
// they are taken the reclaim must find them, and from then on whoever finds nothing waits for the
// end. So the CPU is offered between two such steps, and in none; each does what that function
// may do, and nothing else. The caller holds no lock.
void capacity_step_begin(void);
void capacity_step_end(void);
void capacity_spare_taken(void);        // says so of spare pages: extinct outside a step

#ifdef KERNEL_TESTS
// Tests only: hold `npages` of the pool without allocating (an exempt charge,
// never refused), and give them back.
void capacity_pool_park_for_test(u32 npages);
void capacity_pool_unpark_for_test(u32 npages);
u32  capacity_pool_spare(void);
// `fn` alone, or nothing at all, in place of every registered step, until the restore.
void capacity_reclaim_only_for_test(capacity_reclaim_fn fn);
// The same, but as a registered one is: in a step, and in it whatever a step may do.
void capacity_reclaim_step_for_test(capacity_reclaim_fn fn);
// How many pages count as spare meanwhile, for a search that asks whether a look can help: with too few
// there is none. Until this nobody says, and one look in vain is the last.
void capacity_reclaim_spare_for_test(u32 pages);
// `fn` runs each time that a search asks so: behind a question that was refused, before the answer.
void capacity_reclaim_spare_asked_for_test(void (*fn)(void));
// From here until it says false the calling thread wants the pool to itself: how often another thread
// moved one of its counts, and whether anybody was between a look and the question (alloc_user_cache_page)
// when the last charge of its own landed.
void capacity_pool_alone_for_test(bool on);
u32  capacity_pool_beside_for_test(void);
void phys_beside_from_for_test(int last_tid);
bool phys_beside_on_for_test(void);
u32  phys_beside_said_for_test(u32 i, int *tid, s64 *net, bool *child);
bool capacity_pool_had_in_search_for_test(void);
// Behind the calling thread's next look at the counts `then` runs, once: what another CPU may do there.
void capacity_pool_behind_a_look_for_test(void (*then)(void));
// What that thread's own steps have added to each of the counts, and the least and the most so far of what
// they added to what is taken.
struct pool_steps { s32 charged, spare, least, most; };
struct pool_steps capacity_pool_own_steps_for_test(void);
// Whether the calling thread works for that one, from here on if it asks to; and what those that do have
// charged. Theirs are neither its own steps nor another's.
bool capacity_pool_helps_for_test(bool from_here_on);
// Whether anybody counts, or the calling thread itself (`here`); and whether there were more threads than
// the count can follow, so that it may be wrong.
bool capacity_pool_counted_for_test(bool here);
bool capacity_pool_lost_for_test(void);
s32  capacity_pool_helped_for_test(void);
// The calling thread has taken t's pages. And: what it gives back from here until it says NULL are those of
// t, which has ended. That is the step of who took them, not the calling thread's.
struct Thread;
void capacity_pool_thread_made_for_test(const struct Thread *t);
void capacity_pool_thread_freed_for_test(const struct Thread *t);
// What the word of the two counts is once `npages` have come back, and were spare if it says so.
u64 pool_word_less(u64 word, u32 npages, bool spare);
void capacity_reclaim_restore_for_test(void);
// The clock by which a search for a block rests stands at `now_ns`, or is the timer again at 0. And: no
// search rests, and the timer it is; the runner says so before each test.
void block_search_clock_for_test(u64 now_ns);
void block_search_anew_for_test(void);
// The runner releases whatever a test left parked, after every test, and
// reddens a test that passed while leaking it; answers the pages released.
u32 capacity_pool_unpark_all_for_test(void);
// The pages of every block whose head carries `flag`: the blocks that exist, as
// against what any counter says of them.
u64 phys_block_pages_for_test(u32 flag);
#endif // KERNEL_TESTS

// Public allocation API per ARCHITECTURE.md §6.3.
struct page *alloc_pages(unsigned order, unsigned flags);
// The same, but for a block of up to 2 MiB idle memory is reclaimed, 1 MiB at a time
// and 32 at most, until there is one or nothing idle is left. Behind such a search in vain it
// is alloc_pages for that size (a single page's apart) for 100 ms, behind each further one for
// twice as long, a minute at most, until a search finds a block. Charges nothing. Same
// calling context as alloc_user_pages; with KP_NOWAIT it is alloc_pages.
struct page *alloc_pages_reclaiming(unsigned order, unsigned flags);
// Whether so many pages in blocks of each order are to be had. Nothing that is given back makes a block
// above 2 MiB, or is asked for one whose search rests, so those have to be free. Whoever makes room in
// the pool for a block asks this first: else others give their cache for one that is then refused.
bool blocks_to_be_had(const u32 pages[MAX_ORDER + 1]);
// What was in a block goes with it: a page that is free holds nothing, whoever had it, so that no
// file, no message and no key outlives its owner in the memory of the machine. Wiping is most of
// the cost of a free, and grows with the block: a caller that holds a spinlock takes its blocks
// off under it and frees them behind it, unless it is a page or two. Where the lock is only its
// own space's or its own group's, no more than SCHED_LOOP_STRIDE pages go in one hold.
void free_pages(struct page *p, unsigned order);
// The same for a large block and a caller that holds no spinlock: the CPU is offered in between.
void free_pages_in_turns(struct page *p, unsigned order);
// The same for a block whose address a device was told. It is wiped and does not say that it is clean
// (PG_CLEAN): a device that is late, or that its driver forgot to stop, can still write there, and
// whoever asks for zeros next has them cleared.
void free_device_pages(struct page *p, unsigned order);
// For a block that has had nothing but zeros written to it since it was allocated. It need not be
// clean for that: who asked for no zeros may have it from the board's own start.
void free_pages_unwritten(struct page *p, unsigned order);
#ifdef KERNEL_TESTS
// In steps of `block` bytes, which is no more than a CPU's own; 0 as where there is no DC ZVA.
void pages_wipe_for_test(struct page *p, size_t n, u32 block);
// Of what the calling thread frees from here on, until it says false: the pages that are wiped
// for it, and the most spin locks it held at any one free.
void phys_wipes_watch_for_test(bool on);
u32 phys_wipes_pages_for_test(void);
u32 phys_wipes_locks_for_test(void);
// Asked behind the watch's start: the least that `of` says while a block is wiped for the thread.
void phys_wipes_least_of_for_test(const u32 *of);
u32 phys_wipes_least_for_test(void);
// Frees by an order that no block has: the thread that watches is told, any other's is the end.
u32 phys_wipes_refused_for_test(void);
// The spare pages among them, and those of these that went outside a step or, in one, under a lock.
u32 phys_wipes_spare_for_test(void);
u32 phys_wipes_loose_for_test(void);
// All that it freed, wiped or not.
u32 phys_wipes_freed_for_test(void);
// Of the pages that were zeroed for it: those that were cleared, and those that were clean.
u32 phys_wipes_cleared_for_test(void);
u32 phys_wipes_clean_for_test(void);
// Of the pages that it freed: those that say from there on that they are clean.
u32 phys_wipes_said_for_test(void);
// From here on each page that says it is clean is read before that is believed, and a lie is the end.
void phys_doubt_clean_for_test(bool on);
bool phys_page_is_zero_for_test(const struct page *p);
#endif
// For pages of alloc_pages that nobody may have again, since a device could still write there: whoever
// paid for them pays no longer, and they stay taken. Pages of the pool stay in its count, for it has
// no room for others in their place.
void pages_set_aside(struct page *p, unsigned order);
// Zero the `n` pages from `p` on; every CPU reads zeroes when it returns. A page that
// is clean is left as it is. For a caller that allocates with KP_ZERO_LATER, to zero
// a large block in pieces.
void pages_zero(struct page *p, size_t n);

void *kpage_alloc(unsigned flags);   // single 4 KiB page; returns PA-as-void*
void  kpage_free(void *p);

#endif // THYLACINE_MM_PHYS_H

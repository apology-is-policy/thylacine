// Per-CPU magazines (Bonwick & Adams 2001, illumos kmem) layered in
// front of the buddy allocator. Each CPU has small stacks of pre-
// fetched pages at the most common allocation orders (0 = 4 KiB and
// 9 = 2 MiB). Fast path: pop / push a single page, no buddy lock.
// Slow path: refill on empty, drain on full — both batch operations
// that amortize one buddy-lock acquisition over MAGAZINE_SIZE pages.
//
// One magazine set per CPU (NCPUS = DTB_MAX_CPUS), indexed by
// my_cpu() = MPIDR_EL1.Aff0. The fast path runs with IRQs masked so a
// CPU touches only its own set, non-reentrantly (an IRQ-context alloc
// cannot re-enter; preemption -- being IRQ-driven -- cannot migrate the
// thread mid-op onto another CPU's set). Each set also has its own
// spinlock, taken inside the mask by the owner on every alloc and free
// and by any CPU that drains the set: the mask alone excludes nothing
// running on a peer, so without the lock a peer's drain could pop an
// entry the owner was pushing or popping and hand one page to two
// owners with every count in range. The interface is fixed so callers
// don't change. Before #807 NCPUS was pinned at 1 with my_cpu()==0 and
// no IRQ discipline -- all CPUs shared one set and raced the non-atomic
// count RMW under -smp >1.
//
// Per ARCHITECTURE.md §6.3.

#ifndef THYLACINE_MM_MAGAZINES_H
#define THYLACINE_MM_MAGAZINES_H

#include <thylacine/page.h>
#include <thylacine/smp.h>      // DTB_MAX_CPUS
#include <thylacine/spinlock.h>
#include <thylacine/types.h>

// 16 entries per magazine matches Linux's per-CPU page cache default.
#define MAGAZINE_SIZE       16

// Two magazine orders: 4 KiB (the page-allocator default) and 2 MiB
// (matches the L2 block size for kernel large mappings — useful for
// future direct-map / vmalloc allocations).
#define MAG_IDX_ORDER_4K    0
#define MAG_IDX_ORDER_2M    1
#define NUM_MAG_ORDERS      2

struct magazine {
    int count;                              // entries in use [0, MAGAZINE_SIZE]
    struct page *entries[MAGAZINE_SIZE];
};

struct percpu_data {
    spin_lock_t lock;                       // both sets; magazine lock -> zone lock
    struct magazine mags[NUM_MAG_ORDERS];
};

#define NCPUS               DTB_MAX_CPUS   // #807: one set per CPU (was 1).

extern struct percpu_data g_percpu[NCPUS];

// Reset all magazines to empty. Called from phys_init.
void magazines_init(void);

// Try to allocate a page via the local magazine. Returns NULL when:
//   - the requested order isn't magazine-managed (caller should fall
//     through to buddy_alloc directly), OR
//   - the magazine was empty and the buddy refill failed (OOM).
struct page *mag_alloc(unsigned order);

// Try to free a page via the local magazine. Returns true when freed
// (caller's job is done); false when order isn't magazine-managed, or an
// allocator is on its last try (caller should fall through to buddy_free).
bool mag_free(struct page *p, unsigned order);

// Drain ALL per-CPU magazines back to the buddy, each set under its own
// lock, so it is safe at any time: a peer allocating concurrently sees its
// set before or after the drain, never during. The in-kernel suite calls it
// for clean accounting.
void magazines_drain_all(void);

// The pages in all sets: free, and nothing the buddy counts. Each set is read
// under its own lock, one after the other.
u64 magazines_held_pages(void);

// The last try before a refusal: every CPU's parked blocks go back to the
// buddy, none are parked while it asks, and NULL means that no free memory
// makes a block of this order.
struct page *mag_alloc_last(unsigned order);

#endif // THYLACINE_MM_MAGAZINES_H

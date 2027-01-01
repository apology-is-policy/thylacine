// Per-CPU magazines (Bonwick & Adams 2001, illumos kmem) layered in
// front of the buddy allocator. Each CPU has one small stack of
// pre-fetched single pages (order 0, 4 KiB). Fast path: pop / push a
// page, no buddy lock. Slow path: refill on empty, drain on full, half
// a magazine each time.
//
// A larger block is never parked: it is the buddy's as soon as it is
// freed, where it merges and every CPU finds it.
//
// One magazine per CPU (NCPUS = DTB_MAX_CPUS), indexed by
// my_cpu() = MPIDR_EL1.Aff0. The fast path runs with IRQs masked so a
// CPU touches only its own, non-reentrantly (an IRQ-context alloc
// cannot re-enter; preemption -- being IRQ-driven -- cannot migrate the
// thread mid-op onto another CPU's). Each also has its own spinlock,
// taken inside the mask by the owner on every alloc and free and by any
// CPU that drains it: the mask alone excludes nothing running on a
// peer, so without the lock a peer's drain could pop an entry the owner
// was pushing or popping and hand one page to two owners with every
// count in range. Before #807 NCPUS was pinned at 1 with my_cpu()==0
// and no IRQ discipline -- all CPUs shared one magazine and raced the
// non-atomic count RMW under -smp >1.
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

struct magazine {
    int count;                              // entries in use [0, MAGAZINE_SIZE]
    struct page *entries[MAGAZINE_SIZE];
};

struct percpu_data {
    spin_lock_t lock;                       // guards mag; magazine lock -> zone lock
    struct magazine mag;
};

#define NCPUS               DTB_MAX_CPUS   // #807: one per CPU (was 1).

extern struct percpu_data g_percpu[NCPUS];

// Reset all magazines to empty. Called from phys_init.
void magazines_init(void);

// Try to allocate a page via the local magazine. Returns NULL when:
//   - order isn't 0 (caller should fall through to buddy_alloc), OR
//   - the magazine was empty and the buddy refill failed (OOM).
struct page *mag_alloc(unsigned order);

// Try to free a page via the local magazine. Returns true when freed
// (caller's job is done); false when order isn't 0, or an allocator is on
// its last try (caller should fall through to buddy_free).
bool mag_free(struct page *p, unsigned order);

// Drain ALL per-CPU magazines back to the buddy, each under its own lock,
// so it is safe at any time: a peer allocating concurrently sees its own
// before or after the drain, never during. The in-kernel suite calls it
// for clean accounting.
void magazines_drain_all(void);

// The pages in all sets: free, and nothing the buddy counts. Each set is read
// under its own lock, one after the other.
u64 magazines_held_pages(void);

// The last try before a refusal: every CPU's parked pages go back to the
// buddy, none are parked while it asks, and NULL means that no free memory
// makes a block of this order.
struct page *mag_alloc_last(unsigned order);
// Whether that would find so many pages in blocks of each order, with nothing taken.
bool mag_finds_last(const u32 pages[MAX_ORDER + 1]);

#endif // THYLACINE_MM_MAGAZINES_H

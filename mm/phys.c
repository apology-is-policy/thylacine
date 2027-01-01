// Physical allocator coordinator. The board's map of memory (rammap.h, filled from the
// device tree by ramtree.c) says which pages there are and which are somebody's; the
// tables of the direct map and the frames are laid into its lowest free run, and every
// free run that is left goes to the buddy. Per ARCHITECTURE.md section 6.3.

#include "phys.h"
#include "buddy.h"
#include "devmem.h"
#include "magazines.h"

#include "../arch/arm64/hwfeat.h"    // hw_zva_block
#include "../arch/arm64/mmu.h"
#include "../arch/arm64/timer.h"    // timer_now_ns: until when a search for a block rests

#include <thylacine/dtb.h>
#include <thylacine/errno.h>
#include <thylacine/extinction.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/spinlock.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/visibility.h>

static struct ram_map g_ram;             // written by phys_discover and phys_init alone
static enum ram_devices g_devices;
static struct ram_range g_span;          // the frames' pages, first bank to last
static u64 g_initial_free_pages;

bool phys_discover(const struct ram_boot *b, struct ram_fault *f) {
    if (!ram_from_tree(&g_ram, b, f)) return false;
    g_devices = ram_place_for_devices(&g_ram);
    return true;
}

enum ram_devices phys_devices(void) {
    return g_devices;
}

#ifdef KERNEL_TESTS
enum ram_devices phys_devices_for_test(enum ram_devices d) {
    const enum ram_devices was = g_devices;
    g_devices = d;
    return was;
}
#endif

const struct ram_map *phys_map(void) {
    return &g_ram;
}

bool phys_init(void) {
    if (!dtb_is_ready()) {
        extinction("phys_init: DTB not ready");
    }
    mmu_map_ram(&g_ram);
    devmem_init();

    struct ram_range frames;
    if (!ram_place_frames(&g_ram, sizeof(struct page), &g_span, &frames)) {
        extinction("phys_init: no free run of memory holds the page frames");
    }
    // Every frame starts out PG_RESERVED, and those of a hole or of a held page stay so:
    // no block of the buddy grows over them.
    buddy_zone_init(&g_zone0, g_span.start, g_span.end, (struct page *)pa_to_kva(frames.start));
    for (struct ram_range r = { 0, 0 }; ram_next_free(&g_ram, &r); )
        buddy_free_region(&g_zone0, r.start, r.end);

    magazines_init();
    g_initial_free_pages = g_zone0.total_free_pages;
    return true;
}

// ---------------------------------------------------------------------------
// Diagnostic accessors.
// ---------------------------------------------------------------------------

u64 phys_total_pages(void) {
    return ram_pages(&g_ram);
}

u64 phys_free_pages(void) {
    return g_zone0.total_free_pages + magazines_held_pages();
}

u64 phys_reserved_pages(void) {
    return ram_pages(&g_ram) - g_initial_free_pages;
}

bool phys_pa_is_ram(paddr_t pa) {
    return ram_is_mapped(&g_ram, pa);
}

bool phys_range_touches_ram(paddr_t pa, u64 size) {
    return ram_touches(&g_ram, pa, size);
}

#ifdef KERNEL_TESTS
void phys_zone_bounds(paddr_t *base, paddr_t *end) {
    if (base) *base = g_span.start;
    if (end)  *end  = g_span.end;
}

paddr_t phys_ram_end(void) {
    return g_ram.banks.r[g_ram.banks.n - 1].end;
}
#endif // KERNEL_TESTS

// ---------------------------------------------------------------------------
// B-1a': the user pool (phys.h). Sized once at capacity_init; charged by every
// alloc_user_pages and returned by every free_pages of a PG_USER page, under
// no common lock, hence CAS. Zero until init, which refuses every non-exempt
// charge -- the fail-closed reading of "not sized yet".
// ---------------------------------------------------------------------------

static u32 g_user_pool_pages;
static u32 g_user_reserve_pages;
// Two counts in one word (pressure_less_spare): what is charged, never more than 32 bits can say
// (pool_take), and above it what of that a cache gives back when asked (phys.h).
static u64 g_user_pool;
static u64 g_user_pool_aside;        // of the charged ones, what was set aside: on no account
// The pool's own level (thylacine/pressure.h), judged by account.c for whoever reads the pool.
static struct pressure g_user_pool_pressure;
static u32 g_searches;               // how many have looked for room and not asked again yet

static u64 pool_word(u32 charged, u32 spare) { return (u64)spare << 32 | charged; }

#ifdef KERNEL_TESTS
// What happens on another CPU behind one thread's next look at the word: played on its own.
static struct Thread *g_looks;
static void (*g_behind_a_look)(void);
void capacity_pool_behind_a_look_for_test(void (*then)(void)) {
    g_behind_a_look = then;
    __atomic_store_n(&g_looks, then ? current_thread() : NULL, __ATOMIC_RELEASE);
}
static void pool_looked_at(void) {
    const struct Thread *who = __atomic_load_n(&g_looks, __ATOMIC_ACQUIRE);
    if (!who || who != current_thread()) return;
    __atomic_store_n(&g_looks, NULL, __ATOMIC_RELEASE);
    g_behind_a_look();
}
// While one thread has the pool to itself: how often another moved one of its counts, whether
// somebody searched when the last charge of its own landed, and what its own steps add to the counts.
// A thread's pages come back where it last ran, by whoever runs there next: `paid` has the threads whose
// pages that thread or a helper took, `frees` who gives back an ended thread's just now. `lost`: one more
// than these have room for, so the count may be wrong.
#define POOL_HELPERS 4u
#define POOL_PAID    64u
#define POOL_FREES   16u
static struct {
    struct Thread *who, *with[POOL_HELPERS];
    const struct Thread *paid[POOL_PAID];
    struct { const struct Thread *by; bool paid; } frees[POOL_FREES];
    u32 beside, nwith;
    s32 helped;
    struct pool_steps own;
    bool searching, lost;
} g_alone;
void capacity_pool_alone_for_test(bool on) {
    __atomic_store_n(&g_alone.nwith, 0u, __ATOMIC_RELEASE);
    for (u32 i = 0; i < POOL_HELPERS; i++) __atomic_store_n(&g_alone.with[i], NULL, __ATOMIC_RELEASE);
    for (u32 i = 0; i < POOL_PAID; i++) __atomic_store_n(&g_alone.paid[i], NULL, __ATOMIC_RELEASE);
    g_alone.helped = 0;
    g_alone.beside = 0;
    g_alone.searching = g_alone.lost = false;
    g_alone.own.charged = g_alone.own.spare = g_alone.own.least = g_alone.own.most = 0;
    __atomic_store_n(&g_alone.who, on ? current_thread() : NULL, __ATOMIC_RELEASE);
}
u32 capacity_pool_beside_for_test(void) { return __atomic_load_n(&g_alone.beside, __ATOMIC_ACQUIRE); }
bool capacity_pool_had_in_search_for_test(void) { return g_alone.searching; }
struct pool_steps capacity_pool_own_steps_for_test(void) { return g_alone.own; }
s32 capacity_pool_helped_for_test(void) { return __atomic_load_n(&g_alone.helped, __ATOMIC_ACQUIRE); }
bool capacity_pool_counted_for_test(bool here) {
    const struct Thread *who = __atomic_load_n(&g_alone.who, __ATOMIC_ACQUIRE);
    return here ? who == current_thread() : who != NULL;
}
bool capacity_pool_lost_for_test(void) { return __atomic_load_n(&g_alone.lost, __ATOMIC_ACQUIRE); }
bool capacity_pool_helps_for_test(bool from_here_on) {
    for (u32 i = 0; i < POOL_HELPERS; i++)
        if (__atomic_load_n(&g_alone.with[i], __ATOMIC_ACQUIRE) == current_thread()) return true;
    if (!from_here_on || !__atomic_load_n(&g_alone.who, __ATOMIC_ACQUIRE)) return false;
    const u32 i = __atomic_fetch_add(&g_alone.nwith, 1u, __ATOMIC_ACQ_REL);
    if (i < POOL_HELPERS) __atomic_store_n(&g_alone.with[i], current_thread(), __ATOMIC_RELEASE);
    return i < POOL_HELPERS;
}
static bool pool_forget_paid(const struct Thread *t) {
    bool had = false;
    for (u32 i = 0; i < POOL_PAID; i++) {
        const struct Thread *is = t;
        had |= __atomic_compare_exchange_n(&g_alone.paid[i], &is, NULL, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    }
    return had;
}
static void pool_forget(struct Thread **at, const struct Thread *t) {
    struct Thread *is = (struct Thread *)(uintptr_t)t;
    (void)__atomic_compare_exchange_n(at, &is, NULL, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}
void capacity_pool_thread_made_for_test(const struct Thread *t) {
    (void)pool_forget_paid(t);              // one that ended had this address before
    pool_forget(&g_alone.who, t);
    for (u32 i = 0; i < POOL_HELPERS; i++) pool_forget(&g_alone.with[i], t);
    const struct Thread *who = __atomic_load_n(&g_alone.who, __ATOMIC_ACQUIRE);
    if (!who || (who != current_thread() && !capacity_pool_helps_for_test(false))) return;
    for (u32 i = 0; i < POOL_PAID; i++) {
        const struct Thread *is = NULL;
        if (__atomic_compare_exchange_n(&g_alone.paid[i], &is, t, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    }
    __atomic_store_n(&g_alone.lost, true, __ATOMIC_RELEASE);
}
void capacity_pool_thread_freed_for_test(const struct Thread *t) {
    const struct Thread *const me = current_thread();
    for (u32 i = 0; i < POOL_FREES; i++) {
        const struct Thread *is = t ? NULL : me;
        if (!__atomic_compare_exchange_n(&g_alone.frees[i].by, &is, t ? me : NULL, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
        if (t) g_alone.frees[i].paid = pool_forget_paid(t);     // which nobody else reads
        return;
    }
    if (t) __atomic_store_n(&g_alone.lost, true, __ATOMIC_RELEASE);
}
static void pool_moved(u64 was, u64 now, bool charged) {
    const struct Thread *who = __atomic_load_n(&g_alone.who, __ATOMIC_ACQUIRE);
    if (!who) return;
    bool frees = false, paid = false;
    for (u32 i = 0; i < POOL_FREES; i++)
        if (__atomic_load_n(&g_alone.frees[i].by, __ATOMIC_ACQUIRE) == current_thread()) {
            frees = true;
            paid = g_alone.frees[i].paid;
        }
    if (frees || who != current_thread()) {
        if (frees ? paid : capacity_pool_helps_for_test(false))
            __atomic_fetch_add(&g_alone.helped, (s32)((u32)now - (u32)was), __ATOMIC_ACQ_REL);
        else
            __atomic_fetch_add(&g_alone.beside, 1u, __ATOMIC_ACQ_REL);
        return;
    }
    // By this step alone: what the whole pool has is moved by others too, seen in `beside` only later.
    // And each half as it moves: what is taken stops at 0, where a page that stays spare would not show.
    struct pool_steps *const own = &g_alone.own;
    own->charged += (s32)((u32)now - (u32)was);
    own->spare   += (s32)((u32)(now >> 32) - (u32)(was >> 32));
    const s32 taken = own->charged - own->spare;
    if (taken < own->least) own->least = taken;
    if (taken > own->most)  own->most = taken;
    if (charged) g_alone.searching = __atomic_load_n(&g_searches, __ATOMIC_SEQ_CST) != 0u;
}
#else
static inline void pool_looked_at(void) {}
static inline void pool_moved(u64 was, u64 now, bool charged) { (void)was; (void)now; (void)charged; }
#endif
static u64 pool_now(void) {
    const u64 word = __atomic_load_n(&g_user_pool, __ATOMIC_SEQ_CST);
    pool_looked_at();
    return word;
}

void capacity_init(void) {
    if (g_user_pool_pages) extinction("capacity_init called twice");
    // Not of all RAM: what the boot image and the kernel have by now never comes back, and a
    // pool that promised it would let programs take the last free page and the reserve with it.
    u64 free    = phys_free_pages();
    u64 reserve = phys_total_pages() / 8;
    if (reserve < CAPACITY_RESERVE_MIN_PAGES) reserve = CAPACITY_RESERVE_MIN_PAGES;
    if (reserve > free / 2)                   reserve = free / 2;    // a tiny guest keeps a pool
    u64 pool = free - reserve;
    if (pool == 0)             extinction("capacity_init: no RAM left for a user pool");
    if (pool > 0xFFFFFFFFull)  pool = 0xFFFFFFFFull;                  // u32 pages: 16 TiB
    g_user_reserve_pages = (u32)reserve;
    g_user_pool_pages    = (u32)pool;
}

u32 capacity_pool_pages(void)    { return g_user_pool_pages; }
u32 capacity_reserve_pages(void) { return g_user_reserve_pages; }
u32 capacity_pool_charged(void)  { return (u32)pool_now(); }
u32 capacity_pool_taken(void)    { return (u32)pressure_less_spare(pool_now()); }
void capacity_pool_counts(u32 *charged, u32 *spare) {
    const u64 word = pool_now();
    *charged = (u32)word;
    *spare = (u32)(word >> 32);
}
u64 capacity_pool_aside(void) { return __atomic_load_n(&g_user_pool_aside, __ATOMIC_RELAXED); }
struct pressure *capacity_pressure(void) { return &g_user_pool_pressure; }
#ifdef KERNEL_TESTS
u32 capacity_pool_spare(void) { return (u32)(pool_now() >> 32); }
#endif

void capacity_judge(void) {
    pressure_judge(&g_user_pool_pressure, g_user_pool_pages, 0u, &g_user_pool, true);
}

// Whoever moves the word looks at the thresholds by what it is behind his own step. The steps have one
// order, so of those that cross a threshold together the last sees what all of them did.
void capacity_spare_moved(u32 was, u32 now) {
    // Fewer is a sum that wraps around within the upper half.
    const u64 step = pool_word(0u, now - was);
    const u64 word = __atomic_add_fetch(&g_user_pool, step, __ATOMIC_SEQ_CST);
    pool_moved(word - step, word, false);
    pressure_moved(&g_user_pool_pressure, pressure_less_spare(word));
    pressure_deliver();
}

// Refuses a non-exempt charge that would take the pool past its size, counts
// every charge that proceeds. Returns false having changed nothing.
// `spare`: for a cache, which gives the pages back when asked.
static bool pool_take(u32 npages, bool spare, bool exempt) {
    u32 pool = g_user_pool_pages;
    u64 cur  = __atomic_load_n(&g_user_pool, __ATOMIC_RELAXED);
    for (;;) {
        const u32 charged = (u32)cur;
        if (npages > 0xFFFFFFFFu - charged)            return false;   // counter overflow (refuse)
        if (!exempt && (u64)charged + npages > pool)   return false;   // the machine-wide bound
        const u64 now = cur + pool_word(npages, spare ? npages : 0u);
        if (__atomic_compare_exchange_n(&g_user_pool, &cur, now,
                                        true, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            pool_moved(cur, now, true);
            pressure_rose(&g_user_pool_pressure, pressure_less_spare(now));
            return true;
        }
    }
}
static bool pool_charge(u32 npages, bool spare, bool exempt) {
    const bool room = pool_take(npages, spare, exempt);
    if (room) pressure_deliver();
    return room;
}

// Whether that would succeed now.
static bool pool_has_room(u32 npages, bool exempt) {
    const u64 count = (u64)(u32)__atomic_load_n(&g_user_pool, __ATOMIC_RELAXED) + npages;
    return count <= (exempt ? 0xFFFFFFFFu : g_user_pool_pages);
}

// Clamps at 0 rather than wrapping: every return pairs with a charge, so a
// wrap would mean the pairing is already broken, and a four-billion-page
// counter would hide it behind a pool that refuses everyone.
static u32 less(u32 count, u32 n) { return count > n ? count - n : 0u; }
// Each half by itself, so what is too much for the one is not taken from the other.
VISIBLE_IF_KERNEL_TESTS u64 pool_word_less(u64 word, u32 npages, bool spare) {
    return pool_word(less((u32)word, npages), less((u32)(word >> 32), spare ? npages : 0u));
}
static void pool_uncharge(u32 npages, bool spare) {
    u64 cur = __atomic_load_n(&g_user_pool, __ATOMIC_RELAXED);
    for (;;) {
        const u64 now = pool_word_less(cur, npages, spare);
        if (__atomic_compare_exchange_n(&g_user_pool, &cur, now,
                                        true, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            pool_moved(cur, now, false);
            pressure_fell(&g_user_pool_pressure, pressure_less_spare(now));
            pressure_deliver();
            return;
        }
    }
}

#ifdef KERNEL_TESTS
// What the tests have parked and not yet given back. The runner releases it
// after every test: a parking test unparks on its last line, and a failing
// assertion returns before that line with the pool full for every test after.
static u32 g_pool_parked;
// Walks every frame: slow, and for a test that wants the blocks themselves.
u64 phys_block_pages_for_test(u32 flag) {
    u64 total = 0;
    for (u64 i = 0; i < g_zone0.num_pages; i++) {
        const struct page *p = pa_to_page(g_zone0.base_pa + i * PAGE_SIZE);
        if (p->flags & flag) total += 1ull << p->order;
    }
    return total;
}

void capacity_pool_park_for_test(u32 npages) {
    if (pool_charge(npages, false, true))
        __atomic_add_fetch(&g_pool_parked, npages, __ATOMIC_RELAXED);
}
void capacity_pool_unpark_for_test(u32 npages) {
    u32 cur = __atomic_load_n(&g_pool_parked, __ATOMIC_RELAXED);
    for (;;) {
        u32 nv = (cur >= npages) ? cur - npages : 0;
        if (__atomic_compare_exchange_n(&g_pool_parked, &cur, nv,
                                        true, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            break;
    }
    pool_uncharge(npages, false);
}
u32 capacity_pool_unpark_all_for_test(void) {
    u32 n = __atomic_exchange_n(&g_pool_parked, 0u, __ATOMIC_RELAXED);
    if (n != 0)
        pool_uncharge(n, false);
    return n;
}
#endif // KERNEL_TESTS

#define CAPACITY_RECLAIM_MAX 2
static capacity_reclaim_fn g_capacity_reclaim[CAPACITY_RECLAIM_MAX];
void capacity_set_reclaim(capacity_reclaim_fn fn) {
    for (unsigned i = 0; i < CAPACITY_RECLAIM_MAX; i++) {
        if (!g_capacity_reclaim[i]) { g_capacity_reclaim[i] = fn; return; }
    }
    extinction("capacity_set_reclaim: no room for another");
}

#ifdef KERNEL_TESTS
enum { AS_REGISTERED, ONE_ALONE, ONE_STEP };
static u32 g_reclaim_replaced = AS_REGISTERED;
static capacity_reclaim_fn g_reclaim_stand_in;
void capacity_reclaim_only_for_test(capacity_reclaim_fn fn) {
    g_reclaim_stand_in = fn;
    __atomic_store_n(&g_reclaim_replaced, ONE_ALONE, __ATOMIC_RELEASE);
}
void capacity_reclaim_step_for_test(capacity_reclaim_fn fn) {
    g_reclaim_stand_in = fn;
    __atomic_store_n(&g_reclaim_replaced, ONE_STEP, __ATOMIC_RELEASE);
}
#define NOBODY_SAID (~0u)
static u32 g_reclaim_stand_in_spare = NOBODY_SAID;
static void (*g_reclaim_spare_asked)(void);
void capacity_reclaim_spare_for_test(u32 pages) {
    __atomic_store_n(&g_reclaim_stand_in_spare, pages, __ATOMIC_RELAXED);
}
void capacity_reclaim_spare_asked_for_test(void (*fn)(void)) {
    __atomic_store_n(&g_reclaim_spare_asked, fn, __ATOMIC_RELEASE);
}
void capacity_reclaim_restore_for_test(void) {
    capacity_reclaim_spare_asked_for_test(NULL);
    capacity_reclaim_spare_for_test(NOBODY_SAID);
    __atomic_store_n(&g_reclaim_replaced, AS_REGISTERED, __ATOMIC_RELEASE);
}
#endif

static u32 reclaim_step(u32 want) {
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&g_reclaim_replaced, __ATOMIC_ACQUIRE) == ONE_STEP) return g_reclaim_stand_in(want);
#endif
    // One gives in a step, and the next only when it has nothing: each may give less than was
    // asked for, and what comes after it is dearer to lose.
    u32 got = 0;
    for (unsigned i = 0; i < CAPACITY_RECLAIM_MAX && got == 0 && g_capacity_reclaim[i]; i++)
        got = g_capacity_reclaim[i](want);
    return got;
}

// Steps run side by side, each on one CPU to its end, and one is over when what it took off is
// wiped and back in the pool. A reclaim that finds nothing waits for those under way, since what
// is missing may be in their hands: behind it the pool has all of that. No step waits for another,
// and only those that ran when all the numbers were read are waited for, side by side: so that
// wait is one step long at the most.
static struct { u32 nth; } __attribute__((aligned(64))) g_step_on[DTB_MAX_CPUS];  // odd: one runs

void capacity_step_begin(void) {
    spin_preempt_inc();                             // whoever waits for it spins
    u32 *const nth = &g_step_on[smp_cpu_idx_self()].nth;
    if (*nth & 1u) extinction("capacity_step_begin: a step within a step");
    __atomic_store_n(nth, *nth + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);        // before anything it takes is gone
}
void capacity_step_end(void) {
    u32 *const nth = &g_step_on[smp_cpu_idx_self()].nth;
    __atomic_store_n(nth, *nth + 1u, __ATOMIC_RELEASE);
    spin_preempt_dec();
}
static bool step_is_on(void) { return g_step_on[smp_cpu_idx_self()].nth & 1u; }

static void steps_under_way_end(void) {
    if (step_is_on()) extinction("a step waits for its own end");
    __atomic_thread_fence(__ATOMIC_SEQ_CST);        // behind the look that found nothing
    u32 nth[DTB_MAX_CPUS];
    for (unsigned c = 0; c < DTB_MAX_CPUS; c++) nth[c] = __atomic_load_n(&g_step_on[c].nth, __ATOMIC_ACQUIRE);
    for (unsigned c = 0; c < DTB_MAX_CPUS; c++)
        while ((nth[c] & 1u) && __atomic_load_n(&g_step_on[c].nth, __ATOMIC_ACQUIRE) == nth[c])
            __asm__ __volatile__("yield" ::: "memory");
}

static u32 capacity_reclaim(u32 want) {
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&g_reclaim_replaced, __ATOMIC_ACQUIRE) == ONE_ALONE)
        return g_reclaim_stand_in ? g_reclaim_stand_in(want) : 0u;
#endif
    capacity_step_begin();
    const u32 got = reclaim_step(want);
    capacity_step_end();
    if (got == 0) steps_under_way_end();
    return got;
}

// What a refused charge of `n` is short by: the pages that have to leave the
// pool for it to land, an exempt overshoot (the TCB charged past the size)
// among them. The reclaim is asked for all of it, so that a step does as much
// as its bound allows and scans its cache once for that, not once per page
// (B-1a' audit F19). Never 0: the charge was refused, so at least one page is
// wanted; the read can race a return that already made room, in which case the
// retry simply lands.
static u32 pool_shortfall(u32 n) {
    u64 cur  = (u32)__atomic_load_n(&g_user_pool, __ATOMIC_RELAXED);
    u64 pool = g_user_pool_pages;
    u64 over = cur + n > pool ? cur + n - pool : 1;
    return over > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)over;
}

// Whoever is refused searches: a look, which is a step and the wait for those under way, and the
// question again. From the look to the question no cache takes a page or begins a table
// (alloc_user_cache_page, capacity_cache_fits): it would have what the look has made room for, and
// show it only behind the look. What it took before
// is found, since each cache is looked at under the lock it takes pages under. Between the question
// and the next look the CPU is offered, and the caches may take pages: a thread that waits for its
// turn keeps nobody from anything.
// It ends when no give-back can help. An image that programs take up and let go of can be spare at
// each count and in no look: SEARCH_LOOKS in vain in a row are enough, for the caller may hold
// as->lock.
#define SEARCH_LOOKS 8u

// Whether `n` more would fit without all that is spare. A page that a cache lets go is spare until it
// has left the pool, so a no is one.
static bool give_back_helps(const struct capacity_search *s, u32 n) {
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&g_reclaim_replaced, __ATOMIC_ACQUIRE) != AS_REGISTERED) {
        void (*const asked)(void) = __atomic_load_n(&g_reclaim_spare_asked, __ATOMIC_ACQUIRE);
        if (asked) asked();
        const u32 spare = __atomic_load_n(&g_reclaim_stand_in_spare, __ATOMIC_RELAXED);
        return spare == NOBODY_SAID ? s->vain == 0u : (u64)capacity_pool_charged() + n <= (u64)g_user_pool_pages + spare;
    }
#endif
    (void)s;
    return (u64)capacity_pool_taken() + n <= g_user_pool_pages;
}

void capacity_search_end(struct capacity_search *s) {
    if (s->on) __atomic_fetch_sub(&g_searches, 1u, __ATOMIC_SEQ_CST);
    s->on = false;
}
// `dies`: the caller holds no lock, and a thread that is to die goes no further.
static bool search_goes_on(struct capacity_search *s, u32 n, bool dies) {
    if (s->vain == SEARCH_LOOKS || !give_back_helps(s, n)) return false;
    capacity_search_end(s);
    if (s->looked) {
        if (!dies) sched_loop_offer(SCHED_LOOP_STRIDE - 1u);
        else if (sched_loop_pause(SCHED_LOOP_STRIDE - 1u)) { s->dead = true; return false; }
    }
    s->looked = s->on = true;
    __atomic_fetch_add(&g_searches, 1u, __ATOMIC_SEQ_CST);
    if (capacity_reclaim(pool_shortfall(n)) != 0u) s->vain = 0;
    else                                           s->vain++;
    return true;
}
bool capacity_search_on(struct capacity_search *s, u32 npages) { return search_goes_on(s, npages, true); }

// ---------------------------------------------------------------------------
// Public alloc / free API.
// ---------------------------------------------------------------------------

// Through the kernel's direct map, which no TTBR0 change touches. DC ZVA clears a block of the
// CPU's own size, 2 KiB at most, without reading what is there. `block` is that size or a part of
// it, which clears some twice; 0 is by words.
static void wipe_by(struct page *p, size_t n, u32 block) {
    u8 *at = pa_to_kva(page_to_pa(p));
    u8 *const end = at + n * PAGE_SIZE;
    if (block == 0) {
        for (; at < end; at += 8) *(u64 *)at = 0;
        return;
    }
    for (; at < end; at += block) __asm__ __volatile__("dc zva, %0" :: "r"(at) : "memory");
}
static void pages_wipe(struct page *p, size_t n) { wipe_by(p, n, hw_zva_block()); }
#ifdef KERNEL_TESTS
void pages_wipe_for_test(struct page *p, size_t n, u32 block) { wipe_by(p, n, block); }

// Of the frees of one thread: the pages they wiped, the most spin locks it held at one, the least
// that a counter said meanwhile, the frees that were refused, and the spare pages, all of them and
// those that went outside a step or, in one, under a lock. And of its zeroed pages those that had
// to be cleared and those that were clean, and of its freed ones those that say so from there on.
static struct { struct Thread *who; const u32 *of; u32 pages, locks, least, refused, spare, loose, freed, cleared, clean, said; } g_wipes;
void phys_wipes_watch_for_test(bool on) {
    if (on) g_wipes.pages = g_wipes.locks = g_wipes.refused = g_wipes.spare = g_wipes.loose = g_wipes.freed = g_wipes.cleared = g_wipes.clean = g_wipes.said = 0;
    g_wipes.of = NULL;
    __atomic_store_n(&g_wipes.who, on ? current_thread() : NULL, __ATOMIC_RELEASE);
}
u32 phys_wipes_pages_for_test(void) { return g_wipes.pages; }
u32 phys_wipes_locks_for_test(void) { return g_wipes.locks; }
void phys_wipes_least_of_for_test(const u32 *of) { g_wipes.least = ~0u; g_wipes.of = of; }
u32 phys_wipes_least_for_test(void) { return g_wipes.least; }
u32 phys_wipes_refused_for_test(void) { return g_wipes.refused; }
u32 phys_wipes_spare_for_test(void) { return g_wipes.spare; }
u32 phys_wipes_loose_for_test(void) { return g_wipes.loose; }
u32 phys_wipes_freed_for_test(void) { return g_wipes.freed; }
u32 phys_wipes_cleared_for_test(void) { return g_wipes.cleared; }
u32 phys_wipes_clean_for_test(void) { return g_wipes.clean; }
u32 phys_wipes_said_for_test(void) { return g_wipes.said; }
static bool wipes_watched(void) {
    const struct Thread *t = current_thread();
    return t && t == __atomic_load_n(&g_wipes.who, __ATOMIC_ACQUIRE);
}
static void wipe_seen(size_t n) {
    const struct Thread *t = current_thread();
    if (!wipes_watched()) return;
    g_wipes.pages += (u32)n;
    const u32 is = g_wipes.of ? __atomic_load_n(g_wipes.of, __ATOMIC_RELAXED) : ~0u;
    if (is < g_wipes.least) g_wipes.least = is;
    if (t->preempt_count > g_wipes.locks) g_wipes.locks = t->preempt_count;
}
static void spare_seen(u32 n) {
    if (!wipes_watched()) return;
    g_wipes.spare += n;
    if (!step_is_on() || current_thread()->preempt_count != 1u) g_wipes.loose += n;
}
static void freed_seen(u32 n) { if (wipes_watched()) g_wipes.freed += n; }
static void said_seen(size_t n) { if (wipes_watched()) g_wipes.said += (u32)n; }
static void zeroed_seen(size_t cleared, size_t clean) {
    if (!wipes_watched()) return;
    g_wipes.cleared += (u32)cleared;
    g_wipes.clean   += (u32)clean;
}
// While the suite runs, and for good with the boot's word for it, no page is taken at its word.
static bool g_clean_doubted;
void phys_doubt_clean_for_test(bool on) { __atomic_store_n(&g_clean_doubted, on, __ATOMIC_RELAXED); }
bool phys_page_is_zero_for_test(const struct page *p) {
    const u64 *w = pa_to_kva(page_to_pa(p));
    u64 any = 0;
    for (size_t i = 0; i < PAGE_SIZE / 8u; i++) any |= w[i];
    return any == 0;
}
static void clean_believed(const struct page *p) {
    if (__atomic_load_n(&g_clean_doubted, __ATOMIC_RELAXED) && !phys_page_is_zero_for_test(p))
        extinction("a page that says it is clean is not");
}
#else
static inline void wipe_seen(size_t n) { (void)n; }
static inline void spare_seen(u32 n) { (void)n; }
static inline void freed_seen(u32 n) { (void)n; }
static inline void said_seen(size_t n) { (void)n; }
static inline void zeroed_seen(size_t cleared, size_t clean) { (void)cleared; (void)clean; }
static inline void clean_believed(const struct page *p) { (void)p; }
#endif

void capacity_spare_taken(void) {
    if (!step_is_on()) extinction("spare pages are taken off outside a step");
}

static bool is_clean(const struct page *p) { return (p->flags & PG_CLEAN) != 0u; }

// Wiped as it comes back, a page is not cleared once more for the next who asks for zeros. It says
// so for as long as nobody has it: here the word is taken off before anybody writes.
void pages_zero(struct page *p, size_t n) {
    size_t clean = 0;
    for (size_t at = 0; at < n;) {
        size_t to = at;
        while (to < n && !is_clean(p + to)) to++;
        if (to != at) pages_wipe(p + at, to - at);
        for (; to < n && is_clean(p + to); to++, clean++) {
            clean_believed(p + to);
            p[to].flags &= ~PG_CLEAN;
        }
        at = to;
    }
    zeroed_seen(n - clean, clean);

    // Drained into the inner-shareable domain before the caller has the pages:
    // another CPU may map one at another VA (a user page fault installs the PTE
    // there) and must not read what was in it before. Also when none had to be
    // cleared: then the zeros are the stores of the CPU that freed the page.
    __asm__ __volatile__("dsb ish" ::: "memory");
}

#ifdef KERNEL_TESTS
static struct { struct Thread *who; int last; struct { const struct Thread *t; int tid; s64 net; u32 moves; } by[12]; u32 more; } g_beside;
void phys_beside_from_for_test(int last_tid) {
    __atomic_store_n(&g_beside.who, NULL, __ATOMIC_RELEASE);
    for (u32 i = 0; i < 12u; i++) { g_beside.by[i].t = NULL; g_beside.by[i].net = 0; g_beside.by[i].moves = 0; }
    g_beside.more = 0; g_beside.last = last_tid;
    __atomic_store_n(&g_beside.who, last_tid ? current_thread() : NULL, __ATOMIC_RELEASE);
}
bool phys_beside_on_for_test(void) { return __atomic_load_n(&g_beside.who, __ATOMIC_ACQUIRE) != NULL; }
u32 phys_beside_said_for_test(u32 i, int *tid, s64 *net, bool *child) {
    if (i >= 12u) { *net = g_beside.more; return 0; }
    *tid = g_beside.by[i].tid; *net = g_beside.by[i].net; *child = g_beside.by[i].tid > g_beside.last;
    return g_beside.by[i].moves;
}
static void beside_moved(s64 n) {
    const struct Thread *who = __atomic_load_n(&g_beside.who, __ATOMIC_ACQUIRE), *me = current_thread();
    if (!who || who == me || !me) return;
    for (u32 i = 0; i < 12u; i++) {
        const struct Thread *is = NULL;
        if (__atomic_compare_exchange_n(&g_beside.by[i].t, &is, me, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { g_beside.by[i].tid = me->tid; is = me; }
        if (is != me) continue;
        __atomic_fetch_add(&g_beside.by[i].net, n, __ATOMIC_RELAXED); __atomic_fetch_add(&g_beside.by[i].moves, 1u, __ATOMIC_RELAXED);
        return;
    }
    __atomic_fetch_add(&g_beside.more, 1u, __ATOMIC_RELAXED);
}
#else
static inline void beside_moved(s64 n) { (void)n; }
#endif
struct page *alloc_pages(unsigned order, unsigned flags) {
    struct page *p = mag_alloc(order);
    if (!p) {
        // More than a single page, or a magazine miss. Buddy direct.
        p = buddy_alloc(&g_zone0, order);
    }
    // The single pages that the CPUs keep parked are free memory, and each keeps the block around
    // it from merging until the buddy has it: only a caller that can do without is refused before
    // that.
    if (!p && order <= MAX_ORDER && !(flags & KP_NOWAIT)) p = mag_alloc_last(order);
    if (!p) return NULL;
    beside_moved(-(s64)(1ull << order));

    const size_t n = (size_t)1 << order;
    if (flags & KP_ZERO) pages_zero(p, n);
    else if (!(flags & KP_ZERO_LATER))
        for (size_t i = 0; i < n; i++) p[i].flags &= ~PG_CLEAN;
    return p;
}

// A refusal is first an offer to reclaim what the machine can spare (an idle
// image's pages, then cached ones); the charge is asked again until it lands
// or the search is at its end. An exempt charge never refuses, so the TCB never
// reclaims and never waits on it. There are as many steps as the caches are
// large: the CPU is offered between two, if the caller holds no lock.
bool capacity_charge(u32 npages, bool exempt) {
    struct capacity_search s = { 0 };
    bool in;
    while (!(in = pool_charge(npages, false, exempt)) && search_goes_on(&s, npages, false)) {}
    capacity_search_end(&s);
    return in;
}

void capacity_uncharge(u32 npages) {
    pool_uncharge(npages, false);
}

bool capacity_charge_now(u32 npages) {
    return pool_take(npages, false, false);
}

bool capacity_charge_in_turns(u32 npages) {
    struct capacity_search s = { 0 };
    bool in;
    while (!(in = pool_charge(npages, false, false)) && capacity_search_on(&s, npages)) {}
    capacity_search_end(&s);
    return in;
}

bool capacity_within_size(void) {
    struct capacity_search s = { 0 };
    bool in;
    while (!(in = capacity_pool_charged() <= g_user_pool_pages) && capacity_search_on(&s, 0)) {}
    capacity_search_end(&s);
    return in;
}

// Idle pages lie anywhere, so as many as a block has seldom make one: a call asks for the
// largest block's, of which a step gives half at most, and so often and no more, for its caller
// may hold as->lock. Pages from anywhere do not make a still larger block, and asking would take
// what others can use for nothing.
#define BLOCK_RECLAIM_ORDER 9u
#define BLOCK_RECLAIM_TURNS 32u

// A search in vain has taken others' cache for nothing, and whoever asks again and again would keep
// it empty. So behind one there is none for that size for a while, twice as long behind each further
// one, until one finds a block. Meanwhile who asks has a block that is free, or none. A word an
// order: until when, and in its low bits how many were in vain, so that of CPUs that search side by
// side the first alone counts. A single page never rests: whatever is given back is one.
#define BLOCK_REST_FIRST_NS 100000000ull
#define BLOCK_REST_MOST_NS  60000000000ull
#define BLOCK_REST_VAIN     15ull
_Static_assert((BLOCK_REST_FIRST_NS << BLOCK_REST_VAIN) >= BLOCK_REST_MOST_NS,
               "the longest rest comes before the count runs out of its bits");
static u64 g_block_rest[BLOCK_RECLAIM_ORDER + 1u];

#ifdef KERNEL_TESTS
static u64 g_block_clock;               // what the clock says, or 0: the timer's own
void block_search_clock_for_test(u64 now_ns) { __atomic_store_n(&g_block_clock, now_ns, __ATOMIC_RELAXED); }
void block_search_anew_for_test(void) {
    for (unsigned o = 0; o <= BLOCK_RECLAIM_ORDER; o++) __atomic_store_n(&g_block_rest[o], 0ull, __ATOMIC_RELAXED);
    block_search_clock_for_test(0);
}
#endif
static u64 block_clock(void) {
#ifdef KERNEL_TESTS
    const u64 now = __atomic_load_n(&g_block_clock, __ATOMIC_RELAXED);
    if (now) return now;
#endif
    return timer_now_ns();
}

static bool block_search_rests(unsigned order) {
    const u64 rest = __atomic_load_n(&g_block_rest[order], __ATOMIC_RELAXED);
    return rest && block_clock() < (rest & ~BLOCK_REST_VAIN);
}

static void block_search_in_vain(unsigned order, u64 was) {
    u64 vain = was & BLOCK_REST_VAIN, ns = BLOCK_REST_FIRST_NS << vain;
    if (ns < BLOCK_REST_MOST_NS) vain++;
    else                         ns = BLOCK_REST_MOST_NS;
    (void)__atomic_compare_exchange_n(&g_block_rest[order], &was, ((block_clock() + ns) & ~BLOCK_REST_VAIN) | vain,
                                      false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

struct page *alloc_pages_reclaiming(unsigned order, unsigned flags) {
    struct page *p = alloc_pages(order, flags);
    if (p || order > BLOCK_RECLAIM_ORDER || (flags & KP_NOWAIT)) return p;
    const u64 was = __atomic_load_n(&g_block_rest[order], __ATOMIC_RELAXED);
    if (block_search_rests(order)) return NULL;
    bool gave = true;
    for (unsigned turn = 0; !p && gave && turn < BLOCK_RECLAIM_TURNS; turn++) {
        if (turn) sched_loop_offer(SCHED_LOOP_STRIDE - 1u);
        gave = capacity_reclaim(1u << BLOCK_RECLAIM_ORDER) != 0u;
        p = alloc_pages(order, flags);
    }
    // Found: a rest that is over from now on, and not the 0 of none so far, or a search beside this one
    // that read 0 and ends in vain would count.
    if (p) __atomic_store_n(&g_block_rest[order], block_clock() & ~BLOCK_REST_VAIN, __ATOMIC_RELAXED);
    else if (order) block_search_in_vain(order, was);
    return p;
}

bool blocks_to_be_had(const u32 pages[MAX_ORDER + 1]) {
    u32 free_ones[MAX_ORDER + 1], some = 0;
    for (unsigned o = 0; o <= MAX_ORDER; o++) {
        free_ones[o] = o <= BLOCK_RECLAIM_ORDER && !block_search_rests(o) ? 0u : pages[o];
        some |= free_ones[o];
    }
    return !some || mag_finds_last(free_ones);
}

static bool block_to_be_had(unsigned order) {
    u32 one[MAX_ORDER + 1];
    for (unsigned o = 0; o <= MAX_ORDER; o++) one[o] = o == order ? 1u << order : 0u;
    return blocks_to_be_had(one);
}

// `ask`: a limit is asked, and before the pool, which reclaims before it refuses. That takes
// the accounts' lock, so a caller that may hold a spinlock has a block only where no limit is.
// Without `reclaim` the caller takes only what is free, and does without or asks again: nobody
// is told of its refusal. `spare`: such a caller, a cache that gives the block back when asked.
static struct page *user_block(struct MemoryAccount *sponsor, unsigned order, unsigned flags,
                               bool exempt, bool reclaim, bool ask, bool spare) {
    if (order > MAX_ORDER) return NULL;
    u32 n = 1u << order;
    if (!(!ask    ? account_admit_unlimited(sponsor, CLASS_ALLOC, n)
          : reclaim ? account_admit(sponsor, CLASS_ALLOC, n)
                    : account_admit_quiet(sponsor, CLASS_ALLOC, n)))
        return NULL;
    struct page *p = NULL;
    const bool there = !reclaim || !order || block_to_be_had(order);
    if (there && (reclaim ? capacity_charge(n, exempt) : pool_charge(n, spare, exempt))) {
        p = alloc_pages_reclaiming(order, flags);
        if (!p) pool_uncharge(n, spare);
    }
    if (!p) {
        account_refund(sponsor, CLASS_ALLOC, n);
        if (reclaim) account_refused(sponsor);
        return NULL;
    }
    // The tag rides the block's HEAD page: the descriptor the buddy keys
    // everything on (flags, order, refcount) and the one free_pages is given.
    p->flags |= PG_USER | (spare ? PG_SPARE : 0u);
    account_sponsor_admitted(p, sponsor);
    return p;
}

struct page *alloc_user_pages_for(struct MemoryAccount *sponsor, unsigned order,
                                  unsigned flags, bool exempt) {
    return user_block(sponsor, order, flags, exempt, !(flags & KP_NOWAIT), true, false);
}

struct page *alloc_user_pages(unsigned order, unsigned flags, bool exempt) {
    return alloc_user_pages_for(account_current(), order, flags, exempt);
}

struct page *alloc_user_pages_at_hand(struct MemoryAccount *sponsor, unsigned order, unsigned flags) {
    return user_block(sponsor, order, flags | KP_NOWAIT, false, false, false, false);
}

// None between somebody's look for room and their next question.
struct page *alloc_user_cache_page(struct MemoryAccount *sponsor) {
    if (__atomic_load_n(&g_searches, __ATOMIC_SEQ_CST) != 0u) return NULL;
    return user_block(sponsor, 0, KP_NOWAIT, false, false, false, true);
}

// Charged when both have room, and not while the pool looks for it: until then the pages are
// there for whoever touches one. Between the look and the charge somebody else can have taken
// the room; then it looks again.
static int pages_pay(struct MemoryAccount *sponsor, u32 n, bool exempt, struct capacity_search *s) {
    for (;;) {
        if (!account_has_room(sponsor, CLASS_ALLOC, n)) return -(int)T_E_NOMEM;
        while (!pool_has_room(n, exempt)) {
            if (!search_goes_on(s, n, true)) {
                if (s->dead) return -(int)T_E_IO;
                account_refused(sponsor);
                return -(int)T_E_NOMEM;
            }
        }
        if (!account_admit(sponsor, CLASS_ALLOC, n)) return -(int)T_E_NOMEM;
        if (pool_charge(n, false, exempt)) return 0;
        account_refund(sponsor, CLASS_ALLOC, n);
    }
}
int user_pages_pay(struct MemoryAccount *sponsor, u32 n, bool exempt) {
    struct capacity_search s = { 0 };
    const int rc = pages_pay(sponsor, n, exempt, &s);
    capacity_search_end(&s);
    return rc;
}

void user_pages_unpay(struct MemoryAccount *sponsor, u32 n) {
    if (n == 0) return;
    pool_uncharge(n, false);
    account_refund(sponsor, CLASS_ALLOC, n);
}

struct page *alloc_user_page_paid(struct MemoryAccount *sponsor, unsigned flags) {
    struct page *p = alloc_pages_reclaiming(0, flags);
    if (!p) return NULL;
    p->flags |= PG_USER;
    account_sponsor_admitted(p, sponsor);
    return p;
}

static unsigned bytes_order(size_t bytes) {
    unsigned order = 0;
    while (((size_t)PAGE_SIZE << order) < bytes) order++;
    return order;
}

bool capacity_cache_fits(const size_t *bytes, unsigned n) {
    u32 of[MAX_ORDER + 1], pages = 0;
    for (unsigned o = 0; o <= MAX_ORDER; o++) of[o] = 0;    // an initializer calls memset, and there is none
    for (unsigned i = 0; i < n; i++) {
        const unsigned order = bytes_order(bytes[i]);
        if (order > MAX_ORDER) return false;
        of[order] += 1u << order;
        pages     += 1u << order;
    }
    if (__atomic_load_n(&g_searches, __ATOMIC_SEQ_CST) != 0u || !pool_has_room(pages, false)) return false;
    return buddy_has(&g_zone0, of);
}
void *alloc_user_bytes(struct MemoryAccount *sponsor, size_t bytes, unsigned flags,
                       bool at_hand, bool exempt) {
    unsigned order = bytes_order(bytes);
    struct page *pg = at_hand ? alloc_user_pages_at_hand(sponsor, order, flags)
                            : user_block(sponsor, order, flags, exempt, true, false, false);
    return pg ? pa_to_kva(page_to_pa(pg)) : NULL;
}

void *alloc_user_bytes_asking(struct MemoryAccount *sponsor, size_t bytes, unsigned flags, bool exempt) {
    struct page *pg = user_block(sponsor, bytes_order(bytes), flags, exempt, true, true, false);
    return pg ? pa_to_kva(page_to_pa(pg)) : NULL;
}

void free_user_bytes(void *at, size_t bytes) {
    if (at) free_pages(pa_to_page(kva_to_pa(at)), bytes_order(bytes));
}
void free_user_bytes_unwritten(void *at, size_t bytes) {
    if (at) free_pages_unwritten(pa_to_page(kva_to_pa(at)), bytes_order(bytes));
}

// Whoever frees by the order in the frame (kfree) may have a corrupted one, and that would wipe
// what lies behind the block before the buddy looked at it. Only a test that watches lives on.
static bool order_is_sound(unsigned order) {
    if (order <= MAX_ORDER) return true;
#ifdef KERNEL_TESTS
    if (wipes_watched()) { g_wipes.refused++; return false; }
#endif
    extinction("free_pages: order > MAX_ORDER (corrupted page metadata?)");
}

// What free_pages writes to a block, and the one place where a page comes to say that it is clean.
// Whoever has a page has it without that word, so one that says it here is free already, or its
// owner said KP_ZERO_LATER and left it out.
static void pages_leave(struct page *p, size_t n, bool clean) {
    pages_wipe(p, n);
    for (size_t i = 0; i < n; i++) {
        if (is_clean(p + i)) extinction("a page comes back that nobody has, or that was never zeroed");
        if (clean) p[i].flags |= PG_CLEAN;
    }
    if (clean) said_seen(n);
}

// Wiped while whoever had it still pays for it, so that the pool has no room for the next before
// this is done. No barrier: the block becomes free under a lock, and its next owner took that.
void free_pages(struct page *p, unsigned order) {
    if (!p) return;
    if (!order_is_sound(order)) return;
    wipe_seen((size_t)1 << order);
    pages_leave(p, (size_t)1 << order, true);
    free_pages_unwritten(p, order);
}

static void leave_in_turns(struct page *p, unsigned order, bool clean) {
    if (!p) return;
    if (!order_is_sound(order)) return;
    wipe_seen((size_t)1 << order);
    const size_t whole = (size_t)1 << order;
    for (size_t at = 0; at < whole; at += SCHED_LOOP_STRIDE) {
        const size_t n = whole - at < SCHED_LOOP_STRIDE ? whole - at : SCHED_LOOP_STRIDE;
        pages_leave(p + at, n, clean);
        sched_loop_offer(at + n - 1);
    }
    free_pages_unwritten(p, order);
}
void free_pages_in_turns(struct page *p, unsigned order) { leave_in_turns(p, order, true); }
void free_device_pages(struct page *p, unsigned order) { leave_in_turns(p, order, false); }

void free_pages_unwritten(struct page *p, unsigned order) {
    if (!p) return;
    freed_seen(1u << order);
    beside_moved((s64)(1ull << order));
    // B-1a': the pool's ONE return site. Whoever frees a user page -- a
    // detach, a decommit, a COW put, a pagemap take, a table reclaim,
    // proc_pgtable_destroy, a failed install's unwind -- returns its charge
    // here, so the pool cannot drift from the pages that exist.
    // The ledger first: it reads PG_USER to tell pool pages from raw ones.
    if (p->flags & PG_SPONSORED) account_release_block(p, order);
    if (p->flags & PG_USER) {
        const bool spare = p->flags & PG_SPARE;
        if (spare) spare_seen(1u << order);
        p->flags &= ~(PG_USER | PG_SPARE);
        pool_uncharge(1u << order, spare);
    }
    if (mag_free(p, order)) return;
    buddy_free(&g_zone0, p, order);
}

void pages_set_aside(struct page *p, unsigned order) {
    if (p->flags & PG_USER) __atomic_fetch_add(&g_user_pool_aside, 1ull << order, __ATOMIC_RELAXED);
    if (p->flags & PG_SPONSORED) account_release_block(p, order);
}

// kpage_alloc returns a void * that's a kernel direct-map VA (P3-Bb).
// Pre-P3-Bb this returned the cast load PA via TTBR0 identity; the
// direct map at 0xFFFF_0000_* now provides a stable high-VA pointer
// independent of TTBR0 contents.
void *kpage_alloc(unsigned flags) {
    struct page *p = alloc_pages(0, flags);
    if (!p) return NULL;
    return pa_to_kva(page_to_pa(p));
}

void kpage_free(void *p) {
    if (!p) return;
    // P3-Bb: convert direct-map KVA to PA for page-frame database lookup.
    paddr_t pa = kva_to_pa(p);
    free_pages(pa_to_page(pa), 0);
}

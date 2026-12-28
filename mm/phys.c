// Physical allocator coordinator + DTB-driven bootstrap.
//
// Layout:
//   [mem_base, _kernel_pa_start)             — RESERVED low firmware region
//   [_kernel_pa_start, _kernel_pa_end)       — RESERVED kernel image
//   [struct_page_pa_start, struct_page_pa_end) — RESERVED struct page array
//   [..., dtb_pa_start)                       — FREE
//   [dtb_pa_start, dtb_pa_end)                — RESERVED DTB blob
//   [dtb_pa_end, mem_end)                     — FREE
//
// We sort the three reservation ranges by start address, then walk
// the gaps between them and call buddy_free_region for each gap.
//
// Per ARCHITECTURE.md §6.3.

#include "phys.h"
#include "buddy.h"
#include "magazines.h"

#include "../arch/arm64/kaslr.h"
#include "../arch/arm64/sections.h"     // _saved_dtb_ptr
#include "../arch/arm64/uart.h"

#include <thylacine/dtb.h>
#include <thylacine/errno.h>
#include <thylacine/extinction.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/sched.h>
#include <thylacine/types.h>

// Snapshot of the layout for diagnostic queries (banner).
static u64 g_total_pages;
static u64 g_initial_free_pages;
// Buddy zone bounds (post-cap): what phys_pa_is_ram answers from.
static paddr_t g_zone_base;
static paddr_t g_zone_end;
// The memory bank as the DTB gave it, before the cap.
static paddr_t g_ram_end;

// F3 (audit-r-memory-model): The kernel direct map (arch/arm64/mmu.c
// build_page_tables) covers PA [1 GiB, 9 GiB) via l1_directmap[1..8].
// alloc_pages's KP_ZERO loop dereferences pa_to_kva(pa) -- which past
// 9 GiB lands at an unmapped VA -> EL1 translation fault ->
// extinction. Cap zone_end at this value to ensure every PA the buddy
// can hand out is direct-map-reachable. To raise the cap, extend the
// direct map first (see arch/arm64/mmu.c build_page_tables and the
// l1_directmap definition).
//
// #808 caveat (Lazarus loose end, dormant at v1.0): the cap below is
// mem_base-RELATIVE (zone_end = mem_base + 8 GiB), but the direct map is
// ABSOLUTE: l1_directmap[1..8] = PA [1 GiB, 9 GiB). They coincide only when
// mem_base == 1 GiB (QEMU virt). If a future board reports mem_base != 1 GiB,
// this relative cap would permit PAs above the absolute 9 GiB ceiling, which
// the direct map cannot reach (the original F3 fault). At Lazarus board
// bringup, express the cap as
// the absolute ceiling -- min(mem_base + 8 GiB, 9 GiB) -- or widen the direct
// map. (Pre-existing; surfaced by the #808 audit F2.)

// ---------------------------------------------------------------------------
// Layout helpers.
// ---------------------------------------------------------------------------

struct reservation { paddr_t start; paddr_t end; };

static void sort_by_start(struct reservation *r, int n) {
    // Tiny insertion sort; n elements.
    for (int i = 1; i < n; i++) {
        struct reservation key = r[i];
        int j = i - 1;
        while (j >= 0 && r[j].start > key.start) {
            r[j + 1] = r[j];
            j--;
        }
        r[j + 1] = key;
    }
}

// Check that sorted reservations don't overlap. Audit-r3 F29: on
// machines where firmware places the DTB blob inside the range we
// claim for the struct_pages array (Pi 5 with 8 GiB RAM has ~96 MiB
// of struct_pages — easy to collide), the buddy_zone_init clear pass
// would silently overwrite the DTB. Detect at boot-time before any
// damage is done.
static bool reservations_disjoint(const struct reservation *r, int n) {
    for (int i = 1; i < n; i++) {
        if (r[i].start < r[i - 1].end) return false;
    }
    return true;
}

static inline paddr_t round_up(paddr_t v, paddr_t a) {
    return (v + (a - 1)) & ~(a - 1);
}

static inline paddr_t round_down(paddr_t v, paddr_t a) {
    return v & ~(a - 1);
}

// ---------------------------------------------------------------------------
// phys_init.
// ---------------------------------------------------------------------------

bool phys_init(void) {
    if (!dtb_is_ready()) {
        extinction("phys_init: DTB not ready");
    }

    // 1. Discover RAM.
    u64 mem_base, mem_size;
    if (!dtb_get_memory(&mem_base, &mem_size)) {
        extinction("phys_init: DTB has no /memory node");
    }
    paddr_t zone_base    = (paddr_t)mem_base;
    paddr_t zone_end_dtb = (paddr_t)(mem_base + mem_size);

    // F3: cap zone_end at the direct map's usable upper bound. Without
    // the cap, alloc_pages can return a PA the direct map can't reach
    // and the KP_ZERO loop takes an unhandled EL1 translation fault.
    paddr_t zone_end_cap = (paddr_t)(mem_base + DIRECTMAP_USABLE_RAM_MAX);
    paddr_t zone_end     = zone_end_dtb < zone_end_cap ? zone_end_dtb
                                                       : zone_end_cap;
    if (zone_end < zone_end_dtb) {
        uart_puts("  phys_init: capping RAM at 0x");
        uart_puthex64(zone_end);
        uart_puts(" (direct map reaches 8 GiB; DTB reported 0x");
        uart_puthex64(zone_end_dtb);
        uart_puts(" -- extend l1_directmap to raise the cap)\n");
    }

    // 2. Kernel image PA range — captured by kaslr.c during kaslr_init
    //    while still running at PA. After the long-branch into TTBR1,
    //    PC-relative adrp+add gives high VAs, so we read the cached
    //    values rather than re-deriving here.
    paddr_t kern_pa_start = (paddr_t)kaslr_kernel_pa_start();
    paddr_t kern_pa_end   = round_up((paddr_t)kaslr_kernel_pa_end(), PAGE_SIZE);

    // 3. struct page array placement: just past the kernel image,
    //    page-aligned. Sized for the full zone.
    paddr_t struct_pages_pa_start = kern_pa_end;
    u64 num_pages_total = (zone_end - zone_base) >> PAGE_SHIFT;
    u64 struct_pages_bytes = round_up(num_pages_total * sizeof(struct page),
                                      PAGE_SIZE);
    paddr_t struct_pages_pa_end = struct_pages_pa_start + struct_pages_bytes;

    // 4. DTB blob reservation: [dtb_pa, dtb_pa + dtb_size), page-aligned.
    paddr_t dtb_pa_start = round_down((paddr_t)_saved_dtb_ptr, PAGE_SIZE);
    paddr_t dtb_pa_end   = round_up((paddr_t)_saved_dtb_ptr +
                                    (paddr_t)dtb_get_total_size(),
                                    PAGE_SIZE);

    // 4b. Initrd reservation (P4-E). When QEMU's `-initrd` is in play,
    //     the bootloader records [linux,initrd-start, linux,initrd-end)
    //     in /chosen. The cpio blob lives in this range and devramfs
    //     reads from it after dev_init; if the buddy isn't told to
    //     reserve it, those pages free + get reused, clobbering the
    //     blob bytes that g_ramfs_files[].name + .data point at.
    //     The bug surfaces deterministically once the kernel image grows
    //     enough (e.g., UBSan build) to push buddy allocations past the
    //     low-zone threshold.
    paddr_t initrd_pa_start = 0, initrd_pa_end = 0;
    bool    have_initrd = false;
    {
        u64 s, e;
        if (dtb_get_chosen_initrd(&s, &e)) {
            initrd_pa_start = round_down((paddr_t)s, PAGE_SIZE);
            initrd_pa_end   = round_up((paddr_t)e, PAGE_SIZE);
            have_initrd = true;
        }
    }

    // Sanity: every reservation must lie within the zone.
    if (kern_pa_start < zone_base || kern_pa_end > zone_end ||
        struct_pages_pa_end > zone_end ||
        dtb_pa_start < zone_base || dtb_pa_end > zone_end ||
        (have_initrd && (initrd_pa_start < zone_base ||
                         initrd_pa_end > zone_end))) {
        extinction("phys_init: reservation outside DTB-discovered RAM");
    }

    // F34 (audit-r3): make the low-firmware reservation EXPLICIT in
    // the array rather than threading it through cursor manipulation.
    // F29 (audit-r3): verify no overlap among the reservations.
    // P4-E: append initrd reservation if present.
    struct reservation res[5] = {
        { zone_base,             kern_pa_start },        // low firmware
        { kern_pa_start,         kern_pa_end },          // kernel image
        { struct_pages_pa_start, struct_pages_pa_end },  // struct page array
        { dtb_pa_start,          dtb_pa_end },           // DTB blob
        { 0, 0 },                                        // initrd (filled below)
    };
    int res_count = 4;
    if (have_initrd) {
        res[4].start = initrd_pa_start;
        res[4].end   = initrd_pa_end;
        res_count = 5;
    }
    sort_by_start(res, res_count);
    if (!reservations_disjoint(res, res_count)) {
        extinction("phys_init: reservation overlap "
                   "(DTB collides with kernel/struct_pages/initrd?)");
    }

    // 5. Initialize the buddy zone. struct_pages lives at PA
    //    `struct_pages_pa_start` in physical RAM. Pre-P3-Bda we
    //    addressed it via TTBR0 identity (PA-as-VA); P3-Bda retires
    //    TTBR0 identity, so we now use the kernel direct map (TTBR1
    //    high half at 0xFFFF_0000_*) — pa_to_kva(pa) = pa | base. The
    //    direct-map alias of the struct_pages region is RW + XN at
    //    runtime; reads/writes through it walk via TTBR1's
    //    l1_directmap → l2_directmap_kernel (for the kernel-image GiB)
    //    or l1_directmap[gib] 1 GiB block (for other GiBs).
    struct page *struct_pages =
        (struct page *)pa_to_kva(struct_pages_pa_start);
    buddy_zone_init(&g_zone0, zone_base, zone_end, struct_pages);

    // 6. Free regions = the gaps between sorted reservations.
    //    [zone_base, kern_pa_start) (low firmware) is the first entry
    //    in res[]; we treat it as fully reserved.
    paddr_t cursor = round_up(zone_base, PAGE_SIZE);

    for (int i = 0; i < res_count; i++) {
        if (cursor < res[i].start) {
            buddy_free_region(&g_zone0, cursor, res[i].start);
        }
        if (cursor < res[i].end) cursor = res[i].end;
    }
    if (cursor < zone_end) {
        buddy_free_region(&g_zone0, cursor, zone_end);
    }

    // 7. Initialize per-CPU magazines.
    magazines_init();

    g_total_pages        = num_pages_total;
    g_initial_free_pages = g_zone0.total_free_pages;
    g_zone_base          = zone_base;
    g_zone_end           = zone_end;
    g_ram_end            = zone_end_dtb;

    return true;
}

// ---------------------------------------------------------------------------
// Diagnostic accessors.
// ---------------------------------------------------------------------------

u64 phys_total_pages(void) {
    return g_total_pages;
}

u64 phys_free_pages(void) {
    return g_zone0.total_free_pages + magazines_held_pages();
}

u64 phys_reserved_pages(void) {
    return g_total_pages - g_initial_free_pages;
}

bool phys_pa_is_ram(paddr_t pa) {
    return pa >= g_zone_base && pa < g_zone_end;
}

bool phys_range_touches_ram(paddr_t pa, u64 size) {
    return size != 0 && pa < g_ram_end && pa + size > g_zone_base;
}

#ifdef KERNEL_TESTS
void phys_zone_bounds(paddr_t *base, paddr_t *end) {
    if (base) *base = g_zone_base;
    if (end)  *end  = g_zone_end;
}

paddr_t phys_ram_end(void) {
    return g_ram_end;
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
static u64 g_user_pool_charged;      // never more than 32 bits can say (pool_charge)
static u64 g_user_pool_spare;        // of those, what a cache gives back when asked (phys.h)
// The pool's own level (thylacine/pressure.h), judged by account.c for whoever reads the pool.
static struct pressure g_user_pool_pressure;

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
u32 capacity_pool_charged(void)  {
    return (u32)__atomic_load_n(&g_user_pool_charged, __ATOMIC_SEQ_CST);
}
struct pressure *capacity_pressure(void) { return &g_user_pool_pressure; }
u32 capacity_pool_spare(void) {
    return (u32)__atomic_load_n(&g_user_pool_spare, __ATOMIC_SEQ_CST);
}

// What is charged and not spare. Whoever moves one of the two counts reads both after it, and all
// of that is sequentially consistent, so the later of two movers sees what both have done and meets
// the threshold that they cross together. Between a page's two counts it can be off by that page.
static u64 pool_taken(u64 charged) {
    const u64 spare = __atomic_load_n(&g_user_pool_spare, __ATOMIC_SEQ_CST);
    return charged > spare ? charged - spare : 0u;
}
u32 capacity_pool_taken(void) { return (u32)pressure_counted(&g_user_pool_charged, &g_user_pool_spare); }

void capacity_judge(void) {
    pressure_judge(&g_user_pool_pressure, g_user_pool_pages, 0u, &g_user_pool_charged, &g_user_pool_spare);
}

void capacity_spare_moved(u32 was, u32 now) {
    __atomic_fetch_add(&g_user_pool_spare, (u64)now - was, __ATOMIC_SEQ_CST);
    pressure_moved(&g_user_pool_pressure, pool_taken(capacity_pool_charged()));
    pressure_deliver();
}

// Refuses a non-exempt charge that would take the pool past its size, counts
// every charge that proceeds. Returns false having changed nothing.
static bool pool_take(u32 npages, bool exempt) {
    u32 pool = g_user_pool_pages;
    u64 cur  = __atomic_load_n(&g_user_pool_charged, __ATOMIC_RELAXED);
    for (;;) {
        if (npages > 0xFFFFFFFFu - cur)      return false;   // counter overflow (refuse)
        if (!exempt && cur + npages > pool)  return false;   // the machine-wide bound
        if (__atomic_compare_exchange_n(&g_user_pool_charged, &cur, cur + npages,
                                        true, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            pressure_rose(&g_user_pool_pressure, pool_taken(cur + npages));
            return true;
        }
    }
}
static bool pool_charge(u32 npages, bool exempt) {
    const bool room = pool_take(npages, exempt);
    if (room) pressure_deliver();
    return room;
}

// Whether that would succeed now.
static bool pool_has_room(u32 npages, bool exempt) {
    const u64 count = __atomic_load_n(&g_user_pool_charged, __ATOMIC_RELAXED) + npages;
    return count <= (exempt ? 0xFFFFFFFFu : g_user_pool_pages);
}

// Clamps at 0 rather than wrapping: every return pairs with a charge, so a
// wrap would mean the pairing is already broken, and a four-billion-page
// counter would hide it behind a pool that refuses everyone.
static void pool_uncharge(u32 npages) {
    u64 cur = __atomic_load_n(&g_user_pool_charged, __ATOMIC_RELAXED);
    for (;;) {
        u64 nv = (cur >= npages) ? cur - npages : 0;
        if (__atomic_compare_exchange_n(&g_user_pool_charged, &cur, nv,
                                        true, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            pressure_fell(&g_user_pool_pressure, pool_taken(nv));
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
    if (pool_charge(npages, true))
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
    pool_uncharge(npages);
}
u32 capacity_pool_unpark_all_for_test(void) {
    u32 n = __atomic_exchange_n(&g_pool_parked, 0u, __ATOMIC_RELAXED);
    if (n != 0)
        pool_uncharge(n);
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
static bool g_reclaim_replaced;
static capacity_reclaim_fn g_reclaim_stand_in;
void capacity_reclaim_only_for_test(capacity_reclaim_fn fn) {
    g_reclaim_stand_in = fn;
    __atomic_store_n(&g_reclaim_replaced, true, __ATOMIC_RELEASE);
}
void capacity_reclaim_restore_for_test(void) {
    __atomic_store_n(&g_reclaim_replaced, false, __ATOMIC_RELEASE);
}
#endif

static u32 capacity_reclaim(u32 want) {
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&g_reclaim_replaced, __ATOMIC_ACQUIRE))
        return g_reclaim_stand_in ? g_reclaim_stand_in(want) : 0u;
#endif
    // One gives in a step, and the next only when it has nothing: each may give less than was
    // asked for, and what comes after it is dearer to lose.
    u32 got = 0;
    for (unsigned i = 0; i < CAPACITY_RECLAIM_MAX && got == 0 && g_capacity_reclaim[i]; i++)
        got = g_capacity_reclaim[i](want);
    return got;
}

// ---------------------------------------------------------------------------
// Public alloc / free API.
// ---------------------------------------------------------------------------

void pages_zero(struct page *p, size_t n) {
    // Through the kernel's direct map, which no TTBR0 change touches.
    u64 *q = pa_to_kva(page_to_pa(p));
    for (size_t i = 0; i < n * (PAGE_SIZE / 8); i++) q[i] = 0;

    // Drained into the inner-shareable domain before the caller has the pages:
    // another CPU may map one at another VA (a user page fault installs the PTE
    // there) and must not read what was in it before.
    __asm__ __volatile__("dsb ish" ::: "memory");
}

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

    if (flags & KP_ZERO) pages_zero(p, (size_t)1 << order);
    return p;
}

// What a refused charge of `n` is short by: the pages that have to leave the
// pool for it to land, an exempt overshoot (the TCB charged past the size)
// among them. The reclaim is asked for all of it, so that a step does as much
// as its bound allows and scans its cache once for that, not once per page
// (B-1a' audit F19). Never 0: the charge was refused, so at least one page is
// wanted; the read can race a return that already made room, in which case the
// retry simply lands.
static u32 pool_shortfall(u32 n) {
    u64 cur  = __atomic_load_n(&g_user_pool_charged, __ATOMIC_RELAXED);
    u64 pool = g_user_pool_pages;
    u64 over = cur + n > pool ? cur + n - pool : 1;
    return over > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)over;
}

// A refusal is first an offer to reclaim what the machine can spare (an idle
// image's pages, then cached ones); the charge is asked again until it lands
// or nothing is left to reclaim. An exempt charge never
// refuses, so the TCB never reclaims and never waits on it.
bool capacity_charge(u32 npages, bool exempt) {
    while (!pool_charge(npages, exempt)) {
        if (capacity_reclaim(pool_shortfall(npages)) == 0) return false;
    }
    return true;
}

void capacity_uncharge(u32 npages) {
    pool_uncharge(npages);
}

bool capacity_charge_now(u32 npages) {
    return pool_take(npages, false);
}

bool capacity_reclaim_in_turn(u32 npages) {
    return capacity_reclaim(pool_shortfall(npages)) != 0 && !sched_loop_pause(SCHED_LOOP_STRIDE - 1u);
}

bool capacity_charge_in_turns(u32 npages) {
    while (!pool_charge(npages, false)) {
        if (!capacity_reclaim_in_turn(npages)) return false;
    }
    return true;
}

bool capacity_within_size(void) {
    while (capacity_pool_charged() > g_user_pool_pages) {
        if (!capacity_reclaim_in_turn(0)) return false;
    }
    return true;
}

// Idle pages lie anywhere, so as many as a block has seldom make one: a call asks for the
// largest block's at a time, and so often and no more, for its caller may hold as->lock. Pages
// from anywhere do not make a still larger block, and asking would take what others can use
// for nothing.
#define BLOCK_RECLAIM_ORDER 9u
#define BLOCK_RECLAIM_TURNS 16u

struct page *alloc_pages_reclaiming(unsigned order, unsigned flags) {
    struct page *p = alloc_pages(order, flags);
    if (order > BLOCK_RECLAIM_ORDER || (flags & KP_NOWAIT)) return p;
    for (unsigned turn = 0; !p && turn < BLOCK_RECLAIM_TURNS; turn++) {
        if (capacity_reclaim(1u << BLOCK_RECLAIM_ORDER) == 0) break;
        p = alloc_pages(order, flags);
    }
    return p;
}

// `ask`: a limit is asked, and before the pool, which reclaims before it refuses. That takes
// the accounts' lock, so a caller that may hold a spinlock has a block only where no limit is.
// Without `reclaim` the caller takes only what is free, and does without or asks again: nobody
// is told of its refusal.
static struct page *user_block(struct MemoryAccount *sponsor, unsigned order, unsigned flags,
                               bool exempt, bool reclaim, bool ask) {
    if (order > MAX_ORDER) return NULL;
    u32 n = 1u << order;
    if (!(!ask    ? account_admit_unlimited(sponsor, CLASS_ALLOC, n)
          : reclaim ? account_admit(sponsor, CLASS_ALLOC, n)
                    : account_admit_quiet(sponsor, CLASS_ALLOC, n)))
        return NULL;
    struct page *p = NULL;
    if (reclaim ? capacity_charge(n, exempt) : pool_charge(n, exempt)) {
        p = alloc_pages_reclaiming(order, flags);
        if (!p) pool_uncharge(n);
    }
    if (!p) {
        account_refund(sponsor, CLASS_ALLOC, n);
        if (reclaim) account_refused(sponsor);
        return NULL;
    }
    // The tag rides the block's HEAD page: the descriptor the buddy keys
    // everything on (flags, order, refcount) and the one free_pages is given.
    p->flags |= PG_USER;
    account_sponsor_admitted(p, sponsor);
    return p;
}

struct page *alloc_user_pages_for(struct MemoryAccount *sponsor, unsigned order,
                                  unsigned flags, bool exempt) {
    return user_block(sponsor, order, flags, exempt, !(flags & KP_NOWAIT), true);
}

struct page *alloc_user_pages(unsigned order, unsigned flags, bool exempt) {
    return alloc_user_pages_for(account_current(), order, flags, exempt);
}

struct page *alloc_user_pages_at_hand(struct MemoryAccount *sponsor, unsigned order, unsigned flags) {
    return user_block(sponsor, order, flags | KP_NOWAIT, false, false, false);
}

// Counted as spare first and charged then, and the other way round in free_pages: the pool's look
// at its level comes last in both, and finds what it was. Without the page it is one more taken.
struct page *alloc_user_cache_page(struct MemoryAccount *sponsor) {
    __atomic_fetch_add(&g_user_pool_spare, 1u, __ATOMIC_SEQ_CST);
    struct page *p = alloc_user_pages_at_hand(sponsor, 0, 0);
    if (p) p->flags |= PG_SPARE;
    else   capacity_spare_moved(1u, 0u);
    return p;
}

// Charged when both have room, and not while the pool looks for it: until then the pages are
// there for whoever touches one. Between the look and the charge somebody else can have taken
// the room; then it looks again.
int user_pages_pay(struct MemoryAccount *sponsor, u32 n, bool exempt) {
    for (;;) {
        if (!account_has_room(sponsor, CLASS_ALLOC, n)) return -(int)T_E_NOMEM;
        while (!pool_has_room(n, exempt)) {
            if (capacity_reclaim(pool_shortfall(n)) == 0) {
                account_refused(sponsor);
                return -(int)T_E_NOMEM;
            }
            // There are as many steps as the caches are large.
            if (sched_loop_pause(SCHED_LOOP_STRIDE - 1u)) return -(int)T_E_IO;
        }
        if (!account_admit(sponsor, CLASS_ALLOC, n)) return -(int)T_E_NOMEM;
        if (pool_charge(n, exempt)) return 0;
        account_refund(sponsor, CLASS_ALLOC, n);
    }
}

void user_pages_unpay(struct MemoryAccount *sponsor, u32 n) {
    if (n == 0) return;
    pool_uncharge(n);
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

void *alloc_user_bytes(struct MemoryAccount *sponsor, size_t bytes, unsigned flags,
                       bool at_hand, bool exempt) {
    unsigned order = bytes_order(bytes);
    struct page *pg = at_hand ? alloc_user_pages_at_hand(sponsor, order, flags)
                            : user_block(sponsor, order, flags, exempt, true, false);
    return pg ? pa_to_kva(page_to_pa(pg)) : NULL;
}

void *alloc_user_bytes_asking(struct MemoryAccount *sponsor, size_t bytes, unsigned flags, bool exempt) {
    struct page *pg = user_block(sponsor, bytes_order(bytes), flags, exempt, true, true);
    return pg ? pa_to_kva(page_to_pa(pg)) : NULL;
}

void free_user_bytes(void *at, size_t bytes) {
    if (at) free_pages(pa_to_page(kva_to_pa(at)), bytes_order(bytes));
}

void free_pages(struct page *p, unsigned order) {
    if (!p) return;
    // B-1a': the pool's ONE return site. Whoever frees a user page -- a
    // detach, a decommit, a COW put, a pagemap take, a table reclaim,
    // proc_pgtable_destroy, a failed install's unwind -- returns its charge
    // here, so the pool cannot drift from the pages that exist.
    // The ledger first: it reads PG_USER to tell pool pages from raw ones.
    if (p->flags & PG_SPONSORED) account_release_block(p, order);
    if (p->flags & PG_USER) {
        if (p->flags & PG_SPARE) __atomic_fetch_sub(&g_user_pool_spare, 1ull << order, __ATOMIC_SEQ_CST);
        p->flags &= ~(PG_USER | PG_SPARE);
        pool_uncharge(1u << order);
    }
    if (mag_free(p, order)) return;
    buddy_free(&g_zone0, p, order);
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

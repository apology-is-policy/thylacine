// phys.c smoke test — refactored from boot_main's inline version.
//
// Exercises the magazine fast path (single pages), the magazine
// refill / drain machinery, AND larger blocks, which bypass the
// magazines and hit the buddy direct. Verifies the free-page count
// returns to baseline after `magazines_drain_all`.

#include "test.h"

#include "../../mm/phys.h"
#include "../../mm/buddy.h"
#include "../../mm/magazines.h"
#include "../../arch/arm64/gic.h"    // drain_meets_live_owners: wake each owner's CPU
#include "../../arch/arm64/hwfeat.h"  // hw_zva_block
#include "../../arch/arm64/uart.h"
#include <thylacine/burrow.h>
#include <thylacine/image.h>
#include <thylacine/memaccount.h>
#include <thylacine/dma_handle.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/spinlock.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

#define SMOKE_N 256

void test_phys_alloc_smoke(void) {
    static struct page *pages[SMOKE_N];   // static so we don't crowd boot stack

    // Drain magazines BEFORE taking the baseline. Phase 1 didn't need
    // this — no SLUB allocations happened pre-test so the magazine was
    // empty. P2-A's proc_init + thread_init each kmem_cache_create +
    // kmem_cache_alloc, which trigger first-time slab_new calls, which
    // refill the order-0 magazine to half-full (8) and consume one or
    // two pages, leaving ~5 pages resident at test entry. Without a
    // pre-drain, the post-drain comparison reads HIGHER than baseline
    // by the resident count and the test reports false drift.
    u64 baseline = test_free_pages_settled();

    // Order-0 (4 KiB) allocations — exercises the magazine's refill/drain.
    for (int i = 0; i < SMOKE_N; i++) {
        pages[i] = alloc_pages(0, KP_ZERO);
        TEST_ASSERT(pages[i] != NULL, "alloc_pages(0) returned NULL");
    }
    for (int i = 0; i < SMOKE_N; i++) {
        free_pages(pages[i], 0);
    }

    // Order-9 (2 MiB) and order-10 (4 MiB) round-trips — buddy direct.
    struct page *big2 = alloc_pages(9, KP_ZERO);
    TEST_ASSERT(big2 != NULL, "alloc_pages(9) returned NULL");
    free_pages(big2, 9);

    struct page *big10 = alloc_pages(10, 0);
    TEST_ASSERT(big10 != NULL, "alloc_pages(10) returned NULL");
    free_pages(big10, 10);

    // Drain magazines so the comparison is exact (otherwise the
    // refill residency holds 7-8 pages per magazine).

    u64 after = test_free_pages_settled();
    TEST_ASSERT(after == baseline,
        "phys_free_pages drift: free count not restored after smoke");
}

// 10 000-iteration alloc/free leak check (ROADMAP §4.2 exit criterion).
// Cycles a single order-0 page through alloc → free 10 000 times,
// drains magazines, verifies the free-page count exactly matches the
// baseline. Catches per-cycle leaks of any size that compound over a
// realistic kernel uptime.
//
// Why a SINGLE pointer (not 10000 simultaneous): the 10K array would
// overflow the boot stack (10000 × 8 = 80 KiB; boot stack is 16 KiB).
// Sequential single-allocation is the right test for "leak per
// alloc/free pair" — a leak would manifest as free-count drift that
// compounds; the magazine refill/drain hysteresis is exercised
// implicitly across iterations.
//
// Test runs in <100 ms on QEMU virt; fits inside tools/test.sh's
// 10-second timeout with margin.
void test_phys_leak_10k(void) {
    // Same robustness rule as alloc_smoke: drain pre-baseline so the
    // post-drain comparison is exact regardless of resident magazine
    // pages at test entry.
    u64 baseline = test_free_pages_settled();

    for (unsigned i = 0; i < 10000; i++) {
        struct page *p = alloc_pages(0, KP_ZERO);
        TEST_ASSERT(p != NULL, "alloc_pages(0) returned NULL mid-10k");
        free_pages(p, 0);
    }


    u64 after = test_free_pages_settled();
    TEST_ASSERT(after == baseline,
        "phys_free_pages drift after 10000-iter alloc/free");
}

// Makes the allocated block `p` one of half its order, and returns the other half, allocated too.
static struct page *split(struct page *p) {
    struct page *right = p + (1u << --p->order);
    right->order    = p->order;
    right->flags    = p->flags;
    right->refcount = p->refcount;
    return right;
}

// phys.parked_pages_come_back: with no block of order 10 left anywhere, one goes back in pieces,
// the last two of them single pages, which this CPU parks. An order-10 request finds none in the
// buddy and has to be served all the same. Whoever else allocates meanwhile finds the halves of
// a few more such blocks, whose other halves are held.
//
// A thread that takes one of the pieces keeps the block apart, and one that keeps a page leaves
// the count short, so a whole try may fail with nothing wrong. A kernel that refuses with pages
// parked here fails every try. For pages parked on a peer the host model is the witness
// (tools/test-magazines.py).
#define PPC_ROOM 8
struct ppc_try { bool premise, spare, fill, again; u64 before, after; };

static struct page *volatile g_stock_page;
static volatile bool g_stock_freed, g_stock_exited;
static void stock_peer(void *arg) {
    (void)arg;
    free_pages(g_stock_page, 0);
    __atomic_store_n(&g_stock_freed, true, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_stock_exited);
}
static void free_on_a_peer(struct Thread *t, struct page *p) {
    const unsigned cpu = (smp_cpu_idx_self() + 1u) % smp_cpu_count();
    g_stock_page = p;
    ready_on(cpu, t);
    (void)gic_send_ipi(cpu, IPI_RESCHED);
    struct test_limit from = test_limit(TEST_YIELD_BUDGET_NS);
    while (!__atomic_load_n(&g_stock_freed, __ATOMIC_ACQUIRE) && test_limit_left(&from)) {}
}

// With `peer`, a thread not yet started, the last page is given back on another CPU.
static struct ppc_try parked_pages_try(struct Thread *peer) {
    struct ppc_try r = { .before = test_free_pages_settled() };
    struct page *room[PPC_ROOM] = { 0 }, *held = NULL;
    unsigned nroom = 0;
    for (; nroom < PPC_ROOM; nroom++) {
        struct page *p = alloc_pages(10, 0);
        if (!p) break;
        room[nroom] = split(p);
        free_pages(p, 9);
    }
    for (struct page *p; (p = alloc_pages(10, 0)) != NULL; held = p) p->next = held;
    r.premise = nroom == PPC_ROOM && held != NULL;
    if (held) {
        struct page *one = held, *got;
        held = one->next;
        while (one->order > 0) {
            struct page *right = split(one);
            free_pages(right, right->order);
        }
        if (peer) free_on_a_peer(peer, one);
        else      free_pages(one, 0);
        got = alloc_pages(10, KP_NOWAIT);
        r.spare = got != NULL;
        if (got) free_pages(got, 10);
        got = alloc_user_pages_at_hand(account_current(), 10, 0);
        r.fill = got != NULL;
        if (got) free_pages(got, 10);
        got = alloc_pages(10, 0);
        r.again = got != NULL;
        if (got) free_pages(got, 10);
    }
    while (held) {
        struct page *p = held;
        held = p->next;
        p->next = NULL;
        free_pages(p, 10);
    }
    for (unsigned i = 0; i < nroom; i++) free_pages(room[i], 9);
    r.after = test_free_pages_settled();
    return r;
}

void test_phys_parked_pages_come_back(void) {
    struct ppc_try r = { 0 };
    for (unsigned i = 0; i < 3; i++) {
        r = parked_pages_try(NULL);
        if (r.premise && !r.spare && !r.fill && r.again && r.after == r.before) return;
    }
    TEST_ASSERT(r.premise, "premise: there were blocks of order 10 to take");
    TEST_ASSERT(!r.spare, "a caller that can do without is refused, and nothing drained for it");
    TEST_ASSERT(!r.fill, "a cache's page is such a caller");
    TEST_ASSERT(r.again, "for any other the parked pages serve the order they came from");
    TEST_EXPECT_EQ(r.after, r.before, "and every page is back");
}

// phys.a_peers_stock_is_free: pages that are given back count as free although their CPU keeps
// them, and the one page of a block that another CPU keeps is had here before anybody is
// refused. The turns and the tries are for whoever else takes or gives a page meanwhile.
#define STOCK_PAGES 4u
#define STOCK_TURNS 16u
static bool stock_is_counted(unsigned *kept) {
    unsigned exact = 0;
    *kept = 0;
    for (unsigned turn = 0; turn < STOCK_TURNS; turn++) {
        struct page *own[STOCK_PAGES];
        unsigned n = 0;
        while (n < STOCK_PAGES && (own[n] = alloc_pages(0, 0)) != NULL) n++;
        magazines_drain_all();
        const u64 before = phys_free_pages(), buddy = before - magazines_held_pages();
        for (unsigned i = 0; i < n; i++) free_pages(own[i], 0);
        const u64 after = phys_free_pages();
        if (after - magazines_held_pages() == buddy) (*kept)++;
        if (n == STOCK_PAGES && after == before + STOCK_PAGES) exact++;
    }
    return exact > STOCK_TURNS / 2u;
}

void test_phys_a_peers_stock_is_free(void) {
    unsigned kept;
    const bool counted = stock_is_counted(&kept);
    TEST_ASSERT(kept > STOCK_TURNS / 2u, "premise: the CPU keeps the pages, and the buddy gets none");
    TEST_ASSERT(counted, "a page in a CPU's stock is not counted as free");

    if (smp_cpu_online_count() == 1u) return;
    struct ppc_try r = { 0 };
    for (unsigned i = 0; i < 3; i++) {
        g_stock_freed = g_stock_exited = false;
        g_stock_page  = NULL;
        struct Thread *t = test_kthread_create_with_arg(stock_peer, NULL);
        TEST_ASSERT(t, "no thread for the peer");
        r = parked_pages_try(t);
        if (!g_stock_page) {                    // never started: there was no block for it
            g_stock_page = alloc_pages(0, 0);
            ready(t);
        }
        TEST_ASSERT(test_kthread_join_free(t, &g_stock_exited), "the peer did not end");
        if (r.premise && !r.spare && r.again) return;
    }
    TEST_ASSERT(r.premise, "premise: there were blocks of order 10 to take");
    TEST_ASSERT(!r.spare, "premise: the peer keeps the page");
    TEST_ASSERT(r.again, "refused while another CPU has the block's last page in stock");
}

// phys.big_blocks_are_never_parked: a block of any order but 0 leaves the buddy alone and is back
// there as soon as it is freed. Another thread can move the count meanwhile, so each order has
// three tries. Each starts with every magazine drained: a stock that the try before had filled
// would take one block for one, as the buddy does.
void test_phys_big_blocks_are_never_parked(void) {
    unsigned order = 1;
    for (; order <= MAX_ORDER; order++) {
        u64 before = 0, held = 0, after = 0;
        bool none = false, exact = false;
        for (unsigned i = 0; i < 3 && !none && !exact; i++) {
            magazines_drain_all();
            before = phys_free_pages();
            struct page *p = alloc_pages(order, KP_NOWAIT);
            held = phys_free_pages();
            if (p) free_pages(p, order);
            after = phys_free_pages();
            none  = p == NULL && i == 0;
            exact = held + (1ull << order) == before && after == before;
        }
        if (none) break;
        TEST_ASSERT(held + (1ull << order) == before, "a block leaves the buddy, and no other with it");
        TEST_ASSERT(after == before, "a freed block is the buddy's at once");
    }
    TEST_ASSERT(order > 10, "premise: there was a block of every order up to 10");
}

// phys.drain_meets_live_owners: magazines_drain_all while three kthreads churn
// their own order-0 sets on the other CPUs. Each owner stamps every page it
// holds and checks the stamps before freeing them: a drain that frees a page
// its owner is popping hands that page to a second owner, whose stamp
// overwrites the first. The suite's drains run with live peers too.
//
// The owners churn until the drainer releases them, which it does once
// DMO_BESIDE of its drains have run beside a live owner. Nothing orders one
// kthread's first instruction before another's last, so a fixed iteration
// count lets the owners finish before the first drain. An owner never
// released ends by the clock, not by a count: a count's wall time is the
// emulator's, and the failure has to print inside the boot's own timeout.
#define DMO_OWNERS 3
#define DMO_HOLD   24       // past MAGAZINE_SIZE: refill and drain-on-full both run
#define DMO_ITERS  4000u    // an owner's floor
#define DMO_HELD_NS TEST_YIELD_BUDGET_NS   // an owner never released ends this long after its first run, and the counts fail the test
#define DMO_BESIDE 64u
#define DMO_IDLE   0xffffffffu

static volatile bool g_dmo_exited[DMO_OWNERS];
static volatile u32  g_dmo_cpu[DMO_OWNERS];
static volatile u32  g_dmo_running, g_dmo_bad, g_dmo_short, g_dmo_release;

static u64 dmo_stamp(u64 id, u64 iter, u64 k) { return id << 56 | iter << 8 | k; }
static volatile u64 *dmo_word(struct page *p) { return (volatile u64 *)pa_to_kva(page_to_pa(p)); }

static void dmo_owner(void *arg) {
    u64 id = (u64)(uintptr_t)arg;
    struct page *held[DMO_HOLD];
    u64 born = timer_now_ns();
    for (u64 i = 0; i < DMO_ITERS ||
         (__atomic_load_n(&g_dmo_release, __ATOMIC_ACQUIRE) == 0u &&
          timer_now_ns() - born < DMO_HELD_NS); i++) {
        __atomic_store_n(&g_dmo_cpu[id], smp_cpu_idx_self(), __ATOMIC_RELAXED);
        unsigned n = 1u + (unsigned)((i * 7u + id) % DMO_HOLD), k = 0;
        for (; k < n; k++) {
            held[k] = alloc_pages(0, 0);
            if (!held[k]) { __atomic_fetch_add(&g_dmo_short, 1u, __ATOMIC_RELAXED); break; }
            *dmo_word(held[k]) = dmo_stamp(id, i, k);
        }
        for (unsigned j = 0; j < k; j++)
            if (*dmo_word(held[j]) != dmo_stamp(id, i, j))
                __atomic_fetch_add(&g_dmo_bad, 1u, __ATOMIC_RELAXED);
        while (k) free_pages(held[--k], 0);
    }
    __atomic_store_n(&g_dmo_cpu[id], DMO_IDLE, __ATOMIC_RELAXED);
    __atomic_fetch_sub(&g_dmo_running, 1u, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_dmo_exited[id]);
}

void test_phys_drain_meets_live_owners(void) {
    struct Thread *t[DMO_OWNERS];
    bool smp = smp_cpu_online_count() > 1;
    g_dmo_bad = 0;
    g_dmo_short = 0;
    __atomic_store_n(&g_dmo_running, DMO_OWNERS, __ATOMIC_RELAXED);
    // With one CPU an owner runs only when the drainer yields, after its first
    // drain, so there is nothing to hold.
    __atomic_store_n(&g_dmo_release, smp ? 0u : 1u, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < DMO_OWNERS; i++) {
        g_dmo_exited[i] = false;
        g_dmo_cpu[i] = DMO_IDLE;
        t[i] = test_kthread_create_with_arg(dmo_owner, (void *)(uintptr_t)i);
        TEST_ASSERT(t[i] != NULL, "thread_create_with_arg(owner) failed");
    }
    // In-kernel tests send no idle-peer IPIs, so a ready()d owner is queued on this
    // CPU and no peer is sure to wake for it. Each owner is placed on a peer, which
    // is woken to run it.
    unsigned me = smp_cpu_idx_self(), ncpu = smp_cpu_count();
    // What a failure prints: how long after the owners were placed the first
    // drain came (or, with no drain at all, how long the drainer waited), and
    // how many context switches the placing CPU made meanwhile (none = the
    // thread never left it). Both origins are read before the first owner can
    // run.
    u32 placed_cpu = me;
    u64 placed_ns = timer_now_ns(), first_ns = 0;
    u64 placed_ctxt = sched_cpu_ctxt(placed_cpu), first_ctxt = 0;
    for (unsigned i = 0; i < DMO_OWNERS; i++) {
        if (!smp) { ready(t[i]); continue; }
        unsigned peer = (me + 1u + i % (ncpu - 1u)) % ncpu;
        ready_on(peer, t[i]);
        (void)gic_send_ipi(peer, IPI_RESCHED);
    }

    // A drain counts as beside an owner when that owner last reported a CPU
    // other than the drainer's: without one, nothing here raced.
    u64 drains = 0, beside = 0;
    for (u64 spin = 0; spin < 100000000ull &&
         __atomic_load_n(&g_dmo_running, __ATOMIC_ACQUIRE) != 0; spin++) {
        u32 me = smp_cpu_idx_self();
        bool live = false;
        for (unsigned i = 0; i < DMO_OWNERS; i++) {
            u32 c = __atomic_load_n(&g_dmo_cpu[i], __ATOMIC_RELAXED);
            if (c != DMO_IDLE && c != me) live = true;
        }
        if (live) beside++;
        if (drains == 0) {
            first_ns = timer_now_ns() - placed_ns;
            first_ctxt = sched_cpu_ctxt(placed_cpu) - placed_ctxt;
        }
        magazines_drain_all();
        drains++;
        if (beside >= DMO_BESIDE) __atomic_store_n(&g_dmo_release, 1u, __ATOMIC_RELEASE);
        // With one CPU the owners run only when the drainer yields; with more, a
        // yield onto an empty tree would steal back an owner not yet started.
        if (!smp) sched();
    }
    u32 left = __atomic_load_n(&g_dmo_running, __ATOMIC_ACQUIRE);
    if (drains == 0) {
        first_ns = timer_now_ns() - placed_ns;
        first_ctxt = sched_cpu_ctxt(placed_cpu) - placed_ctxt;
    }
    // The spin bound can end the loop with the owners still held.
    __atomic_store_n(&g_dmo_release, 1u, __ATOMIC_RELEASE);
    bool joined = true;
    for (unsigned i = 0; i < DMO_OWNERS; i++)
        if (!test_kthread_join_free(t[i], &g_dmo_exited[i])) joined = false;
    if (!joined) return;

    if (left != 0u || drains == 0 || (smp && beside < DMO_BESIDE)) {
        uart_puts("  [drain_meets_live_owners: drains=");  uart_putdec(drains);
        uart_puts(" beside=");                             uart_putdec(beside);
        uart_puts(drains ? " first drain after " : " no drain in ");
        uart_putdec(first_ns / 1000u);
        uart_puts(" us and ");                             uart_putdec(first_ctxt);
        uart_puts(" switches, owners left=");              uart_putdec(left);
        uart_puts("]\n");
    }
    TEST_EXPECT_EQ(left, 0u, "every owner must finish its churn");
    TEST_ASSERT(drains > 0, "the drainer never drained");
    // The premise comes before the stamps, so a stamp failure is reported only
    // when drains did run beside live owners.
    if (smp) TEST_ASSERT(beside >= DMO_BESIDE, "too few drains ran beside an owner on another CPU");
    TEST_EXPECT_EQ(g_dmo_bad, 0u, "no page may be handed to two owners");
    TEST_EXPECT_EQ(g_dmo_short, 0u, "every owner allocation must succeed");
}

#define STOCKED 9u      // a block of 2 MiB, which one page elsewhere keeps apart

static struct page *g_idle_block;
static unsigned g_idle_asked;
static u32 idle_gives(u32 want) {
    (void)want;
    g_idle_asked++;
    if (!g_idle_block) return 0;
    free_pages(g_idle_block, STOCKED);
    g_idle_block = NULL;
    return 1u << STOCKED;
}

// Memory that is given up, a page at a time and for ever, and makes no block. Far past what a call
// may ask it says that there is no more, so that a call without an end is a red and no hang.
#define CRUMBS_MOST 4096u
static unsigned g_crumbs_asked;
static u32 crumbs(u32 want) {
    (void)want;
    return ++g_crumbs_asked < CRUMBS_MOST ? 1u : 0u;
}

// phys.a_block_that_cannot_be_made_is_given_up: a call asks a few times, though there is always
// more to have, and for a block larger than any it can hope for it does not ask.
void test_phys_a_block_that_cannot_be_made_is_given_up(void) {
    capacity_reclaim_only_for_test(crumbs);
    struct page *all = test_hoard(STOCKED), *user, *big;
    unsigned user_asked, big_asked;
    u32 tries = 0;
    do {
        block_search_anew_for_test();
        test_pool_leave(capacity_pool_pages());
        g_crumbs_asked = 0;
        user = alloc_user_pages(STOCKED, 0, false);
        user_asked = g_crumbs_asked;
        g_crumbs_asked = 0;
        big = alloc_user_pages(STOCKED + 1u, 0, false);
        big_asked = g_crumbs_asked;
    } while (!test_pool_back() && !user && !big && ++tries < TEST_POOL_TRIES);
    // In a full pool the room is asked for before the block is.
    unsigned full_asked[2];
    struct page *full[2];
    for (u32 there = 0; there < 2u; there++) {
        if (there) test_hoard_back(all);
        test_pool_leave(0);
        g_crumbs_asked = 0;
        full[there] = alloc_user_pages(STOCKED + 1u, 0, false);
        full_asked[there] = g_crumbs_asked;
        (void)test_pool_back_moves();
    }
    if (user) free_pages(user, STOCKED);
    if (big) free_pages(big, STOCKED + 1u);
    for (u32 there = 0; there < 2u; there++)
        if (full[there]) free_pages(full[there], STOCKED + 1u);
    capacity_reclaim_restore_for_test();

    TEST_ASSERT(all, "no blocks to begin with");
    TEST_ASSERT(!user && !big, "a block out of nothing");
    TEST_ASSERT(user_asked > 1u, "one page is no block, and it did not ask again");
    TEST_ASSERT(user_asked <= 64u, "it goes on asking, with the caller's lock held");
    TEST_ASSERT(big_asked == 0u, "others' idle memory was asked for a block that it cannot make");
    TEST_ASSERT(tries < TEST_POOL_TRIES, "a refusal left its charge");
    TEST_ASSERT(!full[0] && full_asked[0] == 0u, "it was asked for the room of a block that is not there");
    TEST_ASSERT(full_asked[1] != 0u, "control: for one that is there it is");
}

// phys.idle_memory_goes_for_a_block: room in the pool and no block. Idle memory that holds the last
// one gives it up for a program, for the TCB and for device memory. A cache and a caller that can
// do without ask for nothing, and a refusal charges nothing.
void test_phys_idle_memory_goes_for_a_block(void) {
    capacity_reclaim_only_for_test(idle_gives);
    struct page *held = alloc_pages(STOCKED, 0);
    struct page *all = test_hoard(STOCKED);
    u32 charged = test_pool_own();

    g_idle_block = held;
    g_idle_asked = 0;
    struct page *cache = alloc_user_pages_at_hand(account_root(), STOCKED, 0);
    struct page *brisk = alloc_user_pages(STOCKED, KP_NOWAIT, false);
    struct page *huge  = alloc_pages_reclaiming(MAX_ORDER + 1u, 0);
    unsigned without = g_idle_asked;
    struct page *user = alloc_user_pages(STOCKED, 0, false);
    unsigned user_asked = g_idle_asked;
    u32 user_charged = test_pool_own() - charged;
    struct page *more = alloc_user_pages(STOCKED, 0, false);
    unsigned more_asked = g_idle_asked;
    u32 more_charged = test_pool_own() - charged;

    block_search_anew_for_test();
    g_idle_block = user;
    struct page *tcb = alloc_user_pages(STOCKED, 0, true);
    bool tcb_given = g_idle_block == NULL;
    if (tcb) g_idle_block = tcb;
    int err = 0;
    struct KObj_DMA *k = kobj_dma_create_weave((size_t)PAGE_SIZE << STOCKED, &err);
    bool given = g_idle_block == NULL;

    if (k) kobj_dma_unref(k);
    if (cache) free_pages(cache, STOCKED);
    if (brisk) free_pages(brisk, STOCKED);
    if (more) free_pages(more, STOCKED);
    if (g_idle_block) free_pages(g_idle_block, STOCKED);
    g_idle_block = NULL;
    test_hoard_back(all);
    capacity_reclaim_restore_for_test();

    TEST_ASSERT(held && all, "no blocks to begin with");
    TEST_ASSERT(!cache && !brisk && !huge, "a block out of nothing");
    TEST_ASSERT(without == 0u, "idle memory was asked for who can do without it");
    TEST_ASSERT(user != NULL, "refused while idle memory holds the block");
    TEST_ASSERT(user_asked == 1u && user_charged == 1u << STOCKED, "asked or charged more than once");
    TEST_ASSERT(more == NULL && more_asked == 2u, "a second block out of nothing");
    TEST_ASSERT(more_charged == 1u << STOCKED, "a refusal left its charge");
    TEST_ASSERT(tcb != NULL && tcb_given, "the TCB is refused while idle memory holds the block");
    TEST_ASSERT(k != NULL && given, "device memory is refused while idle memory holds the block");
}

// A block of 2 to the `order` pages with a mark of its own in each word, and how many of them
// are there. In a block that was given back there is none, whoever has it by then.
static u64 mark_of(size_t i) { return 0x4D41524B00000000ull | (u64)i; }
static void mark(struct page *p, unsigned order) {
    volatile u64 *w = pa_to_kva(page_to_pa(p));
    for (size_t i = 0; i < ((size_t)PAGE_SIZE << order) / 8u; i++) w[i] = mark_of(i);
}
static size_t marks(struct page *p, unsigned order) {
    const volatile u64 *w = pa_to_kva(page_to_pa(p));
    size_t n = 0;
    for (size_t i = 0; i < ((size_t)PAGE_SIZE << order) / 8u; i++) n += w[i] == mark_of(i);
    return n;
}

// A page that is free holds nothing of whoever had it, by every way back there is.
void test_phys_what_comes_back_is_wiped(void) {
    static const struct { unsigned order; bool turns; } way[] = {
        { 0, false }, { 1, false }, { 5, false }, { 0, true }, { 3, true }, { STOCKED, true },
    };
    const char *bad = NULL;
    for (u32 i = 0; i < sizeof way / sizeof way[0] && !bad; i++) {
        struct page *p = alloc_pages(way[i].order, 0);
        if (!p) { bad = "fixture: a block"; break; }
        mark(p, way[i].order);
        const bool there = marks(p, way[i].order) == ((size_t)PAGE_SIZE << way[i].order) / 8u;
        if (way[i].turns) free_pages_in_turns(p, way[i].order);
        else              free_pages(p, way[i].order);
        bad = !there ? "control: the marks are there while it is held" : marks(p, way[i].order) ? "a block keeps its marks" : NULL;
    }
    struct Burrow *v = burrow_create_anon(3u * PAGE_SIZE, true);
    struct page *of_v = v ? v->pages : NULL;
    // Each is looked at before the next is made, which may be of the same pages.
    if (of_v) { mark(of_v, 1); burrow_unref(v); }
    const size_t in_v = of_v ? marks(of_v, 1) : 0;
    struct KObj_DMA *k = test_paid_buffer(4u * PAGE_SIZE);      // whose pages go back to the buddy on every board
    struct page *of_k = k ? k->blk[0].pages : NULL;
    if (of_k) { mark(of_k, 2); kobj_dma_unref(k); }
    const size_t in_k = of_k ? marks(of_k, 2) : 0;
    TEST_ASSERT(bad == NULL, bad);
    TEST_ASSERT(of_v && of_k, "fixture: a program's memory, and a device's");
    TEST_EXPECT_EQ(in_v, 0u, "a program's memory keeps its marks");
    TEST_EXPECT_EQ(in_k, 0u, "a device's memory keeps its marks");
}

// By the CPU's own means, in steps of a part of its block, as for another CPU with a smaller one,
// and by words: the pages asked for, whole, and none beside them.
void test_phys_a_wipe_is_exact(void) {
    const size_t page = PAGE_SIZE / 8u;
    const u32 own = hw_zva_block(), step[3] = { own, own ? 16u : 0u, 0u };
    bool ok[3] = { false, false, false };
    for (u32 k = 0; k < 3; k++) {
        struct page *p = alloc_pages(2, 0);
        if (!p) break;
        mark(p, 2);
        pages_wipe_for_test(p + 1, 2, step[k]);
        const u64 *w = pa_to_kva(page_to_pa(p));
        size_t zero = 0;
        for (size_t i = page; i < 3u * page; i++) zero += w[i] == 0;
        ok[k] = marks(p, 2) == 2u * page && zero == 2u * page;
        free_pages(p, 2);
    }
    TEST_ASSERT(ok[0], "two pages of four, by the CPU's own means");
    TEST_ASSERT(ok[1], "two pages of four, in steps of 16 bytes");
    TEST_ASSERT(ok[2], "two pages of four, by words");
}

// phys.the_block_of_every_cpu: what DC ZVA clears at a time is asked of each CPU as it comes up,
// and the smallest holds for all. One that forbids it does so for all, whoever comes after.
void test_phys_the_block_of_every_cpu(void) {
    const u32 first = hw_zva_meet(0xFFFFFFFFu, 4);
    TEST_EXPECT_EQ(first, 64u, "four is 16 words");
    TEST_EXPECT_EQ(hw_zva_meet(first, 5), 64u, "a larger one changes nothing");
    TEST_EXPECT_EQ(hw_zva_meet(first, 3), 32u, "a smaller one holds");
    TEST_EXPECT_EQ(hw_zva_meet(first, 4u | (1u << 4)), 0u, "and so does one that forbids it");
    TEST_EXPECT_EQ(hw_zva_meet(0, 4), 0u, "for good");
    u64 id;
    __asm__ __volatile__("mrs %0, dczid_el0" : "=r"(id));
    const u32 here = hw_zva_meet(0xFFFFFFFFu, id), all = hw_zva_block();
    TEST_ASSERT(all <= here, "no more than this CPU's own");
    TEST_ASSERT(here == 0 || all != 0 || smp_cpu_online_count() > 1u, "control: it has been asked");
}

// The pool is full, and nothing is left to give. `room`: but while the step looked, what another
// CPU's had taken off came back.
static u32 g_came_back;
static u32 only_what_came_back(u32 want) {
    (void)want;
    if (g_came_back) capacity_pool_unpark_for_test(g_came_back);
    g_came_back = 0;
    return 0;
}
static bool asks_a_charge(void) {
    const bool had = capacity_charge(1, false);
    if (had) capacity_uncharge(1);
    return had;
}
static bool asks_in_turns(void) {
    const bool had = capacity_charge_in_turns(1);
    if (had) capacity_uncharge(1);
    return had;
}
static bool asks_to_pay(void) {
    const bool had = user_pages_pay(account_root(), 1, false) == 0;
    if (had) user_pages_unpay(account_root(), 1);
    return had;
}
static bool asks_for_a_page(void) {
    struct page *p = alloc_user_pages(0, 0, false);
    if (p) free_pages(p, 0);
    return p != NULL;
}
static bool asks_whether_it_fits(void) {
    capacity_pool_park_for_test(1);             // one past its size
    return capacity_within_size();
}

// phys.whoever_is_refused_asks_once_more: each way of asking the pool, with room that came after
// the first refusal and with none.
void test_phys_whoever_is_refused_asks_once_more(void) {
    static const struct { bool (*asks)(void); const char *none, *room; } way[] = {
        { asks_a_charge,        "control: a charge is refused",        "a charge is refused with room" },
        { asks_in_turns,        "control: a charge in turns is",       "a charge in turns is refused with room" },
        { asks_to_pay,          "control: a payment is refused",       "a payment is refused with room" },
        { asks_for_a_page,      "control: a page is refused",          "a page is refused with room" },
        { asks_whether_it_fits, "control: a pool past its size is",    "a pool that has come back to its size is not" },
    };
    const char *bad = NULL;
    capacity_reclaim_step_for_test(only_what_came_back);
    for (u32 i = 0; i < sizeof way / sizeof way[0] && !bad; i++) {
        for (u32 room = 0; room < 2 && !bad; room++) {
            bool had;
            u32 tries = 0;
            do {
                test_pool_leave(0);
                g_came_back = room;
                had = way[i].asks();
            } while (!test_pool_back() && ++tries < TEST_POOL_TRIES);
            if (tries == TEST_POOL_TRIES) bad = "premise: a pool that nobody else moves";
            else if (had != (room != 0))  bad = room ? way[i].room : way[i].none;
        }
    }
    capacity_reclaim_restore_for_test();
    TEST_ASSERT(bad == NULL, bad);
}

// phys.a_search_looks_again: while what counts as spare is enough, a look in vain is not the last, and
// eight in a row are. While it is not enough there is no look at all: none could help. From a look to the
// question behind it no cache takes a page, and afterwards one does again.
#define NOBODY_COUNTS (~0u)             // then one look in vain ends it
static struct { u32 looks, room_at, gives_at; bool grew; } g_again;
static bool a_cache_has_a_page(void) {
    struct page *p = alloc_user_cache_page(account_root());
    if (p) free_pages(p, 0);
    return p != NULL;
}
static u32 comes_back_late(u32 want) {
    (void)want;
    if (++g_again.looks == g_again.gives_at) return 1;       // and somebody else has it
    if (g_again.looks != g_again.room_at) return 0;
    capacity_pool_unpark_for_test(2);
    g_again.grew = a_cache_has_a_page();
    return 0;
}
void test_phys_a_search_looks_again(void) {
    static bool (*const way[])(void) = { asks_a_charge, asks_in_turns, asks_to_pay, asks_for_a_page, asks_whether_it_fits };
    static const struct { u32 spare, room_at, looks, gives_at; } leg[] = {
        { NOBODY_COUNTS, 3, 1, 0 }, { 0, 3, 0, 0 }, { 1, 3, 3, 0 }, { 1, 8, 8, 0 }, { 1, 0, 8, 0 }, { 1, 12, 12, 5 },
    };
    const u32 legs = sizeof leg / sizeof leg[0];
    const char *bad = NULL;
    capacity_reclaim_step_for_test(comes_back_late);
    for (u32 i = 0; i < 5u * legs && !bad; i++) {
        const u32 room_at = leg[i % legs].room_at, looks = leg[i % legs].looks;
        capacity_reclaim_spare_for_test(leg[i % legs].spare);
        bool had, kept;
        u32 tries = 0;
        do {
            test_pool_leave(0);
            g_again.looks = 0;
            g_again.room_at = room_at;
            g_again.gives_at = leg[i % legs].gives_at;
            g_again.grew = false;
            had = way[i / legs]();
            kept = way[i / legs] == asks_whether_it_fits || capacity_pool_had_in_search_for_test();
        } while (!test_pool_back() && ++tries < TEST_POOL_TRIES);
        if (tries == TEST_POOL_TRIES)        bad = "premise: a pool that nobody else moves";
        else if (g_again.looks != looks)     bad = "as many looks as there is a reason for";
        else if (had != (room_at == looks))  bad = "what the last look brought is had, and nothing else";
        else if (g_again.grew)               bad = "a cache took a page while somebody searched";
        else if (had && !kept)               bad = "what a look brought was there for a cache before the question";
        else if (!a_cache_has_a_page())      bad = "a cache has none after a search";
    }
    capacity_reclaim_restore_for_test();
    TEST_ASSERT(bad == NULL, bad);
}

// phys.who_waits_for_a_turn_keeps_no_cache_off: between two looks the CPU is offered, and whoever has it
// then may be long. A thread that waits for its turn keeps nobody's cache from growing.
static struct { u32 looks, moves; bool started, ran, within, beside; } g_turn;
static void a_cache_grows_beside(void) { g_turn.beside = a_cache_has_a_page(); }
static u32 looks_in_vain(u32 want) {
    (void)want;
    if (a_cache_has_a_page()) g_turn.within = true;
    if (++g_turn.looks == 1u) g_turn.started = test_beside_start();
    if (g_turn.looks == 2u) g_turn.ran = test_beside_ran();
    return 0;
}
static bool four_by_a_charge(void) { return capacity_charge(4, false); }
static bool four_in_turns(void)    { return capacity_charge_in_turns(4); }
static bool four_paid(void)        { return user_pages_pay(account_root(), 4, false) == 0; }
static bool (*g_four)(void);
static void asks_for_four(void *arg) {
    (void)arg;
    capacity_reclaim_only_for_test(looks_in_vain);
    capacity_reclaim_spare_for_test(1000);
    test_beside_does(a_cache_grows_beside);
    test_pool_leave(2);
    const bool had = g_four();
    g_turn.moves = test_pool_back_moves();
    capacity_reclaim_restore_for_test();
    exits(had ? "had" : "ok");
}
void test_phys_who_waits_for_a_turn_keeps_no_cache_off(void) {
    static bool (*const four[])(void) = { four_by_a_charge, four_in_turns, four_paid };
    for (u32 i = 0; i < 3; i++) {
        g_four = four[i];
        int st, pid, got;
        bool ended;
        u32 tries = 0;
        do {                                    // the thread beside takes one page, and gives it back
            g_turn.looks = g_turn.moves = 0;
            g_turn.started = g_turn.ran = g_turn.within = g_turn.beside = false;
            st = -1;
            pid = rfork(RFPROC, asks_for_four, NULL);
            got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
            ended = test_beside_end();
        } while (got == pid && ended && g_turn.moves > 2u && ++tries < TEST_POOL_TRIES);
        TEST_ASSERT(tries < TEST_POOL_TRIES, "premise: a pool that nobody else moves");
        TEST_ASSERT(pid > 0 && got == pid && st == 0 && ended && g_turn.started,
                    "fixture: a child that is refused, and a thread beside it");
        TEST_EXPECT_EQ(g_turn.looks, 8u, "premise: it looks as often as it may");
        TEST_ASSERT(g_turn.ran, "premise: the thread had the CPU between two looks");
        TEST_ASSERT(g_turn.beside, "a cache had no page while the thread that searches waited for the CPU");
        TEST_ASSERT(!g_turn.within, "a cache took a page in a look");
    }
}

// The same for a block that the buddy has not: it came back while the step looked. The pool has room, so
// this search keeps no cache from growing.
static bool g_grew_beside_a_block;
static u32 only_a_block_came_back(u32 want) {
    if (a_cache_has_a_page()) g_grew_beside_a_block = true;
    (void)idle_gives(want);
    return 0;
}
void test_phys_a_block_that_came_back_is_had(void) {
    g_grew_beside_a_block = false;
    capacity_reclaim_step_for_test(only_a_block_came_back);
    struct page *held = alloc_pages(STOCKED, 0);
    struct page *apart = alloc_pages(0, 0);     // of a block that is then none: the rest of it is free
    struct page *all = test_hoard(STOCKED);
    struct page *none = alloc_pages_reclaiming(STOCKED, 0);
    block_search_anew_for_test();
    g_idle_block = held;
    struct page *p = alloc_pages_reclaiming(STOCKED, 0);
    const bool given = g_idle_block == NULL;
    if (none) free_pages(none, STOCKED);
    if (p) free_pages(p, STOCKED);
    if (g_idle_block) free_pages(g_idle_block, STOCKED);
    g_idle_block = NULL;
    if (apart) free_pages(apart, 0);
    test_hoard_back(all);
    capacity_reclaim_restore_for_test();
    TEST_ASSERT(g_grew_beside_a_block, "a cache has no page while somebody looks for a block");
    TEST_ASSERT(held && all, "fixture: every block there is");
    TEST_ASSERT(!none, "control: a block out of nothing");
    TEST_ASSERT(given && p, "it is had");
}

// Behind a search for a block in vain there is none for that size for a while. How often idle memory
// is asked for when somebody wants such a block at that time, and the block if there is one.
#define REST_FIRST 100000000ull
#define REST_MOST  60000000000ull
#define REST_STEP  16u                  // the word that says until when counts in these
static struct page *g_sought;
static unsigned asked_at(unsigned order, u64 now_ns) {
    block_search_clock_for_test(now_ns);
    g_crumbs_asked = g_idle_asked = 0;
    g_sought = alloc_pages_reclaiming(order, 0);
    return g_crumbs_asked + g_idle_asked;
}
static bool none_asked_at(unsigned order, u64 now_ns) { return asked_at(order, now_ns) == 0u && !g_sought; }
static bool in_vain_at(unsigned order, u64 now_ns)    { return asked_at(order, now_ns) != 0u && !g_sought; }

// phys.a_search_in_vain_rests: 100 ms, and behind each further one twice as long, a minute at most. Nothing
// is given meanwhile for such a block's room in a full pool either.
void test_phys_a_search_in_vain_rests(void) {
    capacity_reclaim_only_for_test(crumbs);
    struct page *all = test_hoard(STOCKED);
    const char *bad = !all ? "fixture: no blocks to begin with" : NULL;
    u64 now = 1000000000ull, rest = REST_FIRST;
    if (!bad && !in_vain_at(STOCKED, now)) bad = "premise: a search in vain";
    for (u32 i = 0; i < 13u && !bad; i++) {
        now += rest;
        if (!none_asked_at(STOCKED, now - REST_STEP)) bad = "a search before the rest is over";
        else if (!in_vain_at(STOCKED, now))           bad = "none when the rest is over";
        rest = 2u * rest < REST_MOST ? 2u * rest : REST_MOST;
    }
    unsigned room[2];
    for (u32 over = 0; over < 2u; over++) {
        block_search_clock_for_test(over ? now + rest : now + rest - REST_STEP);
        test_pool_leave(0);
        g_crumbs_asked = 0;
        struct page *user = alloc_user_pages(STOCKED, 0, false);
        room[over] = g_crumbs_asked;
        (void)test_pool_back_moves();
        if (user) { free_pages(user, STOCKED); bad = "a block out of nothing"; }
    }
    test_hoard_back(all);
    capacity_reclaim_restore_for_test();
    TEST_ASSERT(bad == NULL, bad);
    TEST_ASSERT(room[0] == 0u, "it was asked for the room of a block whose search rests");
    TEST_ASSERT(room[1] != 0u, "control: when the rest is over it is");
}

// phys.a_block_that_is_found_ends_the_rest: found by a search. One that is free is had while it rests, and
// changes nothing.
void test_phys_a_block_that_is_found_ends_the_rest(void) {
    capacity_reclaim_only_for_test(idle_gives);
    struct page *held = alloc_pages(STOCKED, 0), *all = test_hoard(STOCKED);
    const u64 at = 1000000000ull, then = at + 3u * REST_FIRST;
    const char *bad = !held || !all ? "fixture: no blocks to begin with" : NULL;
    if (!bad && !(in_vain_at(STOCKED, at) && in_vain_at(STOCKED, at + REST_FIRST)))
        bad = "premise: two searches in vain, with nothing idle";
    if (!bad) {
        free_pages(held, STOCKED);
        const unsigned asked = asked_at(STOCKED, then - REST_FIRST);
        held = g_sought;
        if (held) free_pages(held, STOCKED);
        struct page *user = alloc_user_pages(STOCKED, 0, false);
        if (asked != 0u || !held || !user) bad = "a free block is not had while the search rests";
        if (user) free_pages(user, STOCKED);
        held = alloc_pages(STOCKED, KP_NOWAIT);
        if (bad) {}
        else if (!none_asked_at(STOCKED, then - REST_STEP)) bad = "a free block ended the rest";
    }
    if (!bad) {
        g_idle_block = held;
        const unsigned asked = asked_at(STOCKED, then);
        held = g_sought;
        if (asked != 1u || !held) bad = "premise: a search that finds one";
        else if (!in_vain_at(STOCKED, then)) bad = "it rests though the last search found one";
        else if (!none_asked_at(STOCKED, then + REST_FIRST - REST_STEP)) bad = "no rest behind the next in vain";
        else if (!in_vain_at(STOCKED, then + REST_FIRST)) bad = "the next rest is not the first again";
    }
    if (held) free_pages(held, STOCKED);
    if (g_idle_block) free_pages(g_idle_block, STOCKED);
    g_idle_block = NULL;
    test_hoard_back(all);
    capacity_reclaim_restore_for_test();
    TEST_ASSERT(bad == NULL, bad);
}

// phys.a_rest_is_for_one_size: each has its own, and a single page has none, for whatever is given is one.
// For a moment the machine has no page at all.
void test_phys_a_rest_is_for_one_size(void) {
    capacity_reclaim_only_for_test(crumbs);
    const u64 at = 1000000000ull;
    const char *bad;
    u32 tries = 0;
    do {
        bad = NULL;
        block_search_anew_for_test();
        struct page *all = test_hoard(0);
        for (unsigned o = STOCKED + 1u; o-- > 0u && !bad;) {
            if (!in_vain_at(o, at)) bad = "no search for one size behind another's in vain";
            else if (o && !none_asked_at(o, at)) bad = "a size without a rest";
            else if (!o && !in_vain_at(o, at)) bad = "a rest for a single page";
            if (g_sought) free_pages(g_sought, o);
        }
        test_hoard_back(all);
    } while (bad && g_sought && ++tries < TEST_POOL_TRIES);     // somebody gave a page back meanwhile
    capacity_reclaim_restore_for_test();
    TEST_ASSERT(bad == NULL, bad);
}

// phys.who_search_side_by_side_count_once: a second search runs from its beginning to its end within the
// first one's only step. Of two in vain the second alone counts, for it was the first to end. Where it
// has found a block, the first one in vain begins no rest.
static struct { bool ran; u64 at, then; struct page *had; } g_second;
static u32 another_searches(u32 want) {
    if (g_second.ran) return idle_gives(want);
    g_second.ran = true;
    (void)asked_at(STOCKED, g_second.at);
    g_second.had = g_sought;
    block_search_clock_for_test(g_second.then);
    return 0;
}
static bool two_in_vain_at(u64 at, u64 then) {      // the second at `at`, the first ends at `then`
    g_second.ran = false;
    g_second.at = at;
    g_second.then = then;
    g_second.had = NULL;
    (void)asked_at(STOCKED, at);
    return g_second.ran && !g_sought;
}
void test_phys_who_search_side_by_side_count_once(void) {
    capacity_reclaim_only_for_test(another_searches);
    struct page *held = alloc_pages(STOCKED, 0), *all = test_hoard(STOCKED);
    const u64 at = 1000000000ull, then = at + REST_FIRST;
    const char *bad = !held || !all ? "fixture: no blocks to begin with" : NULL;
    if (!bad && !(two_in_vain_at(at, at + REST_FIRST / 2u) && !g_second.had)) bad = "premise: two in vain";
    else if (!bad && !none_asked_at(STOCKED, then - REST_STEP)) bad = "no rest behind two in vain";
    if (!bad) {
        g_idle_block = held;
        const bool two = two_in_vain_at(then, then);
        held = g_second.had;
        if (!two)       bad = "the rest behind two in vain is longer than behind one";
        else if (!held) bad = "premise: the second finds the block";
        else if (!in_vain_at(STOCKED, then)) bad = "a rest though a search beside it found one";
    }
    if (!bad) {                     // the same where none was in vain before
        block_search_anew_for_test();
        g_idle_block = held;
        const bool two = two_in_vain_at(then, then);
        held = g_second.had;
        if (!two || !held) bad = "premise: the first is in vain and the second finds the block";
        else if (!in_vain_at(STOCKED, then)) bad = "the first rest though a search beside it found one";
    }
    if (held) free_pages(held, STOCKED);
    if (g_idle_block) free_pages(g_idle_block, STOCKED);
    g_idle_block = NULL;
    test_hoard_back(all);
    capacity_reclaim_restore_for_test();
    TEST_ASSERT(bad == NULL, bad);
}

// phys.a_rest_holds_for_a_gpu_buffer: its room in a full pool is asked for only when its blocks are to be had,
// each of them, a shorter last one too.
void test_phys_a_rest_holds_for_a_gpu_buffer(void) {
    capacity_reclaim_only_for_test(crumbs);
    struct page *held[2] = { alloc_pages(STOCKED, 0), alloc_pages(STOCKED, 0) }, *all = test_hoard(STOCKED - 1u);
    const u64 at = 1000000000ull;
    const char *bad = !held[0] || !held[1] || !all ? "fixture: no blocks to begin with" : NULL;
    if (!bad && !(in_vain_at(STOCKED, at) && in_vain_at(STOCKED - 1u, at))) bad = "premise: two searches in vain";
    unsigned room[2][4];            // none, one and both are free, and none when the rest is over
    test_pool_leave(0);
    for (u32 i = 0; i < 4u && !bad; i++) {
        if (i == 1u || i == 2u) { free_pages(held[i - 1u], STOCKED); held[i - 1u] = NULL; }
        if (i == 3u && !((held[0] = alloc_pages(STOCKED, 0)) && (held[1] = alloc_pages(STOCKED, 0)))) bad = "premise: both back";
        block_search_clock_for_test(i == 3u ? at + REST_FIRST : at);
        for (u32 shorter = 0; shorter < 2u && !bad; shorter++) {
            g_crumbs_asked = 0;
            struct KObj_DMA *k = kobj_dma_create_gpu_bo(shorter ? SKEIN_BLOCK + SKEIN_BLOCK / 2u : 2u * SKEIN_BLOCK, NULL);
            room[shorter][i] = g_crumbs_asked;
            if (k) { kobj_dma_unref(k); bad = "a buffer out of nothing"; }
        }
    }
    (void)test_pool_back_moves();
    for (u32 i = 0; i < 2u; i++) if (held[i]) free_pages(held[i], STOCKED);
    test_hoard_back(all);
    capacity_reclaim_restore_for_test();
    TEST_ASSERT(bad == NULL, bad);
    for (u32 s = 0; s < 2u; s++) {
        TEST_ASSERT(room[s][0] == 0u, "room is made for a buffer whose blocks nobody looks for");
        TEST_ASSERT(room[s][1] == 0u, "room is made for a buffer that finds one of its two blocks");
        TEST_ASSERT(room[s][2] != 0u, "control: none is asked for though both blocks are free");
        TEST_ASSERT(room[s][3] != 0u, "control: none is asked for though the rest is over");
    }
}

// phys.a_rest_ends_by_the_timer: with the machine's own clock. None that began behind the rest's end is
// refused without a search, and none before it searches.
void test_phys_a_rest_ends_by_the_timer(void) {
    capacity_reclaim_only_for_test(crumbs);
    struct page *all = test_hoard(STOCKED);
    const u64 before = timer_now_ns();
    const bool vain = in_vain_at(STOCKED, 0);
    const u64 behind = timer_now_ns();
    struct test_limit far = test_limit(TEST_YIELD_BUDGET_NS);
    bool late = false, searched = false;
    while (vain && !late && !searched && test_limit_left(&far)) {
        const u64 now = timer_now_ns();
        searched = asked_at(STOCKED, 0) != 0u;
        late = !searched && now >= behind + REST_FIRST;
        sched();
    }
    const u64 end = timer_now_ns();
    test_hoard_back(all);
    capacity_reclaim_restore_for_test();
    TEST_ASSERT(all && vain, "premise: a search in vain");
    TEST_ASSERT(!late && searched, "it rests longer than 100 ms");
    TEST_ASSERT(end - before >= REST_FIRST, "it rests less than 100 ms");
}

// phys.a_long_search_offers_the_cpu: who looks for room, or for a block, wipes what each step
// takes off, and lets another thread run between two of them.
static struct { u32 steps; bool started, ran; } g_search;
static u32 gives_a_little(u32 want) {
    (void)want;
    if (++g_search.steps == 1u) g_search.started = test_beside_start();
    if (g_search.steps == 2u) g_search.ran = test_beside_ran();
    return g_search.steps < 4u ? 1u : 0u;
}
static void searches(void *arg) {
    capacity_reclaim_only_for_test(gives_a_little);
    if (arg) {
        struct page *all = test_hoard(STOCKED), *p = alloc_pages_reclaiming(STOCKED, 0);
        if (p) free_pages(p, STOCKED);
        test_hoard_back(all);
    } else {
        capacity_pool_park_for_test(capacity_pool_pages() - capacity_pool_charged());
        if (capacity_charge(1, false)) capacity_uncharge(1);
        (void)capacity_pool_unpark_all_for_test();
    }
    capacity_reclaim_restore_for_test();
    exits("ok");
}
void test_phys_a_long_search_offers_the_cpu(void) {
    for (u32 block = 0; block < 2; block++) {
        g_search.steps = 0;
        g_search.started = g_search.ran = false;
        int st = -1, pid = rfork(RFPROC, searches, block ? &g_search : NULL);
        const int got = pid > 0 ? wait_pid_for(pid, 0, &st) : -1;
        const bool ended = test_beside_end();
        TEST_ASSERT(pid > 0 && got == pid && st == 0 && ended && g_search.started,
                    "fixture: a child, and a thread beside it");
        TEST_EXPECT_EQ(g_search.steps, 4u, "it looks as long as something is given");
        TEST_ASSERT(g_search.ran, block ? "not in the search for a block" : "not in the search for room");
    }
}

// phys.who_finds_nothing_waits: a CPU that finds the pool full while another's step has taken pages
// off is told so only when they are back, and has one of them. Its own step runs beside the other
// and gives nothing.
static struct { u32 in, most, calls; bool go, asks, had, told, early, exited; } g_one;
static u32 a_step_that_takes_long(u32 want) {
    (void)want;
    const u32 in = __atomic_add_fetch(&g_one.in, 1u, __ATOMIC_SEQ_CST);
    if (in > __atomic_load_n(&g_one.most, __ATOMIC_SEQ_CST)) __atomic_store_n(&g_one.most, in, __ATOMIC_SEQ_CST);
    const bool first = __atomic_fetch_add(&g_one.calls, 1u, __ATOMIC_SEQ_CST) == 0u;
    if (first) {
        __atomic_store_n(&g_one.go, true, __ATOMIC_RELEASE);
        struct test_limit far = test_limit(TEST_YIELD_BUDGET_NS);   // until the other's has come and gone
        while ((__atomic_load_n(&g_one.calls, __ATOMIC_SEQ_CST) < 2u ||
                __atomic_load_n(&g_one.in, __ATOMIC_SEQ_CST) > 1u) && test_limit_left(&far)) {}
        struct test_limit on = test_limit(20ull * 1000000ull);      // long, for what comes next there
        while (!__atomic_load_n(&g_one.told, __ATOMIC_ACQUIRE) && test_limit_left(&on)) {}
        g_one.early = __atomic_load_n(&g_one.told, __ATOMIC_ACQUIRE);
        capacity_pool_unpark_for_test(2);
    }
    (void)__atomic_sub_fetch(&g_one.in, 1u, __ATOMIC_SEQ_CST);
    return first ? 2u : 0u;
}
static void asks_beside(void *arg) {
    (void)arg;
    struct test_limit far = test_limit(TEST_YIELD_BUDGET_NS);
    while (!__atomic_load_n(&g_one.go, __ATOMIC_ACQUIRE) && test_limit_left(&far)) {}
    __atomic_store_n(&g_one.asks, true, __ATOMIC_RELEASE);
    g_one.had = capacity_charge(1, false);
    __atomic_store_n(&g_one.told, true, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_one.exited);
}
void test_phys_who_finds_nothing_waits(void) {
    if (smp_cpu_online_count() < 2u) return;
    g_one.in = g_one.most = g_one.calls = 0;
    g_one.go = g_one.asks = g_one.had = g_one.told = g_one.early = g_one.exited = false;
    struct Thread *t = test_kthread_create_with_arg(asks_beside, NULL);
    TEST_ASSERT(t, "no thread to ask beside");
    capacity_reclaim_step_for_test(a_step_that_takes_long);
    capacity_pool_park_for_test(capacity_pool_pages() - capacity_pool_charged());
    const unsigned cpu = (smp_cpu_idx_self() + 1u) % smp_cpu_count();
    ready_on(cpu, t);
    (void)gic_send_ipi(cpu, IPI_RESCHED);
    const bool own = capacity_charge(1, false);
    const bool ended = test_kthread_join_free(t, &g_one.exited);
    if (own) capacity_uncharge(1);
    if (g_one.had) capacity_uncharge(1);
    (void)capacity_pool_unpark_all_for_test();
    capacity_reclaim_restore_for_test();
    TEST_ASSERT(ended && g_one.asks, "fixture: a thread that asks on another CPU");
    TEST_ASSERT(own, "control: whose step it is has its page");
    TEST_EXPECT_EQ(g_one.most, 2u, "control: steps run side by side");
    TEST_ASSERT(!g_one.early && g_one.had, "refused while two pages were on their way back");
}

// phys.a_caches_page_is_never_taken: a page that a cache takes or gives back moves both of the pool's
// counts at once. So whoever looks finds as much taken as before, whenever he looks. Only this thread's
// own steps are asked about: others may move the pool meanwhile. The same where the machine has no page
// for it, and then none is left on either count.
void test_phys_a_caches_page_is_never_taken(void) {
    capacity_pool_alone_for_test(true);
    struct page *p = alloc_user_cache_page(account_root());
    const bool cached = p != NULL, marked = p && (p->flags & PG_SPARE);
    if (p) free_pages(p, 0);
    const struct pool_steps come = capacity_pool_own_steps_for_test();
    bool none = false;
    for (u32 tries = 0; !none && tries < TEST_POOL_TRIES; tries++) {    // somebody else can give one back just then
        struct page *const all = test_hoard(0);
        p = alloc_user_cache_page(account_root());
        none = p == NULL;
        if (p) free_pages(p, 0);
        test_hoard_back(all);
    }
    const struct pool_steps not_had = capacity_pool_own_steps_for_test();
    p = alloc_user_pages(0, 0, false);
    const bool own = p != NULL;
    if (p) free_pages(p, 0);
    const struct pool_steps control = capacity_pool_own_steps_for_test();
    capacity_pool_alone_for_test(false);
    TEST_ASSERT(cached && own, "premise: a cache's page, and a program's");
    TEST_ASSERT(marked, "a cache's page does not say that it is spare");
    TEST_ASSERT(come.least == 0 && come.most == 0, "a cache's page was taken for a moment, or missing");
    TEST_ASSERT(come.charged == 0 && come.spare == 0, "it has gone, and stays on both counts");
    TEST_ASSERT(none, "premise: a machine without a page");
    TEST_ASSERT(not_had.least == 0 && not_had.most == 0, "a page that was not had stays on one of the counts");
    TEST_ASSERT(not_had.charged == 0 && not_had.spare == 0, "a page that was not had stays on both");
    TEST_ASSERT(control.least == 0 && control.most == 1, "control: a program's page is seen to come and to go");
}

// phys.a_look_is_of_one_moment: who asks what is taken reads both counts at once. A cache's page that
// comes behind the first read of one look is in neither count of it; read one after the other, they would
// be a page apart, each time. (That somebody else moves the pool just then, each time, is not so.)
static struct page *g_comes;
static void a_cache_takes_a_page(void) { g_comes = alloc_user_cache_page(account_root()); }
static u32 taken_by_one_call(void) { return capacity_pool_taken(); }
static u32 taken_by_both_counts(void) {
    u32 charged, spare;
    capacity_pool_counts(&charged, &spare);
    return charged - spare;
}
static u32 looks_as_a_page_comes(u32 (*look)(void), bool *came) {
    g_comes = NULL;
    capacity_pool_behind_a_look_for_test(a_cache_takes_a_page);
    const u32 seen = look();
    capacity_pool_behind_a_look_for_test(NULL);
    if (g_comes) free_pages(g_comes, 0);
    else         *came = false;
    return seen;
}
void test_phys_a_look_is_of_one_moment(void) {
    u32 tries = 0, before, seen, both;
    bool came = true;
    struct page *const some = alloc_user_pages(0, 0, false);
    TEST_ASSERT(some, "a program's page");
    do {
        before = capacity_pool_taken();
        seen = looks_as_a_page_comes(taken_by_one_call, &came);
        both = looks_as_a_page_comes(taken_by_both_counts, &came);
    } while ((seen != before || both != before) && ++tries < TEST_POOL_TRIES);
    free_pages(some, 0);
    TEST_ASSERT(came, "premise: a cache's page came behind the look");
    TEST_ASSERT(tries < TEST_POOL_TRIES, "a look puts two moments together");
}

// phys.a_charge_past_32_bits_is_refused: also one that is never refused for want of room, for the count
// of what is charged ends where that of the spare ones begins.
void test_phys_a_charge_past_32_bits_is_refused(void) {
    struct page *const some = alloc_user_pages(0, 0, false);
    TEST_ASSERT(some, "a program's page");
    capacity_pool_alone_for_test(true);
    const bool had = capacity_charge(0xFFFFFFFFu, true);
    const struct pool_steps own = capacity_pool_own_steps_for_test();
    capacity_pool_alone_for_test(false);
    if (had) {      // one fewer charged and one more spare is what it did: undone by the same, for the tests behind this one
        capacity_spare_moved(1u, 0u);
        (void)capacity_charge(1u, true);
    }
    free_pages(some, 0);
    TEST_ASSERT(!had && own.charged == 0 && own.spare == 0, "it went over into the count of the spare ones");
}

// phys.a_return_too_many_takes_none_of_the_other: with more pages coming back than are counted the one half ends at
// 0, and the other is as it was. Asked of the sum alone: no pairing of the pool's own is broken for it.
void test_phys_a_return_too_many_takes_none_of_the_other(void) {
    const u64 word = 5ull << 32 | 7u;
    TEST_EXPECT_EQ(pool_word_less(word, 2u, false), 5ull << 32 | 5u, "control: a program's two");
    TEST_EXPECT_EQ(pool_word_less(word, 2u, true), 3ull << 32 | 5u, "control: a cache's two");
    TEST_EXPECT_EQ(pool_word_less(word, 9u, false), 5ull << 32, "of what is charged");
    TEST_EXPECT_EQ(pool_word_less(word, 6u, true), 1ull, "of the spare ones");
    TEST_EXPECT_EQ(pool_word_less(word, 0xFFFFFFFFu, true), 0ull, "of both");
}

// phys.a_page_on_its_way_out_is_had: a page that a cache lets go is spare until it has left the pool, and
// no look finds it on the way. Who is refused then, with nothing else to be had, waits for that step's
// end and has it.
static struct { struct page *gives; bool between, asks, told, early, exited; } g_two;
static void gives_one_back(void *arg) {
    (void)arg;
    capacity_step_begin();
    __atomic_store_n(&g_two.between, true, __ATOMIC_RELEASE);
    struct test_limit far = test_limit(TEST_YIELD_BUDGET_NS);
    while (!__atomic_load_n(&g_two.asks, __ATOMIC_ACQUIRE) && test_limit_left(&far)) {}
    struct test_limit on = test_limit(20ull * 1000000ull);          // long, for an answer that does not wait
    while (!__atomic_load_n(&g_two.told, __ATOMIC_ACQUIRE) && test_limit_left(&on)) {}
    g_two.early = __atomic_load_n(&g_two.told, __ATOMIC_ACQUIRE);
    free_pages(g_two.gives, 0);
    capacity_step_end();
    test_kthread_park_terminal(&g_two.exited);
}
void test_phys_a_page_on_its_way_out_is_had(void) {
    if (smp_cpu_online_count() < 2u) return;
    const char *bad = NULL;
    u32 tries = 0, moves;
    bool had;
    do {                                        // the other thread moves the pool once
        g_two.between = g_two.asks = g_two.told = g_two.early = g_two.exited = false;
        (void)image_cache_evict_idle_for_test();
        struct Thread *t = test_kthread_create_with_arg(gives_one_back, NULL);
        TEST_ASSERT(t, "no thread to give beside");
        g_two.gives = alloc_user_cache_page(account_root());
        if (!g_two.gives) (void)test_kthread_claim_free(t);
        TEST_ASSERT(g_two.gives, "a cache's page");
        const u32 spare = capacity_pool_spare();
        test_pool_leave(0);
        const unsigned cpu = (smp_cpu_idx_self() + 1u) % smp_cpu_count();
        ready_on(cpu, t);
        (void)gic_send_ipi(cpu, IPI_RESCHED);
        struct test_limit far = test_limit(TEST_YIELD_BUDGET_NS);
        while (!__atomic_load_n(&g_two.between, __ATOMIC_ACQUIRE) && test_limit_left(&far)) {}
        __atomic_store_n(&g_two.asks, true, __ATOMIC_RELEASE);
        had = capacity_charge(1, false);
        __atomic_store_n(&g_two.told, true, __ATOMIC_RELEASE);
        const bool ended = test_kthread_join_free(t, &g_two.exited);
        if (had) capacity_uncharge(1);
        moves = test_pool_back_moves();
        if (!ended || !g_two.between) bad = "fixture: a thread that gives a page back on another CPU";
        else if (spare != 1u)         bad = "premise: nothing else is spare";
    } while (!bad && moves > 1u && ++tries < TEST_POOL_TRIES);
    TEST_ASSERT(bad == NULL, bad);
    TEST_ASSERT(tries < TEST_POOL_TRIES, "premise: a pool that nobody else moves");
    TEST_ASSERT(!g_two.early && had, "refused while a page was on its way out");
}

// phys.a_wrong_order_wipes_nothing: a free by an order that no block has ends before the wipe, which
// would go over all that lies behind the block.
void test_phys_a_wrong_order_wipes_nothing(void) {
    struct page *p = alloc_pages(0, KP_ZERO);
    TEST_ASSERT(p, "a page");
    u64 *const at = pa_to_kva(page_to_pa(p));
    *at = 0x5AFE5AFE5AFE5AFEull;
    phys_wipes_watch_for_test(true);
    free_pages(p, MAX_ORDER + 1u);
    const u32 one = phys_wipes_refused_for_test();
    free_pages_in_turns(p, MAX_ORDER + 1u);
    const u32 both = phys_wipes_refused_for_test(), wiped = phys_wipes_pages_for_test();
    phys_wipes_watch_for_test(false);
    const u64 has = *at;
    free_pages(p, 0);
    TEST_EXPECT_EQ(one, 1u, "a free is refused");
    TEST_EXPECT_EQ(both, 2u, "and one in turns");
    TEST_EXPECT_EQ(wiped, 0u, "and nothing was to be wiped by then");
    TEST_EXPECT_EQ(has, 0x5AFE5AFE5AFE5AFEull, "the block has what it had");
}

// ---- a page that is known to be clean ----

static bool says_clean(const struct page *p) { return (p->flags & PG_CLEAN) != 0u; }

// phys.a_page_keeps_its_word_through_blocks: in a zone of its own over 16 pages that the test holds,
// the right half of a block, so that the machine's zone takes none of them for the free one beside
// what somebody gives back. Blocks are taken and given back by any order, so that they split and merge all the time. Each page
// says of itself at the end what it said at the start, whichever block it was in.
void test_phys_a_page_keeps_its_word_through_blocks(void) {
    enum { ORDER = 4, PAGES = 1 << ORDER };
    static struct buddy_zone z;
    struct page *both = alloc_pages(ORDER + 1u, 0), *all = both ? both + PAGES : NULL;
    TEST_ASSERT(all, "a block");
    z.base_pa   = page_to_pa(all);
    z.end_pa    = z.base_pa + ((u64)PAGE_SIZE << ORDER);
    z.num_pages = PAGES;
    spin_lock_init(&z.lock);
    for (unsigned o = 0; o <= MAX_ORDER; o++) {
        z.free_lists[o].next = z.free_lists[o].prev = &z.free_lists[o];
        z.free_pages_per_order[o] = 0;
    }
    z.total_free_pages = 0;

    u32 lost = 0, invented = 0, splits = 0;
    bool whole = true;
    u64 dice = 0x9E3779B97F4A7C15ull;
    for (u32 round = 0; round < 64u && whole; round++) {
        const u32 said = round == 0 ? 0u : round == 1 ? 0xFFFFu : (u32)(dice >> 40) & 0xFFFFu;
        for (u32 i = 0; i < PAGES; i++) all[i].flags = said >> i & 1u ? PG_CLEAN : 0u;
        buddy_free(&z, all, ORDER);
        struct page *held[PAGES];
        unsigned of[PAGES];
        u32 n = 0;
        for (u32 step = 0; step < 48u; step++) {
            dice = dice * 6364136223846793005ull + 1442695040888963407ull;
            const u32 k = (u32)(dice >> 33);
            if (k & 1u) {
                const unsigned order = (k >> 1) % (ORDER + 1u);
                struct page *p = buddy_alloc(&z, order);
                if (p) { held[n] = p; of[n++] = order; splits += order < ORDER; }
            } else if (n) {
                const u32 at = (k >> 1) % n;
                buddy_free(&z, held[at], of[at]);
                n--;
                held[at] = held[n];
                of[at]   = of[n];
            }
        }
        while (n) { n--; buddy_free(&z, held[n], of[n]); }
        whole = buddy_alloc(&z, ORDER) == all;
        for (u32 i = 0; i < PAGES; i++) {
            lost     += (said >> i & 1u) && !says_clean(&all[i]);
            invented += !(said >> i & 1u) && says_clean(&all[i]);
        }
    }
    for (u32 i = 0; i < PAGES; i++) all[i].flags = 0;
    if (whole) free_pages(all, ORDER);
    free_pages(both, ORDER);
    TEST_ASSERT(whole, "the pages are no block again");
    TEST_ASSERT(splits > 64u, "control: blocks were split");
    TEST_EXPECT_EQ(invented, 0u, "a page came to say that it is clean");
    TEST_EXPECT_EQ(lost, 0u, "a page no longer says that it is clean");
}

// The left half of a block that the test holds, whose right half keeps it from merging: given back
// by `back`, and asked for again by `again`. Whoever is quicker may have it in between, and may have
// given it back, so the caller goes on until all is as it should be, and is red if it never is.
enum way_back  { BACK_FREE, BACK_TURNS, BACK_UNWRITTEN };
struct had_again { bool same; u32 cleared, clean, dirty; };
static struct had_again had_again(struct page *half, unsigned order, enum way_back back, unsigned again) {
    struct had_again h = { false, 0, 0, 0 };
    if (back == BACK_FREE)       free_pages(half, order);
    else if (back == BACK_TURNS) free_pages_in_turns(half, order);
    else                         free_pages_unwritten(half, order);
    phys_wipes_watch_for_test(true);
    struct page *p = alloc_pages(order, again);
    h.cleared = phys_wipes_cleared_for_test();
    h.clean   = phys_wipes_clean_for_test();
    phys_wipes_watch_for_test(false);
    h.same = p == half;
    if (h.same) for (u32 i = 0; i < 1u << order; i++) h.dirty += !phys_page_is_zero_for_test(p + i);
    else if (p) {
        if (again & KP_ZERO_LATER) pages_zero(p, (size_t)1 << order);
        free_pages(p, order);
    }
    return h;
}
#define CLEAN_TRIES 64u

// phys.a_clean_page_is_not_cleared_again: by each way back that wipes, a block that is asked for
// again with zeros has them, and nobody cleared it a second time. One that somebody had without
// asking for zeros, and that came back as unwritten, is cleared.
void test_phys_a_clean_page_is_not_cleared_again(void) {
    static const struct { unsigned order; enum way_back back; } way[] = {
        { 0, BACK_FREE }, { 1, BACK_FREE }, { 5, BACK_FREE }, { 0, BACK_TURNS }, { 3, BACK_TURNS }, { STOCKED, BACK_TURNS },
    };
    const char *bad = NULL;
    for (u32 i = 0; i < sizeof way / sizeof way[0] && !bad; i++) {
        const unsigned order = way[i].order;
        const u32 n = 1u << order;
        bool held = true;
        for (u32 tries = 0; tries < CLEAN_TRIES && (tries == 0 || bad) && held; tries++) {
            struct had_again wiped = { false, 0, 0, 0 }, unsaid = { false, 0, 0, 0 };
            struct page *both = alloc_pages(order + 1u, 0);
            if (!both) { bad = "fixture: a block"; held = false; break; }
            mark(both, order + 1u);
            wiped = had_again(both, order, way[i].back, KP_ZERO);
            if (wiped.same) {
                // Handed out without a promise, written to, and back by the way that wipes nothing.
                free_pages(both, order);
                struct page *p = alloc_pages(order, 0);
                const bool ours = p == both;
                if (ours) {
                    mark(p, order);
                    unsaid = had_again(p, order, BACK_UNWRITTEN, KP_ZERO);
                } else if (p) free_pages(p, order);
                if (ours && unsaid.same) free_pages(both, order);
            }
            free_pages(both + n, order);
            bad = !unsaid.same          ? "fixture: the same block again"
                : wiped.dirty           ? "a block that came back wiped is not zero"
                : wiped.cleared         ? "a clean page is cleared once more"
                : wiped.clean != n      ? "a page of the block did not say that it is clean"
                : unsaid.dirty          ? "zeros were promised, and the block has what was in it"
                : unsaid.cleared != n   ? "a page still says that it is clean, and somebody had it" : NULL;
        }
    }
    TEST_ASSERT(bad == NULL, bad);
}

// phys.a_block_in_pieces_is_not_cleared_again: who zeroes a block in pieces finds what is clean, and
// what it left alone still says so. A program's memory is taken in this way.
void test_phys_a_block_in_pieces_is_not_cleared_again(void) {
    enum { ORDER = 3, PAGES = 1 << ORDER, HALF = PAGES / 2 };
    u32 in_clean = 0, in_cleared = 0, word_kept = 0;
    bool taken = false;
    // The first half, and then the second, so that a clean page has one behind it that is not.
    for (u32 from = 0; from < PAGES; from += HALF) {
        const char *bad = NULL;
        for (u32 tries = 0; tries < CLEAN_TRIES && (tries == 0 || bad); tries++) {
            struct had_again later = { false, 0, 0, 0 }, rest = { false, 0, 0, 0 };
            struct page *both = alloc_pages(ORDER + 1u, 0);
            TEST_ASSERT(both, "fixture: a block");
            mark(both, ORDER + 1u);
            later = had_again(both, ORDER, BACK_FREE, KP_ZERO_LATER);
            if (later.same) {
                phys_wipes_watch_for_test(true);
                pages_zero(both + from, HALF);
                in_clean   = phys_wipes_clean_for_test();
                in_cleared = phys_wipes_cleared_for_test();
                phys_wipes_watch_for_test(false);
                word_kept = 0;
                for (u32 i = 0; i < PAGES; i++) word_kept += says_clean(&both[i]) == (i < from || i >= from + HALF);
                rest = had_again(both, ORDER, BACK_UNWRITTEN, KP_ZERO);
                if (rest.same) free_pages(both, ORDER);
            }
            free_pages(both + PAGES, ORDER);
            bad = !rest.same                                  ? "fixture: the same block again"
                : later.cleared || later.clean                ? "zeroed for who said later"
                : later.dirty                                 ? "a block that came back wiped is not zero"
                : in_clean != HALF || in_cleared              ? "a piece that is clean is cleared once more"
                : word_kept != PAGES                          ? "a piece that is done still says something, or another no longer does"
                : rest.clean != HALF || rest.cleared != HALF || rest.dirty ? "a block that was given up half way" : NULL;
        }
        TEST_ASSERT(bad == NULL, bad);
    }

    const char *bad = NULL;
    for (u32 tries = 0; tries < CLEAN_TRIES && (tries == 0 || bad); tries++) {
        struct Burrow *v = burrow_create_anon((size_t)PAGES * PAGE_SIZE, true);
        TEST_ASSERT(v, "fixture: a program's memory");
        struct page *of_v = v->pages;
        mark(of_v, ORDER);
        burrow_unref(v);
        phys_wipes_watch_for_test(true);
        v = burrow_create_anon((size_t)PAGES * PAGE_SIZE, true);
        in_clean   = phys_wipes_clean_for_test();
        in_cleared = phys_wipes_cleared_for_test();
        phys_wipes_watch_for_test(false);
        taken = v && v->pages == of_v;
        word_kept = 0;
        if (taken) for (u32 i = 0; i < PAGES; i++) word_kept += phys_page_is_zero_for_test(&of_v[i]) && !says_clean(&of_v[i]);
        if (v) burrow_unref(v);
        bad = !taken                              ? "fixture: the same memory again"
            : word_kept != PAGES                  ? "a program's memory is not zero, or a page of it says that it is clean"
            : in_clean != PAGES || in_cleared     ? "a program's memory is cleared once more" : NULL;
    }
    TEST_ASSERT(bad == NULL, bad);
}

// phys.what_a_device_knows_is_never_clean: a buffer that goes back says that it is clean, and one
// whose address somebody was told for a device does not, though it is wiped as well.
void test_phys_what_a_device_knows_is_never_clean(void) {
    enum { PAGES = 4 };
    u32 wiped[2] = { 0, 0 }, said[2] = { 0, 0 };
    bool refused = false;
    for (u32 told = 0; told < 2u; told++) {
        int err = 0;
        struct KObj_DMA *k = kobj_dma_create_weave((size_t)PAGES * PAGE_SIZE, &err);
        TEST_ASSERT(k, "fixture: a buffer");
        if (told) refused = !kobj_dma_tell(k, NULL);
        phys_wipes_watch_for_test(true);
        kobj_dma_unref(k);
        wiped[told] = phys_wipes_pages_for_test();
        said[told]  = phys_wipes_said_for_test();
        phys_wipes_watch_for_test(false);
    }
    TEST_ASSERT(!refused, "fixture: it may be told");
    // Where the object that names the buffer was the last of its page, that page goes back too, and says so.
    TEST_ASSERT(wiped[0] >= PAGES && wiped[1] >= PAGES, "both are wiped");
    TEST_EXPECT_EQ(said[0], wiped[0], "control: what no device was told of says that it is clean");
    TEST_EXPECT_EQ(said[1], wiped[1] - PAGES, "a page says that it is clean, and a device can still write there");
}

// phys.whoever_says_it_is_clean_is: every page of the machine that says so, free or parked, is read.
// One that is taken meanwhile says it no longer; for the case that it was taken, written to and
// given back between two looks, a page is a liar only if it is one three times.
void test_phys_whoever_says_it_is_clean_is(void) {
    u32 say = 0, lie = 0;
    struct page *some = alloc_pages(5, 0);      // for the control, so that some say it whatever ran before
    TEST_ASSERT(some, "fixture: a block");
    free_pages(some, 5);
    for (u64 i = 0; i < g_zone0.num_pages; i++) {
        const struct page *p = &_g_struct_pages[i];
        sched_loop_offer(i);
        if (!says_clean(p)) continue;
        say++;
        u32 k = 0;
        while (k < 3u && says_clean(p) && !phys_page_is_zero_for_test(p) && says_clean(p)) k++;
        lie += k == 3u;
    }
    TEST_ASSERT(say != 0u, "control: there are pages that say so");
    TEST_EXPECT_EQ(lie, 0u, "a page says that it is clean and is not");
}

// phys.a_doubt_sees_the_last_word: what the suite reads a clean page with, while it runs.
void test_phys_a_doubt_sees_the_last_word(void) {
    struct page *p = alloc_pages(0, KP_ZERO);
    TEST_ASSERT(p, "a page");
    u64 *const w = pa_to_kva(page_to_pa(p));
    const bool zero = phys_page_is_zero_for_test(p);
    w[PAGE_SIZE / 8u - 1u] = 1u;
    const bool last = phys_page_is_zero_for_test(p);
    w[PAGE_SIZE / 8u - 1u] = 0;
    w[0] = 1ull << 63;
    const bool first = phys_page_is_zero_for_test(p);
    free_pages(p, 0);
    TEST_ASSERT(zero, "a page of zeros");
    TEST_ASSERT(!last && !first, "a word that is not");
}

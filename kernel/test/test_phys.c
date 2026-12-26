// phys.c smoke test — refactored from boot_main's inline version.
//
// Exercises the magazine fast path (orders 0 and 9), the magazine
// refill / drain machinery, AND a non-magazine order (>= 10 bypasses
// magazines and hits buddy direct). Verifies the free-page count
// returns to baseline after `magazines_drain_all`.

#include "test.h"

#include "../../mm/phys.h"
#include "../../mm/magazines.h"
#include "../../arch/arm64/gic.h"    // drain_meets_live_owners: wake each owner's CPU
#include "../../arch/arm64/uart.h"
#include <thylacine/memaccount.h>
#include <thylacine/dma_handle.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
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

    // Order-0 (4 KiB) allocations — exercises magazine[0] refill/drain.
    for (int i = 0; i < SMOKE_N; i++) {
        pages[i] = alloc_pages(0, KP_ZERO);
        TEST_ASSERT(pages[i] != NULL, "alloc_pages(0) returned NULL");
    }
    for (int i = 0; i < SMOKE_N; i++) {
        free_pages(pages[i], 0);
    }

    // Order-9 (2 MiB) round-trip — exercises magazine[1].
    struct page *big2 = alloc_pages(9, KP_ZERO);
    TEST_ASSERT(big2 != NULL, "alloc_pages(9) returned NULL");
    free_pages(big2, 9);

    // Order-10 (4 MiB) — bypasses magazines, hits buddy direct.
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

// An allocated order-10 block as two of order 9, each its owner's to free.
static struct page *split_ten(struct page *ten) {
    struct page *right = ten + (1u << 9);
    ten->order      = 9;
    right->order    = 9;
    right->flags    = ten->flags;
    right->refcount = ten->refcount;
    return right;
}

// phys.parked_blocks_come_back: with no block of order 10 left anywhere, one goes back as its
// two halves, which this CPU parks at order 9. An order-10 request finds the buddy empty and
// has to be served all the same. A few single halves go back first, for whoever else
// allocates meanwhile: their other halves are held, so they never merge into an order 10.
#define PBC_ROOM 8
void test_phys_parked_blocks_come_back(void) {
    u64 baseline = test_free_pages_settled();
    struct page *room[PBC_ROOM] = { 0 }, *held = NULL;
    unsigned nroom = 0, nheld = 0;
    for (; nroom < PBC_ROOM; nroom++) {
        struct page *p = alloc_pages(10, 0);
        if (!p) break;
        room[nroom] = split_ten(p);
        free_pages(p, 9);
    }
    for (struct page *p; (p = alloc_pages(10, 0)) != NULL; nheld++) {
        p->next = held;
        held = p;
    }
    struct page *spare = NULL, *fill = NULL, *again = NULL;
    if (held) {
        struct page *p = held, *right = split_ten(p);
        held = p->next;
        free_pages(p, 9);
        free_pages(right, 9);
        spare = alloc_pages(10, KP_NOWAIT);
        if (!spare) fill = alloc_user_pages_spare(account_current(), 10, 0);
        if (!spare && !fill) again = alloc_pages(10, 0);
    }
    if (spare) free_pages(spare, 10);
    if (fill) free_pages(fill, 10);
    if (again) free_pages(again, 10);
    while (held) {
        struct page *p = held;
        held = p->next;
        p->next = NULL;
        free_pages(p, 10);
    }
    for (unsigned i = 0; i < nroom; i++) free_pages(room[i], 9);
    u64 after = test_free_pages_settled();

    TEST_ASSERT(nroom == PBC_ROOM && nheld > 0, "premise: there were blocks of order 10 to take");
    TEST_ASSERT(spare == NULL, "a caller that can do without is refused, and nothing drained for it");
    TEST_ASSERT(fill == NULL, "a cache's page is such a caller");
    TEST_ASSERT(again != NULL, "for any other the parked halves serve the order they came from");
    TEST_EXPECT_EQ(after, baseline, "and every page is back");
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
#define DMO_HELD_NS 5000000000ull   // an owner never released ends this long after its first run, and the counts fail the test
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

// Every block of `least` and more there is, chained through its own first words, so that the
// next one that is asked for is there only if something gives it back.
static struct page *hoard(unsigned least) {
    struct page *all = NULL, *p;
    for (unsigned o = MAX_ORDER + 1u; o-- > least;)
        while ((p = alloc_pages(o, 0)) != NULL) {
            u64 *w = pa_to_kva(page_to_pa(p));
            w[0] = (u64)(uintptr_t)all;
            w[1] = o;
            all = p;
        }
    return all;
}

static void hoard_back(struct page *all) {
    while (all) {
        const u64 *w = pa_to_kva(page_to_pa(all));
        struct page *next = (struct page *)(uintptr_t)w[0];
        free_pages(all, (unsigned)w[1]);
        all = next;
    }
}

#define STOCKED 9u      // an order the CPUs keep in stock

static struct page *volatile g_stock_block;
static volatile bool g_stock_freed, g_stock_exited;
static void stock_peer(void *arg) {
    (void)arg;
    free_pages(g_stock_block, STOCKED);
    __atomic_store_n(&g_stock_freed, true, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_stock_exited);
}

// phys.a_peers_stock_is_free: a block that is given back is counted as free although its CPU keeps
// it in stock, and one that another CPU keeps is had here before anybody is refused.
void test_phys_a_peers_stock_is_free(void) {
    g_stock_freed = g_stock_exited = false;
    unsigned me = smp_cpu_idx_self(), ncpu = smp_cpu_count();
    struct Thread *t = smp_cpu_online_count() > 1 ? test_kthread_create_with_arg(stock_peer, NULL) : NULL;
    struct page *own = alloc_pages(STOCKED, 0), *peers = alloc_pages(STOCKED, 0);
    struct page *all = hoard(STOCKED);

    u64 before = phys_free_pages();
    if (own) free_pages(own, STOCKED);
    bool counted = phys_free_pages() >= before + (1ull << STOCKED) / 2u;    // peers take and give single pages
    own = alloc_pages(STOCKED, 0);

    g_stock_block = peers;
    struct page *from_peer = NULL;
    if (t && peers) {
        ready_on((me + 1u) % ncpu, t);
        (void)gic_send_ipi((me + 1u) % ncpu, IPI_RESCHED);
        u64 from = timer_now_ns();
        while (!__atomic_load_n(&g_stock_freed, __ATOMIC_ACQUIRE) && timer_now_ns() - from < 5000000000ull) {}
        from_peer = alloc_pages(STOCKED, 0);
    }
    hoard_back(all);
    if (own) free_pages(own, STOCKED);
    if (from_peer) free_pages(from_peer, STOCKED);
    bool joined = !t || test_kthread_join_free(t, &g_stock_exited);
    if (!t && peers) free_pages(peers, STOCKED);

    TEST_ASSERT(own && peers && all, "no blocks to begin with");
    TEST_ASSERT(t || smp_cpu_online_count() == 1u, "no thread for the peer");
    TEST_ASSERT(counted, "a block in a CPU's stock is not counted as free");
    TEST_ASSERT(joined, "the peer did not end");
    TEST_ASSERT(!t || g_stock_freed, "the peer never gave its block back");
    TEST_ASSERT(!t || from_peer != NULL, "refused while another CPU has the block in stock");
}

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
    struct page *all = hoard(STOCKED);
    u32 charged = capacity_pool_charged();
    g_crumbs_asked = 0;
    struct page *user = alloc_user_pages(STOCKED, 0, false);
    unsigned user_asked = g_crumbs_asked;
    g_crumbs_asked = 0;
    struct page *big = alloc_user_pages(STOCKED + 1u, 0, false);
    unsigned big_asked = g_crumbs_asked;
    u32 after = capacity_pool_charged();
    if (user) free_pages(user, STOCKED);
    if (big) free_pages(big, STOCKED + 1u);
    hoard_back(all);
    capacity_reclaim_restore_for_test();

    TEST_ASSERT(all, "no blocks to begin with");
    TEST_ASSERT(!user && !big, "a block out of nothing");
    TEST_ASSERT(user_asked > 1u, "one page is no block, and it did not ask again");
    TEST_ASSERT(user_asked <= 64u, "it goes on asking, with the caller's lock held");
    TEST_ASSERT(big_asked == 0u, "others' idle memory was asked for a block that it cannot make");
    TEST_ASSERT(after == charged, "a refusal left its charge");
}

// phys.idle_memory_goes_for_a_block: room in the pool and no block. Idle memory that holds the last
// one gives it up for a program, for the TCB and for device memory. A cache and a caller that can
// do without ask for nothing, and a refusal charges nothing.
void test_phys_idle_memory_goes_for_a_block(void) {
    capacity_reclaim_only_for_test(idle_gives);
    struct page *held = alloc_pages(STOCKED, 0);
    struct page *all = hoard(STOCKED);
    u32 charged = capacity_pool_charged();

    g_idle_block = held;
    g_idle_asked = 0;
    struct page *cache = alloc_user_pages_spare(account_root(), STOCKED, 0);
    struct page *brisk = alloc_user_pages(STOCKED, KP_NOWAIT, false);
    struct page *huge  = alloc_pages_reclaiming(MAX_ORDER + 1u, 0);
    unsigned without = g_idle_asked;
    struct page *user = alloc_user_pages(STOCKED, 0, false);
    unsigned user_asked = g_idle_asked;
    u32 user_charged = capacity_pool_charged() - charged;
    struct page *more = alloc_user_pages(STOCKED, 0, false);
    unsigned more_asked = g_idle_asked;
    u32 more_charged = capacity_pool_charged() - charged;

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
    hoard_back(all);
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

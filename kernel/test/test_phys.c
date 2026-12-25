// phys.c smoke test — refactored from boot_main's inline version.
//
// Exercises the magazine fast path (single pages), the magazine
// refill / drain machinery, AND larger blocks, which bypass the
// magazines and hit the buddy direct. Verifies the free-page count
// returns to baseline after `magazines_drain_all`.

#include "test.h"

#include "../../mm/phys.h"
#include "../../mm/magazines.h"
#include "../../arch/arm64/gic.h"    // drain_meets_live_owners: wake each owner's CPU
#include "../../arch/arm64/uart.h"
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

// Every block of order 10 there is, held. Half of a few goes back, for whoever else allocates
// meanwhile: the other halves are held, so they never merge into an order 10.
#define TENS_ROOM 8
struct all_tens { struct page *room[TENS_ROOM], *held; unsigned nroom, nheld; };

static void tens_take(struct all_tens *t) {
    *t = (struct all_tens){ 0 };
    for (; t->nroom < TENS_ROOM; t->nroom++) {
        struct page *p = alloc_pages(10, 0);
        if (!p) break;
        t->room[t->nroom] = split(p);
        free_pages(p, 9);
    }
    for (struct page *p; (p = alloc_pages(10, 0)) != NULL; t->nheld++) {
        p->next = t->held;
        t->held = p;
    }
}

static struct page *tens_one(struct all_tens *t) {
    struct page *p = t->held;
    if (!p) return NULL;
    t->held = p->next;
    p->next = NULL;
    return p;
}

static void tens_give_back(struct all_tens *t) {
    for (struct page *p; (p = tens_one(t)) != NULL; ) free_pages(p, 10);
    for (unsigned i = 0; i < t->nroom; i++) free_pages(t->room[i], 9);
}

// phys.parked_pages_come_back: with no block of order 10 left anywhere, one goes back in pieces,
// the last two of them single pages, which this CPU parks. An order-10 request finds none in the
// buddy and has to be served all the same. A thread that takes one of the pieces meanwhile keeps
// that block apart, so there are three tries; a kernel that refuses with pages parked fails all.
void test_phys_parked_pages_come_back(void) {
    u64 baseline = test_free_pages_settled();
    struct all_tens t;
    tens_take(&t);
    struct page *spare = NULL, *fill = NULL, *again = NULL;
    for (unsigned i = 0; i < 3 && !spare && !fill && !again; i++) {
        struct page *one = tens_one(&t);
        if (!one) break;
        while (one->order > 0) {
            struct page *right = split(one);
            free_pages(right, right->order);
        }
        free_pages(one, 0);
        spare = alloc_pages(10, KP_NOWAIT);
        if (!spare) fill = alloc_user_pages_spare(10, 0);
        if (!spare && !fill) again = alloc_pages(10, 0);
    }
    if (spare) free_pages(spare, 10);
    if (fill) free_pages(fill, 10);
    if (again) free_pages(again, 10);
    tens_give_back(&t);
    u64 after = test_free_pages_settled();

    TEST_ASSERT(t.nroom == TENS_ROOM && t.nheld > 0, "premise: there were blocks of order 10 to take");
    TEST_ASSERT(spare == NULL, "a caller that can do without is refused, and nothing drained for it");
    TEST_ASSERT(fill == NULL, "a cache's page is such a caller");
    TEST_ASSERT(again != NULL, "for any other the parked pages serve the order they came from");
    TEST_EXPECT_EQ(after, baseline, "and every page is back");
}

// phys.big_blocks_are_never_parked: the same with the two halves of 2 MiB. They are the buddy's
// as soon as they are freed, so they are one block again for a caller that no magazine is
// drained for; and a CPU that takes one such block takes no others with it.
void test_phys_big_blocks_are_never_parked(void) {
    u64 baseline = test_free_pages_settled();
    struct all_tens t;
    tens_take(&t);
    struct page *one = tens_one(&t), *joined = NULL;
    if (one) {
        struct page *right = split(one);
        free_pages(one, 9);
        free_pages(right, 9);
        joined = alloc_pages(10, KP_NOWAIT);
    }
    if (joined) free_pages(joined, 10);
    tens_give_back(&t);

    u64 before = test_free_pages_settled();
    struct page *big = alloc_pages(9, KP_NOWAIT);
    u64 left = phys_free_pages();
    if (big) free_pages(big, 9);
    u64 after = test_free_pages_settled();

    TEST_ASSERT(t.nroom == TENS_ROOM && t.nheld > 0, "premise: there were blocks of order 10 to take");
    TEST_ASSERT(joined != NULL, "two freed halves of 2 MiB are one block again at once");
    TEST_ASSERT(big != NULL, "a block of 2 MiB is there to take");
    TEST_ASSERT(left + (2u << 9) > before, "and taking it takes no second one out of the buddy");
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

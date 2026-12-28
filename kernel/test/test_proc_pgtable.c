// P3-Bcb / P3-Db: per-Proc page-table allocator tests.
//
// Three+1 smoke tests:
//
//   proc.pgtable_alloc_smoke
//     proc_alloc returns a Proc with non-zero, page-aligned pgtable_root and
//     context_id == 0 (RW-1 B-F1: no ASID is assigned until the first context
//     switch; the rolling allocator stamps it then).
//
//   proc.pgtable_lifecycle_stress
//     Many alloc/free cycles. Verify proc_total_created /
//     proc_total_destroyed advance in step (no leak).
//
//   proc.ttbr0_swap_smoke
//     Two rfork'd children record their live TTBR0_EL1; verify the ASID pre-
//     hook installed (rolling asid << 48) | pgtable_root with a valid user
//     ASID, and that two concurrently-live children hold distinct ASIDs.
//
//   proc.pgtable_destroy_walk_releases_subtables  (P3-Db; closes
//                                                  trip-hazard #116)
//     Manually install a 3-deep sub-table chain (L1 → L2 → L3) under
//     the Proc's L0; drop the Proc; verify all 4 page-table pages
//     return to buddy (proc_pgtable_destroy walks the tree, not just
//     the L0 root).
//
// At v1.0 P3-Db the page table sits mostly empty — burrow_map installs
// only VMAs (not PTEs); demand paging via P3-Dc populates sub-tables
// on fault. The destroy_walk test exercises the walker by manually
// installing the tree the way demand paging will once it lands.

#include "test.h"
#include "../../arch/arm64/uart.h"

#include "../../arch/arm64/asid.h"
#include "../../arch/arm64/mmu.h"

#include "../../mm/phys.h"

#include <thylacine/extinction.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

void test_proc_pgtable_alloc_smoke(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc returned NULL");

    TEST_ASSERT(p->as && p->as->pgtable_root != 0,
        "proc_alloc did not install a pgtable_root");
    TEST_ASSERT((p->as->pgtable_root & (PAGE_SIZE - 1)) == 0,
        "pgtable_root is not page-aligned");

    // RW-1 B-F1: no ASID at proc_alloc -- context_id stays 0 ("never assigned")
    // until the rolling allocator stamps it at the first context switch.
    TEST_EXPECT_EQ(p->as->context_id, 0ull,
        "proc_alloc should leave context_id 0 (rolling ASID assigned at switch)");

    // Drive Proc to ZOMBIE so proc_free's lifecycle gate passes.
    p->state = 2;     // PROC_STATE_ZOMBIE
    proc_free(p);
}

void test_proc_pgtable_lifecycle_stress(void) {
    enum { ITERS = 64 };

    u64 created_before   = proc_total_created();
    u64 destroyed_before = proc_total_destroyed();

    for (int i = 0; i < ITERS; i++) {
        struct Proc *p = proc_alloc();
        TEST_ASSERT(p != NULL, "proc_alloc failed mid-stress");
        TEST_ASSERT(p->as && p->as->pgtable_root != 0,
            "proc_alloc didn't install pgtable_root mid-stress");

        p->state = 2;     // PROC_STATE_ZOMBIE
        proc_free(p);
    }

    TEST_ASSERT(proc_total_created()   - created_before   == ITERS,
        "proc_total_created didn't advance by ITERS");
    TEST_ASSERT(proc_total_destroyed() - destroyed_before == ITERS,
        "proc_total_destroyed didn't advance by ITERS (leak?)");
}

// =============================================================================
// P3-Bdb: TTBR0 swap on context switch.
// =============================================================================

// Cross-thread observation slots. Two children each record their live
// TTBR0_EL1 and their Proc's pgtable_root. The parent verifies post-reap that
// the context-switch ASID pre-hook (RW-1 B-F1) installed a valid rolling
// (asid << 48) | pgtable_root.
static volatile u64 g_ttbr0_test_ttbr0[2];
static volatile u64 g_ttbr0_test_pgtable[2];

// Each stays until the other has recorded, so that both spaces are there at once. A Proc gives its
// tables back as it ends (ARCH 7.9), and the next one may get the very page.
static volatile u32 g_ttbr0_test_there;
static bool ttbr0_test_both(void) { return __atomic_load_n(&g_ttbr0_test_there, __ATOMIC_ACQUIRE) == 2u; }

static void ttbr0_swap_child(void *arg) {
    int idx = (int)(uintptr_t)arg;

    // Read TTBR0_EL1 — the value cpu_switch_context loaded when switching into
    // us, composed by the ASID pre-hook = (rolling asid << 48) | pgtable_root.
    u64 ttbr0;
    __asm__ __volatile__("mrs %0, ttbr0_el1" : "=r"(ttbr0));

    struct Thread *t = current_thread();
    g_ttbr0_test_ttbr0[idx]   = ttbr0;
    g_ttbr0_test_pgtable[idx] = t->proc->as->pgtable_root;

    __atomic_fetch_add(&g_ttbr0_test_there, 1u, __ATOMIC_ACQ_REL);
    struct test_limit until = test_limit(TEST_YIELD_BUDGET_NS);
    while (!ttbr0_test_both() && test_limit_left(&until)) sched();
    exits(ttbr0_test_both() ? "ok" : "alone");
}

void test_proc_ttbr0_swap_smoke(void) {
    for (int i = 0; i < 2; i++) {
        g_ttbr0_test_ttbr0[i]   = 0;
        g_ttbr0_test_pgtable[i] = 0;
    }
    g_ttbr0_test_there = 0;

    int pid0 = rfork(RFPROC, ttbr0_swap_child, (void *)(uintptr_t)0);
    TEST_ASSERT(pid0 > 0, "rfork pid0 failed");
    int pid1 = rfork(RFPROC, ttbr0_swap_child, (void *)(uintptr_t)1);
    TEST_ASSERT(pid1 > 0, "rfork pid1 failed");

    int status0 = -1, status1 = -1;
    int reaped0 = wait_pid(&status0);
    int reaped1 = wait_pid(&status1);
    TEST_ASSERT(reaped0 > 0 && reaped1 > 0, "wait_pid failed");
    TEST_ASSERT(status0 == 0 && status1 == 0, "fixture: both children are there at once");

    u64 asid_max = (1ull << asid_bits()) - 1u;   // 255 (8-bit) or 65535 (16-bit)
    u64 child_asid[2];

    for (int i = 0; i < 2; i++) {
        TEST_ASSERT(g_ttbr0_test_pgtable[i] != 0,
            "child pgtable_root is 0 (rfork didn't allocate?)");

        // Low 48 bits of the live TTBR0 are the page-table base = pgtable_root.
        u64 base = g_ttbr0_test_ttbr0[i] & ((1ull << 48) - 1u);
        TEST_EXPECT_EQ(base, g_ttbr0_test_pgtable[i],
            "live TTBR0_EL1 base doesn't match pgtable_root");

        // High bits are the rolling ASID; it must be a valid user ASID.
        child_asid[i] = g_ttbr0_test_ttbr0[i] >> 48;
        TEST_ASSERT(child_asid[i] >= ASID_USER_FIRST && child_asid[i] <= asid_max,
            "child rolling ASID out of valid range");
    }

    // Two children that both ran before any rollover (true at v1.0 test scales:
    // an ASID is reserved, not reused, until a rollover) hold distinct ASIDs --
    // else the rolling allocator handed one ASID to two address spaces or the
    // switch loaded the wrong TTBR0.
    TEST_ASSERT(child_asid[0] != child_asid[1],
        "two live children share the same rolling ASID");

    // And distinct pgtable roots.
    TEST_ASSERT(g_ttbr0_test_pgtable[0] != g_ttbr0_test_pgtable[1],
        "two rfork'd children share the same pgtable_root "
        "(proc_pgtable_create bug?)");
}

// =============================================================================
// P3-Db: proc_pgtable_destroy walks the L0 → L1 → L2 → L3 tree.
// =============================================================================

// Local PTE-bit duplicates for table-descriptor construction. The
// production constants live in arch/arm64/mmu.h; we duplicate just the
// two bits we need so the test stays a self-contained unit and isn't
// fragile to PTE-bit-layout refactors elsewhere.
#define PTE_BIT_VALID       (1ull << 0)
#define PTE_BIT_TYPE_TABLE  (1ull << 1)

static inline u64 mk_table_pte(paddr_t next_table_pa) {
    return next_table_pa | PTE_BIT_VALID | PTE_BIT_TYPE_TABLE;
}

void test_proc_pgtable_destroy_walk_releases_subtables(void) {
    // Snapshot free-page count BEFORE we allocate anything. proc_alloc
    // may consume non-pgtable buddy pages too (struct Proc via SLUB
    // cache, handle table fill, etc.) — but proc_free releases them
    // symmetrically, so the round-trip check `free_after == free_before`
    // is the meaningful invariant.
    u64 free_before = test_free_pages_settled();

    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    TEST_ASSERT(p->as && p->as->pgtable_root != 0, "pgtable_root is 0");

    // Allocate three sub-tables (L1, L2, L3). Each is one 4 KiB page.
    struct page *l1_pg = alloc_pages(0, KP_ZERO);
    struct page *l2_pg = alloc_pages(0, KP_ZERO);
    struct page *l3_pg = alloc_pages(0, KP_ZERO);
    TEST_ASSERT(l1_pg && l2_pg && l3_pg, "alloc_pages for sub-tables failed");

    paddr_t l1_pa = page_to_pa(l1_pg);
    paddr_t l2_pa = page_to_pa(l2_pg);
    paddr_t l3_pa = page_to_pa(l3_pg);

    // Install the chain. L0[0] → L1; L1[0] → L2; L2[0] → L3; L3[0]
    // unset (we don't install a leaf — leaf pages are owned by the VMA
    // layer; the destroy walker correctly DOES NOT free them).
    u64 *l0 = (u64 *)pa_to_kva(p->as->pgtable_root);
    u64 *l1 = (u64 *)pa_to_kva(l1_pa);
    u64 *l2 = (u64 *)pa_to_kva(l2_pa);
    l0[0] = mk_table_pte(l1_pa);
    l1[0] = mk_table_pte(l2_pa);
    l2[0] = mk_table_pte(l3_pa);

    // Drop the Proc. proc_free → proc_pgtable_destroy walks the tree,
    // freeing L1, L2, L3 sub-tables AND the L0 root. (RW-1 B-F1: there is no
    // per-Proc asid_free; the Proc's context_id is just dropped.)
    p->state = 2;     // PROC_STATE_ZOMBIE
    proc_free(p);

    // Round-trip: free count returns to baseline IFF the walker freed
    // every sub-table. Pre-P3-Db implementation freed only the L0 →
    // free_after = free_before - 3 (L1+L2+L3 leaked).
    u64 free_after = test_free_pages_settled();
    if (free_after != free_before) {
        uart_puts("  free_before="); uart_putdec(free_before);
        uart_puts(" free_after=");   uart_putdec(free_after);
        uart_puts("\n");
    }
    TEST_EXPECT_EQ(free_after, free_before,
        "proc_pgtable_destroy must walk + free ALL sub-tables; "
        "if 3 pages are missing, only L0 got freed (the bug this test pins)");
}

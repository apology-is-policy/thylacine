// P3-Da: VMA tree tests -- the per-Proc VMA list. What each test pins is listed
// in the sub-kernel-vma dossier's Tests section.

#include "test.h"

#include <thylacine/errno.h>
#include <thylacine/extinction.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/retain.h>
#include <thylacine/spinlock.h>
#include <thylacine/thread.h>     // the step counter keys on this thread
#include <thylacine/vma.h>
#include <thylacine/burrow.h>

#include "../../mm/slub.h"

// User-VA test ranges. We use bits 47:0 directly (TTBR0 user-half).
// 0x10000000 = 256 MiB; well within any reasonable user-VA bound.
#define VA_BASE       0x10000000ull
#define VA_PAGE       4096ull
#define VA_2MIB       (2ull * 1024 * 1024)

void test_vma_alloc_free_smoke(void) {
    u64 alloc_before = vma_total_allocated();
    u64 free_before  = vma_total_freed();

    struct Burrow *burrow = burrow_create_anon(VA_PAGE, false);
    TEST_ASSERT(burrow != NULL, "burrow_create_anon failed");

    struct Vma *v = vma_alloc(VA_BASE, VA_BASE + VA_PAGE,
                              VMA_PROT_RW, burrow, 0);
    TEST_ASSERT(v != NULL, "vma_alloc failed");
    TEST_EXPECT_EQ(v->vaddr_start, VA_BASE,           "vaddr_start");
    TEST_EXPECT_EQ(v->vaddr_end,   VA_BASE + VA_PAGE, "vaddr_end");
    TEST_EXPECT_EQ(v->prot,        VMA_PROT_RW,       "prot");
    TEST_EXPECT_EQ(v->burrow,         burrow,               "burrow");
    TEST_EXPECT_EQ(v->burrow_offset,  0u,                "burrow_offset");

    TEST_EXPECT_EQ(vma_total_allocated() - alloc_before, 1ull, "allocated counter");

    vma_free(v);
    TEST_EXPECT_EQ(vma_total_freed() - free_before, 1ull, "freed counter");

    burrow_unref(burrow);
}

void test_vma_alloc_constraints(void) {
    struct Burrow *burrow = burrow_create_anon(VA_PAGE, false);
    TEST_ASSERT(burrow != NULL, "burrow_create_anon failed");

    // Zero-length range.
    TEST_ASSERT(vma_alloc(VA_BASE, VA_BASE, VMA_PROT_RW, burrow, 0) == NULL,
        "zero-length range should be rejected");

    // Reversed range.
    TEST_ASSERT(vma_alloc(VA_BASE + VA_PAGE, VA_BASE, VMA_PROT_RW, burrow, 0) == NULL,
        "reversed range should be rejected");

    // Unaligned start.
    TEST_ASSERT(vma_alloc(VA_BASE + 1, VA_BASE + VA_PAGE, VMA_PROT_RW, burrow, 0) == NULL,
        "unaligned start should be rejected");

    // Unaligned end.
    TEST_ASSERT(vma_alloc(VA_BASE, VA_BASE + VA_PAGE + 1, VMA_PROT_RW, burrow, 0) == NULL,
        "unaligned end should be rejected");

    // W+X reject.
    TEST_ASSERT(vma_alloc(VA_BASE, VA_BASE + VA_PAGE,
                          VMA_PROT_READ | VMA_PROT_WRITE | VMA_PROT_EXEC,
                          burrow, 0) == NULL,
        "W+X should be rejected");

    // NULL BURROW.
    TEST_ASSERT(vma_alloc(VA_BASE, VA_BASE + VA_PAGE, VMA_PROT_RW, NULL, 0) == NULL,
        "NULL BURROW should be rejected");

    burrow_unref(burrow);
}

void test_vma_insert_lookup_smoke(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    struct Burrow *burrow = burrow_create_anon(VA_2MIB, false);
    TEST_ASSERT(burrow != NULL, "burrow_create_anon failed");

    // Three non-overlapping VMAs at distinct VA offsets.
    struct Vma *v1 = vma_alloc(VA_BASE,                VA_BASE +     VA_PAGE,
                               VMA_PROT_RX, burrow, 0);
    struct Vma *v2 = vma_alloc(VA_BASE + 2 * VA_PAGE,  VA_BASE + 3 * VA_PAGE,
                               VMA_PROT_RW, burrow, VA_PAGE);
    struct Vma *v3 = vma_alloc(VA_BASE + 5 * VA_PAGE,  VA_BASE + 6 * VA_PAGE,
                               VMA_PROT_READ, burrow, 2 * VA_PAGE);
    TEST_ASSERT(v1 && v2 && v3, "vma_alloc failed");

    TEST_EXPECT_EQ(vma_insert(p, v1), 0, "insert v1");
    TEST_EXPECT_EQ(vma_insert(p, v2), 0, "insert v2");
    TEST_EXPECT_EQ(vma_insert(p, v3), 0, "insert v3");

    // Lookup at covered addresses.
    TEST_EXPECT_EQ(vma_lookup(p, VA_BASE),                 v1, "lookup v1 start");
    TEST_EXPECT_EQ(vma_lookup(p, VA_BASE + VA_PAGE - 1),   v1, "lookup v1 end-1");
    TEST_EXPECT_EQ(vma_lookup(p, VA_BASE + 2 * VA_PAGE),   v2, "lookup v2 start");
    TEST_EXPECT_EQ(vma_lookup(p, VA_BASE + 5 * VA_PAGE),   v3, "lookup v3 start");

    // Lookup at uncovered addresses → NULL.
    TEST_ASSERT(vma_lookup(p, VA_BASE + VA_PAGE)     == NULL, "gap after v1");
    TEST_ASSERT(vma_lookup(p, VA_BASE + 4 * VA_PAGE) == NULL, "gap between v2 and v3");
    TEST_ASSERT(vma_lookup(p, 0)                     == NULL, "lookup before any VMA");

    // Drain + free Proc (lifecycle gate).
    vma_drain(p);
    p->state = 2;     // PROC_STATE_ZOMBIE
    proc_free(p);
    burrow_unref(burrow);
}

void test_vma_insert_overlap_rejected(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    struct Burrow *burrow = burrow_create_anon(VA_2MIB, false);
    TEST_ASSERT(burrow != NULL, "burrow_create_anon failed");

    struct Vma *v1 = vma_alloc(VA_BASE, VA_BASE + 2 * VA_PAGE,
                               VMA_PROT_RW, burrow, 0);
    TEST_ASSERT(v1 && vma_insert(p, v1) == 0, "insert v1");

    // Exact-overlap.
    struct Vma *v2 = vma_alloc(VA_BASE, VA_BASE + 2 * VA_PAGE,
                               VMA_PROT_RW, burrow, 0);
    TEST_ASSERT(v2 != NULL, "vma_alloc v2");
    TEST_EXPECT_EQ(vma_insert(p, v2), -1, "exact overlap rejected");
    vma_free(v2);

    // Partial overlap (left).
    struct Vma *v3 = vma_alloc(VA_BASE - VA_PAGE, VA_BASE + VA_PAGE,
                               VMA_PROT_RW, burrow, 0);
    TEST_ASSERT(v3 != NULL, "vma_alloc v3");
    TEST_EXPECT_EQ(vma_insert(p, v3), -1, "partial overlap (left) rejected");
    vma_free(v3);

    // Partial overlap (right).
    struct Vma *v4 = vma_alloc(VA_BASE + VA_PAGE, VA_BASE + 3 * VA_PAGE,
                               VMA_PROT_RW, burrow, 0);
    TEST_ASSERT(v4 != NULL, "vma_alloc v4");
    TEST_EXPECT_EQ(vma_insert(p, v4), -1, "partial overlap (right) rejected");
    vma_free(v4);

    // Adjacent (touching at boundary) should NOT overlap — half-open ranges.
    struct Vma *v5 = vma_alloc(VA_BASE + 2 * VA_PAGE, VA_BASE + 3 * VA_PAGE,
                               VMA_PROT_RW, burrow, 0);
    TEST_ASSERT(v5 != NULL, "vma_alloc v5 (adjacent)");
    TEST_EXPECT_EQ(vma_insert(p, v5), 0, "adjacent (no overlap) accepted");

    vma_drain(p);
    p->state = 2;
    proc_free(p);
    burrow_unref(burrow);
}

void test_vma_insert_sorted_invariant(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    struct Burrow *burrow = burrow_create_anon(VA_2MIB, false);
    TEST_ASSERT(burrow != NULL, "burrow_create_anon failed");

    // Insert in mixed order: 4, 2, 6, 1, 3.
    u64 starts[] = { 4, 2, 6, 1, 3 };
    for (unsigned i = 0; i < sizeof(starts) / sizeof(starts[0]); i++) {
        u64 s = VA_BASE + starts[i] * VA_PAGE;
        struct Vma *v = vma_alloc(s, s + VA_PAGE, VMA_PROT_RW, burrow, 0);
        TEST_ASSERT(v != NULL, "vma_alloc");
        TEST_EXPECT_EQ(vma_insert(p, v), 0, "insert");
    }

    // Walk the list; verify ascending order.
    u64 prev_start = 0;
    unsigned count = 0;
    for (struct Vma *cur = p->as->vmas; cur; cur = cur->next) {
        TEST_ASSERT(cur->vaddr_start > prev_start, "list not sorted ascending");
        prev_start = cur->vaddr_start;
        count++;
    }
    TEST_EXPECT_EQ(count, 5u, "5 VMAs in list");

    vma_drain(p);
    p->state = 2;
    proc_free(p);
    burrow_unref(burrow);
}

void test_vma_drain_releases_all(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    struct Burrow *burrow = burrow_create_anon(VA_2MIB, false);
    TEST_ASSERT(burrow != NULL, "burrow_create_anon failed");

    u64 alloc_before = vma_total_allocated();
    u64 free_before  = vma_total_freed();
    int mapping_before = burrow_mapping_count(burrow);

    enum { N = 4 };
    for (int i = 0; i < N; i++) {
        u64 s = VA_BASE + (u64)i * 2 * VA_PAGE;
        struct Vma *v = vma_alloc(s, s + VA_PAGE, VMA_PROT_RW, burrow, 0);
        TEST_ASSERT(v != NULL, "vma_alloc");
        TEST_EXPECT_EQ(vma_insert(p, v), 0, "insert");
    }

    TEST_EXPECT_EQ(burrow_mapping_count(burrow), mapping_before + N,
        "burrow mapping_count advanced by N");

    vma_drain(p);

    TEST_ASSERT(p->as->vmas == NULL, "vmas list emptied");
    TEST_EXPECT_EQ(vma_total_allocated() - alloc_before, (u64)N, "alloc counter");
    TEST_EXPECT_EQ(vma_total_freed()     - free_before,  (u64)N, "free counter");
    TEST_EXPECT_EQ(burrow_mapping_count(burrow), mapping_before,
        "burrow mapping_count returned to baseline");

    p->state = 2;
    proc_free(p);
    burrow_unref(burrow);
}

// vma_remove_in extincts on a Vma its list does not hold, so the predicate it
// asks must tell every linked shape from the same Vma once removed. The sole
// mapping and a removed head look alike by their links (both NULL); only the
// head tells them apart.
void test_vma_linked_in_tracks_the_list(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    struct Burrow *burrow = burrow_create_anon(VA_2MIB, false);
    TEST_ASSERT(burrow != NULL, "burrow_create_anon failed");
    struct AddrSpace *as = p->as;

    struct Vma *v1 = vma_alloc(VA_BASE,               VA_BASE +     VA_PAGE,
                               VMA_PROT_RW, burrow, 0);
    struct Vma *v2 = vma_alloc(VA_BASE + 2 * VA_PAGE, VA_BASE + 3 * VA_PAGE,
                               VMA_PROT_RW, burrow, 0);
    struct Vma *v3 = vma_alloc(VA_BASE + 4 * VA_PAGE, VA_BASE + 5 * VA_PAGE,
                               VMA_PROT_RW, burrow, 0);
    TEST_ASSERT(v1 && v2 && v3, "vma_alloc failed");

    TEST_ASSERT(!vma_linked_in(as, v1), "a Vma never inserted is not linked");
    TEST_EXPECT_EQ(vma_insert(p, v1), 0, "insert v1");
    TEST_ASSERT(vma_linked_in(as, v1), "the sole mapping, both links NULL, is linked");
    TEST_EXPECT_EQ(vma_insert(p, v2), 0, "insert v2");
    TEST_EXPECT_EQ(vma_insert(p, v3), 0, "insert v3");
    TEST_ASSERT(vma_linked_in(as, v1), "the head is linked");
    TEST_ASSERT(vma_linked_in(as, v2), "an interior mapping is linked");
    TEST_ASSERT(vma_linked_in(as, v3), "the tail is linked");

    u32 before = __atomic_load_n(&as->vma_count, __ATOMIC_RELAXED);
    vma_remove_in(as, v2);
    TEST_ASSERT(!vma_linked_in(as, v2), "a removed interior mapping is not linked");
    TEST_ASSERT(as->vmas == v1 && v1->next == v3 && v3->prev == v1,
                "its neighbours closed over it");
    vma_remove_in(as, v1);
    TEST_ASSERT(!vma_linked_in(as, v1),
                "a removed head is not linked, though its links are NULL like a sole mapping's");
    TEST_ASSERT(as->vmas == v3 && v3->prev == NULL, "the next mapping became the head");
    TEST_ASSERT(vma_linked_in(as, v3), "the survivor, now sole, is linked");
    TEST_EXPECT_EQ(__atomic_load_n(&as->vma_count, __ATOMIC_RELAXED), before - 2u,
                   "each remove uncharged once");

    // Links the list does not return: a predecessor that does not point back,
    // and a successor that does not.
    v2->prev = v3;
    TEST_ASSERT(!vma_linked_in(as, v2), "a predecessor that does not point at it");
    v2->prev = NULL;
    v3->next = v2;
    TEST_ASSERT(!vma_linked_in(as, v3), "a successor that does not point back");
    v3->next = NULL;
    TEST_ASSERT(vma_linked_in(as, v3), "(control) the restored sole mapping is linked again");

    vma_free(v1);
    vma_free(v2);
    vma_drain(p);
    TEST_ASSERT(as->vmas == NULL, "the drain removed the survivor");
    p->state = 2;     // PROC_STATE_ZOMBIE
    proc_free(p);
    burrow_unref(burrow);
}

static struct Vma *ia_vma(struct Burrow *b, u64 lo, u64 hi) {
    return vma_alloc(VA_BASE + lo * VA_PAGE, VA_BASE + hi * VA_PAGE, VMA_PROT_RW, b, 0);
}

// The cursor insert compares only the cursor and its successor, which is exact
// on a sorted, disjoint list. The cursor check refuses an overlap and a span
// that belongs before the cursor; the successor check refuses an overlap and a
// span that belongs past the successor (not merely one that overlaps it). A
// refused span then fits at its own cursor, and a span touching its neighbour's
// end fits (half-open). No insert walks.
void test_vma_insert_after_checks_neighbours(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    struct Burrow *b = burrow_create_anon(VA_2MIB, false);
    if (!b) { p->state = 2; proc_free(p); TEST_ASSERT(false, "burrow_create_anon failed"); }
    struct AddrSpace *as = p->as;
    const u64 steps0 = g_vma_insert_steps_for_test;

    struct Vma *a = ia_vma(b, 2, 3), *c = ia_vma(b, 8, 9), *m = ia_vma(b, 5, 6);
    struct Vma *x = ia_vma(b, 2, 4);      // overlaps the cursor a
    struct Vma *z = ia_vma(b, 0, 1);      // belongs before the cursor a
    struct Vma *y = ia_vma(b, 4, 6);      // overlaps a's successor m
    struct Vma *h = ia_vma(b, 1, 3);      // at the head, overlapping it
    struct Vma *w = ia_vma(b, 9, 10);     // touches c's end
    struct Vma *k = ia_vma(b, 10, 11);    // belongs past the cursor a's successor m
    if (!a || !c || !m || !x || !z || !y || !h || !w || !k) {
        struct Vma *all[] = { a, c, m, x, z, y, h, w, k };
        for (u32 i = 0; i < 9; i++) if (all[i]) vma_free(all[i]);
        p->state = 2; proc_free(p); burrow_unref(b);
        TEST_ASSERT(false, "vma_alloc failed");
    }
    g_vma_insert_steps_owner_for_test = current_thread();   // set past every early return
    const int ra = vma_insert_after_in(as, false, a, NULL);   // the first mapping
    const int rc = vma_insert_after_in(as, false, c, a);
    const int rm = vma_insert_after_in(as, false, m, a);      // between a and c
    const int rx = vma_insert_after_in(as, false, x, a);
    const int rz = vma_insert_after_in(as, false, z, a);
    const int ry = vma_insert_after_in(as, false, y, a);
    const int rh = vma_insert_after_in(as, false, h, NULL);
    // z goes in again only if it was refused: a linked mapping inserted twice is
    // an extinction, and a broken check must read as a failure here, not a crash.
    const int rz2 = rz != 0 ? vma_insert_after_in(as, false, z, NULL) : -2;
    const int rw  = vma_insert_after_in(as, false, w, c);
    const int rk  = vma_insert_after_in(as, false, k, a);
    const u64 steps = g_vma_insert_steps_for_test - steps0;
    g_vma_insert_steps_owner_for_test = NULL;

    const struct Vma *want[] = { z, a, m, c, w };
    bool order = true;
    const struct Vma *prev = NULL, *v = as->vmas;
    for (u32 i = 0; i < 5; i++, prev = v, v = v ? v->next : NULL)
        if (v != want[i] || (v && v->prev != prev)) order = false;
    if (v) order = false;

    if (rx != 0) vma_free(x);                 // refused: never linked (else the drain frees it)
    if (ry != 0) vma_free(y);
    if (rh != 0) vma_free(h);
    if (rz != 0 && rz2 != 0) vma_free(z);
    if (rk != 0) vma_free(k);
    vma_drain(p);
    p->state = 2;                             // PROC_STATE_ZOMBIE
    proc_free(p);
    burrow_unref(b);

    TEST_EXPECT_EQ(ra, 0, "the first mapping, at the head");
    TEST_EXPECT_EQ(rc, 0, "a mapping after it");
    TEST_EXPECT_EQ(rm, 0, "a mapping between the cursor and its successor");
    TEST_EXPECT_EQ(rx, -1, "refused: overlaps the cursor");
    TEST_EXPECT_EQ(rz, -1, "refused: belongs before the cursor");
    TEST_EXPECT_EQ(ry, -1, "refused: overlaps the cursor's successor");
    TEST_EXPECT_EQ(rh, -1, "refused: at the head, overlapping it");
    TEST_EXPECT_EQ(rz2, 0, "control: the span refused after a fits at the head");
    TEST_EXPECT_EQ(rw, 0, "control: a span touching its neighbour's end fits");
    TEST_EXPECT_EQ(rk, -1, "refused: belongs past the cursor's successor, overlapping nothing");
    TEST_ASSERT(order, "the list: z a m c w, each back link its predecessor");
    TEST_EXPECT_EQ(steps, 0ull, "no insert walked the list");
}

// =============================================================================
// P6-pouch-mem: vma_find_gap — first-fit free-range finder.
// =============================================================================

// A test window well above the VA_BASE test VMAs (256 MiB) — distinct, so a
// VMA outside the window provably does not perturb the scan.
#define GAP_WIN_BASE   0x40000000ull                  // 1 GiB
#define GAP_WIN_END    (GAP_WIN_BASE + 0x100000ull)   // + 1 MiB

void test_vma_find_gap_smoke(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    struct Burrow *burrow = burrow_create_anon(VA_2MIB, false);
    TEST_ASSERT(burrow != NULL, "burrow_create_anon failed");

    u64 out = 0;

    // Empty list: the gap is the window base.
    TEST_EXPECT_EQ(vma_find_gap(p, VA_PAGE, GAP_WIN_BASE, GAP_WIN_END, &out),
                   0, "find_gap on an empty list");
    TEST_EXPECT_EQ(out, GAP_WIN_BASE, "empty-list gap == window base");

    // A VMA far below the window must not perturb the scan.
    struct Vma *below = vma_alloc(VA_BASE, VA_BASE + VA_PAGE,
                                  VMA_PROT_RW, burrow, 0);
    TEST_ASSERT(below && vma_insert(p, below) == 0, "insert sub-window VMA");
    TEST_EXPECT_EQ(vma_find_gap(p, VA_PAGE, GAP_WIN_BASE, GAP_WIN_END, &out),
                   0, "find_gap ignores a sub-window VMA");
    TEST_EXPECT_EQ(out, GAP_WIN_BASE, "gap still at window base");

    // A VMA at the window base: the gap moves past it.
    struct Vma *v1 = vma_alloc(GAP_WIN_BASE, GAP_WIN_BASE + VA_PAGE,
                               VMA_PROT_RW, burrow, 0);
    TEST_ASSERT(v1 && vma_insert(p, v1) == 0, "insert v1 at window base");
    TEST_EXPECT_EQ(vma_find_gap(p, VA_PAGE, GAP_WIN_BASE, GAP_WIN_END, &out),
                   0, "find_gap past a base VMA");
    TEST_EXPECT_EQ(out, GAP_WIN_BASE + VA_PAGE, "gap placed after v1");

    // A second VMA leaving a 2-page hole between v1 and v2.
    struct Vma *v2 = vma_alloc(GAP_WIN_BASE + 3 * VA_PAGE,
                               GAP_WIN_BASE + 4 * VA_PAGE,
                               VMA_PROT_RW, burrow, 0);
    TEST_ASSERT(v2 && vma_insert(p, v2) == 0, "insert v2");
    TEST_EXPECT_EQ(vma_find_gap(p, 2 * VA_PAGE, GAP_WIN_BASE, GAP_WIN_END, &out),
                   0, "find_gap fits the 2-page hole");
    TEST_EXPECT_EQ(out, GAP_WIN_BASE + VA_PAGE, "2-page gap == the hole base");
    // First-fit: a 1-page request also takes the lowest gap.
    TEST_EXPECT_EQ(vma_find_gap(p, VA_PAGE, GAP_WIN_BASE, GAP_WIN_END, &out),
                   0, "find_gap 1-page first-fit");
    TEST_EXPECT_EQ(out, GAP_WIN_BASE + VA_PAGE, "1-page gap == lowest hole");

    vma_drain(p);
    p->state = 2;
    proc_free(p);
    burrow_unref(burrow);
}

void test_vma_find_gap_no_fit(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    struct Burrow *burrow = burrow_create_anon(VA_2MIB, false);
    TEST_ASSERT(burrow != NULL, "burrow_create_anon failed");

    u64 out = 0;

    // A window too small for the request is rejected up front.
    TEST_EXPECT_EQ(vma_find_gap(p, 2 * VA_PAGE, GAP_WIN_BASE,
                                GAP_WIN_BASE + VA_PAGE, &out),
                   -1, "window smaller than length rejected");

    // A VMA spanning the entire window leaves no gap.
    struct Vma *full = vma_alloc(GAP_WIN_BASE, GAP_WIN_END,
                                 VMA_PROT_RW, burrow, 0);
    TEST_ASSERT(full && vma_insert(p, full) == 0, "insert window-spanning VMA");
    TEST_EXPECT_EQ(vma_find_gap(p, VA_PAGE, GAP_WIN_BASE, GAP_WIN_END, &out),
                   -1, "no gap in a fully-occupied window");
    vma_drain(p);

    // A VMA covering all but the final page: a 2-page request cannot fit,
    // but a 1-page request takes the tail.
    struct Vma *most = vma_alloc(GAP_WIN_BASE, GAP_WIN_END - VA_PAGE,
                                 VMA_PROT_RW, burrow, 0);
    TEST_ASSERT(most && vma_insert(p, most) == 0, "insert all-but-last-page VMA");
    TEST_EXPECT_EQ(vma_find_gap(p, 2 * VA_PAGE, GAP_WIN_BASE, GAP_WIN_END, &out),
                   -1, "2-page request cannot fit a 1-page tail");
    TEST_EXPECT_EQ(vma_find_gap(p, VA_PAGE, GAP_WIN_BASE, GAP_WIN_END, &out),
                   0, "1-page request fits the tail");
    TEST_EXPECT_EQ(out, GAP_WIN_END - VA_PAGE, "tail gap base");

    vma_drain(p);
    p->state = 2;
    proc_free(p);
    burrow_unref(burrow);
}

void test_vma_find_gap_constraints(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    u64 out = 0;

    TEST_EXPECT_EQ(vma_find_gap(NULL, VA_PAGE, GAP_WIN_BASE, GAP_WIN_END, &out),
                   -1, "NULL Proc rejected");
    TEST_EXPECT_EQ(vma_find_gap(p, VA_PAGE, GAP_WIN_BASE, GAP_WIN_END, NULL),
                   -1, "NULL out_vaddr rejected");
    TEST_EXPECT_EQ(vma_find_gap(p, 0, GAP_WIN_BASE, GAP_WIN_END, &out),
                   -1, "zero length rejected");
    TEST_EXPECT_EQ(vma_find_gap(p, VA_PAGE + 1, GAP_WIN_BASE, GAP_WIN_END, &out),
                   -1, "unaligned length rejected");
    TEST_EXPECT_EQ(vma_find_gap(p, VA_PAGE, GAP_WIN_BASE + 1, GAP_WIN_END, &out),
                   -1, "unaligned window_start rejected");
    TEST_EXPECT_EQ(vma_find_gap(p, VA_PAGE, GAP_WIN_BASE, GAP_WIN_END + 1, &out),
                   -1, "unaligned window_end rejected");
    TEST_EXPECT_EQ(vma_find_gap(p, VA_PAGE, GAP_WIN_END, GAP_WIN_BASE, &out),
                   -1, "inverted window rejected");

    p->state = 2;
    proc_free(p);
}

void test_vma_find_gap_straddle(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    struct Burrow *burrow = burrow_create_anon(VA_2MIB, false);
    TEST_ASSERT(burrow != NULL, "burrow_create_anon failed");

    u64 out = 0;

    // A VMA straddling the window's lower edge (starts below window_start,
    // ends inside): the candidate must advance to the VMA's end, not the
    // window base.
    struct Vma *lo = vma_alloc(GAP_WIN_BASE - VA_PAGE, GAP_WIN_BASE + VA_PAGE,
                               VMA_PROT_RW, burrow, 0);
    TEST_ASSERT(lo && vma_insert(p, lo) == 0, "insert window-start straddler");
    TEST_EXPECT_EQ(vma_find_gap(p, VA_PAGE, GAP_WIN_BASE, GAP_WIN_END, &out),
                   0, "find_gap past a window-start straddler");
    TEST_EXPECT_EQ(out, GAP_WIN_BASE + VA_PAGE,
                   "gap starts at the straddler's end, not the window base");

    // A VMA straddling the window's upper edge (starts inside, ends past
    // window_end). The free span is now exactly [base+1p, end-1p); the
    // scan must jump the candidate across `lo` to find it, accept an
    // exact-fit request, and reject one a page larger.
    struct Vma *hi = vma_alloc(GAP_WIN_END - VA_PAGE, GAP_WIN_END + VA_PAGE,
                               VMA_PROT_RW, burrow, 0);
    TEST_ASSERT(hi && vma_insert(p, hi) == 0, "insert window-end straddler");
    u64 free_span = (GAP_WIN_END - VA_PAGE) - (GAP_WIN_BASE + VA_PAGE);
    TEST_EXPECT_EQ(vma_find_gap(p, free_span, GAP_WIN_BASE, GAP_WIN_END, &out),
                   0, "exact-fit request between the two straddlers");
    TEST_EXPECT_EQ(out, GAP_WIN_BASE + VA_PAGE, "exact-fit gap base");
    TEST_EXPECT_EQ(vma_find_gap(p, free_span + VA_PAGE, GAP_WIN_BASE,
                                GAP_WIN_END, &out),
                   -1, "a request one page too large is rejected");

    vma_drain(p);
    p->state = 2;
    proc_free(p);
    burrow_unref(burrow);
}

// The pieces of one mapping share its claim, and the last to go gives it back. A mapping with
// a claim of its own is no piece of its neighbour, though the two show one window of one
// object at one prot. An eager block's mappings differ by their stakes besides; a lazy
// region that nobody pays for has none, so there the claim is all that tells them apart.
static int claimed_protect(struct Proc *p, u64 at, u64 len, u32 prot) {
    spin_lock(&p->as->lock);
    int rc = vma_reprotect_range_in(p->as, false, at, len, prot, false);
    spin_unlock(&p->as->lock);
    return rc;
}
static int claimed_detach(struct Proc *p, u64 at, u64 len) {
    struct vma_dead gone = { 0 };
    spin_lock(&p->as->lock);
    int rc = vma_detach_range_in(p->as, false, p, at, len, 0, &gone);
    spin_unlock(&p->as->lock);
    vma_dead_finish(&gone);
    return rc;
}
static const char *claim_pieces(struct Proc *p, struct Burrow *b, bool claimed, u64 pages) {
    const char *error = NULL;
    const u64 each = 3u * VA_PAGE, at[2] = { VA_BASE, VA_BASE + each };
    struct retain_hold *hold[2] = { NULL, NULL };
#define CP(c, msg) do { if (!(c)) { error = msg; goto done; } } while (0)
    for (u32 i = 0; i < 2; i++) {
        CP(!claimed || (retain_hold_new(burrow_retainee(b), p->account, &hold[i]) && hold[i]),
           "a claim for each mapping");
        struct Vma *v = vma_alloc(at[i], at[i] + each, VMA_PROT_RW, b, i * each);
        CP(v, "a mapping of three pages");
        spin_lock(&p->as->lock);
        int rc = vma_insert_in(p->as, false, v);
        if (rc == 0 && claimed) {
            vma_retain_in(p->as, at[i], b, hold[i]);
            hold[i] = NULL;
        }
        spin_unlock(&p->as->lock);
        if (rc != 0) vma_free(v);
        CP(rc == 0, "in its place");
    }
    CP(p->as->vma_count == 2u && test_proc_retains(p) == pages, "one object, whole, paid for once");

    CP(!claimed_protect(p, at[0] + VA_PAGE, VA_PAGE, VMA_PROT_READ) && p->as->vma_count == 4u,
       "a protect in the middle cuts one in three");
    CP(!claimed_protect(p, at[0] + VA_PAGE, VA_PAGE, VMA_PROT_RW) && p->as->vma_count == 2u,
       "which join again, and not with the neighbour");
    CP(!claimed_protect(p, at[0], 2u * each, VMA_PROT_READ) && p->as->vma_count == 2u,
       "a protect of both leaves two");

    kmem_cache_test_refuse("vma-stake", 1);     // the mappings that can have a claim (struct StakeVma)
    int no = claimed_protect(p, at[0] + VA_PAGE, VA_PAGE, VMA_PROT_RW);
    CP(kmem_cache_test_refused() && no == -T_E_NOMEM && p->as->vma_count == 2u,
       "a cut whose second piece is refused is not made");
    CP(!claimed_detach(p, at[1], each) && test_proc_retains(p) == pages, "one mapping goes, the other pays");
    CP(!claimed_detach(p, at[0], each) && test_proc_retains(p) == 0u,
       "and then nothing, whatever a refused cut had begun");
done:
    for (u32 i = 0; i < 2; i++) retain_hold_put(hold[i]);
#undef CP
    return error;
}
void test_vma_pieces_share_a_claim(void) {
    struct test_retained was = test_retained_now();
    // Neighbours that differ in stake and claim, in the claim alone, and in the stake alone.
    static const struct { bool lazy, claimed; u64 pages; } turn[3] = {
        { false, true, 8u }, { true, true, 6u }, { false, false, 0u },
    };
    for (u32 i = 0; i < 3; i++) {
        struct Proc *p = proc_alloc();
        struct Burrow *b = turn[i].lazy ? burrow_create_anon_lazy(6u * VA_PAGE) : burrow_create_anon(6u * VA_PAGE, false);
        const char *error = p && b && test_proc_own_account(p)
                          ? claim_pieces(p, b, turn[i].claimed, turn[i].pages) : "a Proc, its account and memory";
        if (p) test_proc_free_drained(p);
        if (b) burrow_unref(b);
        TEST_ASSERT(error == NULL, error);
        TEST_ASSERT(test_retained_same(&was), "no claim, record or account is left");
    }
}

// A removal adds to the list it is given, whichever way the mapping goes: with several in
// one hold, as the orphan sweep has them, one finish ends the memory and the claim of each.
enum { GOES_DETACHED, GOES_REPLACED, GOES_UNMAPPED, GOES_WAYS };
static int removal(struct Proc *p, u32 way, u64 at, struct Burrow *over, struct vma_dead *gone) {
    switch (way) {
    case GOES_DETACHED: return vma_detach_range_in(p->as, false, NULL, at, VA_PAGE, 0, gone);
    case GOES_REPLACED: return vma_replace_range_in(p->as, false, NULL, at, VA_PAGE, over, VMA_PROT_RW, 0, gone);
    default:            return burrow_unmap_dead_in(p->as, at, VA_PAGE, gone);
    }
}
static const char *removals_add(struct Proc *p, u32 way, struct Burrow *over) {
    for (u32 i = 0; i < 2; i++) {
        const u64 at = VA_BASE + i * VA_PAGE;
        struct Burrow *b = burrow_create_anon(VA_PAGE, false);
        struct retain_hold *hold = NULL;
        struct Vma *v = b && retain_hold_new(burrow_retainee(b), p->account, &hold) && hold
                      ? vma_alloc(at, at + VA_PAGE, VMA_PROT_RW, b, 0) : NULL;
        if (b) burrow_unref(b);                 // the mapping alone keeps it
        if (!v) { retain_hold_put(hold); return "a page, a claim and a mapping"; }
        spin_lock(&p->as->lock);
        const int rc = vma_insert_in(p->as, false, v);
        if (rc == 0) vma_retain_in(p->as, at, b, hold);
        spin_unlock(&p->as->lock);
        if (rc != 0) { vma_free(v); retain_hold_put(hold); return "in its place"; }
    }
    if (test_proc_retains(p) == 0u) return "both are paid for";

    const u64 ended = burrow_total_destroyed();
    struct vma_dead gone = { 0 };
    spin_lock(&p->as->lock);
    const int one = removal(p, way, VA_BASE, over, &gone), two = removal(p, way, VA_BASE + VA_PAGE, over, &gone);
    spin_unlock(&p->as->lock);
    const u64 in_hold = burrow_total_destroyed() - ended;
    vma_dead_finish(&gone);
    if (one != 0 || two != 0) return "two removals in one hold";
    if (in_hold != 0)         return "nothing is freed in it";
    if (burrow_total_destroyed() - ended != 2u) return "the finish frees what both left";
    return test_proc_retains(p) == 0u ? NULL : "and ends both claims";
}
void test_vma_removals_share_a_list(void) {
    struct test_retained was = test_retained_now();
    for (u32 way = 0; way < GOES_WAYS; way++) {
        struct Proc *p = proc_alloc();
        struct Burrow *over = burrow_create_anon(VA_PAGE, false);
        const char *error = p && over && test_proc_own_account(p) ? removals_add(p, way, over)
                                                                  : "a Proc, its account and memory";
        if (p) test_proc_free_drained(p);
        if (over) burrow_unref(over);
        TEST_ASSERT(error == NULL, error);
        TEST_ASSERT(test_retained_same(&was), "no claim, record or account is left");
    }
}

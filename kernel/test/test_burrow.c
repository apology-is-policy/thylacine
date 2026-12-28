// BURROW refcount + mapping lifecycle tests (P2-Fd / P3-Db).
//
// Six original tests cover the dual-refcount lifecycle. Two more added at
// P3-Db cover the new burrow_map(Proc, ...) / burrow_unmap(Proc, ...) entry
// points; see test_vmo_map_proc.c.
//
//   burrow.create_close_round_trip
//     burrow_create_anon → burrow_unref. Verify cumulative counters increment.
//
//   burrow.refcount_lifecycle
//     create + ref + unref + unref → freed at last unref. Verifies that
//     handle_count tracking is accurate; pages stay alive through the
//     intermediate count of 1.
//
//   burrow.map_unmap_lifecycle
//     create + map + unref + unmap → freed only on unmap. Verifies that
//     handle_count alone reaching 0 does NOT free if mapping_count > 0.
//     Uses the bare refcount ops (burrow_acquire_mapping /
//     burrow_release_mapping) directly so the lifecycle is exercised in
//     isolation without going through the VMA layer.
//
//   burrow.handles_x_mappings_matrix
//     Cross-product: close-handle-then-unmap, unmap-then-close, multiple
//     handles + multiple mappings. Each combination should free exactly
//     once at the right boundary.
//
//   burrow.via_handle_table
//     End-to-end through the handle table: burrow_create_anon + handle_alloc
//     (KOBJ_BURROW) + handle_dup + handle_close (both) → unrefs propagate;
//     BURROW freed on the last close.
//
//   burrow.handle_table_orphan_cleanup
//     handle_table_free with an open KOBJ_BURROW handle releases the BURROW
//     reference (the orphan-cleanup path used by proc_free).
//
// Maps to specs/burrow.tla:
//   - create_close_round_trip + refcount_lifecycle: HandleOpen +
//     HandleClose action sequences; NoUseAfterFree invariant.
//   - map_unmap_lifecycle: MapVmo + UnmapVmo; NoUseAfterFree.
//   - handles_x_mappings_matrix: cross-product of all spec actions
//     verifying the iff-form NoUseAfterFree invariant.
//   - via_handle_table: integration with handles.tla's HandleAlloc /
//     HandleClose / HandleDup actions for KOBJ_BURROW.

#include "test.h"

#include <thylacine/dev.h>          // REVENANT R-1: devnone as the backing Dev for a test Spoor
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/proc.h>
#include <thylacine/spoor.h>        // REVENANT R-1: spoor_alloc/clunk + spoor_total_freed
#include <thylacine/types.h>
#include <thylacine/burrow.h>
#include <thylacine/vma.h>         // AS-R9: VMA_PROT_RW for the unmap-refusal witness
#include "../../mm/phys.h"

// Convenience: test "did we free a BURROW this turn" by snapshot diff.
static u64 created_diff_snap;
static u64 destroyed_diff_snap;

static void snap_counters(void) {
    created_diff_snap   = burrow_total_created();
    destroyed_diff_snap = burrow_total_destroyed();
}

static u64 created_since_snap(void) {
    return burrow_total_created() - created_diff_snap;
}

static u64 destroyed_since_snap(void) {
    return burrow_total_destroyed() - destroyed_diff_snap;
}

void test_vmo_create_close_round_trip(void) {
    snap_counters();

    struct Burrow *v = burrow_create_anon(4096, false);
    TEST_ASSERT(v != NULL, "burrow_create_anon(4096) returned NULL");
    TEST_EXPECT_EQ(burrow_get_size(v), (size_t)4096, "size mismatch");
    TEST_EXPECT_EQ(burrow_handle_count(v), 1,
        "fresh BURROW must have handle_count=1");
    TEST_EXPECT_EQ(burrow_mapping_count(v), 0,
        "fresh BURROW must have mapping_count=0");
    TEST_EXPECT_EQ(created_since_snap(), (u64)1, "1 create");
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)0, "0 destroyed");

    // unref → both counts 0 → freed.
    burrow_unref(v);
    // v is now an invalid pointer — must NOT dereference.
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)1,
        "BURROW must be destroyed by the unref that brings handle_count to 0 "
        "(when mapping_count was already 0)");
}

void test_vmo_refcount_lifecycle(void) {
    snap_counters();

    struct Burrow *v = burrow_create_anon(8192, false);   // 2 pages
    TEST_ASSERT(v != NULL, "burrow_create_anon(8192) NULL");
    TEST_EXPECT_EQ(burrow_get_size(v), (size_t)8192, "size 8192");

    // Acquire a second handle. handle_count = 2.
    burrow_ref(v);
    TEST_EXPECT_EQ(burrow_handle_count(v), 2, "ref → handle_count=2");

    // Release one. handle_count = 1; not yet freed.
    burrow_unref(v);
    TEST_EXPECT_EQ(burrow_handle_count(v), 1, "unref → handle_count=1");
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)0,
        "must not be freed while handle_count > 0");

    // Release the last. handle_count = 0; mapping_count = 0; freed.
    burrow_unref(v);
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)1,
        "freed at last unref");
}

void test_vmo_map_unmap_lifecycle(void) {
    snap_counters();

    struct Burrow *v = burrow_create_anon(4096, false);
    TEST_ASSERT(v != NULL, "burrow_create_anon NULL");

    // Open a mapping. mapping_count = 1, handle_count = 1.
    burrow_acquire_mapping(v);
    TEST_EXPECT_EQ(burrow_mapping_count(v), 1, "map → mapping_count=1");
    TEST_EXPECT_EQ(burrow_handle_count(v), 1, "handle_count unchanged by map");

    // Release the handle. handle_count = 0; mapping_count = 1; pages
    // STILL alive (mapping holds them). Spec's NoUseAfterFree:
    // mapping_count > 0 ⇒ pages alive.
    burrow_unref(v);
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)0,
        "must not be freed while mapping_count > 0 even with handle_count=0");
    TEST_EXPECT_EQ(burrow_handle_count(v), 0, "handle_count = 0");
    TEST_EXPECT_EQ(burrow_mapping_count(v), 1, "mapping_count = 1");

    // Release the last mapping. Now both counts = 0; freed.
    burrow_release_mapping(v);
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)1,
        "freed at last unmap when handle_count was already 0");
}

void test_vmo_handles_x_mappings_matrix(void) {
    // Six combinations to exhaust the dual-refcount free boundary.
    // Each subtest asserts the BURROW is freed at exactly the right moment
    // (no premature, no delayed).
    snap_counters();

    // 1. close-handle-then-unmap (asymmetric: handle 1 + map 1)
    {
        struct Burrow *v = burrow_create_anon(4096, false);
        TEST_ASSERT(v, "create_1 NULL");
        burrow_acquire_mapping(v);
        u64 before_destroys = destroyed_since_snap();
        burrow_unref(v);
        TEST_EXPECT_EQ(destroyed_since_snap(), before_destroys,
            "case 1: handle close while mapped — must NOT free");
        burrow_release_mapping(v);
        TEST_EXPECT_EQ(destroyed_since_snap(), before_destroys + 1,
            "case 1: unmap brings both to 0 — MUST free");
    }

    // 2. unmap-then-close-handle (mirror of 1)
    {
        struct Burrow *v = burrow_create_anon(4096, false);
        TEST_ASSERT(v, "create_2 NULL");
        burrow_acquire_mapping(v);
        u64 before_destroys = destroyed_since_snap();
        burrow_release_mapping(v);
        TEST_EXPECT_EQ(destroyed_since_snap(), before_destroys,
            "case 2: unmap while handle held — must NOT free");
        burrow_unref(v);
        TEST_EXPECT_EQ(destroyed_since_snap(), before_destroys + 1,
            "case 2: handle close brings both to 0 — MUST free");
    }

    // 3. multiple handles + one mapping; close handles first
    {
        struct Burrow *v = burrow_create_anon(4096, false);
        TEST_ASSERT(v, "create_3 NULL");
        burrow_ref(v);                  // handle_count = 2
        burrow_acquire_mapping(v);                  // mapping_count = 1
        u64 before_destroys = destroyed_since_snap();
        burrow_unref(v);                // handle_count = 1
        TEST_EXPECT_EQ(destroyed_since_snap(), before_destroys,
            "case 3a: handle 1→0 with handle_count still > 0 — no free");
        burrow_unref(v);                // handle_count = 0
        TEST_EXPECT_EQ(destroyed_since_snap(), before_destroys,
            "case 3b: last handle close while mapping_count > 0 — no free");
        burrow_release_mapping(v);                // mapping_count = 0
        TEST_EXPECT_EQ(destroyed_since_snap(), before_destroys + 1,
            "case 3c: last unmap — free");
    }

    // 4. multiple mappings + one handle; unmap first
    {
        struct Burrow *v = burrow_create_anon(4096, false);
        TEST_ASSERT(v, "create_4 NULL");
        burrow_acquire_mapping(v); burrow_acquire_mapping(v);      // mapping_count = 2
        u64 before_destroys = destroyed_since_snap();
        burrow_release_mapping(v);                // mapping_count = 1
        TEST_EXPECT_EQ(destroyed_since_snap(), before_destroys,
            "case 4a: unmap with mapping_count still > 0 — no free");
        burrow_release_mapping(v);                // mapping_count = 0
        TEST_EXPECT_EQ(destroyed_since_snap(), before_destroys,
            "case 4b: last unmap with handle_count > 0 — no free");
        burrow_unref(v);                // handle_count = 0
        TEST_EXPECT_EQ(destroyed_since_snap(), before_destroys + 1,
            "case 4c: last handle close — free");
    }

    // 5. interleaved: ref, map, unref, ref, unmap, unref, unref
    {
        struct Burrow *v = burrow_create_anon(4096, false);
        TEST_ASSERT(v, "create_5 NULL");
        burrow_ref(v);                  // h=2
        burrow_acquire_mapping(v);                  // m=1
        burrow_unref(v);                // h=1
        burrow_ref(v);                  // h=2
        burrow_release_mapping(v);                // m=0
        u64 before_destroys = destroyed_since_snap();
        burrow_unref(v);                // h=1
        TEST_EXPECT_EQ(destroyed_since_snap(), before_destroys,
            "case 5: still has h=1 — no free");
        burrow_unref(v);                // h=0, m=0 — free
        TEST_EXPECT_EQ(destroyed_since_snap(), before_destroys + 1,
            "case 5: last unref — free");
    }

    // 6. only handles, no mappings (handle-only lifecycle)
    {
        struct Burrow *v = burrow_create_anon(4096, false);
        TEST_ASSERT(v, "create_6 NULL");
        burrow_ref(v); burrow_ref(v); burrow_ref(v);   // h=4
        u64 before_destroys = destroyed_since_snap();
        burrow_unref(v); burrow_unref(v); burrow_unref(v);
        TEST_EXPECT_EQ(destroyed_since_snap(), before_destroys,
            "case 6a: 3 of 4 handles closed — no free");
        burrow_unref(v);                // last handle
        TEST_EXPECT_EQ(destroyed_since_snap(), before_destroys + 1,
            "case 6b: last handle close — free");
    }
}

// Helper: allocate a fresh test Proc, run a body, drop. Mirrors the
// pattern in test_handle.c.
static struct Proc *test_proc_make_for_vmo(void) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    return p;
}

static void test_proc_drop_for_vmo(struct Proc *p) {
    if (!p) return;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

void test_vmo_via_handle_table(void) {
    snap_counters();
    u64 created_before = created_diff_snap;
    u64 destroyed_before = destroyed_diff_snap;

    struct Proc *p = test_proc_make_for_vmo();
    TEST_ASSERT(p, "test_proc_make NULL");

    struct Burrow *v = burrow_create_anon(4096, false);
    TEST_ASSERT(v, "burrow_create_anon NULL");

    // handle_alloc on a KOBJ_BURROW. The BURROW's handle_count was set to 1
    // by burrow_create_anon; handle_alloc does NOT increment (the count
    // already accounts for this initial handle).
    hidx_t h = handle_alloc(p, KOBJ_BURROW, RIGHT_READ | RIGHT_MAP, v);
    TEST_ASSERT(h >= 0, "handle_alloc(KOBJ_BURROW) failed");
    TEST_EXPECT_EQ(burrow_handle_count(v), 1,
        "BURROW handle_count remains 1 after handle_alloc (count was already 1 from create)");

    // handle_dup increments via burrow_ref. Now handle_count = 2.
    hidx_t hd = handle_dup(p, h, RIGHT_READ);
    TEST_ASSERT(hd >= 0, "handle_dup failed");
    TEST_EXPECT_EQ(burrow_handle_count(v), 2,
        "handle_dup must burrow_ref the underlying BURROW (handle_count = 2)");

    // Close the dup. handle_count = 1; not freed.
    TEST_EXPECT_EQ(handle_close(p, hd), 0, "close dup");
    TEST_EXPECT_EQ(burrow_handle_count(v), 1,
        "handle_close on dup must burrow_unref (handle_count = 1)");
    TEST_EXPECT_EQ(burrow_total_destroyed() - destroyed_before, (u64)0,
        "must not be freed while handle_count > 0");

    // Close the original. handle_count = 0; mapping_count = 0; FREE.
    TEST_EXPECT_EQ(handle_close(p, h), 0, "close original");
    TEST_EXPECT_EQ(burrow_total_destroyed() - destroyed_before, (u64)1,
        "BURROW must be freed on the last handle close");
    TEST_EXPECT_EQ(burrow_total_created() - created_before, (u64)1,
        "exactly 1 BURROW created");

    test_proc_drop_for_vmo(p);
}

void test_vmo_size_overflow_rejected(void) {
    // P2-Fd self-audit (pre-R5-F): burrow_create_anon's `(size + PAGE_SIZE
    // - 1) / PAGE_SIZE` arithmetic wraps when size is within
    // (PAGE_SIZE - 1) of SIZE_MAX, producing page_count = 0 and a
    // 1-page BURROW claiming size = 0. The fix in burrow_create_anon adds an
    // explicit overflow guard before the arithmetic; this test pins the
    // rejection.
    u64 destroyed_before = burrow_total_destroyed();

    // Just within the wrap boundary — must reject.
    struct Burrow *v1 = burrow_create_anon((size_t)-1, false);    // SIZE_MAX
    TEST_EXPECT_EQ(v1, NULL,
        "burrow_create_anon(SIZE_MAX) must return NULL (overflow guard)");

    struct Burrow *v2 = burrow_create_anon((size_t)-2, false);    // SIZE_MAX - 1
    TEST_EXPECT_EQ(v2, NULL,
        "burrow_create_anon(SIZE_MAX-1) must return NULL (overflow guard)");

    // No allocations performed; counter unchanged.
    TEST_EXPECT_EQ(burrow_total_destroyed() - destroyed_before, (u64)0,
        "rejected requests must not allocate or destroy any BURROW");

    // Sanity: a normal small size still works.
    struct Burrow *v3 = burrow_create_anon(4096, false);
    TEST_ASSERT(v3 != NULL,
        "burrow_create_anon(4096) must succeed (overflow guard not over-broad)");
    burrow_unref(v3);
}

void test_vmo_dup_oom_rollback(void) {
    // handle_dup takes the object's reference only once it has a number for
    // it, so a dup a full table refuses must leave the count as it was.
    //
    // Construction: fill the handle table with KOBJ_BURROW duplicates
    // of a single BURROW; verify handle_count tracks the slot count;
    // attempt one more dup (must fail); verify handle_count is
    // UNCHANGED; cleanup closes all handles and
    // verifies the BURROW is freed exactly once.
    u64 destroyed_before = burrow_total_destroyed();

    struct Proc *p = test_proc_make_for_vmo();
    TEST_ASSERT(p, "test_proc_make NULL");
    handle_table_limit_for_test(p, HANDLE_TEST_LIMIT);

    struct Burrow *v = burrow_create_anon(4096, false);
    TEST_ASSERT(v, "burrow_create_anon NULL");
    // After burrow_create_anon: handle_count = 1 (consumed reference).

    hidx_t parent = handle_alloc(p, KOBJ_BURROW, RIGHT_READ, v);
    TEST_ASSERT(parent >= 0, "parent alloc failed");
    TEST_EXPECT_EQ(burrow_handle_count(v), 1,
        "after handle_alloc(KOBJ_BURROW) — count remains 1 (consumed-ref convention)");

    // Dup until the table is full. The first dup goes into a fresh
    // slot; subsequent dups fill the remaining slots. Each successful
    // dup increments handle_count via burrow_ref.
    int successes = 0;
    for (int i = 0; i < HANDLE_TEST_LIMIT; i++) {
        hidx_t hd = handle_dup(p, parent, RIGHT_READ);
        if (hd < 0) break;
        successes++;
    }
    // HANDLE_TEST_LIMIT slots total; 1 used by parent; HANDLE_TEST_LIMIT-1
    // successful dups before the table is full.
    TEST_EXPECT_EQ(successes, HANDLE_TEST_LIMIT - 1,
        "should fit HANDLE_TEST_LIMIT-1 dups alongside the parent");
    TEST_EXPECT_EQ(handle_table_count(p->handles), HANDLE_TEST_LIMIT,
        "table should be full");
    TEST_EXPECT_EQ(burrow_handle_count(v), HANDLE_TEST_LIMIT,
        "handle_count should equal slot count (parent + dups)");

    // The next dup MUST fail (table full) and leave the count unchanged.
    hidx_t failed = handle_dup(p, parent, RIGHT_READ);
    TEST_EXPECT_EQ(failed, -T_E_MFILE,
        "dup past HANDLE_TEST_LIMIT must answer EMFILE");
    TEST_EXPECT_EQ(burrow_handle_count(v), HANDLE_TEST_LIMIT,
        "a refused dup leaves the count unchanged");
    TEST_EXPECT_EQ(burrow_total_destroyed() - destroyed_before, (u64)0,
        "rollback must NOT trigger a free");

    // Cleanup. test_proc_drop calls proc_free which calls
    // handle_table_free which closes every slot via handle_release_obj
    // → burrow_unref. After all 64 closes, count = 0 + mapping_count = 0
    // → BURROW freed exactly once.
    test_proc_drop_for_vmo(p);
    TEST_EXPECT_EQ(burrow_total_destroyed() - destroyed_before, (u64)1,
        "BURROW must be freed exactly once after proc_free closes all handles");
}

void test_vmo_handle_table_orphan_cleanup(void) {
    // Verifies the orphan-cleanup path in handle_table_free correctly
    // releases BURROW references — proc_free relies on this for cleanup
    // when a Proc dies with open handles (the normal lifecycle, since
    // userspace processes don't always close everything before exit).
    u64 destroyed_before = burrow_total_destroyed();

    struct Proc *p = test_proc_make_for_vmo();
    TEST_ASSERT(p, "test_proc_make NULL");

    struct Burrow *v = burrow_create_anon(4096, false);
    TEST_ASSERT(v, "burrow_create_anon NULL");

    hidx_t h = handle_alloc(p, KOBJ_BURROW, RIGHT_READ, v);
    TEST_ASSERT(h >= 0, "handle_alloc(KOBJ_BURROW) failed");
    TEST_EXPECT_EQ(burrow_handle_count(v), 1, "handle_count=1 via the table");

    // proc_free → handle_table_free → handle_release_obj → burrow_unref.
    // BURROW's handle_count drops to 0 (mapping_count is 0); freed.
    test_proc_drop_for_vmo(p);

    TEST_EXPECT_EQ(burrow_total_destroyed() - destroyed_before, (u64)1,
        "BURROW must be freed when proc_free orphan-cleans the handle table");
    // Note: cannot assert burrow_handle_count(v) — v is now invalid.
}

// =============================================================================
// REVENANT R-1: BURROW_TYPE_FILE lifecycle (file-backed demand-paged text).
// burrow_create_file ADOPTS one ref on the backing Spoor and spoor_clunks it at
// the last unref; the sparse filepages array + any resident pages are freed in
// the FILE arm of burrow_free_internal. These exercise the lifecycle in
// isolation — before R-2 wires the demand-page fault arm that fills slots.
// =============================================================================

void test_vmo_file_create_close_round_trip(void) {
    snap_counters();
    u64 spoor_freed_before = spoor_total_freed();

    // A backing Spoor (ref 1, the test's). burrow_create_file ADOPTS this ref,
    // so the test must NOT clunk it afterward — the Burrow owns it now.
    struct Spoor *s = spoor_alloc(&devnone);
    TEST_ASSERT(s != NULL, "spoor_alloc(&devnone) NULL");

    struct Burrow *v = burrow_create_file(s, /*file_offset=*/0, /*length=*/8192, false);
    TEST_ASSERT(v != NULL, "burrow_create_file(8192) returned NULL");
    TEST_EXPECT_EQ(burrow_get_size(v), (size_t)8192, "FILE size rounds to 2 pages");
    TEST_EXPECT_EQ(burrow_handle_count(v), 1, "fresh FILE Burrow handle_count=1");
    TEST_EXPECT_EQ(burrow_mapping_count(v), 0, "fresh FILE Burrow mapping_count=0");
    TEST_EXPECT_EQ(created_since_snap(), (u64)1, "1 create");

    // unref → both counts 0 → free → the FILE arm spoor_clunks the adopted ref
    // (ref 1→0 → Spoor freed). No resident pages; the sparse array is kfreed.
    burrow_unref(v);
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)1, "FILE Burrow freed at last unref");
    TEST_EXPECT_EQ(spoor_total_freed() - spoor_freed_before, (u64)1,
        "the adopted backing Spoor is clunked (freed) when the FILE Burrow frees");
}

void test_vmo_file_create_failure_retains_spoor(void) {
    // A failure path (length == 0) returns NULL having taken NO ref — the
    // caller still owns the Spoor and must clunk it. Pin that the failure path
    // does not consume/clunk the ref (else a double-free or a leak in exec).
    u64 spoor_freed_before = spoor_total_freed();

    struct Spoor *s = spoor_alloc(&devnone);
    TEST_ASSERT(s != NULL, "spoor_alloc NULL");

    struct Burrow *v = burrow_create_file(s, 0, 0, false);     // length 0 → reject
    TEST_EXPECT_EQ(v, NULL, "burrow_create_file(length=0) must return NULL");
    TEST_EXPECT_EQ(spoor_total_freed() - spoor_freed_before, (u64)0,
        "a rejected create must NOT clunk the caller's Spoor (no ref taken)");

    // The test still owns s; clunk it now — only NOW is it freed.
    spoor_clunk(s);
    TEST_EXPECT_EQ(spoor_total_freed() - spoor_freed_before, (u64)1,
        "the retained Spoor frees on the caller's own clunk");
}

void test_vmo_file_map_unmap_lifecycle(void) {
    // The dual-refcount (#847/I-7) holds for FILE exactly as for ANON, and the
    // burrow_acquire_mapping FILE liveness arm accepts a not-yet-faulted Burrow.
    snap_counters();
    u64 spoor_freed_before = spoor_total_freed();

    struct Spoor *s = spoor_alloc(&devnone);
    TEST_ASSERT(s != NULL, "spoor_alloc NULL");

    struct Burrow *v = burrow_create_file(s, 0, 4096, false);
    TEST_ASSERT(v != NULL, "burrow_create_file NULL");

    burrow_acquire_mapping(v);                  // mapping_count = 1 (FILE liveness arm)
    TEST_EXPECT_EQ(burrow_mapping_count(v), 1, "map → mapping_count=1");

    // Drop the handle. handle_count 0, mapping_count 1 → NOT freed (the mapping
    // holds it); the Spoor stays pinned.
    burrow_unref(v);
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)0,
        "FILE Burrow not freed while mapping_count > 0");
    TEST_EXPECT_EQ(burrow_handle_count(v), 0, "handle_count=0");
    TEST_EXPECT_EQ(burrow_mapping_count(v), 1, "mapping_count=1");
    TEST_EXPECT_EQ(spoor_total_freed() - spoor_freed_before, (u64)0,
        "Spoor stays pinned while the Burrow is mapped");

    // Drop the last mapping → both 0 → free → Spoor clunked.
    burrow_release_mapping(v);
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)1, "freed at last unmap");
    TEST_EXPECT_EQ(spoor_total_freed() - spoor_freed_before, (u64)1,
        "Spoor clunked when the FILE Burrow frees");
}

void test_vmo_file_resident_pages_freed(void) {
    // burrow_free_internal's FILE arm frees every resident demand-paged page
    // and skips the sparse NULL slots. Other CPUs take and give single pages
    // meanwhile, so one balanced cycle shows nothing: run MANY. A free-path leak
    // is PAGES_PER pages a cycle, far past what the peers' moves come to.
    snap_counters();
    u64 spoor_freed_before = spoor_total_freed();
    const int ITERS     = 256;     // 256 * 4 = 1024 page-frees — a leak signal far past the slop
    const int PAGES_PER = 4;       // install every slot each cycle (also covers sparse-skip = none NULL)
    const u64 SLOP      = 256;     // what the peers may hold meanwhile, << 1024

    u64 free_before = phys_free_pages();

    for (int it = 0; it < ITERS; it++) {
        struct Spoor *s = spoor_alloc(&devnone);
        TEST_ASSERT(s != NULL, "spoor_alloc NULL");
        struct Burrow *v = burrow_create_file(s, 0, PAGES_PER * 4096, false);
        TEST_ASSERT(v != NULL, "burrow_create_file NULL");
        for (int i = 0; i < PAGES_PER; i++)
            burrow_file_install_page_for_test(v, (size_t)i);
        // free → the FILE arm free_pages each resident slot + kfrees the array
        // + clunks the adopted Spoor.
        burrow_unref(v);
    }

    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)ITERS, "every FILE Burrow freed");
    TEST_EXPECT_EQ(spoor_total_freed() - spoor_freed_before, (u64)ITERS,
        "every adopted Spoor clunked across the cycles");

    // A leak of ITERS*PAGES_PER (1024) pages would crater phys_free_pages well
    // past the slop; a correct balanced free keeps it ~flat.
    u64 free_after = phys_free_pages();
    TEST_ASSERT(free_after + SLOP >= free_before,
        "resident pages must not leak across many create/install/free cycles");
}

// #106: burrow_backing_pages must equal what the allocator actually took.
//
// This is the ANTI-DRIFT test, and it deliberately does not hard-code any
// expected order table: it creates a REAL Burrow and compares the helper's
// answer against v->order, the value the Burrow itself hands to free_pages.
// So it fails if EITHER side changes without the other -- which is the only
// failure mode that silently re-opens the I-32 undercount, since a charge
// computed from a stale rounding rule looks perfectly reasonable at its call
// site. (The pre-#106 charge expression, size / PAGE_SIZE, is exactly what
// this comparison rejects for every non-power-of-two size below.)
void test_burrow_backing_pages_matches_alloc(void) {
    // Sizes chosen so the set contains both fixed points (a request that is
    // already a power-of-two page count, where the helper must NOT inflate)
    // and worst cases (2^k + 1 pages, where it must nearly double).
    static const size_t kSizes[] = {
        1,                      // sub-page -> 1 page
        4096,                   // exactly 1 page (fixed point)
        4097,                   // 2 pages
        3 * 4096,               // 3 -> 4 (the smallest real round-up)
        4 * 4096,               // fixed point
        5 * 4096,               // 5 -> 8
        (1u << 11) * 4096,      // 2048 pages, fixed point
        ((1u << 11) + 1) * 4096 // 2049 -> 4096: the ~2x worst case from #106
    };

    for (unsigned i = 0; i < sizeof(kSizes) / sizeof(kSizes[0]); i++) {
        size_t want = burrow_backing_pages(kSizes[i]);
        TEST_ASSERT(want != 0, "burrow_backing_pages returned 0 for a creatable size");

        struct Burrow *v = burrow_create_anon(kSizes[i], false);
        TEST_ASSERT(v != NULL, "burrow_create_anon failed");
        TEST_EXPECT_EQ(want, (size_t)1u << v->order,
            "burrow_backing_pages must equal the allocator's own 1 << order");
        // And it must never UNDER-state the request -- an occupancy below the
        // page-rounded page_count would be an over-refund, the other direction.
        TEST_ASSERT(want >= v->page_count,
            "backing pages must cover the whole requested page count");
        burrow_unref(v);
    }

    // The two inputs that produce no Burrow at all answer 0, so a charge-then-
    // create caller and a creator that then refuses agree on "no pages".
    TEST_EXPECT_EQ(burrow_backing_pages(0), (size_t)0, "size 0 -> 0 pages");
    TEST_EXPECT_EQ(burrow_backing_pages((size_t)-1), (size_t)0,
        "a size whose page round-up would wrap -> 0 pages (no silent truncation)");
    TEST_ASSERT(burrow_create_anon((size_t)-1, false) == NULL,
        "and the creator refuses the same size (the guards agree)");
}


// =============================================================================
// AS-R9: the settled drops. The pre-fix sequence was claim the charge record,
// drop a ref, and -- if the drop reported non-final -- restore the record. The
// Burrow's lock protected each of those three operations and none of the gaps
// between them, so another holder could make the FINAL drop inside the window:
// the restore then wrote through a pointer whose last reference was gone (a
// use-after-free write, which burrow_free_internal's magic clobber turns into
// an extinction when the slot is still free, and into a charge planted on an
// unrelated region when SLUB has already reissued it), and the holder that
// actually freed the region found an empty record and refunded nothing.
//
// The repair folds the charge decision into the SAME lock interval that decides
// finality. These tests pin both halves of that: a non-final drop must leave
// the record ALONE, and the drop that frees must take it exactly once.
// =============================================================================

// Read a payer's charge record WITHOUT settling it. The kernel has no
// stand-alone claim any more (AS-R9), so the tests peek under the record's own
// leaf lock instead of claiming and restoring.
static u32 charge_held(struct Burrow *v, const struct AddrSpace *as) {
    spin_lock(&v->lock);
    u32 held = (v->charge_pages != 0 && v->charge_as_id == as->id) ? v->charge_pages : 0;
    spin_unlock(&v->lock);
    return held;
}

void test_burrow_settled_drop_retains_nonfinal_charge(void) {
    snap_counters();
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    struct Burrow *v = burrow_create_anon(2 * PAGE_SIZE, false);
    TEST_ASSERT(v != NULL, "burrow_create_anon NULL");
    burrow_charge_record(v, p, 2);
    burrow_ref(v);                                  // handle_count = 2
    TEST_EXPECT_EQ(burrow_handle_count(v), 2, "ref -> handle_count=2");

    u32 r1 = 0;
    bool f1 = burrow_unref_settled(v, p, &r1);
    TEST_ASSERT(!f1, "a non-final settled drop must not free");
    TEST_EXPECT_EQ(r1, 0u, "a non-final settled drop must settle nothing");

    // The AS-R9 property. The old sequence cleared the record here and put it
    // back afterwards; a racing final holder in that window found it empty.
    TEST_EXPECT_EQ(charge_held(v, p->as), 2u, "a non-final drop must RETAIN the payer's record");

    u32 r2 = 0;
    bool f2 = burrow_unref_settled(v, p, &r2);
    TEST_ASSERT(f2, "the last settled drop frees the region");
    TEST_EXPECT_EQ(r2, 2u, "the freeing drop settles exactly the recorded pages");
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)1, "freed exactly once");

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// The payer unmaps a block that a call of its own holds and another space maps too, as a fork's child
// does. Its last handle settles then, unless the payer has mapped the block again.
static const char *settled_by_a_handle(struct Proc *payer, struct Proc *child, bool again) {
    const u64 va = 0x40000000ull, len = 2 * PAGE_SIZE;
    const u32 paid = payer->as->page_count;
    struct Burrow *v = burrow_create_anon(len, false);
    if (!v) return "burrow_create_anon";
    if (!addrspace_charge_pages(payer->as, 2, false)) return "fixture: room for two pages";
    burrow_charge_record(v, payer, 2);
    if (burrow_map(payer, v, va, len, VMA_PROT_RW) != 0 || burrow_map(child, v, va, len, VMA_PROT_RW) != 0) return "fixture: mapped twice";
    if (burrow_detach_range(payer, va, len) != 0) return "fixture: the payer unmaps it";
    if (payer->as->page_count != paid + 2 || charge_held(v, payer->as) != 2) return "a handle of the payer's keeps the charge";
    if (again && burrow_map(payer, v, va, len, VMA_PROT_RW) != 0) return "fixture: mapped again";
    u32 back = 0;
    if (burrow_unref_settled(v, payer, &back)) return "the child still maps it";
    if (back) addrspace_uncharge_pages(payer->as, back);
    if (back != (again ? 0u : 2u)) return again ? "the new mapping keeps the charge" : "the last handle settles what no mapping of the payer's can";
    if (again && burrow_detach_range(payer, va, len) != 0) return "fixture: unmapped again";
    if (payer->as->page_count != paid) return "the payer pays for nothing in the end";
    return burrow_detach_range(child, va, len) != 0 ? "fixture: the child unmaps it" : NULL;
}
void test_burrow_settled_by_the_last_handle(void) {
    snap_counters();
    struct Proc *payer = proc_alloc(), *child = proc_alloc();
    TEST_ASSERT(payer && child, "proc_alloc failed");
    const char *once = settled_by_a_handle(payer, child, false), *twice = once ? NULL : settled_by_a_handle(payer, child, true);
    payer->state = child->state = PROC_STATE_ZOMBIE;
    proc_free(payer);
    proc_free(child);
    TEST_ASSERT(!once, once);
    TEST_ASSERT(!twice, twice);
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)2, "both are freed");
}

void test_burrow_settled_drop_exact_payer(void) {
    snap_counters();
    struct Proc *payer = proc_alloc();
    struct Proc *other = proc_alloc();
    TEST_ASSERT(payer != NULL && other != NULL, "proc_alloc failed");

    // A NULL payer settles nothing -- how a caller whose policy predicate fails
    // opts out (vma.c passes NULL for a shared-in or non-eager-ANON mapping).
    struct Burrow *a = burrow_create_anon(PAGE_SIZE, false);
    TEST_ASSERT(a != NULL, "burrow_create_anon NULL");
    burrow_charge_record(a, payer, 1);
    u32 ra = 0;
    TEST_ASSERT(burrow_unref_settled_in(a, NULL, &ra), "final drop frees");
    TEST_EXPECT_EQ(ra, 0u, "a NULL payer must settle nothing");

    // A non-payer's FINAL drop frees the region but must refund nothing: the
    // exact-payer rule is what keeps a Weft ring shared in from being refunded
    // to its consumer, and the repair must not have widened it.
    struct Burrow *b = burrow_create_anon(PAGE_SIZE, false);
    TEST_ASSERT(b != NULL, "burrow_create_anon NULL");
    burrow_charge_record(b, payer, 1);
    u32 rb = 0;
    TEST_ASSERT(burrow_unref_settled(b, other, &rb),
        "the last drop frees regardless of who makes it");
    TEST_EXPECT_EQ(rb, 0u, "a non-payer's final drop must refund nothing");

    // The positive control one variable away: the SAME fixture, differing only
    // in WHO makes the final drop, must refund exactly the recorded pages.
    // Without it both refusals above are zero-assertions that a
    // burrow_charge_record which recorded nothing would also satisfy.
    struct Burrow *c = burrow_create_anon(PAGE_SIZE, false);
    TEST_ASSERT(c != NULL, "burrow_create_anon NULL");
    burrow_charge_record(c, payer, 1);
    u32 rc = 0;
    TEST_ASSERT(burrow_unref_settled(c, payer, &rc),
        "the payer's final drop frees");
    TEST_EXPECT_EQ(rc, 1u,
        "the PAYER's final drop must refund exactly the recorded pages -- the "
        "control that makes the two refusals above discriminating");

    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)3, "all three regions freed, once each");

    payer->state = PROC_STATE_ZOMBIE; proc_free(payer);
    other->state = PROC_STATE_ZOMBIE; proc_free(other);
}

void test_burrow_settled_mapping_drop_defers_free(void) {
    snap_counters();
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    struct Burrow *v = burrow_create_anon(PAGE_SIZE, false);
    TEST_ASSERT(v != NULL, "burrow_create_anon NULL");
    burrow_charge_record(v, p, 1);
    burrow_acquire_mapping(v);                      // handle=1, mapping=1

    // Drop the HANDLE first -- the mixed-holder order. Not final, so the record
    // must survive for the mapping drop that does end the occupancy.
    u32 r1 = 0;
    bool f1 = burrow_unref_settled(v, p, &r1);
    TEST_ASSERT(!f1, "a handle drop with a live mapping must not free");
    TEST_EXPECT_EQ(r1, 0u, "a non-final handle drop settles nothing");
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)0, "mapping still holds the pages");

    // Now the mapping drop is the last reference. Deferred contract: hand back
    // the dead Burrow rather than free it under the caller's as->lock, and
    // settle in the same interval that decided it.
    u32 r2 = 0;
    struct Burrow *dead = burrow_release_mapping_settled_deferred(v, p->as, false, false, &r2);
    TEST_ASSERT(dead == v, "the last mapping drop hands back the dead Burrow");
    TEST_EXPECT_EQ(r2, 1u, "the freeing mapping drop settles the record");
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)0,
        "deferred: the caller frees after its unlock, not inside the drop");

    burrow_free_deferred(dead);
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)1, "freed by burrow_free_deferred");

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// SYS_JIT_DESTROY refunds a code region's footprint only when both of its
// unmaps succeed, and otherwise leaves the charge with the alias that survives,
// for the retry or for exit to settle. That is sound only because every failure
// return in burrow_unmap_dead_in precedes that function's first mutation: a
// refused unmap is NO teardown, not a partial one, so the alias it names still
// holds its mapping ref and the region cannot have been freed. That premise is
// the fragile half -- a failure return added BELOW the mutation point would
// silently strand the charge of whatever it tore down -- so it is pinned here
// rather than left to a comment.
void test_burrow_unmap_failure_leaves_mapping_attached(void) {
    snap_counters();
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    struct Burrow *v = burrow_create_anon(PAGE_SIZE, false);
    TEST_ASSERT(v != NULL, "burrow_create_anon NULL");
    TEST_EXPECT_EQ(burrow_map(p, v, 0x10000000ull, PAGE_SIZE, VMA_PROT_RW), 0,
        "burrow_map should succeed on a clean Proc");
    int attached = burrow_mapping_count(v);
    TEST_ASSERT(attached >= 1, "the mapping must be attached before the refusals");
    burrow_charge_record(v, p, 1);

    // burrow_unmap and its _gone_in core refuse in nine places, all of
    // them above the first mutation (the vma_uninstall_range_in call), which is
    // what the proof above rests on. One, the core's NULL address space, cannot
    // be reached through burrow_unmap: a live Proc's `as` is never NULL. Seven
    // of the other eight are probed here, and each must leave the mapping
    // attached and the charge record intact: end mismatch, no VMA at the
    // address, zero length, misaligned vaddr, misaligned length, a null Proc,
    // and a range whose end wraps past 2^64. (Named by predicate, not by line:
    // a line number here would be re-pointed by hand on the next edit to
    // burrow.c, and silently wrong until someone noticed.)
    //
    // The wrap is a BEHAVIOUR pin, not a guard pin, and saying so is the
    // honest form: no VMA can be installed spanning a wrapped range, so
    // deleting its guard still refuses -- at the no-VMA miss, with an identical
    // observable. What that assertion buys is that the input is refused without
    // faulting and without mutating, NOT that the guard named beside it is the
    // one that fired. The null Proc IS a guard pin: the wrapper reads p->as
    // right after its guard, so deleting the guard faults instead of refusing.
    //
    // The eighth, vma->vaddr_start != vaddr, IS load-bearing, and the geometry
    // that makes it so needs its own fixture -- see
    // burrow.unmap_interior_start_refused below.
    TEST_ASSERT(burrow_unmap(p, 0x10000000ull, 2 * PAGE_SIZE) != 0,
        "a length that does not match the mapping exactly must be refused");
    TEST_ASSERT(burrow_unmap(p, 0x10000000ull + PAGE_SIZE, PAGE_SIZE) != 0,
        "a vaddr that is not the mapping's start must be refused");
    TEST_ASSERT(burrow_unmap(p, 0x10000000ull, 0) != 0,
        "a zero length must be refused");
    TEST_ASSERT(burrow_unmap(p, 0x10000000ull + 1, PAGE_SIZE) != 0,
        "a misaligned vaddr must be refused");
    TEST_ASSERT(burrow_unmap(p, 0x10000000ull, PAGE_SIZE + 1) != 0,
        "a misaligned length must be refused");
    TEST_ASSERT(burrow_unmap(NULL, 0x10000000ull, PAGE_SIZE) != 0,
        "a null Proc must be refused, never dereferenced");
    TEST_ASSERT(burrow_unmap(p, ~(u64)0 & ~(u64)(PAGE_SIZE - 1), 2 * PAGE_SIZE) != 0,
        "a range whose end wraps past 2^64 must be refused");

    TEST_EXPECT_EQ(burrow_mapping_count(v), attached,
        "a REFUSED burrow_unmap must leave its mapping attached -- this is the "
        "no-teardown premise SYS_JIT_DESTROY's keep-the-charge arm rests on");
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)0,
        "no refused unmap may free the region");
    TEST_EXPECT_EQ(charge_held(v, p->as), 1u,
        "a refused burrow_unmap must leave the charge record intact");

    // The positive control one variable away: the same call with the mapping's
    // exact geometry succeeds. Without it, every assertion above is satisfied by
    // a burrow_unmap that refuses unconditionally.
    TEST_EXPECT_EQ(burrow_unmap(p, 0x10000000ull, PAGE_SIZE), 0,
        "the correctly-shaped unmap must still succeed");
    TEST_EXPECT_EQ(burrow_mapping_count(v), attached - 1,
        "the accepted unmap detaches exactly one mapping");

    u32 settled = 0;
    TEST_ASSERT(burrow_unref_settled(v, p, &settled), "last handle drop frees");
    TEST_EXPECT_EQ(settled, 1u, "and settles the record it left intact");
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)1, "freed exactly once");

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// The one unmap refusal that is load-bearing rather than defence-in-depth:
// burrow_unmap_dead_in's vma->vaddr_start != vaddr check. The geometry below
// is the probe for which it is the ONLY guard left -- a tail-aligned interior
// page, whose want_end equals the VMA's own end, so the end-mismatch check
// passes too. Delete the start check and this call stops refusing: it
// uninstalls the tail page and then vma_remove_in()s the WHOLE two-page VMA, a
// partial unmap silently accepted as a full teardown, leaving the head page's
// PTEs installed over a Burrow whose mapping reference is gone. That is why it
// gets its own fixture: unlike the wrapped-end probe, which collapses onto the
// no-VMA miss, this refusal is observably the work of the guard it names.
void test_burrow_unmap_interior_start_refused(void) {
    snap_counters();
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    struct Burrow *v = burrow_create_anon(2 * PAGE_SIZE, false);
    TEST_ASSERT(v != NULL, "burrow_create_anon NULL");
    TEST_EXPECT_EQ(burrow_map(p, v, 0x20000000ull, 2 * PAGE_SIZE, VMA_PROT_RW), 0,
        "burrow_map should succeed on a clean Proc");
    int attached = burrow_mapping_count(v);
    TEST_ASSERT(attached >= 1, "the mapping must be attached before the refusal");

    TEST_ASSERT(burrow_unmap(p, 0x20000000ull + PAGE_SIZE, PAGE_SIZE) != 0,
        "an interior start must be refused -- v1.0 has no partial unmap");
    TEST_EXPECT_EQ(burrow_mapping_count(v), attached,
        "the refused interior unmap must leave the VMA attached");
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)0,
        "and must not free the region");

    // The control that proves the probe reached the start check and not the
    // no-VMA miss: the same VMA unmaps on its exact geometry, which is only
    // possible if it was installed spanning BOTH pages -- so the interior
    // address above was covered, and vma_lookup returned it rather than NULL.
    TEST_EXPECT_EQ(burrow_unmap(p, 0x20000000ull, 2 * PAGE_SIZE), 0,
        "the whole-VMA geometry must still succeed");
    TEST_EXPECT_EQ(burrow_mapping_count(v), attached - 1,
        "the accepted unmap detaches exactly one mapping");

    burrow_unref(v);
    TEST_EXPECT_EQ(destroyed_since_snap(), (u64)1,
        "the last handle drop frees it exactly once");

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

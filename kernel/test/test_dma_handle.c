// P4-Ic5b1b: KObj_DMA lifecycle + Burrow integration + syscall-path tests.
//
// Per <thylacine/dma_handle.h> + specs/handles.tla. The KObj_DMA's
// HwResourceExclusive enforcement comes "for free" from the buddy
// allocator (each alloc_pages call returns a fresh chunk), so the tests
// here focus on:
//
//   1. Basic lifecycle: create returns a valid struct with refcount=1,
//      contiguous PA, page-aligned size.
//   2. Argument validation: zero / overflow / oversize rejected.
//   3. Refcount discipline: ref/unref balanced; last unref frees pages.
//   4. Burrow integration: burrow_create_dma takes a kobj_dma ref;
//      burrow_unref drops it; proc_free tears down VMA → Burrow → KObj.
//   5. Page-content correctness: KP_ZERO at create ⇒ the buffer reads
//      as all-zero from the kernel direct-map alias.

#include "test.h"

#include <thylacine/addrspace.h>
#include <thylacine/allowance.h>   // a step of a create that fails
#include <thylacine/burrow.h>
#include <thylacine/caps.h>
#include <thylacine/dma_handle.h>
#include <thylacine/handle.h>   // handle_alloc/close for the SYS_DMA_SEGMENTS legs
#include <thylacine/errno.h>
#include <thylacine/exec.h>
#include <thylacine/extinction.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/retain.h>
#include <thylacine/spoor.h>
#include <thylacine/thread.h>
#include <thylacine/vivarium.h>
#include <thylacine/proc.h>
#include <thylacine/types.h>
#include <thylacine/vma.h>
#include <thylacine/voucher.h>

#include "../../arch/arm64/uart.h"
#include "../../mm/devmem.h"
#include "../../mm/slub.h"
#include "../../mm/phys.h"   // alloc_pages/free_pages for the hand-built skein
#include <thylacine/syscall.h>

// Test sizes — small (fits comfortably in any test universe).
#define TEST_DMA_SIZE_1PAGE  0x1000ull
#define TEST_DMA_SIZE_4PAGE  0x4000ull
#define USER_VA_DMA          0x50000000ull

// =============================================================================
// KObj_DMA layer.
// =============================================================================

void test_dma_handle_create_basic(void) {
    struct KObj_DMA *k = kobj_dma_create(TEST_DMA_SIZE_1PAGE, NULL);
    TEST_ASSERT(k != NULL, "kobj_dma_create returned NULL");
    TEST_EXPECT_EQ(k->size, (size_t)TEST_DMA_SIZE_1PAGE, "wrong size");
    TEST_EXPECT_EQ(k->ref, 1, "ref should start at 1");
    // WEAVE-SKEIN: plain DMA is single-block by construction (a virtqueue
    // descriptor table must be contiguous), so nblk == 1 is part of its
    // contract, not an accident of this size.
    TEST_EXPECT_EQ((int)k->nblk, 1, "plain DMA must be single-block");
    TEST_ASSERT(k->blk[0].pages != NULL, "pages should be allocated");
    TEST_ASSERT((k->blk[0].pa & (PAGE_SIZE - 1)) == 0, "pa should be page-aligned");
    TEST_EXPECT_EQ(k->blk[0].pa, page_to_pa(k->blk[0].pages),
                   "pa should match page_to_pa(pages)");
    TEST_EXPECT_EQ(kobj_dma_pa_at(k, 0), k->blk[0].pa,
                   "offset 0 must resolve to block 0's base");
    kobj_dma_unref(k);
}

void test_dma_handle_create_zero_size_rejected(void) {
    struct KObj_DMA *k = kobj_dma_create(0, NULL);
    TEST_ASSERT(k == NULL, "size=0 must reject");
}

void test_dma_handle_create_oversize_rejected(void) {
    // KOBJ_DMA_MAX_SIZE + 1 page must reject.
    struct KObj_DMA *k = kobj_dma_create(KOBJ_DMA_MAX_SIZE + PAGE_SIZE, NULL);
    TEST_ASSERT(k == NULL, "oversize must reject");
}

// Sub-page request gets rounded up to a full page.
void test_dma_handle_create_round_up_to_page(void) {
    struct KObj_DMA *k = kobj_dma_create(1, NULL);
    TEST_ASSERT(k != NULL, "kobj_dma_create(1) failed (page-up rounding)");
    TEST_EXPECT_EQ(k->size, (size_t)PAGE_SIZE, "size should round up to PAGE_SIZE");
    kobj_dma_unref(k);
}

// Two creates must yield distinct PAs (buddy allocator's per-alloc
// partitioning is the HwResourceExclusive enforcement for DMA).
void test_dma_handle_distinct_pa(void) {
    struct KObj_DMA *k1 = kobj_dma_create(TEST_DMA_SIZE_1PAGE, NULL);
    TEST_ASSERT(k1 != NULL, "k1 create failed");
    struct KObj_DMA *k2 = kobj_dma_create(TEST_DMA_SIZE_1PAGE, NULL);
    TEST_ASSERT(k2 != NULL, "k2 create failed");
    TEST_EXPECT_NE(k1->blk[0].pa, k2->blk[0].pa, "two creates must yield distinct PAs");
    kobj_dma_unref(k1);
    kobj_dma_unref(k2);
}

void test_dma_handle_unref_releases_chunk(void) {
    u64 live_before = kobj_dma_live_count();
    struct KObj_DMA *k = kobj_dma_create(TEST_DMA_SIZE_4PAGE, NULL);
    TEST_ASSERT(k != NULL, "create failed");
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before + 1, "live should bump");

    kobj_dma_unref(k);
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before, "live should drop on final unref");
}

// KP_ZERO at alloc means the buffer reads as all-zero immediately.
// Verify by reading through the kernel direct map (pa_to_kva).
void test_dma_handle_zero_init(void) {
    struct KObj_DMA *k = kobj_dma_create(TEST_DMA_SIZE_1PAGE, NULL);
    TEST_ASSERT(k != NULL, "create failed");

    volatile u8 *p = (volatile u8 *)pa_to_kva(kobj_dma_pa_at(k, 0));
    for (size_t i = 0; i < k->size; i++) {
        TEST_EXPECT_EQ(p[i], (u8)0, "DMA buffer not zero-initialized");
    }
    kobj_dma_unref(k);
}

// =============================================================================
// burrow_create_dma layer.
// =============================================================================

void test_burrow_dma_create_basic(void) {
    struct KObj_DMA *kd = kobj_dma_create(TEST_DMA_SIZE_1PAGE, NULL);
    TEST_ASSERT(kd != NULL, "kobj_dma_create failed");

    struct Burrow *b = burrow_create_dma(kd);
    TEST_ASSERT(b != NULL, "burrow_create_dma failed");
    TEST_EXPECT_EQ((int)b->type, (int)BURROW_TYPE_DMA, "wrong type");
    TEST_EXPECT_EQ(b->size, (size_t)TEST_DMA_SIZE_1PAGE, "wrong size");
    // WEAVE-SKEIN: a DMA Burrow carries NO base PA -- the backing is a skein
    // resolved per page through kobj_dma_pa_at. 0 here is the contract, not
    // an unset field: a plausible base is what a future reader would add an
    // offset to and address another object's pages once a weave scatters.
    TEST_EXPECT_EQ(b->pa, (u64)0, "DMA Burrow must carry no base pa");
    TEST_ASSERT(b->pages == NULL, "DMA Burrow should have pages=NULL (chunk on kobj)");
    TEST_EXPECT_EQ(b->handle_count, 1, "construction ref should be 1");
    TEST_EXPECT_EQ(b->mapping_count, 0, "mapping_count starts at 0");
    TEST_ASSERT(b->kobj_dma == kd, "kobj_dma field not set correctly");

    burrow_unref(b);    // frees b + drops Burrow's kobj_dma ref
    kobj_dma_unref(kd);  // drops caller's ref → KObj_DMA freed + pages released
}

void test_burrow_dma_create_null_rejected(void) {
    struct Burrow *b = burrow_create_dma(NULL);
    TEST_ASSERT(b == NULL, "burrow_create_dma(NULL) should return NULL");
}

// Burrow's ref keeps the underlying KObj_DMA alive past the caller's
// own unref. Verified via kobj_dma_live_count.
void test_burrow_dma_holds_kobj_ref(void) {
    u64 live_before = kobj_dma_live_count();

    struct KObj_DMA *kd = kobj_dma_create(TEST_DMA_SIZE_1PAGE, NULL);
    TEST_ASSERT(kd != NULL, "create failed");
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before + 1, "create should bump live");

    struct Burrow *b = burrow_create_dma(kd);
    TEST_ASSERT(b != NULL, "burrow_create_dma failed");
    // Burrow create doesn't make a new KObj_DMA.
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before + 1,
                   "burrow_create_dma should not bump live");

    // Drop caller's ref. Burrow's ref keeps it alive.
    kobj_dma_unref(kd);
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before + 1,
                   "kobj should stay alive (Burrow holds ref)");

    // Drop Burrow → last ref drops → kobj freed.
    burrow_unref(b);
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before,
                   "kobj should be freed after Burrow unref");
}

// Symmetric: Burrow first, kobj second.
void test_burrow_dma_lifecycle_round_trip(void) {
    u64 live_before = kobj_dma_live_count();

    struct KObj_DMA *kd = kobj_dma_create(TEST_DMA_SIZE_1PAGE, NULL);
    TEST_ASSERT(kd != NULL, "create failed");
    struct Burrow *b = burrow_create_dma(kd);
    TEST_ASSERT(b != NULL, "burrow create failed");

    burrow_unref(b);
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before + 1,
                   "kobj alive while caller holds ref");

    kobj_dma_unref(kd);
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before,
                   "kobj freed when both refs gone");
}

// =============================================================================
// burrow_map + VMA integration.
// =============================================================================

// burrow_create_dma + burrow_map installs a VMA reachable via vma_lookup.
// proc_free tears down: VMA → burrow_release_mapping → burrow_free_internal
// → kobj_dma_unref → free_pages.
void test_dma_map_install_vma(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    struct KObj_DMA *kd = kobj_dma_create(TEST_DMA_SIZE_4PAGE, NULL);
    TEST_ASSERT(kd != NULL, "kobj_dma_create failed");

    struct Burrow *b = burrow_create_dma(kd);
    TEST_ASSERT(b != NULL, "burrow_create_dma failed");

    int rc = burrow_map(p, b, USER_VA_DMA, TEST_DMA_SIZE_4PAGE, VMA_PROT_RW);
    TEST_EXPECT_EQ(rc, 0, "burrow_map failed");
    burrow_unref(b);    // transfer ref to VMA

    struct Vma *vma = vma_lookup(p, USER_VA_DMA);
    TEST_ASSERT(vma != NULL, "vma_lookup didn't find the new VMA");
    TEST_EXPECT_EQ(vma->vaddr_start, (u64)USER_VA_DMA, "wrong vaddr_start");
    TEST_EXPECT_EQ(vma->vaddr_end,   (u64)(USER_VA_DMA + TEST_DMA_SIZE_4PAGE),
                   "wrong vaddr_end");
    TEST_ASSERT(vma->burrow != NULL, "VMA's burrow is NULL");
    TEST_EXPECT_EQ((int)vma->burrow->type, (int)BURROW_TYPE_DMA,
                   "VMA's burrow has wrong type");
    TEST_EXPECT_EQ(vma->burrow->pa, (u64)0, "DMA Burrow must carry no base pa");
    TEST_EXPECT_EQ(kobj_dma_pa_at(vma->burrow->kobj_dma, 0), kd->blk[0].pa,
                   "the VMA's burrow must resolve to the same backing");

    // Clean up.
    p->state = 2;     // PROC_STATE_ZOMBIE
    proc_free(p);
    kobj_dma_unref(kd);
}

// proc_free path correctly tears down the entire chain even when only
// the VMA holds the Burrow ref (caller already dropped kd). Verifies
// the cross-subsystem refcount handoff matches the MMIO pattern.
void test_dma_map_proc_free_releases_kobj(void) {
    u64 live_before = kobj_dma_live_count();

    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    struct KObj_DMA *kd = kobj_dma_create(TEST_DMA_SIZE_1PAGE, NULL);
    TEST_ASSERT(kd != NULL, "create failed");
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before + 1, "live +1");

    struct Burrow *b = burrow_create_dma(kd);
    TEST_ASSERT(b != NULL, "burrow create failed");
    int rc = burrow_map(p, b, USER_VA_DMA, TEST_DMA_SIZE_1PAGE, VMA_PROT_RW);
    TEST_EXPECT_EQ(rc, 0, "burrow_map failed");
    burrow_unref(b);   // transfer to VMA

    // Drop caller's kd ref BEFORE proc_free. VMA's Burrow still holds.
    kobj_dma_unref(kd);
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before + 1,
                   "kobj stays alive while VMA's Burrow holds ref");

    p->state = 2;     // PROC_STATE_ZOMBIE
    proc_free(p);
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before,
                   "kobj freed after proc_free walks VMAs + Burrows");
}

// A buffer of four pages at `at` that nothing but its mapping keeps.
static bool dma_mapped_alone(struct Proc *p, u64 at) {
    struct KObj_DMA *kd = test_paid_buffer(TEST_DMA_SIZE_4PAGE);
    hidx_t h = kd ? handle_alloc(p, KOBJ_DMA, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP, kd) : -1;
    if (kd && h < 0) kobj_dma_unref(kd);
    return h >= 0 && test_paid_buffer_maps(p, h, at, VMA_PROT_RW) && handle_close(p, h) == 0;
}

// A driver's buffer costs its account once, whatever names it: a handle, a mapping, the
// pieces a mapping is cut into (SHARED-MEMORY-ACCOUNTING.md section 16).
static const char *dma_retention(struct Proc *p, const struct MemoryAccount *mine) {
    const char *error = NULL;
    const u64 at = 0x140000000ull, len = TEST_DMA_SIZE_4PAGE;
    struct KObj_DMA *kd = test_paid_buffer(len);
#define DR(c, msg) do { if (!(c)) { error = msg; goto done; } } while (0)
#define PAID account_used(mine, CLASS_RETAIN)
    DR(kd, "a buffer");
    static const char *const step[] = { "retain_unit", "retain_member", "retain_hold" };
    for (unsigned i = 0; i < 2; i++) {
        struct test_retained now = test_retained_now();
        kmem_cache_test_refuse(step[i], 0);
        hidx_t no = handle_alloc(p, KOBJ_DMA, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP, kd);
        DR(kmem_cache_test_refused() && no == -T_E_NOMEM, "a handle whose claim is refused is not made");
        DR(PAID == 0u && test_retained_same(&now), "and leaves nothing");
    }
    u32 slots = 0;
    handle_table_limit_for_test(p, HANDLE_TEST_LIMIT);
    for (hidx_t at_h = 0; at_h < HANDLE_TEST_LIMIT; at_h++) slots += handle_reserve(p, at_h) == at_h;
    struct test_retained full = test_retained_now();
    hidx_t h = handle_alloc(p, KOBJ_DMA, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP, kd);
    bool even = PAID == 0u;
    for (hidx_t at_h = 0; at_h < HANDLE_TEST_LIMIT; at_h++) handle_unreserve(p, at_h);
    handle_table_limit_for_test(p, 0);
    DR(slots == HANDLE_TEST_LIMIT && h == -T_E_MFILE && even, "a handle with no slot left costs nothing");
    DR(test_retained_now().members == full.members, "nor stays in a list");
    h = handle_alloc(p, KOBJ_DMA, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP, kd);
    DR(h >= 0, "a handle");
    kd = NULL;                                          // the handle's now
    DR(PAID == 4u, "pays for the whole buffer");
    for (unsigned i = 0; i < 3; i++) {
        struct test_retained now = test_retained_now();
        kmem_cache_test_refuse(step[i], 0);
        s64 no = sys_dma_map_for_proc(p, (u64)h, at, VMA_PROT_RW);
        DR(kmem_cache_test_refused() && no == -T_E_NOMEM, "a mapping whose claim is refused is not made");
        DR(!vma_lookup(p, at) && PAID == 4u && test_retained_same(&now), "and leaves nothing");
    }
    DR(test_paid_buffer_maps(p, h, at, VMA_PROT_RW), "mapped");
    DR(PAID == 4u, "a mapping beside the handle costs nothing more");
    struct test_retained mapped = test_retained_now();
    DR(sys_dma_map_for_proc(p, (u64)h, at, VMA_PROT_RW) == -1, "a second at its address is refused");
    DR(PAID == 4u && test_retained_same(&mapped), "and its claim goes back");
    DR(handle_close(p, h) == 0 && PAID == 4u, "without the handle the mapping pays");
    DR(!sys_burrow_detach_for_proc(p, at + PAGE_SIZE, PAGE_SIZE), "a hole in the middle");
    DR(vma_lookup(p, at) && vma_lookup(p, at + 2u * PAGE_SIZE), "two pieces are left");
    DR(PAID == 4u, "which still keep all of it");
    DR(!sys_burrow_detach_for_proc(p, at, PAGE_SIZE) && PAID == 4u, "one goes, the other pays");
    DR(!sys_burrow_detach_for_proc(p, at + 2u * PAGE_SIZE, 2u * PAGE_SIZE) && PAID == 0u,
       "the last piece gives it back");

    // Who removes a mapping pays until its pages have gone, whoever settles meanwhile.
    DR(dma_mapped_alone(p, at), "a second buffer, mapped alone");
    struct vma_dead gone = { 0 }, other = { 0 };
    spin_lock(&p->as->lock);
    int rc = vma_detach_range_in(p->as, true, p, at, len, 0, &gone);
    spin_unlock(&p->as->lock);
    bool left = gone.burrows && gone.owed;
    vma_dead_finish(&other);                            // as a close among the frees would
    u64 due = PAID;
    vma_dead_finish(&gone);
    DR(rc == 0 && left, "removed, with its pages and its claim still to go");
    DR(due == 4u, "nobody else's removal settles it");
    DR(PAID == 0u && !gone.burrows && !gone.owed, "its own does, once");

    // And with the Proc: a handle, a whole mapping and the pieces of another buffer.
    kd = test_paid_buffer(len);
    DR(kd, "a third buffer");
    h = handle_alloc(p, KOBJ_DMA, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP, kd);
    DR(h >= 0, "its handle");
    kd = NULL;
    DR(test_paid_buffer_maps(p, h, at, VMA_PROT_RW) && test_paid_buffer_maps(p, h, at + len, VMA_PROT_RW), "mapped twice");
    DR(!sys_burrow_detach_for_proc(p, at + PAGE_SIZE, PAGE_SIZE) && PAID == 4u, "one in pieces");
done:
    if (kd) kobj_dma_unref(kd);
#undef PAID
#undef DR
    return error;
}
void test_dma_buffer_pays_retention(void) {
    struct test_retained was = test_retained_now();
    u64 live = kobj_dma_live_count();
    struct MemoryAccount *mine = account_child(account_root());
    struct Proc *p = proc_alloc();
    if (p && mine) test_proc_adopt(p, mine);
    if (p) p->caps = CAP_HW_CREATE;
    const char *error = p && mine ? dma_retention(p, mine) : "a Proc and its account";
    if (p) test_proc_free_drained(p);
    u64 left = mine ? account_used(mine, CLASS_RETAIN) : 0u;
    if (mine) account_unref(mine);
    TEST_ASSERT(error == NULL, error);
    TEST_EXPECT_EQ(left, 0ull, "a Proc's end gives back what it held");
    TEST_EXPECT_EQ(kobj_dma_live_count(), live, "and no buffer outlives it");
    TEST_ASSERT(test_retained_same(&was), "nor a claim, a record or the account");
}

// Each call that can take a mapping away gives its claim back, and only with the last piece.
enum { BY_DETACH, BY_MUNMAP, BY_FIXED_MEMORY, BY_FIXED_FILE, REMOVERS };
static bool removed_by(struct Proc *p, u32 door, hidx_t file, u64 at, u64 len) {
    const u32 rw = (u32)(VIV_PROT_READ | VIV_PROT_WRITE);
    switch (door) {
    case BY_DETACH:       return sys_burrow_detach_for_proc(p, at, len) == 0;
    case BY_MUNMAP:       return sys_munmap_range_for_proc(p, at, len) == 0;
    case BY_FIXED_MEMORY: return sys_mmap_fixed_anon_for_proc(p, at, len, rw) == (s64)at;
    default:              return sys_mmap_fixed_file_for_proc(p, at, (u64)file, len, rw, 0) == (s64)at;
    }
}
static const char *removers_settle(struct Proc *p, const struct MemoryAccount *mine, hidx_t file) {
    static const char *const kept[REMOVERS] = {
        "a detach of one page keeps the claim", "a munmap of one page keeps the claim",
        "MAP_FIXED memory over one page keeps the claim", "a MAP_FIXED file over one page keeps the claim" };
    static const char *const settled[REMOVERS] = {
        "a detach gives the claim back", "a munmap gives the claim back",
        "MAP_FIXED memory gives the claim back", "a MAP_FIXED file gives the claim back" };
    const u64 at = EXEC_USER_BURROW_BASE + 0x200000ull, len = TEST_DMA_SIZE_4PAGE;
    struct test_retained none = test_retained_now();
    u64 live = kobj_dma_live_count();
    for (u32 door = 0; door < REMOVERS; door++) {
        if (!dma_mapped_alone(p, at) || account_used(mine, CLASS_RETAIN) != 4u) return "a mapping that pays alone";
        if (!removed_by(p, door, file, at + PAGE_SIZE, PAGE_SIZE))              return "the second page removed";
        if (account_used(mine, CLASS_RETAIN) != 4u)                             return kept[door];
        if (!removed_by(p, door, file, at, len))                                return "all four removed";
        if (account_used(mine, CLASS_RETAIN) != 0u || !test_retained_same(&none)) return settled[door];
        if (kobj_dma_live_count() != live)                                      return "and the buffer is gone";
        if (sys_burrow_detach_for_proc(p, at, len) != 0)                        return "the range is empty again";
    }
    return NULL;
}
void test_dma_each_remover_settles(void) {
    struct test_retained was = test_retained_now();
    size_t size = 0;
    struct Spoor *exe = exec_resolve_from_namespace(current_thread()->proc, "/bin/hello", 10, &size);
    struct MemoryAccount *mine = account_child(account_root());
    struct Proc *p = proc_alloc();
    if (p && mine) test_proc_adopt(p, mine);
    if (p) p->caps = CAP_HW_CREATE;
    hidx_t file = p && exe ? handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, exe) : -1;
    if (exe && file < 0) spoor_clunk(exe);
    const char *error = p && mine && file >= 0 ? removers_settle(p, mine, file) : "a Proc, its account and a file";
    if (p) test_proc_free_drained(p);
    if (mine) account_unref(mine);
    TEST_ASSERT(error == NULL, error);
    TEST_ASSERT(test_retained_same(&was), "no claim, record or account is left");
}

// The limit of the account that would have to keep a buffer refuses the handle, as want of
// memory does, and the caller still has the buffer.
void test_dma_a_limit_refuses_a_buffer(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *mine = account_child(account_root());
    struct Proc *p = proc_alloc();
    struct KObj_DMA *four = test_paid_buffer(TEST_DMA_SIZE_4PAGE), *one = test_paid_buffer(PAGE_SIZE);
    const char *error = p && mine && four && one ? NULL : "a Proc, its account and two buffers";
    if (!error) {
        test_proc_adopt(p, mine);
        p->caps = CAP_HW_CREATE;
        u64 limit[ACCOUNT_CLASSES];
        for (unsigned c = 0; c < ACCOUNT_CLASSES; c++) limit[c] = ACCOUNT_LIMIT_NONE;
        limit[CLASS_RETAIN] = TEST_DMA_SIZE_4PAGE;
        if (account_set_limits(mine, limit) != 0) error = "it may keep four pages";
    }
    hidx_t h = error ? -1 : handle_alloc(p, KOBJ_DMA, RIGHT_READ | RIGHT_MAP, four);
    if (!error && h < 0) error = "control: a handle to four";
    if (h >= 0) four = NULL;
    hidx_t fifth = error ? -1 : handle_alloc(p, KOBJ_DMA, RIGHT_READ | RIGHT_MAP, one);
    if (!error && fifth != -T_E_NOMEM) error = "a fifth page is refused";
    if (!error && account_used(mine, CLASS_RETAIN) != 4u) error = "and not paid for";
    if (!error && !test_paid_buffer_maps(p, h, 0x140000000ull, VMA_PROT_READ)) error = "what it keeps already it may map";
    if (h >= 0) (void)handle_close(p, h);
    if (!error) fifth = handle_alloc(p, KOBJ_DMA, RIGHT_READ | RIGHT_MAP, one);
    if (!error && fifth != -T_E_NOMEM) error = "the mapping still keeps the four";
    if (fifth >= 0) one = NULL;         // granted after all: the table's
    if (p) test_proc_free_drained(p);
    if (four) kobj_dma_unref(four);
    if (one) kobj_dma_unref(one);
    if (mine) account_unref(mine);
    TEST_ASSERT(error == NULL, error);
    TEST_ASSERT(test_retained_same(&was), "no claim, record or account is left");
}

// An account pays until the pages have gone: at the refund there is no buffer left, whichever
// was the last to keep it. The figures before and after are the same in either order.
enum { LAST_CLOSE, LAST_DETACH, LAST_HANDLE_AT_EXIT, LAST_MAPPING_AT_EXIT, LASTS };
void test_dma_retention_ends_last(void) {
    static const char *const made_of[LASTS] = {
        "a handle, closed", "a mapping, detached", "a handle and a Proc that ends",
        "a mapping and a Proc that ends" };
    static const char *const late[LASTS] = {
        "a close frees the buffer before its price goes back",
        "a detach frees it before", "a table's end frees it before", "a space's end frees it before" };
    const u64 at = EXEC_USER_BURROW_BASE + 0x200000ull;
    struct test_retained was = test_retained_now();
    for (u32 last = 0; last < LASTS; last++) {
        u64 none = kobj_dma_live_count();
        struct Proc *p = proc_alloc();
        bool ok = p && test_proc_own_account(p);
        if (p) p->caps = CAP_HW_CREATE;
        hidx_t h = -1;
        if (ok && (last == LAST_CLOSE || last == LAST_HANDLE_AT_EXIT)) {
            struct KObj_DMA *kd = test_paid_buffer(TEST_DMA_SIZE_4PAGE);
            h  = kd ? handle_alloc(p, KOBJ_DMA, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP, kd) : -1;
            ok = h >= 0;
            if (kd && !ok) kobj_dma_unref(kd);
            if (ok) h = handle_move_to(p, h, 40, false);        // its claim goes along
            ok = h == 40;
        } else if (ok) {
            ok = dma_mapped_alone(p, at);
        }
        ok = ok && test_proc_retains(p) == 4u && kobj_dma_live_count() == none + 1u;
        (void)retain_watch_for_test(kobj_dma_live_count);
        if (ok && last == LAST_CLOSE)  ok = handle_close(p, h) == 0;
        if (ok && last == LAST_DETACH) ok = sys_burrow_detach_for_proc(p, at, TEST_DMA_SIZE_4PAGE) == 0;
        if (p) test_proc_free_drained(p);
        u64 seen = retain_watch_for_test(NULL);
        TEST_ASSERT(ok, made_of[last]);
        TEST_EXPECT_EQ(seen, none, late[last]);
    }
    TEST_ASSERT(test_retained_same(&was), "no claim, record or account is left");
}

// What a voucher sets aside for an object is what the object takes, tail block and rounding
// included, and whoever paid for it pays until it goes.
void test_dma_plan_is_what_an_object_takes(void) {
    static const u64 sizes[] = {
        1, PAGE_SIZE, PAGE_SIZE + 1u, 3u * PAGE_SIZE, 5u * PAGE_SIZE - 1u, SKEIN_BLOCK - PAGE_SIZE,
        SKEIN_BLOCK - 1u, SKEIN_BLOCK, SKEIN_BLOCK + 1u, 2u * SKEIN_BLOCK + 3u * PAGE_SIZE,
    };
    struct MemoryAccount *a = account_child(account_root());
    struct voucher_maker *m = voucher_maker_new();
    TEST_ASSERT(a && m, "an account and a program");
    struct voucher_list l = { 0 };
    const char *error = NULL;
    const u32 pool = capacity_pool_charged();
    for (u32 i = 0; !error && i < 2u * sizeof(sizes) / sizeof(sizes[0]); i++) {
        u64 size = sizes[i / 2u], id = 0, left = 0, pages = kobj_dma_plan_pages(size);
        struct funding f = { 0 };
        if (voucher_make(&l, a, m, pages, CLASS_ALLOC, pages, &id) != 0 ||
            voucher_draw(&l, id, CLASS_ALLOC, pages, &f, &left) != 0) error = "a voucher for one object, drawn";
        struct KObj_DMA *k = error ? NULL : kobj_dma_create_funded((size_t)size, i % 2u, NULL);
        if (!error && !k) error = "the object";
        if (k) {
            if (kobj_dma_retainee(k).pages != pages)                     error = "it takes what was planned";
            for (u32 b = 0; b < k->nblk; b++)
                if (k->blk[b].pages->flags & PG_SPONSORED)               error = "and has charged nobody";
            if (k->weave == (i % 2u != 0u) || k->gpu_bo != (i % 2u != 0u)) error = "of the kind asked for";
            if (!error) kobj_dma_spend(k, &f);
            if (!error && (f.pages != 0u || account_used(a, CLASS_ALLOC) != pages)) error = "all of it spent";
            for (u32 b = 0; !error && b < k->nblk; b++)
                if (!(k->blk[b].pages->flags & PG_USER))                 error = "on blocks that are the pool's now";
            if (!error && capacity_pool_charged() != pool + pages)       error = "which counts each page once";
        }
        funding_end(&f, &l);
        (void)voucher_close(&l, id, a);
        if (k) kobj_dma_unref(k);
        if (!error && (account_used(a, CLASS_ALLOC) != 0u || account_reserved_for_test(a, CLASS_ALLOC) != 0u))
            error = "and it goes back with the object";
        if (!error && capacity_pool_charged() != pool) error = "to the pool as well";
    }
    voucher_list_close(&l);
    voucher_maker_unref(m);
    account_unref(a);
    TEST_ASSERT(error == NULL, error);
}

// =============================================================================
// WEAVE-SKEIN: the scattered-backing layer.
// =============================================================================
//
// These test the property the whole change exists for: a weave larger than one
// SKEIN_BLOCK is backed by N contiguous runs, and every buffer byte resolves to
// exactly one page of exactly one of them. A single-span 48.8 MiB weave demands
// a 64 MiB naturally-aligned buddy block and fails with 1889 MiB free
// (measured); the skein asks for 2 MiB at a time.
//
// The size below deliberately does NOT divide evenly by SKEIN_BLOCK, so the
// tail block is exercised on every run -- a size that divided evenly would
// leave the tail arm (the one place block length differs from the stride)
// permanently unconstructed.
#define TEST_SKEIN_SIZE  (5ull * 1024 * 1024 + 3ull * 4096)   // 5 MiB + 12 KiB

// The blocks a skein reports must together cover the buffer exactly once:
// contiguous in buffer order, no gap, no overlap, summing to size.
void test_skein_blocks_tile_the_buffer(void) {
    struct KObj_DMA *k = kobj_dma_create_weave(TEST_SKEIN_SIZE, NULL);
    TEST_ASSERT(k != NULL, "weave create failed");

    // 5 MiB + 12 KiB over 2 MiB blocks = 3 blocks (2 full + a 1 MiB+12 KiB
    // tail). Asserted rather than derived so a SKEIN_BLOCK change is a visible
    // test failure rather than a silently-retuned expectation.
    TEST_EXPECT_EQ((int)k->nblk, 3, "5 MiB + 12 KiB must split into 3 blocks");

    u64 sum = 0;
    for (u32 i = 0; i < k->nblk; i++) {
        u64 len = kobj_dma_block_len(k, i);
        TEST_ASSERT(len != 0, "every block must report a non-zero length");
        TEST_ASSERT((k->blk[i].pa & (PAGE_SIZE - 1)) == 0,
                    "every block base must be page-aligned");
        TEST_ASSERT((len & (PAGE_SIZE - 1)) == 0,
                    "every block length must be a page multiple");
        if (i + 1 < k->nblk) {
            TEST_EXPECT_EQ(len, (u64)SKEIN_BLOCK,
                           "every block but the last spans a full SKEIN_BLOCK");
        }
        sum += len;
    }
    TEST_EXPECT_EQ(sum, (u64)k->size, "block lengths must sum to the size");

    // Pairwise disjoint. THE I-45 obligation: no other object's page may
    // appear in the list a device is handed, and two entries naming the same
    // page would also mean the buffer aliases itself.
    for (u32 i = 0; i < k->nblk; i++) {
        for (u32 j = i + 1; j < k->nblk; j++) {
            u64 ai = k->blk[i].pa, bi = ai + kobj_dma_block_len(k, i);
            u64 aj = k->blk[j].pa, bj = aj + kobj_dma_block_len(k, j);
            TEST_ASSERT(bi <= aj || bj <= ai, "skein blocks must not overlap");
        }
    }
    kobj_dma_unref(k);
}

// Every offset resolves into the block that owns it, at the right page, and
// out-of-range offsets refuse. This is the property the demand-fault arm
// depends on: get it wrong and a client's mapping addresses pages the object
// does not own (I-45) or pages that were freed (I-7).
void test_skein_offset_resolution(void) {
    struct KObj_DMA *k = kobj_dma_create_weave(TEST_SKEIN_SIZE, NULL);
    TEST_ASSERT(k != NULL, "weave create failed");

    // Walk EVERY page of the buffer, not a sample: the interesting offsets are
    // the block boundaries, and a sample chosen by stride can step over them.
    u64 covered = 0;
    for (u32 i = 0; i < k->nblk; i++) {
        u64 len = kobj_dma_block_len(k, i);
        for (u64 off = 0; off < len; off += PAGE_SIZE) {
            u64 got = kobj_dma_pa_at(k, covered + off);
            TEST_EXPECT_EQ(got, k->blk[i].pa + off,
                           "offset must resolve inside its own block");
        }
        covered += len;
    }
    TEST_EXPECT_EQ(covered, (u64)k->size, "the walk must cover the buffer");

    // In-page offsets ride along: the resolver is byte-granular, and the fault
    // arm's page-masking is its caller's business, not a precondition.
    TEST_EXPECT_EQ(kobj_dma_pa_at(k, 0x37), k->blk[0].pa + 0x37,
                   "a sub-page offset must carry into the returned PA");

    // Out of range refuses. 0 is never a valid backing PA (page 0 is not
    // buddy-allocated), which is what lets every caller test with one compare.
    TEST_EXPECT_EQ(kobj_dma_pa_at(k, k->size), (u64)0,
                   "the first byte past the buffer must refuse");
    TEST_EXPECT_EQ(kobj_dma_pa_at(k, ~(u64)0), (u64)0,
                   "a wild offset must refuse");
    TEST_EXPECT_EQ(kobj_dma_pa_at(NULL, 0), (u64)0, "NULL must refuse");

    kobj_dma_unref(k);
}

// A weave that fits in ONE block must not be padded up to a full SKEIN_BLOCK:
// the kernel suite and the small-surface path mint tiny weaves, and rounding
// an 8 KiB weave to 2 MiB would be a 256x waste for no gain.
void test_skein_small_weave_stays_one_block(void) {
    struct KObj_DMA *k = kobj_dma_create_weave(2 * PAGE_SIZE, NULL);
    TEST_ASSERT(k != NULL, "small weave create failed");
    TEST_EXPECT_EQ((int)k->nblk, 1, "a weave under SKEIN_BLOCK stays one block");
    TEST_EXPECT_EQ(kobj_dma_block_len(k, 0), (u64)(2 * PAGE_SIZE),
                   "the single block must report exactly the buffer size");
    TEST_EXPECT_EQ((int)k->blk[0].order, 1, "2 pages must not over-allocate");
    kobj_dma_unref(k);
}

// PLAIN DMA never scatters, and that is the load-bearing half of the scope: a
// virtqueue descriptor table must be contiguous because the device walks it by
// address with no length list to consult.
//
// WHAT GUARDS THAT IS NOT THIS TEST, said plainly because the comment here
// used to claim otherwise. Add DMA_SUBTYPE_PLAIN to dma_create_body's
// `scatters` predicate and this stays GREEN -- KOBJ_DMA_MAX_SIZE is 1 MiB, so
// `aligned_size > SKEIN_BLOCK` is false and nblk is 1 either way. The real
// guard is _Static_assert(KOBJ_DMA_MAX_SIZE <= SKEIN_BLOCK), which fires at
// compile time and is therefore never reached at runtime at all.
//
// What this test DOES earn is the page walk: plain DMA resolves across its
// whole envelope. That is the assertion the P0's original test omitted, and
// omitting it is how the P0 shipped.
//
// The GPU-BO half went the other way. The design's weave-only wording
// justified leaving a class unscattered by that class's 1 MiB envelope -- which
// is plain DMA's; a GPU BO's is 64 MiB, and the design never mentions the
// subtype. Leaving them single-block put a 64 MiB naturally-aligned buddy
// demand on a CLIENT-CHOSEN size, and was the asymmetry that produced the
// single-block-over-a-block resolver bug.
void test_skein_scope_plain_never_scatters(void) {
    struct KObj_DMA *plain = kobj_dma_create(KOBJ_DMA_MAX_SIZE, NULL);
    TEST_ASSERT(plain != NULL, "plain create at the envelope failed");
    TEST_EXPECT_EQ((int)plain->nblk, 1, "plain DMA must never scatter");
    // The whole envelope must resolve off the one block -- the property the
    // nblk assertion alone does not establish.
    for (u64 off = 0; off < plain->size; off += PAGE_SIZE) {
        TEST_EXPECT_EQ(kobj_dma_pa_at(plain, off), plain->blk[0].pa + off,
                       "plain DMA must resolve across its whole envelope");
    }
    kobj_dma_unref(plain);
}

// A GPU BO above one block scatters exactly like a weave, and every page of it
// resolves. Its consumer is the same virtio-gpu ATTACH_BACKING entry array.
void test_skein_gpu_bo_scatters(void) {
    struct KObj_DMA *bo = kobj_dma_create_gpu_bo(4 * SKEIN_BLOCK + PAGE_SIZE, NULL);
    TEST_ASSERT(bo != NULL, "gpu_bo create failed");
    TEST_EXPECT_EQ((int)bo->nblk, 5, "a GPU BO above one block must scatter");

    u64 sum = 0, covered = 0;
    for (u32 i = 0; i < bo->nblk; i++) {
        u64 len = kobj_dma_block_len(bo, i);
        for (u64 off = 0; off < len; off += PAGE_SIZE) {
            TEST_EXPECT_EQ(kobj_dma_pa_at(bo, covered + off), bo->blk[i].pa + off,
                           "every GPU-BO page must resolve inside its own block");
        }
        covered += len;
        sum += len;
    }
    TEST_EXPECT_EQ(sum, (u64)bo->size, "the blocks must cover the BO exactly");
    kobj_dma_unref(bo);

    // A BO at or under one block stays contiguous, which is what keeps the
    // guest's 1 MiB-capped ring blobs (RESOURCE_CREATE_BLOB carries ONE mem
    // entry) single-block by construction rather than by luck.
    struct KObj_DMA *ring = kobj_dma_create_gpu_bo(SKEIN_BLOCK, NULL);
    TEST_ASSERT(ring != NULL, "one-block gpu_bo create failed");
    TEST_EXPECT_EQ((int)ring->nblk, 1, "a BO within one block must not scatter");
    kobj_dma_unref(ring);
}

// The whole point, at the size that provoked the change: a weave whose single
// span would be an order-14 (64 MiB) allocation. On a fragmented long-uptime
// heap the single-span form is what fails; here it must succeed, and every
// page must still resolve.
void test_skein_full_envelope_weave(void) {
    struct KObj_DMA *k = kobj_dma_create_weave(KOBJ_DMA_WEAVE_MAX_SIZE, NULL);
    TEST_ASSERT(k != NULL, "a full-envelope weave must allocate");
    TEST_EXPECT_EQ((int)k->nblk, (int)KOBJ_DMA_MAX_BLOCKS,
                   "the full envelope must use every block slot");

    u64 sum = 0;
    for (u32 i = 0; i < k->nblk; i++) sum += kobj_dma_block_len(k, i);
    TEST_EXPECT_EQ(sum, (u64)KOBJ_DMA_WEAVE_MAX_SIZE,
                   "the blocks must cover the whole envelope");

    // The last byte is the one a boundary error loses.
    TEST_ASSERT(kobj_dma_pa_at(k, KOBJ_DMA_WEAVE_MAX_SIZE - 1) != 0,
                "the final byte must resolve");
    TEST_EXPECT_EQ(kobj_dma_pa_at(k, KOBJ_DMA_WEAVE_MAX_SIZE), (u64)0,
                   "one byte past the envelope must refuse");
    kobj_dma_unref(k);
}

// Zeroing survives scattering. KP_ZERO is per-block, so a missed block would
// leak a prior occupant's bytes into a client's first map -- and for a weave
// those bytes are another surface's PIXELS.
void test_skein_zero_init_across_blocks(void) {
    struct KObj_DMA *k = kobj_dma_create_weave(TEST_SKEIN_SIZE, NULL);
    TEST_ASSERT(k != NULL, "weave create failed");

    for (u64 off = 0; off < k->size; off += PAGE_SIZE) {
        u64 pa = kobj_dma_pa_at(k, off);
        TEST_ASSERT(pa != 0, "every page must resolve");
        volatile u64 *w = (volatile u64 *)pa_to_kva(pa);
        // One word per page: the buddy zeroes whole pages, so a per-page
        // sample discriminates a missed BLOCK, which is the failure this
        // guards. A byte-by-byte sweep of 5 MiB would cost the suite far more
        // than it adds.
        TEST_EXPECT_EQ(w[0], (u64)0, "a skein page was not zeroed");
    }
    kobj_dma_unref(k);
}

// The LARGEST single-block object the API can now produce -- exactly one
// SKEIN_BLOCK -- must resolve across the whole of it.
//
// NAMED HONESTLY, because this test's own history is the lesson. It was
// written as `single_block_larger_than_a_block` to catch a real P0: the
// resolver divided by the CONSTANT, so a GPU BO above 2 MiB (envelope 64 MiB;
// tapestryd's own comment names a client's 32 MiB texture heap) lost every
// page past its first block. Then the audit's F2 fix made GPU BOs SCATTER --
// which is correct, and which also made `nblk == 1 && size > SKEIN_BLOCK`
// UNREACHABLE FROM THE API. So the test kept its old name while quietly
// losing the ability to construct what the name claimed.
//
// `skein_stride`'s single-block arm is therefore DEFENSE, not live logic:
// for every reachable object it returns a value the constant would have
// matched. It stays because the case it covers is one subtype-envelope change
// away -- a GPU BO WAS exactly that case -- and its live guard is the
// `_Static_assert(KOBJ_DMA_MAX_SIZE <= SKEIN_BLOCK)` plus the fact that
// `dma_create_body`'s `scatters` predicate is an explicit enumeration, so a
// new subtype cannot join the unscattered class without someone typing it
// there.
//
// What this test still earns: the whole-size walk. Round 1's P0 got through
// because the test that built the dangerous object asserted only its SHAPE
// (`nblk == 1`) and never resolved an offset. Walking is the habit that
// catches the next one.
// THE P0'S DISCRIMINATING REGRESSION TEST, restored.
//
// It was lost twice over, and both losses are instructive. The original
// asserted only `nblk == 1` on an 8 MiB GPU BO -- constructing the dangerous
// object and never querying it, which is how the P0 shipped. The replacement
// walked every page but was then reduced to a ONE-BLOCK object to stop it
// demanding a 16 MiB naturally-aligned run on every boot -- and at exactly one
// block, `off / SKEIN_BLOCK` is 0 for every in-range offset, so it passes on
// the BUGGY resolver too. A fix for a fragile allocation quietly removed the
// only test that could fail.
//
// The state is unreachable through the API (every scattering subtype scatters,
// and plain DMA is static-asserted under one block), so it is built DIRECTLY.
// That is sound because kobj_dma_pa_at reads only magic / size / nblk /
// blk[i].{pa,order,pages} and never dereferences `pages` -- the one page below
// exists so the liveness guard passes and the PA is real.
//
// CLAUDE.md: "every audit finding that can be made to fail without the fix
// MUST land a regression test." This one can: a host harness measured 3584
// pages unresolvable under the constant stride and 0 under the derived one.
void test_skein_stride_is_the_objects_not_the_constant(void) {
    struct page *pg = alloc_pages(0, KP_ZERO);
    TEST_ASSERT(pg != NULL, "backing page alloc failed");

    // A single-block object spanning 16 MiB: the shape the API can no longer
    // mint but the resolver must still handle, because it is one
    // subtype-envelope change away -- and a GPU BO WAS exactly that change.
    // static, not `= {0}`: the struct carries an inline 32-entry block array,
    // so a stack initializer emits a memset the freestanding kernel has no
    // symbol for. BSS gives the same zeroing with no libc, and the test runs
    // once in a single-threaded window.
    static struct KObj_DMA k;
    k.magic       = KOBJ_DMA_MAGIC;
    k.size        = 8 * SKEIN_BLOCK;
    k.nblk        = 1;
    k.blk[0].pa    = page_to_pa(pg);
    // order 12 = 4096 pages = 16 MiB, MATCHING size. Not 11: that is 8 MiB,
    // and the resolver's own "bound the offset against the block's OWN
    // allocation" guard then correctly refuses every offset past 8 MiB of a
    // 16 MiB object -- a malformed skein failing closed, which is the guard
    // working, not the fix failing. Caught by running it; the recipe that
    // proposed 11 was a hypothesis, not a measurement.
    k.blk[0].order = 12;
    k.blk[0].pages = pg;

    // Under a constant SKEIN_BLOCK stride every offset at or past 2 MiB gives
    // a block index >= nblk and resolves to 0. Under the object's own stride
    // they all resolve. This assertion FAILS on the pre-fix resolver.
    TEST_EXPECT_EQ(kobj_dma_pa_at(&k, SKEIN_BLOCK), k.blk[0].pa + SKEIN_BLOCK,
                   "the first offset past one block must resolve");
    TEST_EXPECT_EQ(kobj_dma_pa_at(&k, 4 * SKEIN_BLOCK), k.blk[0].pa + 4 * SKEIN_BLOCK,
                   "mid-object must resolve");
    TEST_EXPECT_EQ(kobj_dma_pa_at(&k, k.size - PAGE_SIZE),
                   k.blk[0].pa + k.size - PAGE_SIZE,
                   "the last page must resolve");
    TEST_EXPECT_EQ(kobj_dma_block_len(&k, 0), (u64)k.size,
                   "the single block must report the whole buffer");
    // Still fail-closed at the edge.
    TEST_EXPECT_EQ(kobj_dma_pa_at(&k, k.size), (u64)0,
                   "one byte past the end must refuse");

    free_pages(pg, 0);
}

// A GPU buffer is a client's, so without a voucher the pool is asked for it like a program, though
// its maker is exempt; pixels without one are the system's own, and outside the pool.
static u32 skein_no_reclaim(u32 npages) { (void)npages; return 0; }
static const char *gpu_buffer_asks(u32 *parked) {
    const u64 size = SKEIN_BLOCK + PAGE_SIZE;            // two blocks
    const u32 plan = (u32)kobj_dma_plan_pages(size);
    const u32 pool = capacity_pool_charged();
    const u64 outside = account_unpooled();
    int err = 0;
    for (u32 leg = 0; leg < 4u; leg++) {                 // short by a page; its second block fails; it fits; pixels
        *parked = capacity_pool_pages() - pool - plan + (leg == 0 || leg == 3u);
        capacity_pool_park_for_test(*parked);
        const u32 before = capacity_pool_charged();
        if (leg == 1u) (void)hw_create_fault_arm_for_test(HW_FAULT_OOM_LATER, current_thread()->proc);
        struct KObj_DMA *k = leg == 3u ? kobj_dma_create_weave(size, &err) : kobj_dma_create_gpu_bo(size, &err);
        const bool spent = leg == 1u && !hw_create_fault_arm_for_test(HW_FAULT_OOM_LATER, NULL);
        const u32 took = capacity_pool_charged() - before;
        const u64 out  = account_unpooled() - outside;
        if (k) kobj_dma_unref(k);
        const bool back = capacity_pool_charged() == before && account_unpooled() == outside;
        capacity_pool_unpark_for_test(*parked);
        *parked = 0;
        if (leg < 2u) {
            if (k || err != -T_E_NOMEM) return leg ? "a block that is not there refuses it" : "a full pool refuses it";
            if (leg && !spent) return "(premise) the second block was asked for";
        } else if (!k) {
            return "the pool has just room for it, and pixels do not ask";
        }
        if (took != (leg == 2u ? plan : 0u)) return "in the pool while it lives, and pixels not";
        if (out != (leg == 3u ? plan : 0u)) return "outside the pool are the pixels alone";
        if (!back) return "and all of it goes back";
    }
    return capacity_pool_charged() == pool ? NULL : "the pool is as it was";
}
void test_skein_gpu_buffer_asks_the_pool(void) {
    u32 parked = 0;
    capacity_reclaim_only_for_test(skein_no_reclaim);
    const char *error = gpu_buffer_asks(&parked);
    capacity_reclaim_restore_for_test();
    if (parked) capacity_pool_unpark_for_test(parked);
    TEST_ASSERT(error == NULL, error);
}

void test_skein_one_block_resolves_throughout(void) {
    // Exactly one block, not 8 -- the obvious `8 * SKEIN_BLOCK` would demand a
    // 16 MiB naturally-aligned buddy run on every boot, the exact allocation
    // class this change exists to call unreliable, on the assertion path of a
    // test whose failure would then read as a resolver defect.
    struct KObj_DMA *k = kobj_dma_create_gpu_bo(SKEIN_BLOCK, NULL);
    TEST_ASSERT(k != NULL, "one-block gpu_bo create failed");
    TEST_EXPECT_EQ((int)k->nblk, 1, "exactly one block must not scatter");

    for (u64 off = 0; off < k->size; off += PAGE_SIZE) {
        TEST_EXPECT_EQ(kobj_dma_pa_at(k, off), k->blk[0].pa + off,
                       "a single-block object must resolve across its whole size");
    }
    TEST_EXPECT_EQ(kobj_dma_block_len(k, 0), (u64)k->size,
                   "the single block must report the whole buffer");
    TEST_EXPECT_EQ(kobj_dma_pa_at(k, k->size), (u64)0,
                   "one byte past the end must still refuse");
    kobj_dma_unref(k);
}

// =============================================================================
// SYS_DMA_SEGMENTS -- the refusal legs.
// =============================================================================
//
// The guest exercises only the SUCCESS path (tapestryd reads a weave's list on
// every mint), so without these the rights gate, the buffer bound and -- most
// importantly -- refuse-vs-truncate are reachable from no test at all. That
// last one is the leg whose failure is SILENT: a truncated list gets attached
// as a whole backing, and the device reads a prefix plus whatever physical
// memory follows it.
//
// Driven on kproc, which holds CAP_ALL: the capability gate passes and the
// REFUSAL legs are what these actually measure. Where devices have a part of the memory to
// themselves every list of a weave is refused, and these would say nothing
// (devmem.who_learns_where_a_surface_lies has that one).
void test_dma_segments_refuses_rather_than_truncates(void) {
    if (!test_requires(!devmem_rules(), "thylacine.anywhere", 0, false, "this board's devices reach a part of its memory")) return;
    struct Proc *me = kproc();
    TEST_ASSERT(me != NULL, "kproc");

    // A weave that genuinely scatters, so nblk > 1 and the bound has teeth.
    struct KObj_DMA *k = kobj_dma_create_weave(4 * SKEIN_BLOCK, NULL);
    TEST_ASSERT(k != NULL, "weave create failed");
    TEST_EXPECT_EQ((int)k->nblk, 4, "the subject must actually be scattered");

    hidx_t h = handle_alloc(me, KOBJ_DMA, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP, k);
    TEST_ASSERT(h >= 0, "handle_alloc failed");

    // An unmapped user VA. Every assertion below must refuse BEFORE the
    // copy-out reaches it -- so a leg that wrongly proceeded would fail on the
    // uaccess rather than pass, which is the safe direction for this fixture.
    const u64 unmapped_user_va = 0x60000000ull;

    TEST_EXPECT_EQ(sys_dma_segments_for_proc(me, (u64)h, unmapped_user_va, 1), (s64)-1,
                   "count > max_entries must REFUSE, never truncate");
    TEST_EXPECT_EQ(sys_dma_segments_for_proc(me, (u64)h, unmapped_user_va, 3), (s64)-1,
                   "one short of the count must still refuse");

    // The rights gate: RIGHT_MAP is required, mirroring SYS_DMA_MAP, because
    // the call discloses the same thing -- where the caller's own buffer lives.
    kobj_dma_ref(k);
    hidx_t hn = handle_alloc(me, KOBJ_DMA, RIGHT_READ, k);
    TEST_ASSERT(hn >= 0, "second handle_alloc failed");
    TEST_EXPECT_EQ(sys_dma_segments_for_proc(me, (u64)hn, unmapped_user_va, 64), (s64)-1,
                   "a handle without RIGHT_MAP must be refused");

    TEST_EXPECT_EQ(sys_dma_segments_for_proc(me, 9999, unmapped_user_va, 64), (s64)-1,
                   "an out-of-range handle must be refused");
    TEST_EXPECT_EQ(sys_dma_segments_for_proc(me, (u64)h, 0, 64), (s64)-1,
                   "a NULL user buffer must be refused even when the count fits");

    handle_close(me, hn);
    handle_close(me, h);
}

// WHAT THIS TEST CANNOT ESTABLISH, said plainly rather than papered over with
// a control that is not one.
//
// Every leg above returns a bare -1, and so would a handler that refuses
// EVERYTHING -- these assertions are all satisfied by a broken-shut syscall.
// The usual remedy is a positive control one variable away, and there is no
// cheap one here: the handler copies out through uaccess to the CURRENT Proc,
// which during the kernel suite is kproc, and giving kproc a mapped user
// buffer to copy into is more fixture than this leg is worth.
//
// The success path is covered elsewhere, and load-bearingly: lictor calls
// t_dma_segments on every weave and BO that it imports, and `scanout direct 0 slot 0` in
// the boot log is downstream of a correct list -- a truncated or empty one
// produces a black or torn scanout, which the G-4 console gate fails on.
// So the split is: the guest boot proves the success path, and these prove the
// refusals it never takes. Neither is sufficient alone, and this comment
// exists so a future reader does not mistake this file for the whole story.

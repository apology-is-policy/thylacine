// The memory that a board keeps for the buffers of its devices (mm/devmem.h), and buffers that
// go to nobody again since a device may still write there.

#include "test.h"

#include "../../arch/arm64/fault.h"
#include "../../arch/arm64/mmu.h"
#include "../../mm/devmem.h"
#include "../../mm/phys.h"

#include <thylacine/addrspace.h>
#include <thylacine/allowance.h>
#include <thylacine/dma_handle.h>
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/retain.h>
#include <thylacine/syscall.h>
#include <thylacine/virtio.h>
#include <thylacine/vma.h>

#define MIB (1ull << 20)
#define AT  0x50000000ull

static bool has_region(void) {
    return test_requires(phys_devices() == RAM_DEVICES_PLACED, "thylacine.devmem", 0, false, "devices reach all of this board's memory");
}

static struct Proc *driver(const struct hw_window *w, u32 windows, u64 dma_max, u32 functions) {
    static const u32 pci[1] = { PCI_BDF_PACK(0, 5, 0) };
    struct Proc *p = proc_alloc();
    if (p && proc_confer_allowance(p, w, windows, NULL, 0, dma_max, pci, functions) != 0) {
        p->state = PROC_STATE_ZOMBIE;
        proc_free(p);
        return NULL;
    }
    return p;
}

static void drop(struct Proc *p) {
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// The descriptor of the page at `va` in p's own tables; 0 without one.
static u64 user_pte(const struct Proc *p, u64 va) {
    paddr_t table = p->as->pgtable_root;
    for (u32 shift = 39; ; shift -= 9) {
        const u64 e = ((const u64 *)pa_to_kva(table))[(va >> shift) & 511u];
        if (!(e & 1u) || shift == PAGE_SHIFT) return e;
        table = e & 0x0000fffffffff000ull;
    }
}

struct KObj_DMA *test_paid_buffer(u64 size) {
    return devmem_rules() ? kobj_dma_create_weave(size, NULL) : kobj_dma_create(size, NULL);
}

bool test_paid_buffer_maps(struct Proc *p, s64 h, u64 at, u32 prot) {
    const s64 rc = sys_dma_map_for_proc(p, (u64)h, at, prot);
    return devmem_rules() ? rc == SYS_DMA_MAP_PA_SCATTERED : rc >= 0;
}

// Made up, so on every board.
void test_devmem_small_from_below_frames_from_above(void) {
    struct devmem d;
    const paddr_t start = 0x10000000, end = start + 64 * MIB;
    devmem_begin(&d, (struct ram_range){ start, end });
    TEST_EXPECT_EQ(devmem_place(&d, 0), 0u, "nothing has no place");
    TEST_EXPECT_EQ(devmem_place(&d, PAGE_SIZE), start, "the first is at the start");
    TEST_EXPECT_EQ(devmem_place(&d, 3 * PAGE_SIZE), start + 4 * PAGE_SIZE, "three pages lie on a multiple of four");
    TEST_EXPECT_EQ(devmem_place(&d, PAGE_SIZE), start + 7 * PAGE_SIZE, "and the fourth is not lost");
    TEST_EXPECT_EQ(devmem_place(&d, MIB), start + MIB, "1 MiB on a multiple of itself");
    TEST_EXPECT_EQ(devmem_place(&d, DEVMEM_FRAME), end - DEVMEM_FRAME, "a frame from above");
    TEST_EXPECT_EQ(devmem_place(&d, DEVMEM_FRAME), end - 2 * DEVMEM_FRAME, "and the next one below it");
    u32 small = 0, frames = 0;
    for (paddr_t last = start + MIB, at; (at = devmem_place(&d, MIB)) != 0; last = at, small++)
        TEST_ASSERT(at == last + MIB && at + MIB <= end - DEVMEM_FOR_FRAMES, "one behind the other, and not where only frames go");
    TEST_EXPECT_EQ(small, 46u, "48 MiB for the small ones, two of them gone before");
    TEST_EXPECT_EQ(devmem_place(&d, PAGE_SIZE), 0u, "not a page more");
    while (devmem_place(&d, DEVMEM_FRAME) != 0) frames++;
    TEST_EXPECT_EQ(frames, 2u, "four frames had their place in any case");

    devmem_begin(&d, (struct ram_range){ start, end });
    TEST_ASSERT(devmem_place(&d, 2 * PAGE_SIZE) == start, "two pages");
    for (frames = 0; devmem_place(&d, DEVMEM_FRAME) != 0; ) frames++;
    TEST_EXPECT_EQ(frames, 15u, "frames may have all that the small ones have not");
    TEST_ASSERT(devmem_place(&d, MIB) == start + MIB && devmem_place(&d, 3 * MIB) == 0, "the small ones have what is left below the last frame");
}

void test_devmem_a_buffer_is_given_once(void) {
    if (!has_region()) return;
    const struct ram_range all = phys_map()->devices;
    const struct devmem_count before = devmem_counts();
    struct MemoryAccount *const mine = account_current();
    const u64 paid = account_used(mine, CLASS_ALLOC), free = phys_free_pages();
    paddr_t had[2] = { 0, 0 };
    u32 dirty = 0, elsewhere = 0, paying = 0;
    for (u32 i = 0; i < 2; i++) {
        int err = 1;
        struct KObj_DMA *k = kobj_dma_create(3 * PAGE_SIZE, &err);
        TEST_ASSERT(k != NULL && err == 0, "three pages for a device");
        had[i] = kobj_dma_pa_at(k, 0);
        elsewhere += had[i] < all.start || had[i] + 3 * PAGE_SIZE > all.end || kobj_dma_pa_at(k, 2 * PAGE_SIZE) != had[i] + 2 * PAGE_SIZE;
        paying += kobj_dma_retainee(k).pages != 0 || account_used(mine, CLASS_ALLOC) != paid;
        volatile u64 *const at = pa_to_kva(had[i]);
        for (u32 j = 0; j < 3 * PAGE_SIZE / sizeof(u64); j++) {
            dirty += at[j] != 0;
            at[j] = ~0ull;
        }
        kobj_dma_unref(k);
    }
    const struct devmem_count after = devmem_counts();
    TEST_EXPECT_EQ(elsewhere, 0u, "a buffer is not in one piece in the devices' memory");
    TEST_EXPECT_EQ(dirty, 0u, "a buffer has something in it");
    TEST_EXPECT_EQ(paying, 0u, "somebody pays for it");
    TEST_ASSERT(had[0] != had[1], "the second one has the first one's place");
    TEST_EXPECT_EQ(after.left - before.left, 6 * PAGE_SIZE, "what is left behind is not counted");
    TEST_ASSERT(after.given - before.given >= 6 * PAGE_SIZE && after.all == all.end - all.start, "what was given out is not counted");
    TEST_EXPECT_EQ(phys_free_pages(), free, "the page allocator has given or got some of it");
}

void test_devmem_is_not_cached_in_a_program(void) {
    if (!has_region()) return;
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "a program");
    p->caps |= CAP_HW_CREATE;
    struct KObj_DMA *plain = kobj_dma_create(PAGE_SIZE, NULL), *weave = kobj_dma_create_weave(PAGE_SIZE, NULL);
    TEST_ASSERT(plain != NULL && weave != NULL, "a buffer and a surface");
    const hidx_t h = handle_alloc(p, KOBJ_DMA, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP, plain);
    const hidx_t w = handle_alloc(p, KOBJ_DMA, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP, weave);
    const s64 said = sys_dma_map_for_proc(p, (u64)h, AT, VMA_PROT_RW), hidden = sys_dma_map_for_proc(p, (u64)w, AT + PAGE_SIZE, VMA_PROT_RW);
    u64 kind[2] = { 9, 9 };
    for (u32 i = 0; i < 2; i++) {
        struct fault_info fi = { .vaddr = AT + i * PAGE_SIZE, .from_user = true, .is_write = true, .is_translation = true };
        if (userland_demand_page(p, &fi) == FAULT_HANDLED) kind[i] = (user_pte(p, fi.vaddr) >> 2) & 7u;
    }
    const s64 pa = (s64)kobj_dma_pa_at(plain, 0);
    drop(p);
    TEST_EXPECT_EQ(said, pa, "a driver does not get its buffer's address");
    TEST_EXPECT_EQ(hidden, (s64)SYS_DMA_MAP_PA_SCATTERED, "a surface's address is told where devices do not reach all");
    TEST_EXPECT_EQ(kind[0], (u64)MAIR_IDX_NORMAL_NC, "a device's buffer is cacheable in its driver");
    TEST_EXPECT_EQ(kind[1], (u64)MAIR_IDX_NORMAL_WB, "a surface is not");
}

// A frame of a panel in one piece: only where devices have their own memory, and only for a
// driver that was granted as much.
void test_devmem_a_frame_wants_an_allowance_as_large(void) {
    const bool region = phys_devices() == RAM_DEVICES_PLACED;
    struct Proc *broad = proc_alloc(), *mine = driver(NULL, 0, DEVMEM_FRAME, 1);
    TEST_ASSERT(broad != NULL && mine != NULL, "two programs");
    int e[4] = { 1, 1, 1, 1 };
    struct KObj_DMA *const no = kobj_dma_create_for(broad, DEVMEM_FRAME, &e[0]);
    struct KObj_DMA *const less = kobj_dma_create_for(mine, DEVMEM_FRAME - PAGE_SIZE, &e[1]);
    struct KObj_DMA *const more = kobj_dma_create_for(mine, DEVMEM_FRAME + PAGE_SIZE, &e[2]);
    struct KObj_DMA *const k = kobj_dma_create_for(mine, DEVMEM_FRAME, &e[3]);
    const paddr_t at = k ? kobj_dma_pa_at(k, 0) : 0;
    const bool whole = k && kobj_dma_pa_at(k, DEVMEM_FRAME - 1) == at + DEVMEM_FRAME - 1 && kobj_dma_block_len(k, 0) == DEVMEM_FRAME && k->nblk == 1;
    if (k) kobj_dma_unref(k);
    drop(broad);
    drop(mine);
    TEST_ASSERT(!no && e[0] == -T_E_INVAL, "a program without an allowance of its own has a frame");
    TEST_ASSERT(!less && e[1] == -T_E_INVAL && !more && e[2] == -T_E_INVAL, "a piece of nearly that size is given");
    TEST_ASSERT(region ? whole && at % DEVMEM_FRAME == 0 : !k && e[3] == -T_E_INVAL, "the frame");
}

void test_devmem_a_device_may_outlive_its_driver(void) {
    static const struct { struct hw_window w[2]; u32 windows, functions; bool outlives; const char *what; } is[] = {
        { .functions = 1, .what = "a PCI function goes on" },
        { .outlives = true, .what = "buffers and no registers: nobody stops the device" },
        { .w = { { 0x1000, PAGE_SIZE } }, .windows = 1, .outlives = true, .what = "registers that nobody knows are taken for virtio's" },
        { .w = { { 0x1000, PAGE_SIZE } }, .windows = 1, .functions = 1, .outlives = true, .what = "a PCI function beside them makes them known" },
    };
    TEST_ASSERT(!allowance_outlived(NULL), "nobody");
    for (u32 i = 0; i < sizeof is / sizeof is[0]; i++) {
        struct Proc *p = driver(is[i].w, is[i].windows, PAGE_SIZE, is[i].functions);
        TEST_ASSERT(p != NULL, "a driver");
        const bool said = allowance_outlived(p);
        drop(p);
        TEST_ASSERT(said == is[i].outlives, is[i].what);
    }
    if (!test_board_has(virtio_mmio_dev_count() > 1, "two virtio-mmio slots")) return;
    const struct virtio_mmio_dev *const a = virtio_mmio_dev_get(0);
    const u64 slot = a->pa, size = a->size;
    TEST_ASSERT(virtio_mmio_covers(slot, size) && !virtio_mmio_covers(slot + 4, size - 4), "a slot is virtio's, from its start");
    TEST_ASSERT(!virtio_mmio_covers(slot, 0) && !virtio_mmio_covers(slot, ~0ull) && !virtio_mmio_covers(0x1000, PAGE_SIZE), "what is none is taken for one");
    struct hw_window w[2] = { { slot, size }, { 0x1000, PAGE_SIZE } };
    for (u32 n = 1; n <= 2; n++) {
        struct Proc *p = driver(w, n, PAGE_SIZE, 0);
        TEST_ASSERT(p != NULL, "a driver");
        const bool said = allowance_outlived(p);
        drop(p);
        TEST_ASSERT(said == (n == 2), n == 2 ? "one window that is not virtio's is passed over" : "a virtio slot goes on");
    }
}

// The same buffer of two drivers. The kernel can stop the one's device and not the other's.
void test_devmem_its_pages_go_to_nobody_again(void) {
    struct hw_window w[1] = { { 0x1000, PAGE_SIZE } };
    struct Proc *stops = driver(NULL, 0, MIB, 1), *goes_on = driver(w, 1, MIB, 0);
    TEST_ASSERT(stops != NULL && goes_on != NULL, "two drivers");
    struct MemoryAccount *const mine = account_current();
    struct KObj_DMA *k = kobj_dma_create_for(goes_on, 16 * PAGE_SIZE, NULL);    // its record's slab is there from now on
    TEST_ASSERT(k != NULL, "a buffer");
    kobj_dma_unref(k);
    u64 lost[2], left[2], owed[2];
    for (u32 i = 0; i < 2; i++) {
        const u64 free = phys_free_pages(), before = devmem_counts().left, paid = account_used(mine, CLASS_ALLOC);
        k = kobj_dma_create_for(i ? goes_on : stops, 16 * PAGE_SIZE, NULL);
        TEST_ASSERT(k != NULL, "a buffer");
        kobj_dma_unref(k);
        lost[i] = free - phys_free_pages(), left[i] = devmem_counts().left - before, owed[i] = account_used(mine, CLASS_ALLOC) - paid;
    }
    drop(stops);
    drop(goes_on);
    const bool region = devmem_rules();
    TEST_EXPECT_EQ(lost[0], 0u, "pages of a device that was stopped are lost");
    TEST_EXPECT_EQ(lost[1], region ? 0u : 16u, "pages that a device may still write to are given out again");
    TEST_EXPECT_EQ(left[0], region ? 16 * PAGE_SIZE : 0u, "the count of a device that was stopped");
    TEST_EXPECT_EQ(left[1], 16 * PAGE_SIZE, "the count of one that goes on");
    TEST_ASSERT(owed[0] == 0 && owed[1] == 0, "somebody goes on paying");
}

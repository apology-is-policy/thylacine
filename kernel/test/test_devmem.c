// The memory that a board keeps for the buffers of its devices (mm/devmem.h), and buffers that
// go to nobody again since a device may still go there.

#include "test.h"

#include "../../arch/arm64/fault.h"
#include "../../arch/arm64/mmu.h"
#include "../../mm/devmem.h"
#include "../../mm/phys.h"

#include <thylacine/addrspace.h>
#include <thylacine/allowance.h>
#include <thylacine/burrow.h>
#include <thylacine/cons.h>
#include <thylacine/dma_handle.h>
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/memaccount.h>
#include <thylacine/mmio_handle.h>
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

    // What nobody was told of goes back, the last one of each side.
    devmem_begin(&d, (struct ram_range){ start, end });
    TEST_ASSERT(!devmem_take_back(&d, start, PAGE_SIZE) && !devmem_take_back(&d, end, DEVMEM_FRAME), "nothing was given");
    TEST_ASSERT(devmem_place(&d, PAGE_SIZE) == start && devmem_place(&d, 3 * PAGE_SIZE) == start + 4 * PAGE_SIZE, "two small ones");
    TEST_ASSERT(devmem_place(&d, DEVMEM_FRAME) == end - DEVMEM_FRAME && devmem_place(&d, DEVMEM_FRAME) == end - 2 * DEVMEM_FRAME, "two frames");
    TEST_ASSERT(!devmem_take_back(&d, start, PAGE_SIZE) && !devmem_take_back(&d, end - DEVMEM_FRAME, DEVMEM_FRAME), "not the last one of its side");
    TEST_ASSERT(devmem_take_back(&d, start + 4 * PAGE_SIZE, 3 * PAGE_SIZE) && d.low == start + 4 * PAGE_SIZE && d.high == end - 2 * DEVMEM_FRAME, "the last small one");
    TEST_ASSERT(devmem_take_back(&d, end - 2 * DEVMEM_FRAME, DEVMEM_FRAME) && d.low == start + 4 * PAGE_SIZE && d.high == end - DEVMEM_FRAME, "the last frame");
    TEST_ASSERT(devmem_place(&d, 3 * PAGE_SIZE) == start + 4 * PAGE_SIZE && devmem_place(&d, DEVMEM_FRAME) == end - 2 * DEVMEM_FRAME, "they are there for the next ones");
}

void test_devmem_a_buffer_is_given_once(void) {
    if (!has_region()) return;
    const struct ram_range all = phys_map()->devices;
    const struct devmem_count before = devmem_counts();
    struct MemoryAccount *const mine = account_current();
    const u64 paid = account_used(mine, CLASS_ALLOC), free = phys_free_pages();
    paddr_t had[4] = { 0, 0, 0, 0 };
    u32 dirty = 0, elsewhere = 0, paying = 0;
    for (u32 i = 0; i < 4; i++) {       // two that a driver was told of, and two that nobody was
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
        if (i < 2) (void)kobj_dma_tell(k, NULL);
        kobj_dma_unref(k);
    }
    const struct devmem_count after = devmem_counts();
    TEST_EXPECT_EQ(elsewhere, 0u, "a buffer is not in one piece in the devices' memory");
    TEST_EXPECT_EQ(dirty, 0u, "a buffer has something in it");
    TEST_EXPECT_EQ(paying, 0u, "somebody pays for it");
    TEST_ASSERT(had[0] != had[1] && had[1] != had[2], "the next one has a place that a device may still go to");
    TEST_EXPECT_EQ(had[2], had[3], "one that nobody was told of is lost");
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
    const s64 said = sys_dma_map_for_proc(p, (u64)h, AT, VMA_PROT_RW);
    (void)sys_dma_map_for_proc(p, (u64)w, AT + PAGE_SIZE, VMA_PROT_RW);
    u64 kind[2] = { 9, 9 };
    for (u32 i = 0; i < 2; i++) {
        struct fault_info fi = { .vaddr = AT + i * PAGE_SIZE, .from_user = true, .is_write = true, .is_translation = true };
        if (userland_demand_page(p, &fi) == FAULT_HANDLED) kind[i] = (user_pte(p, fi.vaddr) >> 2) & 7u;
    }
    const s64 pa = (s64)kobj_dma_pa_at(plain, 0);
    drop(p);
    TEST_EXPECT_EQ(said, pa, "a driver does not get its buffer's address");
    TEST_EXPECT_EQ(kind[0], (u64)MAIR_IDX_NORMAL_NC, "a device's buffer is cacheable in its driver");
    TEST_EXPECT_EQ(kind[1], (u64)MAIR_IDX_NORMAL_WB, "a surface is not");
}

// Two programs: one with registers that the kernel does not know, so that telling it leaves a mark, and one
// without any, as the compositor is. A surface and a GPU's buffer have an address for the first one, on a board
// whose devices have no memory of their own. A buffer of theirs has one for both.
void test_devmem_who_learns_where_a_surface_lies(void) {
    const struct hw_window own = { 0x1000, PAGE_SIZE };
    const rights_t all = RIGHT_READ | RIGHT_WRITE | RIGHT_MAP;
    kobj_dma_unref(kobj_dma_create_weave(PAGE_SIZE, NULL));     // the slab of its record is there from now on
    const char *wrong = NULL;
    for (u32 n = 0; n < 6 && !wrong; n++) {
        const u32 kind = n / 2, windows = n % 2;
        const bool learns = kind == 0 || (windows && !devmem_rules());
        struct Proc *p = driver(&own, windows, MIB, 0);
        struct KObj_DMA *k = !p ? NULL : kind == 0 ? kobj_dma_create_for(p, PAGE_SIZE, NULL) : kind == 1 ? kobj_dma_create_weave(PAGE_SIZE, NULL) : kobj_dma_create_gpu_bo(PAGE_SIZE, NULL);
        if (!k) { wrong = "no program or no buffer"; if (p) drop(p); break; }
        p->caps |= CAP_HW_CREATE;
        const u64 left = devmem_counts().left;
        const s64 at = (s64)kobj_dma_pa_at(k, 0);
        kobj_dma_ref(k);
        const u64 h = (u64)handle_alloc(p, KOBJ_DMA, all, k);
        // The list goes to a program that is not this one, so no copy succeeds. The mark is made before it.
        const s64 list = sys_dma_segments_for_proc(p, h, AT, 64);
        const bool by_list = k->aside;
        const s64 map = sys_dma_map_for_proc(p, h, AT, VMA_PROT_RW);
        const bool by_map = k->aside, there = sys_burrow_detach_for_proc(p, AT, PAGE_SIZE) == 0;
        drop(p);
        kobj_dma_unref(k);
        if (list != -1 || by_list != learns) wrong = learns ? "the list does not tell an address" : "the list tells a surface's address";
        else if (map != (learns ? at : (s64)SYS_DMA_MAP_PA_SCATTERED) || by_map != learns) wrong = learns ? "the map does not tell an address" : "the map tells a surface's address";
        else if (!there) wrong = "it is not mapped";
        else if (devmem_counts().left - left != (learns ? PAGE_SIZE : 0)) wrong = learns ? "what a device may still go to is given out again" : "a surface that no device was sent to is lost";
    }
    TEST_ASSERT(!wrong, wrong);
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
    // Nobody was told, so the next one is the same, and empty again in all its parts.
    u32 dirty = 0;
    if (k) for (u64 i = 0; i < DEVMEM_FRAME; i += PAGE_SIZE) *(u64 *)pa_to_kva(at + i) = ~0ull;
    if (k) kobj_dma_unref(k);
    struct KObj_DMA *const next = k ? kobj_dma_create_for(mine, DEVMEM_FRAME, NULL) : NULL;
    const bool same = next && kobj_dma_pa_at(next, 0) == at;
    if (next) for (u64 i = 0; i < DEVMEM_FRAME; i += PAGE_SIZE) dirty += *(u64 *)pa_to_kva(at + i) != 0;
    if (next) kobj_dma_unref(next);
    drop(broad);
    drop(mine);
    TEST_ASSERT(!no && e[0] == -T_E_INVAL, "a program without an allowance of its own has a frame");
    TEST_ASSERT(!less && e[1] == -T_E_INVAL && !more && e[2] == -T_E_INVAL, "a piece of nearly that size is given");
    TEST_ASSERT(region ? whole && at % DEVMEM_FRAME == 0 : !k && e[3] == -T_E_INVAL, "the frame");
    TEST_ASSERT(!region || (same && dirty == 0), "a frame has something in it");
}

void test_devmem_a_device_may_outlive_its_driver(void) {
    static const struct { struct hw_window w[2]; u32 windows, functions; bool outlives, bare; const char *what; } is[] = {
        { .functions = 1, .what = "a PCI function goes on, or is no registers" },
        { .outlives = true, .bare = true, .what = "buffers and no registers: nobody stops the device" },
        { .w = { { 0x1000, PAGE_SIZE } }, .windows = 1, .outlives = true, .what = "registers that nobody knows are taken for virtio's" },
        { .w = { { 0x1000, PAGE_SIZE } }, .windows = 1, .functions = 1, .outlives = true, .what = "a PCI function beside them makes them known" },
        { .w = { { 0x1000, 0 } }, .windows = 1, .functions = 1, .what = "a window of nothing is registers" },
        { .w = { { 0x1000, 0 } }, .windows = 1, .outlives = true, .bare = true, .what = "a window of nothing is a device that can be stopped" },
    };
    TEST_ASSERT(!allowance_outlived(NULL) && !allowance_without_registers(NULL), "nobody");
    struct Proc *broad = proc_alloc();
    TEST_ASSERT(broad != NULL, "a program without an allowance");
    const bool trusted = !allowance_outlived(broad) && !allowance_without_registers(broad);
    drop(broad);
    TEST_ASSERT(trusted, "a program without an allowance is taken for one without registers");
    for (u32 i = 0; i < sizeof is / sizeof is[0]; i++) {
        struct Proc *p = driver(is[i].w, is[i].windows, PAGE_SIZE, is[i].functions);
        TEST_ASSERT(p != NULL, "a driver");
        const bool said = allowance_outlived(p), bare = allowance_without_registers(p);
        drop(p);
        TEST_ASSERT(said == is[i].outlives && bare == is[i].bare, is[i].what);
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
        const bool said = allowance_outlived(p) && !allowance_without_registers(p);
        drop(p);
        TEST_ASSERT(said == (n == 2), n == 2 ? "one window that is not virtio's is passed over" : "a virtio slot goes on");
    }
}

// Whatever kind it is, and whoever was told where it lies: nobody, a driver whose device the kernel
// stops, one whose device goes on, and one with buffers and no registers.
void test_devmem_its_pages_go_to_nobody_again(void) {
    const struct hw_window own = { 0x1000, PAGE_SIZE };
    struct Proc *const to[4] = { NULL, driver(NULL, 0, MIB, 1), driver(&own, 1, MIB, 0), driver(NULL, 0, MIB, 0) };
    TEST_ASSERT(to[1] != NULL && to[2] != NULL && to[3] != NULL, "three drivers");
    struct MemoryAccount *const mine = account_current();
    const u64 size = 16 * PAGE_SIZE;
    kobj_dma_unref(kobj_dma_create_weave(size, NULL));      // the slab of its record is there from now on
    u64 ledger = 0;
    u32 whole = 0;
    const char *wrong = test_ledger_settled(&ledger, &whole) ? NULL : "premise: the accounts and the pool count the same pages";
    for (u32 i = 0; i < 12 && !wrong; i++) {
        const u32 kind = i / 4, who = i % 4;
        const u64 free = phys_free_pages(), paid = account_used(mine, CLASS_ALLOC);
        const u32 pool = test_pool_own();
        const struct devmem_count before = devmem_counts();
        struct KObj_DMA *k = kind == 0 ? kobj_dma_create_for(to[2], size, NULL) : kind == 1 ? kobj_dma_create_weave(size, NULL) : kobj_dma_create_gpu_bo(size, NULL);
        const bool uncached = k && k->uncached, told = k && who && kobj_dma_tell(k, to[who]);
        kobj_dma_unref(k);
        const struct devmem_count after = devmem_counts();
        const u64 gone = who >= 2 || (uncached && who) ? size : 0;
        if (!k || told != (who != 0)) wrong = "no buffer, or its address may not be told";
        else if (after.left - before.left != gone) wrong = gone ? "what a device may still go to is not counted" : "what no device goes to is lost";
        // A piece of the region begins on a multiple of its size, and what is before it stays taken.
        else if (after.given - before.given < gone || after.given - before.given >= gone + (uncached ? size : 1)) wrong = "what was given out is not counted right";
        else if (free - phys_free_pages() != (uncached ? 0 : gone / PAGE_SIZE)) wrong = gone ? "pages that a device may still go to are given out again" : "pages that no device goes to are lost";
        else if (account_used(mine, CLASS_ALLOC) != paid) wrong = "somebody goes on paying";
        // Of these only a GPU buffer that nobody has paid for beforehand is in the pool.
        else if (test_pool_own() - pool != (kind == 2 ? gone / PAGE_SIZE : 0)) wrong = gone ? "the pool has room for pages that nobody gets" : "the pool goes on counting pages it has back";
        else if (!test_ledger_settled(&ledger, &whole)) wrong = "the accounts and the pool no longer count the same pages";
    }
    for (u32 i = 1; i < 4; i++) drop(to[i]);
    TEST_ASSERT(!wrong, wrong);
}

// As if for one more buffer.
static enum devmem_mark marks(u64 bytes) {
    bool is = false;
    const enum devmem_mark m = devmem_mark(&is, bytes);
    return is == (m == DEVMEM_FIRST) ? m : DEVMEM_BEFORE;
}

// Nobody was told anything by a call that fails.
void test_devmem_a_map_that_fails_tells_nobody(void) {
    const struct hw_window own = { 0x1000, PAGE_SIZE };
    struct Proc *p = driver(&own, 1, MIB, 0);
    struct KObj_DMA *k[3] = { 0 };
    for (u32 i = 0; i < 3; i++) k[i] = kobj_dma_create_for(p, PAGE_SIZE, NULL);
    TEST_ASSERT(p && k[0] && k[1] && k[2], "a driver and three buffers");
    p->caps |= CAP_HW_CREATE;
    const struct devmem_count before = devmem_counts();
    s64 map[5];
    bool mark[5];
    hidx_t h[3];
    for (u32 i = 0; i < 3; i++) h[i] = handle_alloc(p, KOBJ_DMA, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP, k[i]);
    for (u32 i = 0; i < 3; i++) {       // the second one where the first one is, and then beside it
        map[i] = sys_dma_map_for_proc(p, (u64)h[i > 0], AT + (i / 2) * PAGE_SIZE, VMA_PROT_RW);
        mark[i] = k[i > 0]->aside;
    }
    const u32 budget = p->as->page_budget;
    for (u32 i = 3; i < 5; i++) {       // the third one where it takes page tables of its own: without room for one, and with
        p->as->page_budget = i == 3 ? p->as->page_count : budget;
        map[i] = sys_dma_map_for_proc(p, (u64)h[2], AT + (1ull << 30), VMA_PROT_RW);
        mark[i] = k[2]->aside;
    }
    const u64 given = devmem_counts().given - before.given;
    const bool rules = devmem_rules();
    drop(p);
    TEST_ASSERT(map[0] >= 0 && mark[0], "a buffer whose address was told is not marked");
    TEST_ASSERT(map[1] == -1 && !mark[1], "a buffer whose address nobody was told is marked");
    TEST_ASSERT(map[2] >= 0 && mark[2] && given == (rules ? 0 : 3 * PAGE_SIZE), "the refused call has left something");
    TEST_ASSERT(map[3] == -T_E_NOMEM && !mark[3], "a buffer is marked that found no room for a page table");
    TEST_ASSERT(map[4] >= 0 && mark[4], "with room for it the same buffer is mapped and told");
}

// Where devices have no memory of their own there is a bound as well, over what is alive and what is lost.
void test_devmem_only_so_much_is_told(void) {
    const struct hw_window own = { 0x1000, PAGE_SIZE };
    const struct test_retained claims = test_retained_now();
    struct Proc *stops = driver(NULL, 0, MIB, 1), *goes_on = driver(&own, 1, MIB, 0);
    kobj_dma_unref(kobj_dma_create_gpu_bo(PAGE_SIZE, NULL));    // the slab of its record is there from now on
    struct MemoryAccount *const mine = account_current();
    const u64 alive = kobj_dma_live_count(), paid = account_used(mine, CLASS_ALLOC);
    struct KObj_DMA *early = kobj_dma_create_gpu_bo(PAGE_SIZE, NULL), *k = kobj_dma_create_gpu_bo(PAGE_SIZE, NULL);
    TEST_ASSERT(stops && goes_on && early && k, "two drivers and two buffers");
    goes_on->caps |= CAP_HW_CREATE;
    kobj_dma_ref(k);
    const hidx_t h = handle_alloc(goes_on, KOBJ_DMA, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP, k);
    const bool everywhere = !devmem_rules(), first = kobj_dma_tell(early, goes_on);
    u64 taken = 0;
    for (u64 part = DEVICES_SIZE; part >= PAGE_SIZE; part /= 2)
        while (taken <= DEVICES_SIZE && marks(part) == DEVMEM_FIRST) taken += part;
    const u64 given = devmem_counts().given;
    const bool again = kobj_dma_tell(early, goes_on), harmless = kobj_dma_tell(k, stops), late = kobj_dma_tell(k, goes_on);
    const s64 map = everywhere ? sys_dma_map_for_proc(goes_on, (u64)h, AT, VMA_PROT_RW) : -T_E_NOMEM;
    const s64 list = everywhere ? sys_dma_segments_for_proc(goes_on, (u64)h, AT, 64) : -T_E_NOMEM;
    const bool aside = k->aside;
    devmem_unmark_for_test(PAGE_SIZE);
    const bool last = kobj_dma_tell(k, goes_on), full = marks(PAGE_SIZE) == DEVMEM_NO_ROOM;
    const s64 mapped = everywhere ? sys_dma_map_for_proc(goes_on, (u64)h, AT, VMA_PROT_RW) : 0;
    devmem_unmark_for_test(taken - PAGE_SIZE);
    drop(stops);
    drop(goes_on);
    kobj_dma_unref(early);
    kobj_dma_unref(k);
    TEST_ASSERT(kobj_dma_live_count() == alive && account_used(mine, CLASS_ALLOC) == paid, "the refused map keeps the buffer, or its price");
    TEST_ASSERT(test_retained_same(&claims), "the refused map goes on claiming the buffer");
    TEST_ASSERT(first && !everywhere == (given > DEVICES_SIZE) && given >= DEVICES_SIZE, "as much as the devices' memory is may be told");
    TEST_ASSERT(again && harmless, "what was told already, and a device that can be stopped, cost nothing");
    TEST_ASSERT(!late && !aside, "an address too many is told");
    TEST_ASSERT(map == -T_E_NOMEM && list == -T_E_NOMEM, "and by the calls");
    TEST_ASSERT(last && full && mapped >= 0, "one page of room is not enough for a page, or the refused call has left something");
}

// A board whose limited buses leave no place for such memory: there a buffer comes from nowhere.
void test_devmem_no_room_is_no_buffer(void) {
    int e = 1;
    const enum ram_devices was = phys_devices_for_test(RAM_DEVICES_NO_ROOM);
    struct KObj_DMA *plain = kobj_dma_create(PAGE_SIZE, &e), *weave = kobj_dma_create_weave(PAGE_SIZE, NULL);
    (void)phys_devices_for_test(was);
    const bool none = !plain, surface = weave != NULL;
    kobj_dma_unref(plain);
    kobj_dma_unref(weave);
    TEST_ASSERT(none && e == -T_E_NOMEM, "a buffer lies where its device may not reach");
    TEST_ASSERT(surface, "a surface, to which no device goes, is refused");
}

static bool begins(const struct cons_diag_line *l, const u8 *bytes, const char *with) {
    u32 i = 0;
    while (with[i] && i < l->len && bytes[i] == (u8)with[i]) i++;
    return !with[i];
}

void test_devmem_says_who_and_how_much(void) {
    static const struct { const char *who[3], *line; } is[] = {
        { { "one" }, "devices: one leaves 4 KiB behind that a device may still go to; " },
        { { "one", "one" }, "devices: one leaves 8 KiB behind" },
        { { "one", "two", "one" }, "devices: one and others leave 12 KiB behind" },
        { { "" }, "devices: the kernel leaves 4 KiB behind" },
    };
    u8 bytes[224];
    struct cons_diag_line l;
    devmem_say();
    cons_diag_line_init(&l, bytes, sizeof bytes);
    (void)devmem_say_into(&l);
    for (u32 i = 0; i < sizeof is / sizeof is[0]; i++) {
        for (u32 j = 0; j < 3 && is[i].who[j]; j++) {
            TEST_ASSERT(devmem_rules() || marks(PAGE_SIZE) == DEVMEM_FIRST, "room for a page");
            devmem_left_behind(is[i].who[j], PAGE_SIZE);
        }
        cons_diag_line_init(&l, bytes, sizeof bytes);
        const bool said = devmem_say_into(&l), right = begins(&l, bytes, is[i].line);
        TEST_ASSERT(said && right, is[i].line);
        TEST_ASSERT(!devmem_say_into(&l), "it is said twice");
    }
}

// Under the name of the program that was told of it first.
void test_devmem_lost_under_the_name_of_who_was_told(void) {
    const struct hw_window own = { 0x1000, PAGE_SIZE };
    struct Proc *p[2] = { driver(&own, 1, MIB, 0), driver(&own, 1, MIB, 0) };
    TEST_ASSERT(p[0] && p[1], "two drivers");
    static const char *const names[2] = { "first-driver", "second-driver" };
    for (u32 i = 0; i < 2; i++)
        for (u32 j = 0; j < sizeof p[i]->name && (j == 0 || names[i][j - 1]); j++) p[i]->name[j] = names[i][j];
    u8 bytes[224];
    struct cons_diag_line l;
    devmem_say();
    cons_diag_line_init(&l, bytes, sizeof bytes);
    (void)devmem_say_into(&l);
    struct KObj_DMA *k = kobj_dma_create_for(p[0], PAGE_SIZE, NULL);
    const bool told = k && kobj_dma_tell(k, p[0]) && kobj_dma_tell(k, p[1]);
    kobj_dma_unref(k);
    cons_diag_line_init(&l, bytes, sizeof bytes);
    const bool said = devmem_say_into(&l), right = begins(&l, bytes, "devices: first-driver leaves 4 KiB behind");
    drop(p[0]);
    drop(p[1]);
    TEST_ASSERT(told && said && right, "a buffer is lost under another name than that of the first who was told");
}

// A driver that gives its registers back can stop its device no more, and its buffers may go next.
void test_devmem_registers_that_go_stop_their_device(void) {
    struct virtio_mmio_dev *const d = test_virtio_device(VIRTIO_DEVICE_ID_INPUT, "thylacine.virtio-input");
    if (!d) return;
    struct KObj_MMIO *k = kobj_mmio_create((u64)d->pa & ~(u64)(PAGE_SIZE - 1), PAGE_SIZE, NULL);
    TEST_ASSERT(k != NULL, "its registers");
    virtio_add_status(d, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);
    kobj_mmio_ref(k);
    kobj_mmio_unref(k);
    const u32 held = virtio_get_status(d);
    kobj_mmio_unref(k);
    const u32 gone = virtio_get_status(d);
    TEST_EXPECT_EQ(held, (u32)(VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER), "a device is stopped while somebody has its registers");
    TEST_EXPECT_EQ(gone, 0u, "a device goes on without a driver");
}

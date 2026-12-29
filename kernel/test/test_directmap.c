// P3-Bb: kernel direct map + vmalloc tests.
//
// Among them:
//
//   directmap.kva_round_trip
//     Verify pa_to_kva ↔ kva_to_pa is a bijection over physical memory
//     addresses (both arithmetic identity and round-trip through the
//     allocator).
//
//   directmap.alloc_through_directmap
//     Allocate via kpage_alloc and kmem_cache_alloc; verify the returned
//     pointer is in the direct-map range (>= KERNEL_DIRECT_MAP_BASE) and
//     that writes/reads through it work (proves the TTBR1 direct map is
//     live and kernel can dereference KVAs).
//
//   directmap.vmalloc_mmio_smoke
//     Map a page of a device's registers: in the vmalloc range, that page, and as a
//     device's.
//
//   directmap.two_cpus_map_at_once
//     Two CPUs that map at once get two places.
//
//   directmap.scratch_page_changes_hands
//     The page through which the direct map's tables were written before it was there:
//     two frames written through it, one right behind the other, each have their own.

#include "test.h"

#include "../../arch/arm64/gic.h"
#include "../../arch/arm64/kaslr.h"
#include "../../arch/arm64/mmu.h"
#include "../../arch/arm64/sections.h"
#include "../../arch/arm64/timer.h"
#include "../../arch/arm64/uart.h"

#include <thylacine/dtb.h>
#include <thylacine/extinction.h>
#include <thylacine/mmio_handle.h>
#include <thylacine/page.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/spinlock.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

#include "../../mm/phys.h"

void test_directmap_kva_round_trip(void) {
    // Arithmetic identity: pa | KERNEL_DIRECT_MAP_BASE → kva; kva &
    // ~KERNEL_DIRECT_MAP_BASE → pa. Verify across a representative
    // PA range (1 GiB, 2 GiB, 4 GiB-1, page-aligned values).
    paddr_t pas[] = {
        0x40000000ull,                  // 1 GiB (RAM start on QEMU virt)
        0x40001000ull,                  // 1 GiB + 1 page
        0x80000000ull,                  // 2 GiB
        0xBFFFF000ull,                  // ~3 GiB
    };

    for (unsigned i = 0; i < sizeof(pas) / sizeof(pas[0]); i++) {
        paddr_t pa = pas[i];
        void   *kva = pa_to_kva(pa);
        paddr_t pa2 = kva_to_pa(kva);

        TEST_EXPECT_EQ(pa, pa2,
            "pa_to_kva → kva_to_pa is not the identity");
        TEST_ASSERT(((u64)(uintptr_t)kva & KERNEL_DIRECT_MAP_BASE) == KERNEL_DIRECT_MAP_BASE,
            "pa_to_kva did not set KERNEL_DIRECT_MAP_BASE bits");
    }
}

void test_directmap_alloc_through_directmap(void) {
    // kpage_alloc returns a direct-map KVA. Write a sentinel value;
    // read it back; verify it survives. This implicitly verifies the
    // TTBR1 direct-map L1 block PTE is live (the dereference would
    // page-fault otherwise).
    //
    // KP_ZERO ensures the page starts zeroed, so our write sees a
    // distinguishable value (not pre-existing garbage that happens to
    // match the sentinel).
    void *p = kpage_alloc(KP_ZERO);
    TEST_ASSERT(p != NULL, "kpage_alloc failed");
    TEST_ASSERT(((u64)(uintptr_t)p & KERNEL_DIRECT_MAP_BASE) == KERNEL_DIRECT_MAP_BASE,
        "kpage_alloc did not return a direct-map KVA");

    // Write + read sentinel.
    volatile u64 *q = (volatile u64 *)p;
    const u64 sentinel = 0x1EC0DED2E5A113D7ULL;
    q[0] = sentinel;
    q[1] = ~sentinel;
    TEST_EXPECT_EQ(q[0], sentinel,
        "direct-map write/read mismatch (sentinel)");
    TEST_EXPECT_EQ(q[1], ~sentinel,
        "direct-map write/read mismatch (inverse)");

    kpage_free(p);
}

static bool translates(const void *va, bool write, u64 *par) {
    *par = mmu_translate_for_test(va, write);
    return (*par & 1u) == 0;
}

#define PAR_PA    0x0000fffffffff000ull
#define PAR_ATTR  (0xffull << 56)
#define PAR_ATTR_NC (0x44ull << 56)
#define PAR_KIND  (PAR_ATTR | (3ull << 7))
#define TWO_MIB   0x200000ull

// A page of the interrupt controller's, mapped once more. Nothing gives such a mapping back.
void test_directmap_vmalloc_mmio_smoke(void) {
    const paddr_t pa = gic_dist_pa();
    void *const va = mmu_map_mmio(pa, PAGE_SIZE);
    TEST_ASSERT((u64)(uintptr_t)va >= VMALLOC_BASE && (u64)(uintptr_t)va < VMALLOC_BASE + (1ull << 22),
        "mmu_map_mmio returned an address outside the 4 MiB MMIO vmalloc window");
    u64 par;
    TEST_ASSERT(translates(va, true, &par) && (par & PAR_PA) == pa && (par & PAR_ATTR) == 0,
        "the page is not mapped there as a device's");
}

// A driver's claim of a PCI function maps registers on whatever CPU it runs. Two that map at
// once get two places, each with what it asked for. First one of them comes while the other is
// at it, which the lock says that is held here: it has to wait, whether or not the two would
// ever meet by themselves.
#define MAPS 24u
#define MAPS_WAIT_NS 50000000ull
#define MAPS_HOLD_NS 2000000ull
static struct { u32 turn[2]; void *va[2][MAPS]; bool held, asks, has, exited; } g_maps;

static bool map_sees(const bool *what, u64 ns) {
    struct test_limit since = test_limit(ns);
    while (!__atomic_load_n(what, __ATOMIC_SEQ_CST)) if (!test_limit_left(&since)) return false;
    return true;
}

static void map_in_turn(u32 me) {
    for (u32 i = 0; i < MAPS; i++) {
        __atomic_store_n(&g_maps.turn[me], i + 1u, __ATOMIC_SEQ_CST);
        struct test_limit since = test_limit(MAPS_WAIT_NS);
        while (__atomic_load_n(&g_maps.turn[1u - me], __ATOMIC_SEQ_CST) < i + 1u && test_limit_left(&since)) { }
        g_maps.va[me][i] = mmu_map_mmio(gic_dist_pa() + me * PAGE_SIZE, PAGE_SIZE);
    }
}

static void map_peer(void *arg) {
    (void)arg;
    if (map_sees(&g_maps.held, TEST_YIELD_BUDGET_NS)) {
        __atomic_store_n(&g_maps.asks, true, __ATOMIC_SEQ_CST);
        (void)mmu_map_mmio(gic_dist_pa(), PAGE_SIZE);
        __atomic_store_n(&g_maps.has, true, __ATOMIC_SEQ_CST);
    }
    map_in_turn(1);
    test_kthread_park_terminal(&g_maps.exited);
}

void test_directmap_two_cpus_map_at_once(void) {
    if (!test_requires(smp_cpu_online_count() >= 2u, "thylacine.smp", 0, true, "one CPU is online")) return;
    g_maps.turn[0] = g_maps.turn[1] = 0;
    g_maps.held = g_maps.asks = g_maps.has = g_maps.exited = false;
    struct Thread *const t = test_kthread_create_with_arg(map_peer, NULL);
    TEST_ASSERT(t != NULL, "the other mapper");
    const unsigned peer = (smp_cpu_idx_self() + 1u) % smp_cpu_count();
    ready_on(peer, t);
    (void)gic_send_ipi(peer, IPI_RESCHED);
    irq_state_t s = spin_lock_irqsave(mmu_vmalloc_lock_for_test());
    __atomic_store_n(&g_maps.held, true, __ATOMIC_SEQ_CST);
    const bool asked = map_sees(&g_maps.asks, TEST_YIELD_BUDGET_NS), early = map_sees(&g_maps.has, MAPS_HOLD_NS);
    spin_unlock_irqrestore(mmu_vmalloc_lock_for_test(), s);
    const bool then = map_sees(&g_maps.has, TEST_YIELD_BUDGET_NS);
    map_in_turn(0);
    TEST_ASSERT(test_kthread_join_free(t, &g_maps.exited), "the other mapper ends");
    TEST_ASSERT(asked, "premise: the other one came to map");
    TEST_ASSERT(!early, "it mapped while this one was at it");
    TEST_ASSERT(then, "it never did, though this one was done");
    u32 wrong = 0;
    for (u32 me = 0; me < 2u; me++)
        for (u32 i = 0; i < MAPS; i++) {
            u64 par;
            wrong += !translates(g_maps.va[me][i], false, &par) || (par & PAR_PA) != gic_dist_pa() + me * PAGE_SIZE;
        }
    TEST_EXPECT_EQ(wrong, 0u, "one has the other's registers at its place");
    void *const *const va = &g_maps.va[0][0];
    for (u32 i = 0; i < 2u * MAPS; i++)
        for (u32 j = 0; j < i; j++) wrong += va[i] == va[j];
    TEST_EXPECT_EQ(wrong, 0u, "one place was given twice");
}

// Registers that begin inside a page are mapped with it, and memory is nobody's registers.
void test_directmap_registers_inside_a_page(void) {
    volatile void *const va = kobj_mmio_map_kernel(gic_dist_pa() + 0x18, 56);
    u64 par;
    TEST_ASSERT(va != NULL && ((uintptr_t)va & (PAGE_SIZE - 1)) == 0x18, "they are not at their place in the page");
    TEST_ASSERT(translates((const void *)(uintptr_t)va, false, &par) && (par & PAR_PA) == gic_dist_pa(), "another page is mapped");
    void *const page = kpage_alloc(KP_ZERO);
    TEST_ASSERT(page != NULL, "a page");
    volatile void *const over = kobj_mmio_map_kernel(kva_to_pa(page), 8);
    kpage_free(page);
    TEST_ASSERT(over == NULL, "a page of memory is mapped as registers");
}

static paddr_t image_end(void) {
    return ((paddr_t)kaslr_kernel_pa_end() + PAGE_SIZE - 1) & ~(paddr_t)(PAGE_SIZE - 1);
}

// The direct map is the board's map of memory and no other address, for the CPU may read
// ahead in what is Normal memory; and it is in blocks wherever a block says that. The
// image's own pages are the next test's.
void test_directmap_is_the_map(void) {
    const struct ram_map *ram = phys_map();
    const paddr_t image = kaslr_kernel_pa_start(), behind = image_end();
    paddr_t base = 0, end = 0;
    phys_zone_bounds(&base, &end);
    TEST_ASSERT(end > base, "phys_zone_bounds returned an empty zone");

    unsigned blocks = 0, edges = 0, outside = 0, paged = 0, wrong = 0, astray = 0;
    for (paddr_t at = 0; at < end + (1ull << 30); at += TWO_MIB) {
        const bool kernel = at < behind && image < at + TWO_MIB;
        const bool whole = !kernel && ram_covers(ram, at, TWO_MIB) && !ram_meets_nomap(ram, at, TWO_MIB);
        const bool nothing = !kernel && !ram_touches(ram, at, TWO_MIB);
        if (whole) blocks++;
        else if (nothing) outside++;
        else edges++;
        if (whole && mmu_directmap_is_pagemapped(at)) paged++;
        // Of a block its ends; where the memory has an edge, every page.
        for (u64 off = 0; off < TWO_MIB; off += whole || nothing ? TWO_MIB - PAGE_SIZE : PAGE_SIZE) {
            const paddr_t pa = at + off;
            u64 par;
            if (pa >= image && pa < behind) continue;
            const bool there = translates(pa_to_kva(pa), true, &par);
            if (there != ram_is_mapped(ram, pa)) wrong++;
            else if (there && ((par & PAR_PA) != pa || (par & PAR_ATTR) != (pa >= ram->devices.start && pa < ram->devices.end ? PAR_ATTR_NC : PAR_ATTR))) astray++;
        }
    }
    TEST_ASSERT(blocks != 0 && edges != 0 && outside != 0, "the sweep met no whole block, no edge or nothing outside");
    TEST_EXPECT_EQ(wrong, 0u, "a page of the direct map is not what the map of memory says");
    TEST_EXPECT_EQ(astray, 0u, "a page of the direct map leads elsewhere or is no cached memory");
    TEST_EXPECT_EQ(paged, 0u, "2 MiB of memory with nothing special in it are mapped page by page");
    TEST_ASSERT(mmu_directmap_is_pagemapped(image), "the kernel's image is not mapped page by page");
}

// The image has a mapping of its own and one in the direct map, from two sets of tables.
// Over the kernel's whole window: the first has the image and nothing else in it, says for
// every page where it leads and whether it can be written, and the second says the same.
void test_directmap_image_is_alike_in_both(void) {
    const u64 window = 1ull << KASLR_ALIGN_BITS, slide = kaslr_get_offset();
    const u64 text = (u64)(uintptr_t)_kernel_start, ro_end = (u64)(uintptr_t)_rodata_end;
    const u64 va0 = text & ~(TWO_MIB - 1u);
    const paddr_t pa0 = kaslr_kernel_pa_start() & ~(paddr_t)(TWO_MIB - 1u);
    const u64 behind = text + (image_end() - kaslr_kernel_pa_start());

    TEST_ASSERT(slide != 0 && (slide & (window - 1u)) == 0, "the kernel's base is not a step of the slide");
    unsigned there = 0, holes = 0, more = 0, astray = 0, loose = 0, apart = 0;
    for (u64 at = 0; at < window; at += PAGE_SIZE) {
        const u64 va = va0 + at;
        u64 rd, ard, unused;
        const bool r = translates((const void *)(uintptr_t)va, false, &rd);
        const bool w = translates((const void *)(uintptr_t)va, true, &unused);
        if (va < text || va >= behind) {
            more += r;
            continue;
        }
        if (!r) {
            holes++;
        } else {
            there++;
            if ((rd & PAR_PA) != pa0 + at) astray++;
            if (w != (va >= ro_end)) loose++;
        }
        const void *alias = pa_to_kva(pa0 + at);
        const bool ar = translates(alias, false, &ard), aw = translates(alias, true, &unused);
        if (r != ar || w != aw || (r && ((rd ^ ard) & (PAR_PA | PAR_KIND)) != 0)) apart++;
    }
    TEST_EXPECT_EQ(astray, 0u, "a page of the kernel's window leads to another page");
    TEST_EXPECT_EQ(loose, 0u, "a page of the kernel's window can be written and must not be, or the reverse");
    TEST_EXPECT_EQ(apart, 0u, "the image's mapping and the direct map differ over the image");
    TEST_EXPECT_EQ(more, 0u, "a page beside the image is in the image's mapping");
    // The guards: the boot stack's, one for each other CPU's boot stack and for cpu0's idle stack,
    // and one for each overflow stack.
    TEST_EXPECT_EQ(holes, 1u + (DTB_MAX_CPUS - 1u) + 1u + DTB_MAX_CPUS, "a page of the image is missing, or a guard is there");
    TEST_EXPECT_EQ(there + holes, (unsigned)((behind - text) / PAGE_SIZE), "the image is longer than the kernel's window");
}

// The boot CPU writes the direct map's tables through one page of the vmalloc range that
// leads to one frame after the other. A translation kept from the frame before would put
// the next table over it.
void test_directmap_scratch_page_changes_hands(void) {
    enum { FRAMES = 3 };
    u64 *kva[FRAMES];
    paddr_t pa[FRAMES];
    for (u32 i = 0; i < FRAMES; i++) {
        kva[i] = kpage_alloc(KP_ZERO);
        TEST_ASSERT(kva[i] != NULL, "kpage_alloc failed");
        pa[i] = kva_to_pa(kva[i]);
    }
    const void *const scratch = mmu_scratch_fill_for_test(pa, FRAMES);
    unsigned wrong = 0;
    for (u32 i = 0; i < FRAMES; i++)
        for (u32 j = 0; j < PAGE_SIZE / sizeof(u64); j++) wrong += kva[i][j] != pa[i] + j;
    u64 par;
    const bool left = translates(scratch, false, &par);
    for (u32 i = 0; i < FRAMES; i++) kpage_free(kva[i]);
    TEST_EXPECT_EQ(wrong, 0u, "a frame has not what was written to it through the scratch page");
    TEST_ASSERT(!left, "the scratch page still leads somewhere");
}

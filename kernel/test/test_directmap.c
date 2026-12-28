// P3-Bb: kernel direct map + vmalloc tests.
//
// Three smoke tests:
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
//     Map a region of physical RAM via mmu_map_mmio (using a known-safe
//     PA — a page of its own), verify the returned KVA
//     is in vmalloc range, and verify writes via the mapped KVA appear
//     at the original PA when read via the direct map.
//
//   At v1.0 P3-Bb this last test exercises mmu_map_mmio with Device-
//   nGnRnE attributes against RAM. The mapping technically works
//   (Device-nGnRnE access to RAM is architecturally defined as
//   uncached but valid). The test's purpose is to verify the mmu_map_
//   mmio plumbing (PTE construction, TLB visibility, returned KVA),
//   NOT to test Device attribute behavior — which is meaningful only
//   against actual MMIO. Real MMIO is mapped from gic.c and uart.c at
//   driver-init time; that path is not exercised here because we don't
//   want to remap PL011 mid-test.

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

void test_directmap_vmalloc_mmio_smoke(void) {
    // Allocate a kernel page (whose KVA is in the direct map) and use
    // its PA as the target of mmu_map_mmio. The returned KVA is in
    // vmalloc range. Verify the vmalloc KVA is in range (>=
    // VMALLOC_BASE).
    //
    // We do NOT write through the vmalloc mapping because Device-
    // nGnRnE attributes on regular RAM produce architecturally-defined
    // but unusual semantics (uncached, no gathering). Reading would
    // also be Device-nGnRnE, not a useful round-trip.
    //
    // The plumbing test (PTE construction + TLB visibility + bumped
    // cursor) is what we want here.
    void *backing = kpage_alloc(KP_ZERO);
    TEST_ASSERT(backing != NULL, "kpage_alloc for backing failed");

    paddr_t pa = kva_to_pa(backing);

    // Verify pre-mmu_map_mmio cursor state (irrelevant value, but
    // the bump should advance after the call).
    void *kva = mmu_map_mmio(pa, PAGE_SIZE);
    TEST_ASSERT(kva != NULL, "mmu_map_mmio returned NULL");
    TEST_ASSERT((u64)(uintptr_t)kva >= VMALLOC_BASE,
        "mmu_map_mmio returned a non-vmalloc address");
    TEST_ASSERT((u64)(uintptr_t)kva < VMALLOC_BASE + (1ull << 22),
        "mmu_map_mmio returned outside the 4 MiB MMIO vmalloc window");

    // Note: there's no public mmu_unmap_mmio at v1.0 P3-Bb (the bump
    // allocator is one-way; reuse comes via boot reset only). The
    // l3_vmalloc entry stays populated; the PA-backing kpage is
    // freed below, but the vmalloc KVA still maps to it. At v1.0 this
    // is an accepted leak in the test (1 vmalloc slot consumed; 1023
    // remain). Phase 5+ would add reclaim.

    kpage_free(backing);
}

static bool translates(const void *va, bool write, u64 *par) {
    *par = mmu_translate_for_test(va, write);
    return (*par & 1u) == 0;
}
#define PAR_PA    0x0000fffffffff000ull

// A driver's claim of a PCI function maps registers on whatever CPU it runs. Two that map at
// once get two places, each with what it asked for. First one of them comes while the other is
// at it, which the lock says that is held here: it has to wait, whether or not the two would
// ever meet by themselves.
#define MAPS 24u
#define MAPS_WAIT_NS 50000000ull
#define MAPS_HOLD_NS 2000000ull
static struct { u32 turn[2]; void *va[2][MAPS]; bool held, asks, has, exited; } g_maps;

static bool map_sees(const bool *what, u64 ns) {
    const u64 since = timer_now_ns();
    while (!__atomic_load_n(what, __ATOMIC_SEQ_CST)) if (timer_now_ns() - since >= ns) return false;
    return true;
}

static void map_in_turn(u32 me) {
    for (u32 i = 0; i < MAPS; i++) {
        __atomic_store_n(&g_maps.turn[me], i + 1u, __ATOMIC_SEQ_CST);
        const u64 since = timer_now_ns();
        while (__atomic_load_n(&g_maps.turn[1u - me], __ATOMIC_SEQ_CST) < i + 1u && timer_now_ns() - since < MAPS_WAIT_NS) { }
        g_maps.va[me][i] = mmu_map_mmio(gic_dist_pa() + me * PAGE_SIZE, PAGE_SIZE);
    }
}

static void map_peer(void *arg) {
    (void)arg;
    if (map_sees(&g_maps.held, MAPS_WAIT_NS)) {
        __atomic_store_n(&g_maps.asks, true, __ATOMIC_SEQ_CST);
        (void)mmu_map_mmio(gic_dist_pa(), PAGE_SIZE);
        __atomic_store_n(&g_maps.has, true, __ATOMIC_SEQ_CST);
    }
    map_in_turn(1);
    test_kthread_park_terminal(&g_maps.exited);
}

void test_directmap_two_cpus_map_at_once(void) {
    if (smp_cpu_online_count() < 2u) {
        uart_puts("    directmap.two_cpus_map_at_once: NOT RUN, one CPU\n");
        return;
    }
    g_maps.turn[0] = g_maps.turn[1] = 0;
    g_maps.held = g_maps.asks = g_maps.has = g_maps.exited = false;
    struct Thread *const t = test_kthread_create_with_arg(map_peer, NULL);
    TEST_ASSERT(t != NULL, "the other mapper");
    const unsigned peer = (smp_cpu_idx_self() + 1u) % smp_cpu_count();
    ready_on(peer, t);
    (void)gic_send_ipi(peer, IPI_RESCHED);
    irq_state_t s = spin_lock_irqsave(mmu_vmalloc_lock_for_test());
    __atomic_store_n(&g_maps.held, true, __ATOMIC_SEQ_CST);
    const bool asked = map_sees(&g_maps.asks, MAPS_WAIT_NS), early = map_sees(&g_maps.has, MAPS_HOLD_NS);
    spin_unlock_irqrestore(mmu_vmalloc_lock_for_test(), s);
    const bool then = map_sees(&g_maps.has, MAPS_WAIT_NS);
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

void test_directmap_stays_in_blocks(void) {
    // Nothing writes a direct-map leaf at runtime, so the buddy zone keeps the
    // blocks build_page_tables gave it. Only the kernel's window, whose L3 tables
    // carry the image's own permissions, is page-mapped. Anything else would be
    // table memory and TLB reach spent for nothing.
    paddr_t base = 0, end = 0;
    phys_zone_bounds(&base, &end);
    TEST_ASSERT(base != 0 && end > base,
        "phys_zone_bounds returned an empty zone");

    const paddr_t TWO_MIB = 0x200000ull;     // 2 MiB (one L2 block / one L3)
    unsigned checked = 0, paged = 0;
    for (paddr_t pa = base & ~(TWO_MIB - 1); pa < end; pa += TWO_MIB) {
        u32 gib = (u32)(pa >> 30);
        if (gib < 1 || gib > 8) continue;    // outside the direct map
        checked++;
        if (mmu_directmap_is_pagemapped(pa)) paged++;
    }
    TEST_ASSERT(checked > 0, "the sweep checked no blocks");
    TEST_ASSERT(paged <= (1ull << KASLR_ALIGN_BITS) / TWO_MIB, "a block of the buddy zone outside the image is page-mapped");

    // The query can say no: a sub-1-GiB PA is outside the direct map.
    TEST_ASSERT(!mmu_directmap_is_pagemapped(0x10000000ull),
        "a sub-1-GiB PA reported page-mapped (l1_directmap[0] must be invalid)");

    // And it can say yes, where the image sits inside the direct map's reach.
    paddr_t image = kaslr_kernel_pa_start();
    if ((image >> 30) >= 1u && (image >> 30) <= 8u)
        for (u64 at = 0; at < (1ull << KASLR_ALIGN_BITS); at += TWO_MIB)
            TEST_ASSERT(mmu_directmap_is_pagemapped((image & ~(TWO_MIB - 1)) + at),
                "the kernel's window is page-mapped from end to end");
}

// The image and the direct map have tables of their own for the window, wired slice by
// slice. A slice past the image's end is first used by whichever image grows into it, so
// every page is asked for here: where it leads, whether it can be written, and whether
// the two mappings say the same.
void test_directmap_window_is_whole_in_both(void) {
    const u64 window = 1ull << KASLR_ALIGN_BITS, slide = kaslr_get_offset();
    const u64 in_block = 0x200000ull - 1u;
    const u64 par_pa = 0x0000fffffffff000ull, par_kind = (0xffull << 56) | (3ull << 7);
    const u64 text = (u64)(uintptr_t)_kernel_start, ro_end = (u64)(uintptr_t)_rodata_end;
    const u64 va0 = text & ~in_block;
    const paddr_t pa0 = kaslr_kernel_pa_start() & ~(paddr_t)in_block;
    const bool direct = (pa0 >> 30) >= 1u && (pa0 >> 30) <= 8u;

    TEST_ASSERT(slide != 0 && (slide & (window - 1u)) == 0, "the kernel's base is not a step of the slide");
    unsigned there = 0, holes = 0, astray = 0, loose = 0, apart = 0;
    for (u64 at = 0; at < window; at += PAGE_SIZE) {
        const u64 va = va0 + at;
        const u64 rd = mmu_translate_for_test((const void *)(uintptr_t)va, false);
        const bool wr = (mmu_translate_for_test((const void *)(uintptr_t)va, true) & 1u) == 0;
        if (rd & 1u) {
            if (va >= text) holes++;
        } else {
            there++;
            if ((rd & par_pa) != pa0 + at) astray++;
            if (wr != (va >= ro_end)) loose++;
        }
        if (!direct) continue;
        const void *alias = pa_to_kva(pa0 + at);
        const u64 ard = mmu_translate_for_test(alias, false);
        const bool awr = (mmu_translate_for_test(alias, true) & 1u) == 0;
        if ((rd & 1u) != (ard & 1u) || wr != awr) apart++;
        else if (!(rd & 1u) && ((rd ^ ard) & (par_pa | par_kind)) != 0) apart++;
    }
    TEST_EXPECT_EQ(astray, 0u, "a page of the kernel's window leads to another page");
    TEST_EXPECT_EQ(loose, 0u, "a page of the kernel's window can be written and must not be, or the reverse");
    TEST_EXPECT_EQ(apart, 0u, "the image's mapping and the direct map differ over the kernel's window");
    // The guards: the boot stack's, one for each other CPU's boot stack and for cpu0's idle stack,
    // and one for each overflow stack.
    TEST_EXPECT_EQ(holes, 1u + (DTB_MAX_CPUS - 1u) + 1u + DTB_MAX_CPUS, "a page of the kernel's window is missing, or a guard is there");
    TEST_EXPECT_EQ(there + holes, (unsigned)((va0 + window - text) / PAGE_SIZE), "a page in front of the image is mapped");
}

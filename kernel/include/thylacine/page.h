// Page descriptor and physical-allocator common types.
//
// Per ARCHITECTURE.md §6.3. The struct page array is one entry per
// physical 4 KiB frame across the managed zone. Allocated by phys_init
// at boot from contiguous RAM just past the kernel image; sized
// dynamically based on DTB-discovered RAM. Linked-list pointers in
// struct page back the buddy allocator's per-order free lists; the
// magazine layer (mm/magazines.c) stacks pointers to single pages in
// front of them.

#ifndef THYLACINE_PAGE_H
#define THYLACINE_PAGE_H

#include <thylacine/types.h>

// 4 KiB granule (matches MMU TG0 / TG1 = 4K).
#define PAGE_SHIFT  12
#define PAGE_SIZE   (1ull << PAGE_SHIFT)
#define PAGE_MASK   (PAGE_SIZE - 1)

// Maximum buddy order. 2^MAX_ORDER * PAGE_SIZE = largest single
// allocation. ARCH §6.3 documents orders 0..18 (4 KiB to 1 GiB).
#define MAX_ORDER   18

// Forward declaration so struct page can carry a backref. Defined in
// mm/slub.h.
struct kmem_cache;

// Page descriptor. One per physical 4 KiB frame in the managed zone.
//
// Size: 48 bytes — chosen to carry the doubly-linked-list pointers
// (O(1) free-list manipulation) plus the two SLUB-only fields
// (slab_freelist + slab_cache). For 2 GiB of RAM at 4 KiB granule
// (524288 pages), the struct page array is 24 MiB — placed by
// phys_init just past the kernel image at the start of free RAM.
//
// The slab-only fields are valid when (flags & PG_SLAB); for a buddy
// free or generic kernel allocation page they're zero. We accept the
// 50% size growth from P1-D (16 MiB → 24 MiB) over the alternative
// of overlaying with a union — clarity of access and absence of
// "is this field meaningful?" footguns matter more than ~8 MiB of
// BSS at v1.0. holder is the one overlay: its flags say which member it
// is, and a block is never both.
struct page {
    struct page *next;          // free list next (NULL if not on a list)
    struct page *prev;          // free list prev
    u32 order;                  // current order if PG_FREE; slab order if PG_SLAB
    u32 flags;                  // PG_*
    u32 refcount;               // BURROW refcount placeholder; slab: inuse count
    // LINEAGE L-4b (I-44): the copy-on-write SHARE count -- how many anon
    // Burrow slots point at this page. Took the former `_pad`, so the struct
    // is the same 48 bytes and the per-RAM BSS reservation is unchanged.
    //
    // DELIBERATELY NOT `refcount` above, which LINEAGE section 2.8 measures to
    // be unusable for this: the buddy writes it per-BLOCK-HEAD (mm/buddy.c),
    // so every tail page of an order>0 block holds a stale value, and SLUB
    // already double-books it as a slab inuse count reaching 85. Neither
    // reaches THIS field, because no allocator path touches it.
    //
    // THE CONTRACT, which is the whole of its correctness:
    //
    //   cow_share is meaningful ONLY while the page sits in an anon Burrow's
    //   pagemap slot, and it is ESTABLISHED, NEVER INHERITED -- every site
    //   that puts a page into such a slot sets it to 1 (cow_page_set_sole)
    //   rather than assuming what a previous user left behind.
    //
    // That is what keeps it from becoming the very hazard section 2.8 names --
    // "a field whose name states a contract nothing keeps" -- because a page
    // recycled through the buddy carries whatever its last owner left, and a
    // stale count means a premature free or a leak. The sites are a closed,
    // enumerated set of three: burrow_lazy_populate, the demand-zero fault
    // install (arch/arm64/fault.c), and the COW break. Every OTHER pagemap
    // writer is BURROW_TYPE_FILE -- text, shared read-only through the Image
    // cache, never broken -- and deliberately does not participate.
    //
    // Serialized by the GLOBAL g_cow_lock (kernel/cow.c), not by the Burrow
    // lock: two sharers of one page hold DIFFERENT Burrow locks, so no
    // per-Burrow lock could serialise the break's decide. See cow.h.
    u32 cow_share;
    // Which of these: PG_SLAB, or a table of a user address space, which is never a slab's.
    union {
        void *slab_freelist;    // SLUB: head of free objects in this slab
        u64   table_lines;      // the table's cache lines that hold a valid entry (arch/arm64/mmu.c)
    };
    // Which of these a block holds is the head page's flags: PG_SLAB or PG_SPONSORED,
    // never both, because a slab comes from alloc_pages and is never sponsored.
    union {
        struct kmem_cache *slab_cache;   // SLUB: cache backref, under PG_SLAB
        struct MemoryAccount *sponsor;   // the account charged, under PG_SPONSORED
    } holder;
};

// Pin struct page size at compile time (P1-I audit F35). The struct
// page array scales with RAM (24 MiB at 2 GiB / 96 MiB at 8 GiB);
// adding a field silently grows the BSS reservation. Catch the drift
// at build time so a future field addition is intentional.
_Static_assert(sizeof(struct page) == 48,
               "struct page must be 48 bytes (changes scale the per-RAM BSS); "
               "if intentional update phys.c reservation math AND this assert");

// struct page flags.
#define PG_FREE       (1u << 0) // page is currently on a buddy free list
#define PG_RESERVED   (1u << 1) // page is reserved (kernel image, DTB blob,
                                // struct-page array itself, low firmware)
#define PG_KERNEL     (1u << 2) // page is allocated to the kernel
#define PG_SLAB       (1u << 3) // page is a SLUB slab (slab_freelist + slab_cache valid)
#define PG_USER       (1u << 4) // B-1a': counted in the user pool, from alloc_user_pages or
                                // because a program's claim or a voucher put it there;
                                // free_pages clears it and returns the charge (mm/phys.h).
                                // On the block's HEAD page, like the rest.
#define PG_SPONSORED  (1u << 5) // MM-1: holder.sponsor names the account charged for the
                                // block; free_pages refunds it. Independent of PG_USER,
                                // since a driver's own DMA backing is charged and is
                                // outside the pool.
#define PG_SPARE      (1u << 6) // a cache's, in the user pool and counted as spare there
                                // (alloc_user_cache_page, or an idle image's on its way
                                // out); free_pages counts it off again.

// Allocation flags (caller-passed to alloc_pages / kpage_alloc).
//
// Per ARCHITECTURE.md §6.3. KP_NOWAIT: the caller can do without, so a
// refusal comes at once, with pages still parked in the CPUs' magazines.
// The other two are accepted but no-op until later phases:
//   - KP_DMA wants a < 4 GiB PA; v1.0 has a single zone (already low
//     PA) so the flag is satisfied unconditionally.
//   - KP_COMPLETE (don't return until magazine refill) is unused.
#define KP_ZERO       (1u << 0)
#define KP_DMA        (1u << 1)
#define KP_NOWAIT     (1u << 2)
#define KP_COMPLETE   (1u << 3)

// PFN <-> struct page conversion. Backed by globals set during
// buddy_zone_init. Inline so hot allocator paths don't pay function-
// call overhead.
extern struct page *_g_struct_pages;
extern paddr_t _g_zone_base_pfn;

static inline struct page *pfn_to_page(paddr_t pfn) {
    return &_g_struct_pages[pfn - _g_zone_base_pfn];
}

static inline paddr_t page_to_pfn(const struct page *p) {
    return _g_zone_base_pfn + (paddr_t)(p - _g_struct_pages);
}

static inline paddr_t page_to_pa(const struct page *p) {
    return page_to_pfn(p) << PAGE_SHIFT;
}

static inline struct page *pa_to_page(paddr_t pa) {
    return pfn_to_page(pa >> PAGE_SHIFT);
}

// =============================================================================
// P3-Bb: Kernel direct map (KVA ↔ PA conversion).
//
// Per ARCH §6.2 and §6.10: physical RAM is linearly mapped into TTBR1's
// high half at base 0xFFFF_0000_0000_0000. Kernel allocators return
// pointers INTO this direct map; PA↔KVA is constant-offset arithmetic.
//
// Capability-amenable surface (NOVEL §3.9 Contract D): every PA↔KVA
// conversion is funneled through these inlines. v2.x can swap the
// implementation behind them (e.g., capability-derive + capability-
// extract on CHERI hardware) without rewriting callers.
//
// Constraint: PA fits in bits 47:0 (ARCH §6.2: 48-bit VA, ≤ 1 TiB
// physical at v1.0). The OR-with-base produces the KVA; clearing
// bits 63:48 recovers the PA.
//
// **All direct-map PTEs are unconditionally R/W + XN** — kernel direct
// map is data, never code. W^X invariant I-12 holds at the alias level:
// the same physical page mapped R/X via kernel image VA is mapped
// R/W + XN via direct map; never both R/W and X.
// =============================================================================

#define KERNEL_DIRECT_MAP_BASE  0xFFFF000000000000ull

static inline void *pa_to_kva(paddr_t pa) {
    return (void *)(uintptr_t)((u64)pa | KERNEL_DIRECT_MAP_BASE);
}

static inline paddr_t kva_to_pa(const void *kva) {
    return (paddr_t)((u64)(uintptr_t)kva & ~KERNEL_DIRECT_MAP_BASE);
}

// Make `len` bytes at kernel VA `addr` coherent for instruction fetch: clean
// the D-cache to the point-of-unification then invalidate the I-cache to PoU
// over the range (ARM ARM B2.4). Required whenever bytes written via the data
// path will subsequently be EXECUTED -- freshly demand-paged or copied text
// (REVENANT: the file fault arm + exec's eager-from-file fallback; I-42's code
// pages). Strides by the implemented line sizes from CTR_EL0. `addr` may be any
// alias of the bytes, typically the direct map: on an I-cache that aliases
// (anything but PIPT, hw_icache_aliasing) the invalidate covers the whole
// I-cache, so the lines fetched through the user's VA go too.
// Defined in arch/arm64/mmu.c.
void arch_icache_sync_range(const void *addr, size_t len);

#endif // THYLACINE_PAGE_H

// See firstmap.h. tools/test-first-map.py walks what comes out.

#include "firstmap.h"

static u64 *new_table(struct firstmap *f) {
    return f->used < FIRSTMAP_TABLES ? f->tables[f->used++] : 0;
}

static u64 *table_of(u64 entry) {
    return (u64 *)(uintptr_t)(entry & ~(PTE_VALID | PTE_TYPE_TABLE));
}

// The table that `entry` leads to, a new one where there is none.
static u64 *below(struct firstmap *f, u64 *entry) {
    if (*entry == 0) {
        u64 *t = new_table(f);
        if (!t) return 0;
        *entry = make_table_pte_pa((paddr_t)(uintptr_t)t);
    }
    return table_of(*entry);
}

// The entry for the 2 MiB block that has `pa`.
static u64 *block_entry(struct firstmap *f, paddr_t pa) {
    u64 *l1 = below(f, &f->root[(pa >> BLOCK_SHIFT_L0) % ENTRIES_PER_TABLE]);
    u64 *l2 = l1 ? below(f, &l1[(pa >> BLOCK_SHIFT_L1) % ENTRIES_PER_TABLE]) : 0;
    return l2 ? &l2[(pa >> BLOCK_SHIFT_L2) % ENTRIES_PER_TABLE] : 0;
}

bool firstmap_image(struct firstmap *f) {
    u64 *t = f->image_tables;
    for (paddr_t pa = f->image.start & ~(BLOCK_SIZE_L2 - 1); pa < f->image.end; pa += BLOCK_SIZE_L2) {
        u64 *entry = block_entry(f, pa);
        if (!entry || *entry) return false;
        *entry = make_table_pte_pa((paddr_t)(uintptr_t)t);
        t += ENTRIES_PER_TABLE;
    }
    return true;
}

static bool is_images(const struct firstmap *f, const u64 *t) {
    const u64 blocks = (f->image.end - 1) / BLOCK_SIZE_L2 - f->image.start / BLOCK_SIZE_L2 + 1;
    return t >= f->image_tables && t < f->image_tables + blocks * ENTRIES_PER_TABLE;
}

bool firstmap_page(struct firstmap *f, paddr_t pa, u64 attributes) {
    u64 *entry = block_entry(f, pa);
    u64 *t = entry ? below(f, entry) : 0;
    if (!t) return false;
    if (is_images(f, t)) {
        // A copy, for this map alone: what is added here must not appear in the high one.
        const u64 *old = t;
        t = new_table(f);
        if (!t) return false;
        for (u32 i = 0; i < ENTRIES_PER_TABLE; i++) t[i] = old[i];
        *entry = make_table_pte_pa((paddr_t)(uintptr_t)t);
    }
    u64 *page = &t[(pa >> PAGE_SHIFT) % ENTRIES_PER_TABLE];
    if (*page) return false;
    *page = make_page_pte_l3(pa, attributes);
    return true;
}

// See directmap.h. tools/test-direct-map.py walks what comes out for random boards.

#include "directmap.h"
#include "pte.h"

enum part { NOTHING, SOME, WHOLE };

static enum part mapped(const struct directmap *d, paddr_t start, u64 size) {
    const paddr_t end = start + size;
    // No two runs touch, so the first that has a part of it decides.
    for (struct ram_range r = { 0, 0 }; ram_next_mapped(d->ram, &r) && r.start < end; )
        if (r.end > start) return r.start <= start && end <= r.end ? WHOLE : SOME;
    return NOTHING;
}

static bool holds_image(const struct directmap *d, paddr_t start, u64 size) {
    return start < d->image.end && d->image.start < start + size;
}

static bool holds_devices(const struct directmap *d, paddr_t start, u64 size) {
    return start < d->ram->devices.end && d->ram->devices.start < start + size;
}

static u64 page(const struct directmap *d, paddr_t pa) {
    if (mapped(d, pa, PAGE_SIZE) == NOTHING) return 0;
    if (holds_image(d, pa, PAGE_SIZE)) {
        const u64 own = d->image_pages[(pa - d->image.start) / PAGE_SIZE];
        if (!(own & PTE_VALID)) return 0;
        if (own & PTE_AP_RO_EL1) return make_page_pte_l3(pa, PTE_KERN_RO);
    }
    return make_page_pte_l3(pa, PTE_KERN_RW);
}

// Each of the next two gives the descriptor of the table that it makes for what starts
// at `start`. Without `write` it only counts.
static u64 make_l3(const struct directmap *d, paddr_t start, bool write, u32 *used) {
    const paddr_t at = d->tables + (u64)(*used)++ * PAGE_SIZE;
    if (!write) return 0;
    u64 *t = d->table_at(3, at);
    for (u32 i = 0; i < ENTRIES_PER_TABLE; i++) t[i] = page(d, start + (u64)i * PAGE_SIZE);
    return make_table_pte_pa(at);
}

static u64 make_l2(const struct directmap *d, paddr_t start, bool write, u32 *used) {
    const paddr_t at = d->tables + (u64)(*used)++ * PAGE_SIZE;
    u64 *t = write ? d->table_at(2, at) : 0;
    for (u32 i = 0; i < ENTRIES_PER_TABLE; i++) {
        const paddr_t pa = start + (u64)i * BLOCK_SIZE_L2;
        const enum part ram = mapped(d, pa, BLOCK_SIZE_L2);
        u64 e = 0;
        if (holds_devices(d, pa, BLOCK_SIZE_L2)) e = make_block_pte_l2(pa, PTE_KERN_RW_NC_BLOCK);
        else if (ram == WHOLE && !holds_image(d, pa, BLOCK_SIZE_L2)) e = make_block_pte_l2(pa, PTE_KERN_RW_BLOCK);
        else if (ram != NOTHING) e = make_l3(d, pa, write, used);
        if (write) t[i] = e;
    }
    return make_table_pte_pa(at);
}

static u32 make_all(const struct directmap *d, u64 *l1) {
    u32 used = 0;
    for (u32 i = 0; i < ENTRIES_PER_TABLE; i++) {
        const paddr_t pa = (paddr_t)i * BLOCK_SIZE_L1;
        const enum part ram = mapped(d, pa, BLOCK_SIZE_L1);
        u64 e = 0;
        if (ram == WHOLE && !holds_image(d, pa, BLOCK_SIZE_L1) && !holds_devices(d, pa, BLOCK_SIZE_L1))
            e = make_block_pte_l1(pa, PTE_KERN_RW_BLOCK);
        else if (ram != NOTHING) e = make_l2(d, pa, l1 != 0, &used);
        if (l1) l1[i] = e;
    }
    return used;
}

u32 directmap_tables(const struct directmap *d) {
    return make_all(d, 0);
}

u32 directmap_fill(const struct directmap *d, u64 *l1) {
    return make_all(d, l1);
}

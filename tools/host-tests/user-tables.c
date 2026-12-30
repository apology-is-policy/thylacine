// The page tables of a user address space. The code is arch/arm64/mmu.c's own, cut out of it
// by tools/test-user-tables.py with its barriers and invalidates turned into calls of this
// file; kernel/burrow.c, vma.c, pagemap.c and addrspace.c are whole.
//
// `random`: installs, refused ones too, and every form of clear, over ranges near the edges
// of tables. After each:
//
//   - the leaves are the ones they should be, and each that went was invalidated and then
//     waited for, no later than the call's contract says;
//   - each table's count is of its valid entries, and its lines are the ones they are in;
//     no table above a leaf table is empty, and the space pays for the tables there are;
//   - a table goes back only when no CPU may read it any more: one that was in place can be
//     read until an address under it was invalidated, and then waited for, after its unlink;
//   - a clear read what a second walk reads, that finds the empty lines by looking;
//   - mmu_leaves_end ends where that second walk does, with as many leaves and steps left.
//
// `holds`: a leaf kept in each GiB of a large part of the window, and untouched memory
// between. No hold of the space's lock may read more than a few entries for each mapping to
// find its leaves (the look through each table that is freed is not in it), nor give back
// more than a few tables. An unmap's holds wait once for all leaves and once for each table
// that goes, and the CPU is offered between two holds that give the rest of the tables back.
//
// One thread: the other CPUs are what they may still hold, and a store's barrier is not asked.
// Usage: SEED ROUNDS random | SEED GIBS holds

#define REAL_TABLES
#include "burrow-machine.h"

void spoor_clunk(struct Spoor *c)  { (void)c; FAIL("spoor_clunk was called"); }
int  image_cache_reclaim_dev(int dc, u64 devno) { (void)dc; (void)devno; FAIL("the image cache was asked"); return 0; }
void image_cache_reclaim_unnamed(int dc, u64 devno) { (void)dc; (void)devno; FAIL("the image cache was asked"); }
void capacity_spare_moved(u32 was, u32 now) { (void)was; (void)now; FAIL("a page was called spare"); }
void capacity_spare_taken(void) { FAIL("a page was called spare"); }
static void spare_page_goes(void) { FAIL("a page was called spare"); }
void spoor_keep(struct Spoor *c)   { (void)c; FAIL("spoor_keep was called"); }
void spoor_unkeep(struct Spoor *c) { (void)c; FAIL("spoor_unkeep was called"); }
static bool g_offered;
static void look_at_records(void) { g_offered = true; }
static bool unmap_waits(const struct Rendez *r) { (void)r; return false; }

#define TOP     (1ull << 47)
#define GIB     (1ull << 30)
#define EMPTY   MMU_EMPTY_TABLE_STEPS

// ---- The leaves, and what a CPU may still hold of them --------------------------------

enum cached { NONE, HELD, INVALIDATED };        // INVALIDATED: and nobody has waited yet
#define SLOTS (1u << 16)
static struct leaf { u64 va; bool there; enum cached cached; } g_leaf[SLOTS];
static u32 g_used_slots[SLOTS], g_nleaves, g_waiting, g_told;

static struct leaf *leaf_at(u64 va) {
    u32 i = (u32)((va >> 12) * 0x9E3779B1u) % SLOTS;
    while (g_leaf[i].va != 0 && g_leaf[i].va != (va | 1)) i = (i + 1) % SLOTS;
    if (g_leaf[i].va == 0) {
        if (g_nleaves == SLOTS / 2) FAIL("too many leaves for this program");
        g_leaf[i].va = va | 1;
        g_used_slots[g_nleaves++] = i;
    }
    return &g_leaf[i];
}
static struct leaf *leaf_no(u32 k) { return &g_leaf[g_used_slots[k]]; }

// And of the tables: by the level of each and the block it maps, the page a CPU may have read
// the way to. Any CPU may walk at any time, so what is in place at a look, or still in place
// when a wait ends, is held.
static struct AddrSpace *g_as;
static const u32 g_shift[3] = { 39, 30, 21 };
static struct way { u64 key; const struct page *pg; enum cached cached; } g_way[SLOTS];
static u32 g_used_ways[SLOTS], g_nways;

static struct way *way_at(int level, u64 va, bool make) {
    const u32 shift = g_shift[level - 1];
    const u64 key = (va >> shift << shift) | (u64)level;
    u32 i = (u32)((key * 0x9E3779B97F4A7C15ull) >> 48) % SLOTS;
    while (g_way[i].key != 0 && g_way[i].key != key) i = (i + 1) % SLOTS;
    if (g_way[i].key == 0) {
        if (!make) return NULL;
        if (g_nways == SLOTS / 2) FAIL("too many tables for this program");
        g_way[i].key = key;
        g_used_ways[g_nways++] = i;
    }
    return &g_way[i];
}
static void way_held(int level, u64 va, const struct page *pg) {
    struct way *w = way_at(level, va, true);
    if (w->cached != NONE && w->pg != pg) FAIL("a CPU may still read the table that was at %llx", va);
    w->pg     = pg;
    w->cached = HELD;
}
static const struct page *table_in_place(int level, u64 va) {
    paddr_t pa = g_as->pgtable_root;
    for (int l = 0; l < level; l++) {
        const u64 e = ((const u64 *)pa_to_kva(pa))[(va >> g_shift[l]) & 511u];
        if (!(e & PTE_VALID)) return NULL;
        pa = e & ~0xFFFull;
    }
    return pa_to_page(pa);
}

static u64 g_waits;
void host_invalidate(u64 page) {
    const u64 va = page << PAGE_SHIFT;
    struct leaf *l = leaf_at(va);
    if (l->cached == HELD) l->cached = INVALIDATED;
    for (int level = 1; level <= 3; level++) {
        struct way *w = way_at(level, va, false);
        if (w && w->cached == HELD) w->cached = INVALIDATED;
    }
    g_waiting++;
    g_told++;
}
void host_wait(void) {
    g_waits++;
    for (u32 k = 0; g_waiting && k < g_nleaves; k++)
        if (leaf_no(k)->cached == INVALIDATED) leaf_no(k)->cached = NONE;
    for (u32 k = 0; g_waiting && k < g_nways; k++) {
        struct way *w = &g_way[g_used_ways[k]];
        if (w->cached == INVALIDATED)
            w->cached = table_in_place((int)(w->key & 3u), w->key & ~0xFFFull) == w->pg ? HELD : NONE;
    }
    g_waiting = 0;
}
static bool g_only_tables;                      // no other page is freed in this run
static void table_page_freed(const struct page *pg) {
    if (!g_only_tables) return;
    if (g_told == 0) FAIL("a table is freed, and nobody was told");
    if (g_waiting)   FAIL("a table is freed before the wait");
    for (u32 k = 0; k < g_nways; k++)
        if (g_way[g_used_ways[k]].pg == pg && g_way[g_used_ways[k]].cached != NONE)
            FAIL("a table is freed, and a CPU may still read it");
    g_told = 0;
}
paddr_t proc_pgtable_create(void) {
    struct page *root = alloc_user_pages(0, KP_ZERO, true);
    if (!root) FAIL("the fixture's root");
    return page_to_pa(root);
}
static void tables_free(paddr_t pa, int level) {
    const u64 *t = (const u64 *)pa_to_kva(pa);
    for (u32 i = 0; level < 3 && i < 512; i++) if (t[i] & PTE_VALID) tables_free(t[i] & ~0xFFFull, level + 1);
    g_told = 1;
    free_pages(pa_to_page(pa), 0);
}
void proc_pgtable_destroy(paddr_t root) {
    g_waiting = 0;                              // it dies with its space: no CPU walks it any more
    for (u32 k = 0; k < g_nways; k++) g_way[g_used_ways[k]] = (struct way){ 0 };
    g_nways = 0;
    tables_free(root, 0);
}

// ---- A second walk --------------------------------------------------------------------

static const u64 *table_of(paddr_t pa) { return (const u64 *)pa_to_kva(pa & ~0xFFFull); }
static bool line_empty(const u64 *t, u32 i) {
    for (u32 k = i & ~7u; k < (i | 7u) + 1; k++) if (t[k] & PTE_VALID) return false;
    return true;
}
// To the first valid entry in [i, i + n), or past them. False: the steps ended before *i.
static bool seek(const u64 *t, bool root, u32 *i, u64 n, u64 *steps) {
    const u64 stop = *i + n;
    while (*i < 512 && *i < stop && !(t[*i] & PTE_VALID)) {
        if (!root && line_empty(t, *i)) { *i = (*i | 7u) + 1; continue; }
        if (*steps == 0) return false;
        (*steps)--;
        (*i)++;
    }
    return true;
}
static u64 forward(u64 v, u32 shift, u32 n, u64 end) {
    const u64 to = ((v >> shift) + n) << shift;
    return n == 0 ? v : to < end ? to : end;
}
// Where a piece ends. `clearing`: every leaf found goes, and an empty table costs nothing.
static u64 second_walk(u64 v, u64 end, u64 *leaves, u64 *steps, bool clearing) {
    while (v < end) {
        if (*steps == 0) return v;
        (*steps)--;
        paddr_t pa = g_as->pgtable_root;
        int level = 0;
        for (; level < 3; level++) {
            const u64 *t = table_of(pa);
            const u32 from = (u32)(v >> g_shift[level]) & 511u;
            u32 i = from;
            const bool found = seek(t, level == 0, &i, ((end - 1) >> g_shift[level]) - (v >> g_shift[level]) + 1, steps);
            v = forward(v, g_shift[level], i - from, end);
            if (v == end) return end;
            if (!found)   return v;
            if (i >= 512) break;
            pa = t[i];
        }
        if (level < 3) continue;
        const u64 *l3 = table_of(pa), blk = forward(v, 21, 1, end);
        u32 n = 0;
        for (u32 i = 0; i < 512; i++) n += (l3[i] & PTE_VALID) != 0;
        if (n == 0) {
            if (!clearing) {
                if (*steps < EMPTY) return v;
                *steps -= EMPTY;
            }
            v = blk;
        }
        while (v < blk) {
            const u32 from = (u32)(v >> 12) & 511u;
            u32 i = from;
            const bool found = seek(l3, false, &i, (blk - v) >> 12, steps);
            v = forward(v, 12, i - from, blk);
            if (v == blk)                break;
            if (!found || *leaves == 0)  return v;
            (*leaves)--;
            v += PAGE_SIZE;
        }
    }
    return end;
}

static u32 g_tables, g_empty;
static u64 g_ntables, g_nempty;
static u32 look_at_table(paddr_t pa, int level, u64 va) {
    const u64 *t = table_of(pa);
    u32 valid = 0, leaves = 0;
    u64 lines = 0;
    for (u32 i = 0; i < 512; i++) {
        if (!(t[i] & PTE_VALID)) continue;
        const u64 at = va + ((u64)i << (level < 3 ? g_shift[level] : 12));
        valid++;
        lines |= 1ull << (i / 8);
        if (level < 3) leaves += look_at_table(t[i], level + 1, at);
        else {
            leaves++;
            if (!leaf_at(at)->there) FAIL("a leaf at %llx that should be gone", at);
        }
    }
    if (level == 0) return leaves;
    const struct page *pg = pa_to_page(pa & ~0xFFFull);
    if (pg->refcount != valid)       FAIL("a table counts %u entries and has %u", pg->refcount, valid);
    if (pg->table_lines != lines)    FAIL("a table's lines are %llx and it has %llx", pg->table_lines, lines);
    if (valid == 0 && level < 3)     FAIL("an empty table above the leaf tables");
    way_held(level, va, pg);
    g_tables++;
    g_empty += valid == 0;
    return leaves;
}
static void look(void) {
    u32 want = 0;
    for (u32 k = 0; k < g_nleaves; k++) want += leaf_no(k)->there;
    g_tables = g_empty = 0;
    if (look_at_table(g_as->pgtable_root, 0, 0) != want) FAIL("a leaf is missing");
    if (g_as->pgtable_pages != g_tables)
        FAIL("the space pays for %u tables and has %u", g_as->pgtable_pages, g_tables);
    g_ntables += g_tables;
    g_nempty  += g_empty;
}

// ---- Random calls ---------------------------------------------------------------------

static u64 g_installs, g_refused, g_clears, g_kept, g_given, g_ends, g_by_leaves, g_by_steps;

static u64 some_va(void) {                      // near an edge of some table
    static const u64 base[] = { 0, 1ull << 21, GIB, 1ull << 39, (1ull << 39) - GIB, TOP - (1ull << 21),
                                TOP - GIB, 5 * GIB, 5 * GIB - (1ull << 21), 7ull << 39 };
    u64 v = base[rnd(10)];
    switch (rnd(4)) {
    case 0:  v += (u64)rnd(1100) * PAGE_SIZE; break;
    case 1:  v += ((u64)rnd(4) << 21) + (u64)rnd(3) * PAGE_SIZE; break;
    case 2:  v += (u64)rnd(3) * GIB + ((u64)rnd(2) * 511 << 21) + ((u64)rnd(2) * 511 << 12); break;
    default: v += ((u64)rnd(3) << 39) + (u64)rnd(600) * PAGE_SIZE;
    }
    v &= TOP - PAGE_SIZE;
    return v ? v : PAGE_SIZE;
}
static void some_range(u64 *lo, u64 *hi) {
    *lo = some_va();
    *hi = rnd(3) ? some_va() : *lo + (u64)(1 + rnd(20)) * PAGE_SIZE;
    if (*hi < *lo) { const u64 t = *lo; *lo = *hi; *hi = t; }
    if (*hi == *lo) *hi += PAGE_SIZE;
    if (*hi > TOP)  *hi = TOP;
}

static bool has_leaf(u64 va) {
    paddr_t pa = g_as->pgtable_root;
    for (int level = 0; level < 3; level++) {
        const u64 e = table_of(pa)[(va >> g_shift[level]) & 511u];
        if (!(e & PTE_VALID)) return false;
        pa = e;
    }
    return table_of(pa)[(va >> 12) & 511u] & PTE_VALID;
}

static void put(u64 va, int rc) {
    if (rc < 0) { g_refused++; return; }
    struct leaf *l = leaf_at(va);
    l->there  = true;
    l->cached = HELD;
    g_installs++;
}
static void some_installs(void) {
    static paddr_t pa[16];
    const u32 n = 1 + rnd(rnd(3) ? 4 : 600);
    const u64 stride = rnd(3) ? PAGE_SIZE : rnd(2) ? 8 * PAGE_SIZE : 1ull << 21;
    u64 va = some_va();
    if (!g_fail_pages && rnd(4) == 0) g_fail_pages = 3;     // a table refused, and what it began undone
    for (u32 i = 0; i < 16; i++) pa[i] = 0x1000;
    if (stride == PAGE_SIZE && rnd(2)) {
        const u32 run = 1 + n % 16;
        bool room = va + run * PAGE_SIZE <= TOP;
        for (u32 i = 0; room && i < run; i++) room = !leaf_at(va + i * PAGE_SIZE)->there;
        const int rc = room ? mmu_install_user_run(g_as, false, va, pa, run, VMA_PROT_READ, 1) : 0;
        g_refused += rc != 0;                   // and some of them may stand
        for (u32 i = 0; room && i < run; i++)
            if (rc == 0 || has_leaf(va + i * PAGE_SIZE)) put(va + i * PAGE_SIZE, 0);
    } else {
        for (u32 i = 0; i < n && va < TOP; i++, va += stride)
            put(va, rnd(8) ? mmu_install_user_pte(g_as, false, va, 0x1000, VMA_PROT_READ, false)
                           : mmu_replace_user_pte_attr(g_as, NULL, false, va, 0x1000, VMA_PROT_READ, MAIR_IDX_NORMAL_WB));
    }
    g_fail_pages = 0;
}

static u32 empties(u64 lo, u64 hi) {            // leaf tables of the range's blocks without a leaf
    u32 n = 0;
    for (u64 v = lo; v < hi; ) {
        paddr_t pa = g_as->pgtable_root;
        int level = 0;
        for (; level < 3; level++) {
            const u64 e = table_of(pa)[(v >> g_shift[level]) & 511u];
            if (!(e & PTE_VALID)) break;
            pa = e;
        }
        if (level == 3) n += pa_to_page(pa & ~0xFFFull)->refcount == 0;
        v = forward(v, level == 3 ? 21 : g_shift[level], 1, hi);
    }
    return n;
}

static void some_clear(void) {
    u64 lo, hi;
    some_range(&lo, &hi);
    u32 there = 0;
    for (u32 k = 0; k < g_nleaves; k++) {
        const struct leaf *l = leaf_no(k);
        there += l->there && l->va - 1 >= lo && l->va - 1 < hi;
    }
    u64 leaves = ~0ull, steps = ~0ull;
    if (second_walk(lo, hi, &leaves, &steps, true) != hi) FAIL("the second walk stopped");
    const u64 reads = (~0ull - steps) + (~0ull - leaves), before = mmu_uninstall_pte_calls();
    const bool later = rnd(3) != 0;             // the wait, and the way back of some tables
    const u32 quota = rnd(3) * rnd(40), tables = g_as->pgtable_pages;
    struct user_clear c = { .tables = quota };
    const long n = later ? mmu_clear_user_range(g_as, lo, hi, &c) : mmu_uninstall_user_range(g_as, lo, hi);
    const u64 read = mmu_uninstall_pte_calls() - before;
    if (n != (long)there) FAIL("%ld leaves cleared of %u", n, there);
    if (later && !quota && read != reads)           FAIL("a clear read %llu entries and not %llu", read, reads);
    if (read > 2 * reads + 16)                      FAIL("a clear read %llu entries, and %llu were enough", read, reads);
    if (later && g_waiting && !c.waits)             FAIL("a wait is owed and nobody says so");
    if (!later && g_waiting)                        FAIL("a clear returns before its wait");
    if (later) mmu_clear_end(&c);
    for (u32 k = 0; k < g_nleaves; k++) {
        struct leaf *l = leaf_no(k);
        if (!l->there || l->va - 1 < lo || l->va - 1 >= hi) continue;
        if (l->cached != NONE) FAIL("a CPU may still hold the leaf of %llx", l->va - 1);
        l->there = false;
    }
    g_clears++;
    if (!later && empties(lo, hi)) FAIL("a clear leaves an empty table");
    if (later) {
        const u32 left = empties(lo, hi);
        if (tables - g_as->pgtable_pages > 3 * quota) FAIL("%u tables go, and %u may", tables - g_as->pgtable_pages, 3 * quota);
        if (left && c.tables)                         FAIL("a table stays that might have gone");
        if ((left != 0) != (c.kept != 0))             FAIL("%u tables stay, the first at %llx", left, c.kept);
        if (left && empties(c.kept, hi) != left)      FAIL("a table stays before the first one named");
        look();
        g_kept += left;
        if (!quota && rnd(2)) return;           // as a fork's: they stay until a clear comes by
        const u32 pays = g_as->pgtable_pages;
        for (u64 at = c.kept; at && at < hi; ) {
            const u64 to = mmu_reclaim_tables(g_as, at, hi, 1024 + rnd(2000));
            if (to <= at) FAIL("the tables' way back does not go on");
            at = to;
        }
        if (empties(lo, hi)) FAIL("an empty table is forgotten");
        g_given += pays - g_as->pgtable_pages;
    }
}

static void some_ends(void) {
    for (u32 q = 0; q < 30; q++) {
        u64 lo, hi;
        some_range(&lo, &hi);
        struct leaf_budget b = { rnd(3) ? rnd(300) : rnd(4), rnd(3) ? rnd(3000) : rnd(700) };
        if (rnd(3) == 0) {                      // so many as end at the range's end, or one off
            u64 l = ~0ull, st = ~0ull;
            (void)second_walk(lo, hi, &l, &st, false);
            b.leaves = 100000;
            b.steps  = (u32)(~0ull - st) + rnd(3);
            b.steps -= b.steps > 0;
        }
        const struct leaf_budget was = b;
        u64 leaves = b.leaves, steps = b.steps;
        const u64 want = second_walk(lo, hi, &leaves, &steps, false), got = mmu_leaves_end(g_as, lo, hi, &b);
        if (got != want || b.leaves != leaves || b.steps != steps)
            FAIL("[%llx, %llx), %u leaves and %u steps: a piece ends at %llx with %u and %u, not at %llx with %llu and %llu",
                 lo, hi, was.leaves, was.steps, got, b.leaves, b.steps, want, leaves, steps);
        if (was.leaves > 0 && was.steps > 1024 && got <= lo) FAIL("a piece that goes nowhere");
        g_ends++;
        if (got < hi) { if (b.leaves) g_by_steps++; else g_by_leaves++; }
    }
}

static int random_calls(u32 rounds) {
    g_only_tables = true;
    for (u32 r = 0; r < rounds; r++) {
        const u32 pages = g_nused;
        g_as = addrspace_alloc(PAGES);
        for (u32 k = 4 + rnd(20); k > 0; k--) {
            g_op++;
            if (rnd(5) < 3) some_installs();
            else            some_clear();
            look();
            some_ends();
        }
        addrspace_unref(g_as);
        if (g_nused != pages) FAIL("%u pages are left", g_nused - pages);
        for (u32 k = 0; k < g_nleaves; k++) g_leaf[g_used_slots[k]] = (struct leaf){ 0 };
        g_nleaves = g_waiting = 0;
    }
    printf("ok: %llu installs, %llu refused, %llu clears, %llu tables kept, %llu given back later, %llu tables looked at, "
           "%llu of them empty, %llu pieces, %llu ended by leaves, %llu by steps\n", g_installs, g_refused, g_clears, g_kept,
           g_given, g_ntables, g_nempty, g_ends, g_by_leaves, g_by_steps);
    return 0;
}

// ---- Holds ----------------------------------------------------------------------------

static u64 g_reads, g_most, g_pauses, g_gaps, g_waits_then;
static u32 g_tables_then, g_most_tables, g_way_back, g_mappings, g_ahead;
static bool g_unmapping;
static struct Proc *g_p;
static void hold_ends(void) {
    if (!g_p) return;
    const u64 reads = mmu_uninstall_pte_calls() - g_reads, waits = g_waits - g_waits_then;
    const u32 now = g_p->as->pgtable_pages, tables = g_tables_then > now ? g_tables_then - now : 0;
    if (g_waiting)          FAIL("a hold ends before its wait");
    if (waits > tables + 1u) FAIL("one hold waited %llu times and gave back %u tables", waits, tables);
    if (g_unmapping && g_p->as->vma_count == g_mappings) {      // the leaves on their way ahead: a table each at most
        if (tables > 2 * SCHED_LOOP_STRIDE) FAIL("one hold ahead gave back %u tables", tables);
        if (tables) g_ahead++;
    } else if (g_unmapping && tables) {         // the unmap's own hold is the first of them
        if (g_way_back == 0 && tables > 200) FAIL("one hold gave back %u tables", tables);
        if (g_way_back > 1 && !g_offered)       FAIL("tables go back in two holds, and no offer between");
        g_way_back++;
        g_offered = false;
    }
    g_waits_then = g_waits;
    if (reads > g_most)         g_most = reads;
    if (tables > g_most_tables) g_most_tables = tables;
    g_reads += reads;
    g_tables_then = now;
}
static void between(struct AddrSpace *as, u64 at) {
    (void)as;
    if (at) g_pauses++; else g_gaps++;
}
static u64 g_copy_pauses;
static void copied(struct AddrSpace *as) { (void)as; g_copy_pauses++; }

static void map(struct Burrow *b, u64 va, u64 length) {
    spin_lock(&g_p->as->lock);
    if (!b || burrow_map(g_p, b, va, length, VMA_PROT_RW) != 0) FAIL("the fixture's mapping");
    spin_unlock(&g_p->as->lock);
    burrow_unref(b);
}
// Memory of a GiB's length but for a page, with a page in place in the middle of it.
static void map_between(u64 va) {
    struct Burrow *b = burrow_create_anon_lazy(GIB - PAGE_SIZE), *found = NULL;
    const size_t slot = (size_t)((GIB / 2) / PAGE_SIZE);
    struct page *pg = alloc_user_pages(0, KP_ZERO, true), *old = NULL;
    burrow_ref(found = b);
    map(b, va, GIB - PAGE_SIZE);
    if (!pg || !addrspace_charge_pages(g_as, 1, true)) FAIL("the fixture's page");
    cow_page_set_sole(pg);
    if (pagemap_install(&found->pm, &found->lock, slot, pg, g_as, true, &old) != 0 ||
        mmu_install_user_pte(g_as, true, va + slot * PAGE_SIZE, page_to_pa(pg), VMA_PROT_RW, false) != 0)
        FAIL("the fixture's page between");
    burrow_unref(found);
}
// A page of `lent` memory, or of shared anonymous memory, at the end of each GiB: its leaf
// stays for the one hold of an unmap, and a fork passes it. `between_them`: the rest is mapped too.
// What has the last page of each GiB. A ring's table goes with its leaf, ahead of the unmap's
// hold. A waterhole's stays until that hold, and most of those go back after it.
enum { OWN, RING, HOLE };
static void holds(u32 gibs, int kind, bool between_them, bool fork) {
    const u64 base = 0x100000000ull;
    const u32 before = g_nused;
    g_p = calloc(1, sizeof(struct Proc));
    g_p->as = g_as = addrspace_alloc(PAGES);
    struct Burrow *server = kind == HOLE ? burrow_create_waterhole(PAGE_SIZE, true) : burrow_create_anon(PAGE_SIZE, true);
    struct page *page = alloc_user_pages(0, KP_ZERO, true);
    for (u32 i = gibs; i-- > 0; ) {
        const u64 at = base + i * GIB, last = at + GIB - PAGE_SIZE;
        spin_lock(&g_as->lock);
        if (kind == RING && burrow_share_into(g_p, server, last, VMA_PROT_RW) != 0) FAIL("the fixture's lent page");
        if (kind != HOLE) spin_unlock(&g_as->lock);
        else if (burrow_map_waterhole(g_p, server, last, PAGE_SIZE, VMA_PROT_READ, 0) != 0 ||
                 burrow_fill(g_p, server, last, PAGE_SIZE) != 0) FAIL("the fixture's waterhole");
        if (kind == OWN) map(burrow_create_anon_shared(PAGE_SIZE, g_as, true), last, PAGE_SIZE);
        if (kind != HOLE && mmu_install_user_pte(g_as, true, last, page_to_pa(page), VMA_PROT_READ, false) != 0) FAIL("the fixture's leaf");
        if (between_them && fork) map_between(at);
        else if (between_them)    map(burrow_create_anon_lazy(GIB - PAGE_SIZE), at, GIB - PAGE_SIZE);
    }
    const u32 mappings = g_as->vma_count;
    hold_ends();
    g_most = g_most_tables = g_way_back = g_ahead = 0;
    g_mappings = mappings;
    g_unmapping = !fork;
    struct AddrSpace *child = NULL;
    if (fork) child = addrspace_clone(g_as, true);
    else if (burrow_detach_range(g_p, base, gibs * GIB) != 0) FAIL("the unmap");
    g_unmapping = false;
    if (fork && (!child || child->page_count < gibs)) FAIL("the fork");
    if (!fork && g_as->pgtable_pages) FAIL("%u tables stay after the unmap", g_as->pgtable_pages);
    if (g_most > 24ull * mappings) FAIL("%u mappings, and one hold read %llu entries", mappings, g_most);
    if (g_most_tables > 3 * SCHED_LOOP_STRIDE) FAIL("one hold gave back %u tables", g_most_tables);
    if (kind == HOLE ? g_way_back < 3 || g_ahead : !fork && g_ahead < 3)
        FAIL("the fixture's tables go back in %u holds, and %u ahead", g_way_back, g_ahead);
    printf("%u mappings, %llu entries in a hold, %u tables", mappings, g_most, g_most_tables);
    struct Proc *p = g_p;
    g_p = NULL;                                 // hold_ends reads its space, which goes now
    if (child) addrspace_unref(child);
    addrspace_unref(g_as);
    burrow_unref(server);
    free_pages(page, 0);
    free(p);
    if (g_nused != before) FAIL("%u pages are left", g_nused - before);
}

int main(int argc, char **argv) {
    if (argc < 4) return 2;
    g_rng = strtoul(argv[1], NULL, 10) * 0x9E3779B97F4A7C15ull + 1;
    const u32 n = (u32)strtoul(argv[2], NULL, 10);
    if (posix_memalign((void **)&g_arena, PAGE_SIZE, (u64)PAGES * PAGE_SIZE) != 0) return 2;
    _g_struct_pages  = calloc(PAGES, sizeof(struct page));
    _g_zone_base_pfn = kva_to_pa(g_arena) / PAGE_SIZE;
    burrow_init();
    vma_init();
    retain_init();
    if (argv[3][0] == 'r') return random_calls(n);
    burrow_piece_pause_hook_for_test(between);
    addrspace_copy_hook_for_test(copied);
    printf("ok; ");
    holds(n, OWN,  true,  true);  printf(" (fork); ");
    holds(n, HOLE, true,  false); printf(" (unmap); ");
    holds(n, HOLE, false, false); printf(" (waterholes alone); ");
    holds(n, RING, true,  false); printf(" (rings)\n");
    if (!g_pauses || !g_gaps || !g_copy_pauses) FAIL("no pause, or no gap");
    return 0;
}

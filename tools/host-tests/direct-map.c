// arch/arm64/directmap.c for tools/test-direct-map.py: ROUNDS SEED.
//
// Each round takes random banks, places that may not be mapped, a limit and a kernel,
// most of their edges on or near a multiple of 2 MiB or 1 GiB up to 20 GiB. The tables
// are written, walked as the CPU would walk them, and what the walk finds is compared
// with what the ranges alone say. A table is written through a window that moves on with
// the next one of its level, as in the kernel, and its page has rubbish in it before.
// The first difference ends the program with 1 and a line.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <thylacine/extinction.h>
#include <thylacine/page.h>

#include "directmap.h"

#define GIB (1ull << 30)
#define BLOCK (1ull << 21)
#define TABLES_MAX 256
#define TABLES_AT 0x7654321000ull       // any place: a table's address is only looked up here

static u64 seed, state;
static u64 arena[TABLES_MAX][512], window[2][512], l1[512];
static u64 *behind[2];                  // the table that each window stands for
static bool taken[TABLES_MAX];
static u64 gibs, blocks, pages, images, nomaps, cut, devices;

static u64 any(u64 below) {             // splitmix64
    u64 z = (state += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return (z ^ (z >> 31)) % below;
}

static _Noreturn void differ(const char *what, ...) {
    va_list ap;
    va_start(ap, what);
    printf("FAIL round seed %llu: ", (unsigned long long)seed);
    vprintf(what, ap);
    printf("\n");
    exit(1);
}

void extinction(const char *msg) {
    differ("extinction: %s", msg);
}

static void put_back(void) {
    for (u32 i = 0; i < 2; i++)
        if (behind[i]) memcpy(behind[i], window[i], sizeof window[i]);
    behind[0] = behind[1] = NULL;
}

static u64 *through(u32 level, paddr_t table) {
    if (level != 2 && level != 3) differ("a table of level %u", level);
    const u64 n = (table - TABLES_AT) / PAGE_SIZE;
    if (table < TABLES_AT || table % PAGE_SIZE || n >= TABLES_MAX) differ("a table at %llx", (unsigned long long)table);
    const u32 i = level - 2;
    if (behind[i]) memcpy(behind[i], window[i], sizeof window[i]);
    behind[i] = arena[n];
    memset(window[i], 0xa5, sizeof window[i]);
    return window[i];
}

// What the ranges say, and what the walk finds: runs of one kind, 1 read only, 2 writable, 3 writable and not cacheable.
struct run { u64 start, end; int kind; };
struct runs { u32 n; struct run r[20000]; };
static struct runs want, got;

static void add(struct runs *l, u64 start, u64 end, int kind) {
    if (kind == 0 || start == end) return;
    struct run *last = l->n ? &l->r[l->n - 1] : NULL;
    if (last && last->end == start && last->kind == kind) { last->end = end; return; }
    if (l->n == sizeof l->r / sizeof l->r[0]) differ("too many runs");
    l->r[l->n++] = (struct run){ start, end, kind };
}

struct tuple { u64 start, size; };
static struct tuple bank[4], nomap[4];
static u32 nbank, nnomap;
static u64 limit;
static struct ram_range image, devs;
static u64 own[3000];                   // the kernel's own descriptors

static int kind_of(u64 pa) {            // of a page
    bool ram = false;
    for (u32 i = 0; i < nbank; i++) ram |= bank[i].start <= pa && pa + PAGE_SIZE <= bank[i].start + bank[i].size;
    for (u32 i = 0; i < nnomap; i++) ram &= !(nomap[i].size && nomap[i].start < pa + PAGE_SIZE && pa < nomap[i].start + nomap[i].size);
    if (!ram || pa >= limit) return 0;
    if (devs.start <= pa && pa < devs.end) return 3;
    if (pa < image.start || pa >= image.end) return 2;
    const u64 e = own[(pa - image.start) / PAGE_SIZE];
    return e == 0 ? 0 : e & (1u << 7) ? 1 : 2;
}

static int by_value(const void *a, const void *b) {
    const u64 x = *(const u64 *)a, y = *(const u64 *)b;
    return x < y ? -1 : x > y;
}

static void expected(void) {
    static u64 edge[4000];
    u32 n = 0;
    edge[n++] = 0, edge[n++] = limit, edge[n++] = devs.start, edge[n++] = devs.end;
    for (u32 i = 0; i < nbank + nnomap; i++) {
        const struct tuple t = i < nbank ? bank[i] : nomap[i - nbank];
        for (u32 k = 0; k < 2; k++) {
            const u64 at = (k ? t.start + t.size : t.start) & ~(PAGE_SIZE - 1);
            edge[n++] = at, edge[n++] = at + PAGE_SIZE;
        }
    }
    for (u64 pa = image.start; pa <= image.end; pa += PAGE_SIZE) edge[n++] = pa;
    qsort(edge, n, sizeof edge[0], by_value);
    want.n = 0;
    for (u32 i = 0; i + 1 < n; i++)
        if (edge[i] != edge[i + 1]) add(&want, edge[i], edge[i + 1], kind_of(edge[i]));
}

// The bits of a descriptor, from the architecture's manual and not from mmu.h.
static int leaf(u64 e, u64 va, u64 size) {
    const u64 address = e & 0x0000fffffffff000ull, rest = e & ~address;
    const u64 table_bit = size == PAGE_SIZE ? 2 : 0;
    const u64 common = 1 | table_bit | 2ull << 2 | 3ull << 8 | 1ull << 10 | 1ull << 53 | 1ull << 54;
    if (address != va) differ("%llx leads to %llx", (unsigned long long)va, (unsigned long long)address);
    if (rest == common) return 2;
    if (rest == (common | 1ull << 7)) return 1;
    if (rest == (common ^ 3ull << 2)) return 3;         // the second attribute instead of the third
    differ("%llx has the rights %llx", (unsigned long long)va, (unsigned long long)rest);
}

static u32 walk(const u64 *t, u64 va, u64 span) {   // how many tables hang below this one
    u32 below = 0;
    const u64 from = va;
    int kinds = 0;                      // bit 0: something that is no writable leaf
    for (u32 i = 0; i < 512; i++, va += span) {
        const u64 e = t[i];
        if (!(e & 1)) {
            if (e != 0) differ("an entry for %llx that is not valid has %llx in it", (unsigned long long)va, (unsigned long long)e);
            kinds |= 1;
        } else if (span == PAGE_SIZE || !(e & 2)) {
            const int kind = leaf(e, va, span);
            add(&got, va, va + span, kind);
            kinds |= kind != 2 && !(kind == 3 && span == PAGE_SIZE);
            *(span == GIB ? &gibs : span == BLOCK ? &blocks : &pages) += 1;
        } else {
            const u64 at = e & ~3ull, n = (at - TABLES_AT) / PAGE_SIZE;
            if (at < TABLES_AT || at % PAGE_SIZE || n >= TABLES_MAX) differ("%llx has a table at %llx", (unsigned long long)va, (unsigned long long)at);
            if (taken[n]) differ("table %llu hangs in two places", (unsigned long long)n);
            taken[n] = true;
            below += 1 + walk(arena[n], va, span / 512);
            kinds |= 1;
        }
    }
    if (span < GIB && kinds == 0 && !(from < image.end && image.start < va)) differ("a table for %llx where a block would do", (unsigned long long)from);
    return below;
}

static u64 place(u64 gib) {             // mostly on an edge of a block
    u64 at = gib * GIB;
    if (any(3)) at += any(any(2) ? 4 : 512) * BLOCK;
    if (any(3) == 0) at += any(any(2) ? 3 : 512) * PAGE_SIZE;
    if (any(6) == 0) at += any(PAGE_SIZE);
    return at;
}

static bool layout(struct ram_map *m) {
    nbank = 1 + (u32)any(4), nnomap = (u32)any(5);
    ram_map_init(m);
    u64 gib = any(3);
    for (u32 i = 0; i < nbank; i++) {
        const u64 a = place(gib), b = place(gib + any(6));
        bank[i] = a < b ? (struct tuple){ a, b - a } : (struct tuple){ b, a - b };
        gib += any(6);
    }
    for (u32 i = 0; i < nnomap; i++) {
        const struct tuple in = bank[any(nbank)];
        const u64 at = any(2) ? place(any(20)) : in.start + (in.size ? any(in.size) : 0);
        nomap[i] = (struct tuple){ at, any(8) ? 1 + any(any(2) ? 3 * PAGE_SIZE : 5 * BLOCK) : 0 };
    }
    for (u32 i = 0; i < nbank; i++) if (!ram_add_bank(m, bank[i].start, bank[i].size)) differ("no room for a bank");
    for (u32 i = 0; i < nnomap; i++) if (!ram_hold(m, nomap[i].start, nomap[i].size, true)) differ("no room for a hold");
    if (!ram_hold(m, any(20) * GIB, 5 * BLOCK, false)) differ("no room for a hold");    // held, and mapped all the same
    limit = m->top;
    if (any(2)) ram_limit(m, place(any(20)) & ~(PAGE_SIZE - 1), 1ull << 40, 1ull << 40), limit = m->top;
    if (limit > 1ull << 45) limit = 1ull << 45;

    image = (struct ram_range){ 0, 0 };
    if (any(8) == 0) return true;
    for (u32 tries = 0; tries < 50; tries++) {      // a kernel lies whole in what is mapped
        struct ram_range r = { 0, 0 }, in = { 0, 0 };
        for (u64 n = 1 + any(6); n && ram_next_mapped(m, &r); n--) in = r;
        const u64 room = (in.end - in.start) / PAGE_SIZE;
        if (room == 0) return false;
        const u64 length = 1 + any(room < 2999 ? room : 2999), left = room - length;
        const u64 skip = any(3) ? (0x80000 / PAGE_SIZE < left ? 0x80000 / PAGE_SIZE : left) : any(left + 1);
        image.start = in.start + skip * PAGE_SIZE, image.end = image.start + length * PAGE_SIZE;
        break;
    }
    const u64 n = (image.end - image.start) / PAGE_SIZE, text = any(n + 1);
    for (u64 i = 0; i < n; i++) {                   // executable, read only, writable, guards
        const u64 at = (image.start + i * PAGE_SIZE) | 3 | 2ull << 2 | 3ull << 8 | 1ull << 10 | 1ull << 54;
        own[i] = i < text ? at | 1ull << 7 | (i % 2 ? 1ull << 53 : 1ull << 50) : any(40) ? at | 1ull << 53 : 0;
    }
    return true;
}

// Whole blocks of what is mapped, beside the kernel.
static void for_devices(struct ram_map *m) {
    struct ram_range r = { 0, 0 };
    devs = r;
    for (u64 skip = any(3); ram_next_mapped(m, &r); ) {
        const u64 first = (r.start + BLOCK - 1) & ~(BLOCK - 1), behind = r.end & ~(BLOCK - 1);
        if (first >= behind || skip-- != 0) continue;
        const u64 n = 1 + any(any(2) ? 40 : 600), room = (behind - first) / BLOCK;
        const u64 at = first + (any(3) ? any(room < 520 ? room : 520) : any(room)) * BLOCK, end = at + n * BLOCK < behind ? at + n * BLOCK : behind;
        if (at < image.end && image.start < end) return;
        devs = (struct ram_range){ at, end };
        break;
    }
    m->devices = devs;
}

int main(int argc, char **argv) {
    const u64 rounds = strtoull(argv[1], NULL, 0), first = strtoull(argv[argc - 1], NULL, 0);
    static struct ram_map m;
    for (u64 i = 0; i < rounds; i++) {
        state = seed = (first << 32) + i;
        if (!layout(&m)) continue;
        for_devices(&m);
        const struct directmap d = { &m, image, own, TABLES_AT, through };
        memset(arena, 0xa5, sizeof arena), memset(l1, 0xa5, sizeof l1), memset(taken, 0, sizeof taken);
        const u32 count = directmap_tables(&d);
        if (behind[0] || behind[1]) differ("the count opens a table");
        const u32 made = directmap_fill(&d, l1);
        put_back();
        got.n = 0;
        const u32 found = walk(l1, 0, GIB);
        if (count != made || made != found) differ("%u tables counted, %u made, %u found", count, made, found);
        expected();
        for (u32 k = 0; k < got.n || k < want.n; k++) {
            const struct run none = { 0, 0, 0 }, g = k < got.n ? got.r[k] : none, w = k < want.n ? want.r[k] : none;
            if (g.start != w.start || g.end != w.end || g.kind != w.kind)
                differ("%llx to %llx of kind %d is mapped, not %llx to %llx of kind %d", (unsigned long long)g.start, (unsigned long long)g.end, g.kind,
                       (unsigned long long)w.start, (unsigned long long)w.end, w.kind);
        }
        devices += devs.end != 0, images += image.end != 0, nomaps += m.nomap.n != 0, cut += m.top < m.banks.r[m.banks.n ? m.banks.n - 1 : 0].end;
    }
    printf("gibs %llu blocks %llu pages %llu images %llu nomaps %llu cut %llu devices %llu\n", (unsigned long long)gibs, (unsigned long long)blocks,
           (unsigned long long)pages, (unsigned long long)images, (unsigned long long)nomaps, (unsigned long long)cut, (unsigned long long)devices);
    return 0;
}

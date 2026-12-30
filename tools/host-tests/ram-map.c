// mm/rammap.c against one flag per page, for tools/test-ram-map.py: ROUNDS SEED.
//
// Each round puts random banks and holds, in quarters of a page, over 96 pages that
// lie at 0, at 1 GiB or right below the last address, and works out from the ranges
// alone which page is what. Then every question is asked of both. The first
// difference ends the program with 1 and a line; at the end it says how often each
// kind of case came up, for a test that never fills the map proves nothing of that.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <thylacine/page.h>

#include "rammap.h"

#define PAGES 96
#define UNCOUNTED (~0ull)       // rammap.h has no function for this number
#define QUARTER (PAGE_SIZE / 4)
#define LAST (~(u64)(PAGE_SIZE - 1))

static u64 seed, state, base;
static bool ram[PAGES], bank[PAGES], held[PAGES], nomap[PAGES], used[PAGES], some[PAGES];
static u64 full, wrapped, by_reach, by_span, by_sum, found, not_found, covered, touched, placed, no_place;

static u64 any(u64 below) {         // splitmix64
    u64 z = (state += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return (z ^ (z >> 31)) % below;
}

static _Noreturn void differ(const char *what, ...) {
    va_list ap;
    va_start(ap, what);
    printf("FAIL round seed %llu, base %llx: ", (unsigned long long)seed, (unsigned long long)base);
    vprintf(what, ap);
    printf("\n");
    exit(1);
}

static u64 at(u32 page) { return base + (u64)page * PAGE_SIZE; }

// The i-th run of flagged pages, found from below; false when there are not so many.
static bool run(const bool *flag, u32 from, struct ram_range *r) {
    u32 p = from;
    while (p < PAGES && !flag[p]) p++;
    if (p == PAGES) return false;
    r->start = at(p);
    while (p < PAGES && flag[p]) p++;
    r->end = at(p);
    return true;
}

static u32 runs(const bool *flag) {
    u32 n = 0;
    for (u32 p = 0; p < PAGES; p++) n += flag[p] && (p == 0 || !flag[p - 1]);
    return n;
}

static void same_list(const char *what, const struct ram_list *l, const bool *flag) {
    if (l->n != runs(flag)) differ("%s has %u ranges, not %u", what, l->n, runs(flag));
    u32 from = 0;
    for (u32 i = 0; i < l->n; i++) {
        struct ram_range r;
        run(flag, from, &r);
        if (l->r[i].start != r.start || l->r[i].end != r.end) differ("%s, range %u", what, i);
        from = (u32)((r.end - base) / PAGE_SIZE);
    }
}

// Adds one range to the map and to the flags. False when this round cannot go on.
// `apart`: mostly single pages with a gap between them, which fill the lists.
static bool add(struct ram_map *m, bool is_bank, bool apart, u32 longest) {
    const u64 all = PAGES * 4;
    const bool over = base > (1ull << 60) && any(40) == 0;
    const u64 q = any(all), n = over ? all - q + 1 + any(9) : any(any(4) ? 9 : longest);
    const bool no_map = !is_bank && any(3) == 0;
    u64 start = base + q * QUARTER + any(3) * any(2), size = n * QUARTER + any(3) * any(2);
    if (over) start = base + q * QUARTER;
    else if (apart && any(8) != 0) start = at((u32)any(PAGES / 2) * 2), size = PAGE_SIZE;
    else if (start + size > at(PAGES) || start + size < start) size = at(PAGES) - start;
    if (any(20) == 0) size = 0;
    const bool ok = is_bank ? ram_add_bank(m, start, size) : ram_hold(m, start, size, no_map);
    if (over && size != 0) {
        wrapped++;
        if (ok) differ("%llx + %llx is taken", (unsigned long long)start, (unsigned long long)size);
        return true;
    }
    for (u32 p = 0; p < PAGES && size != 0; p++) {
        const u64 lo = at(p), hi = lo + PAGE_SIZE;
        const bool whole = start <= lo && hi <= start + size, some_of_it = start < hi && lo < start + size;
        if (is_bank) bank[p] |= whole, ram[p] |= some_of_it;
        else held[p] |= some_of_it, nomap[p] |= some_of_it && no_map;
    }
    const bool fits = runs(ram) <= RAM_RANGES_MAX && runs(bank) <= RAM_RANGES_MAX && runs(held) <= RAM_RANGES_MAX && runs(nomap) <= RAM_RANGES_MAX;
    if (ok != fits) differ("an added range is %s, the lists have %u, %u, %u and %u", ok ? "taken" : "refused", runs(ram), runs(bank), runs(held), runs(nomap));
    full += !fits;
    return fits;
}

static void limit(struct ram_map *m) {
    memcpy(used, bank, sizeof used);
    if (any(4) == 0) return;
    const u64 reach = any(3) ? at((u32)any(PAGES + 1)) : LAST;
    const u64 span = any(3) ? any(PAGES + 1) * PAGE_SIZE : LAST, most = any(3) ? any(PAGES + 1) * PAGE_SIZE : LAST;
    ram_limit(m, reach, span, most);
    u32 first = PAGES;
    u64 sum = 0;
    for (u32 p = 0; p < PAGES; p++) {
        if (!bank[p]) continue;
        if (first == PAGES) first = p;
        sum += PAGE_SIZE;
        const bool r = at(p) >= reach, s = (p - first) * PAGE_SIZE >= span, t = sum > most;
        if (r || s || t) used[p] = false;
        by_reach += r && !s && !t;
        by_span += s && !r && !t;
        by_sum += t && !r && !s;
    }
}

static void walk(const struct ram_map *m, const char *what, const bool *less, bool (*next)(const struct ram_map *, struct ram_range *), u64 count) {
    u32 from = 0, pages = 0;
    struct ram_range r = { 0, 0 }, want;
    for (u32 p = 0; p < PAGES; p++) pages += some[p] = used[p] && !(less && less[p]);
    while (run(some, from, &want)) {
        if (!next(m, &r)) differ("%s ends before %llx", what, (unsigned long long)want.start);
        if (r.start != want.start || r.end != want.end) differ("%s gives %llx to %llx for %llx to %llx", what, (unsigned long long)r.start, (unsigned long long)r.end, (unsigned long long)want.start, (unsigned long long)want.end);
        from = (u32)((want.end - base) / PAGE_SIZE);
    }
    if (next(m, &r)) differ("%s does not end", what);
    if (count != UNCOUNTED && count != pages) differ("%s: %llu pages counted, %u there", what, (unsigned long long)count, pages);
}

static bool nothing_less(const struct ram_map *m, struct ram_range *r) {      // the count of all RAM in use has no walk of its own
    u32 from = r->end == 0 ? 0 : (u32)((r->end - base) / PAGE_SIZE);
    (void)m;
    return run(some, from, r);
}

static void find(const struct ram_map *m) {
    const u64 size = any(8) ? 1 + any(12 * PAGE_SIZE) : 0, align = PAGE_SIZE << any(5);
    const u64 from = any(3) ? base + any(PAGES * PAGE_SIZE + 1) : any(9) ? 0 : LAST;
    const u32 need = (u32)((size + PAGE_SIZE - 1) / PAGE_SIZE);
    u64 want = 0;
    bool there = false;
    for (u32 p = 0; p < PAGES && size != 0 && !there; p++) {
        if (at(p) % align != 0 || p + need > PAGES || at(p) < from) continue;
        u32 good = 0;
        while (good < need && used[p + good] && !held[p + good]) good++;
        if (good == need) there = true, want = at(p);
    }
    paddr_t got = 0;
    if (ram_find(m, size, align, from, &got) != there || got != want)
        differ("%llx bytes on %llx from %llx: %llx, not %llx", (unsigned long long)size, (unsigned long long)align, (unsigned long long)from, (unsigned long long)got, (unsigned long long)want);
    found += there;
    not_found += !there;
}

static void ask(const struct ram_map *m) {
    const u64 start = base + any(PAGES * PAGE_SIZE), left = at(PAGES) - start;
    const u64 size = any(6) == 0 ? 0 : 1 + any(any(2) ? left : left < 3 * PAGE_SIZE ? left : 3 * PAGE_SIZE);
    bool any_ram = false, any_held = false, any_nomap = false, whole = size != 0;
    for (u32 p = 0; p < PAGES; p++) {
        if (size == 0 || start >= at(p) + PAGE_SIZE || at(p) >= start + size) continue;
        any_ram |= ram[p], any_held |= held[p], any_nomap |= nomap[p], whole &= used[p];
    }
    if (ram_touches(m, start, size) != (any_ram || any_held)) differ("touches %llx + %llx", (unsigned long long)start, (unsigned long long)size);
    if (ram_meets_ram(m, start, size) != any_ram) differ("meets_ram %llx + %llx", (unsigned long long)start, (unsigned long long)size);
    if (ram_meets_held(m, start, size) != any_held) differ("meets_held %llx + %llx", (unsigned long long)start, (unsigned long long)size);
    if (ram_meets_nomap(m, start, size) != any_nomap) differ("meets_nomap %llx + %llx", (unsigned long long)start, (unsigned long long)size);
    if (ram_covers(m, start, size) != whole) differ("covers %llx + %llx", (unsigned long long)start, (unsigned long long)size);
    covered += whole;
    touched += any_ram || any_held;
}

// Where one record for each page from the first bank's start to the last one's end goes.
// It changes the map, so it is the last question of a round.
static void frames(struct ram_map *m) {
    const u64 each = 1 + any(700);
    u32 first = 0, behind = PAGES;
    while (first < PAGES && !used[first]) first++;
    while (behind > first && !used[behind - 1]) behind--;
    const u32 need = (u32)(((behind - first) * each + PAGE_SIZE - 1) / PAGE_SIZE);
    u32 p = 0, good = 0;
    for (; need != 0 && good < need && p < PAGES; p++) good = used[p] && !held[p] ? good + 1 : 0;
    bool there = need != 0 && good == need;
    for (u32 k = p - need; there && k < p; k++) held[k] = true;
    there = there && runs(held) <= RAM_RANGES_MAX;
    struct ram_range span, got;
    if (ram_place_frames(m, each, &span, &got) != there) differ("frames of %llu bytes %s", (unsigned long long)each, there ? "find no place" : "find one");
    if (first < PAGES && (span.start != at(first) || span.end != at(behind))) differ("frames for %llx to %llx", (unsigned long long)span.start, (unsigned long long)span.end);
    if (there && (got.start != at(p - need) || got.end != at(p))) differ("frames at %llx to %llx, not %llx", (unsigned long long)got.start, (unsigned long long)got.end, (unsigned long long)at(p - need));
    if (there) same_list("held with the frames", &m->held, held), same_list("nomap with the frames", &m->nomap, nomap);
    placed += there;
    no_place += !there;
}

int main(int argc, char **argv) {
    const u64 rounds = strtoull(argv[1], NULL, 0), first = strtoull(argv[argc - 1], NULL, 0);
    static struct ram_map m;
    for (u64 i = 0; i < rounds; i++) {
        state = seed = (first << 32) + i;
        base = (u64[]){ 0, 1ull << 30, LAST - PAGES * PAGE_SIZE }[any(3)];
        memset(ram, 0, sizeof ram), memset(bank, 0, sizeof bank), memset(held, 0, sizeof held), memset(nomap, 0, sizeof nomap);
        memset(&m, 0xa5, sizeof m);
        ram_map_init(&m);
        const bool many = any(8) == 0;
        const u32 banks = (u32)any(many ? 90 : 6), holds = (u32)any(many ? 90 : 14);
        bool on = true;
        for (u32 k = 0; k < banks && on; k++) on = add(&m, true, many, 200);
        for (u32 k = 0; k < holds && on; k++) on = add(&m, false, many, 40);
        if (!on) continue;
        same_list("ram", &m.ram, ram), same_list("banks", &m.banks, bank), same_list("held", &m.held, held), same_list("nomap", &m.nomap, nomap);
        limit(&m);
        walk(&m, "free", held, ram_next_free, ram_free_pages(&m));
        walk(&m, "mapped", nomap, ram_next_mapped, UNCOUNTED);
        walk(&m, "in use", NULL, nothing_less, ram_pages(&m));
        for (u32 p = 0; p < PAGES; p++)
            if (ram_is_mapped(&m, at(p) + any(PAGE_SIZE)) != (used[p] && !nomap[p])) differ("is_mapped of page %u", p);
        if (ram_is_mapped(&m, at(PAGES)) || (base != 0 && ram_is_mapped(&m, base - 1))) differ("is_mapped outside");
        for (u32 k = 0; k < 4; k++) find(&m), ask(&m);
        if (!ram_touches(&m, LAST - PAGE_SIZE, 3 * PAGE_SIZE) || ram_covers(&m, LAST - PAGE_SIZE, 3 * PAGE_SIZE)) differ("a range that wraps");
        frames(&m);
    }
    printf("full %llu wrapped %llu by_reach %llu by_span %llu by_sum %llu found %llu not_found %llu covered %llu touched %llu placed %llu no_place %llu\n",
           (unsigned long long)full, (unsigned long long)wrapped, (unsigned long long)by_reach, (unsigned long long)by_span,
           (unsigned long long)by_sum, (unsigned long long)found, (unsigned long long)not_found, (unsigned long long)covered, (unsigned long long)touched, (unsigned long long)placed, (unsigned long long)no_place);
    return 0;
}

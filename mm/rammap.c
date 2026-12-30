// See rammap.h. The header's promises are held against one flag per page by
// tools/test-ram-map.py.

#include "rammap.h"

#include <thylacine/page.h>

// The last page boundary there is. No range ends behind it, so rounding cannot wrap.
#define RAM_LAST (~(u64)(PAGE_SIZE - 1))

static bool wraps(u64 start, u64 size) {
    return start > RAM_LAST || size > RAM_LAST - start;
}

static paddr_t page_up(u64 a)   { return (a + PAGE_SIZE - 1) & RAM_LAST; }
static paddr_t page_down(u64 a) { return a & RAM_LAST; }
static paddr_t lower(paddr_t a, paddr_t b) { return a < b ? a : b; }
static paddr_t higher(paddr_t a, paddr_t b) { return a > b ? a : b; }

void ram_map_init(struct ram_map *m) {
    m->ram.n = m->banks.n = m->held.n = m->nomap.n = 0;
    m->devices = (struct ram_range){ 0, 0 };
    m->top = RAM_LAST;
}

// The list with `r` in it, one range for all that `r` overlaps or touches.
static bool unite(struct ram_list *l, struct ram_range r) {
    u32 first = 0;
    while (first < l->n && l->r[first].end < r.start) first++;
    u32 behind = first;
    for (; behind < l->n && l->r[behind].start <= r.end; behind++) {
        r.start = lower(r.start, l->r[behind].start);
        r.end   = higher(r.end, l->r[behind].end);
    }
    if (behind == first) {
        if (l->n == RAM_RANGES_MAX) return false;
        for (u32 i = l->n; i > first; i--) l->r[i] = l->r[i - 1];
        l->n++;
    } else {
        for (u32 i = behind; i < l->n; i++) l->r[first + 1 + i - behind] = l->r[i];
        l->n -= behind - first - 1;
    }
    l->r[first] = r;
    return true;
}

bool ram_add_bank(struct ram_map *m, u64 start, u64 size) {
    if (size == 0) return true;
    if (wraps(start, size)) return false;
    const struct ram_range some = { page_down(start), page_up(start + size) };
    const struct ram_range whole = { page_up(start), page_down(start + size) };
    return unite(&m->ram, some) && (whole.start >= whole.end || unite(&m->banks, whole));
}

bool ram_hold(struct ram_map *m, u64 start, u64 size, bool nomap) {
    if (size == 0) return true;
    if (wraps(start, size)) return false;
    const struct ram_range r = { page_down(start), page_up(start + size) };
    return unite(&m->held, r) && (!nomap || unite(&m->nomap, r));
}

void ram_limit(struct ram_map *m, paddr_t reach, u64 span, u64 most) {
    if (m->banks.n == 0) return;
    const paddr_t first = m->banks.r[0].start;
    m->top = lower(m->top, reach);
    if (span < RAM_LAST - first) m->top = lower(m->top, first + span);
    for (u32 i = 0; i < m->banks.n; i++) {
        const struct ram_range b = m->banks.r[i];
        if (b.end - b.start > most) {
            m->top = lower(m->top, b.start + most);
            return;
        }
        most -= b.end - b.start;
    }
}

// The first run at r->end or behind it that lies in a bank below the limit and in none
// of `less`.
static bool next_run(const struct ram_map *m, const struct ram_list *less, struct ram_range *r) {
    for (u32 b = 0; b < m->banks.n; b++) {
        paddr_t at = higher(r->end, m->banks.r[b].start);
        paddr_t end = lower(m->banks.r[b].end, m->top);
        for (u32 i = 0; i < less->n && at < end; i++) {
            if (less->r[i].end <= at) continue;
            if (less->r[i].start > at) {
                end = lower(end, less->r[i].start);
                break;
            }
            at = less->r[i].end;
        }
        if (at < end) {
            r->start = at;
            r->end = end;
            return true;
        }
    }
    return false;
}

bool ram_next_free(const struct ram_map *m, struct ram_range *r) {
    return next_run(m, &m->held, r);
}

bool ram_next_mapped(const struct ram_map *m, struct ram_range *r) {
    return next_run(m, &m->nomap, r);
}

bool ram_find(const struct ram_map *m, u64 size, u64 align, paddr_t from, paddr_t *at) {
    if (size == 0) return false;
    for (struct ram_range r = { 0, 0 }; ram_next_free(m, &r); ) {
        const paddr_t first = higher(r.start, from);
        const paddr_t start = (first + align - 1) & ~(align - 1);
        if (start < first || start >= r.end || r.end - start < size) continue;
        *at = start;
        return true;
    }
    return false;
}

bool ram_place_frames(struct ram_map *m, u64 each, struct ram_range *span, struct ram_range *at) {
    span->start = span->end = 0;
    for (u32 i = 0; i < m->banks.n && m->banks.r[i].start < m->top; i++) {
        if (i == 0) span->start = m->banks.r[i].start;
        span->end = lower(m->banks.r[i].end, m->top);
    }
    const u64 bytes = page_up((span->end - span->start) / PAGE_SIZE * each);
    if (!ram_find(m, bytes, PAGE_SIZE, 0, &at->start)) return false;
    at->end = at->start + bytes;
    return ram_hold(m, at->start, bytes, false);
}

static u64 pages_in(const struct ram_map *m, const struct ram_list *less) {
    u64 pages = 0;
    for (struct ram_range r = { 0, 0 }; next_run(m, less, &r); ) pages += (r.end - r.start) / PAGE_SIZE;
    return pages;
}

u64 ram_pages(const struct ram_map *m) {
    static const struct ram_list nothing;
    return pages_in(m, &nothing);
}

u64 ram_free_pages(const struct ram_map *m) {
    return pages_in(m, &m->held);
}

// Whether a range that does not wrap has a byte in the list. One that wraps has.
static bool meets(const struct ram_list *l, u64 start, u64 size) {
    if (size == 0) return false;
    if (wraps(start, size)) return true;
    for (u32 i = 0; i < l->n; i++)
        if (start < l->r[i].end && l->r[i].start < start + size) return true;
    return false;
}

bool ram_meets_ram(const struct ram_map *m, u64 start, u64 size)   { return meets(&m->ram, start, size); }
bool ram_meets_held(const struct ram_map *m, u64 start, u64 size)  { return meets(&m->held, start, size); }
bool ram_meets_nomap(const struct ram_map *m, u64 start, u64 size) { return meets(&m->nomap, start, size); }

bool ram_touches(const struct ram_map *m, u64 start, u64 size) {
    return meets(&m->ram, start, size) || meets(&m->held, start, size);
}

bool ram_covers(const struct ram_map *m, u64 start, u64 size) {
    if (size == 0 || wraps(start, size) || start + size > m->top) return false;
    for (u32 i = 0; i < m->banks.n; i++)
        if (start >= m->banks.r[i].start && start + size <= m->banks.r[i].end) return true;
    return false;
}

bool ram_is_mapped(const struct ram_map *m, paddr_t pa) {
    return ram_covers(m, pa, 1) && !ram_meets_nomap(m, pa, 1);
}

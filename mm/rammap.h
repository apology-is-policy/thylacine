// The one map of a board's memory: which addresses are RAM, what of it is somebody's
// already, and what nobody may map. The allocator, the direct map and the claims of
// hardware registers all ask it (docs/BOARD-MEMORY-DESIGN.md).
//
// Nothing here knows a device tree or a register: a list of ranges goes in.

#ifndef THYLACINE_MM_RAMMAP_H
#define THYLACINE_MM_RAMMAP_H

#include <thylacine/types.h>

struct ram_range { paddr_t start, end; };       // whole pages, end not in it

// Sorted; no two of them touch.
#define RAM_RANGES_MAX 32u
struct ram_list {
    u32 n;
    struct ram_range r[RAM_RANGES_MAX];
};

// The most RAM that is used of any board. The range of kernel stacks is sized by it.
#define RAM_USED_MAX (8ull << 30)

struct ram_map {
    struct ram_list ram;        // every page with a byte of RAM in it
    struct ram_list banks;      // the whole pages of RAM, also those we do not use
    struct ram_list held;       // never given out
    struct ram_list nomap;      // held, and in no map of ours either
    struct ram_range devices;   // held, for the buffers of devices alone; empty without such
    paddr_t top;                // of the banks we use what lies below
};

void ram_map_init(struct ram_map *m);

// Both take bytes. Of a bank only its whole pages can be used, of a hold every page it
// touches is held. An empty one is nothing. False when it wraps or the map has no place left:
// a map that is short of something must not be used.
bool ram_add_bank(struct ram_map *m, u64 start, u64 size);
bool ram_hold(struct ram_map *m, u64 start, u64 size, bool nomap);

// Use no RAM at or above `reach`, none further than `span` from the first bank, and
// `most` bytes in all. Whole pages; after the last bank.
void ram_limit(struct ram_map *m, paddr_t reach, u64 span, u64 most);

// The runs of RAM in use that nobody holds, and those that may be mapped, from below.
// Start with {0, 0} and hand the same record back; false behind the last one.
bool ram_next_free(const struct ram_map *m, struct ram_range *r);
bool ram_next_mapped(const struct ram_map *m, struct ram_range *r);

// The lowest free place for `size` bytes that is aligned to `align`, a power of two and
// at least a page, and begins at `from` or behind it.
bool ram_find(const struct ram_map *m, u64 size, u64 align, paddr_t from, paddr_t *at);

// Room for `each` bytes for every page from the first bank to the last page in use, holes
// among them: *span is what they cover, *at where they lie, and that is held from then
// on. False when no free run has the room.
bool ram_place_frames(struct ram_map *m, u64 each, struct ram_range *span, struct ram_range *at);

// Pages of RAM in use, and those of them that are free.
u64 ram_pages(const struct ram_map *m);
u64 ram_free_pages(const struct ram_map *m);

// Whether this byte lies in RAM that we use and may map.
bool ram_is_mapped(const struct ram_map *m, paddr_t pa);
// Whether the range has a byte in any RAM, used or not, or in anything held.
bool ram_touches(const struct ram_map *m, u64 start, u64 size);
// Whether the range has a byte in any RAM, used or not.
bool ram_meets_ram(const struct ram_map *m, u64 start, u64 size);
// Whether the range has a byte in anything held (in what may not be mapped).
bool ram_meets_held(const struct ram_map *m, u64 start, u64 size);
bool ram_meets_nomap(const struct ram_map *m, u64 start, u64 size);
// Whether the whole range lies in one bank, below the limit. Not an empty one.
bool ram_covers(const struct ram_map *m, u64 start, u64 size);

#endif // THYLACINE_MM_RAMMAP_H

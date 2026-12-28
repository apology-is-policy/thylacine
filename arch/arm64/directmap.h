// The tables of the direct map (KERNEL_DIRECT_MAP_BASE | pa), worked out from the
// board's map of memory: its RAM in use less what may not be mapped, page for page, and
// no other address, since the CPU may read ahead in whatever is Normal memory
// (docs/BOARD-MEMORY-DESIGN.md, R2). Blocks are used wherever one says exactly that. The memory for
// devices, whole blocks of 2 MiB, is not cacheable here either: a page has one attribute everywhere.
//
// Nothing here knows a register, or how a table is reached to be written.

#ifndef THYLACINE_ARCH_ARM64_DIRECTMAP_H
#define THYLACINE_ARCH_ARM64_DIRECTMAP_H

#include "../../mm/rammap.h"

#include <thylacine/types.h>

// One table of 1 GiB entries.
#define DIRECTMAP_REACH (512ull << 30)

struct directmap {
    const struct ram_map *ram;
    // The kernel's image is mapped by pages: read only where its own mapping is, absent
    // where that has a guard, never executable. `image_pages` are the descriptors of its
    // own mapping, one for each page.
    struct ram_range image;
    const u64 *image_pages;
    // Where the tables below the first go, one behind the other, and how one is reached.
    // What `table_at` gives holds until it is asked for the next one of the same level (2 or
    // 3), and what was in the page before does not matter.
    paddr_t tables;
    u64 *(*table_at)(u32 level, paddr_t table);
};

// How many tables there will be. `tables` and `table_at` are not used.
u32 directmap_tables(const struct directmap *d);

// Writes all of them, and the first one, of 512 entries, to `l1`. How many there are.
u32 directmap_fill(const struct directmap *d, u64 *l1);

#endif // THYLACINE_ARCH_ARM64_DIRECTMAP_H

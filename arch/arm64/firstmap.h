// The first map of low addresses, the one that the boot CPU turns the MMU on with: each
// page of the kernel's image and of the firmware's device tree at its own address, and
// nothing else, since the CPU may read ahead in whatever is mapped as Normal memory
// (docs/BOARD-MEMORY-DESIGN.md, R4). It ends with mmu_retire_ttbr0_identity.
//
// Run with the MMU off, where a pointer is a physical address: a table is written, and
// entered in the one above it, by the same number.

#ifndef THYLACINE_ARCH_ARM64_FIRSTMAP_H
#define THYLACINE_ARCH_ARM64_FIRSTMAP_H

#include "pte.h"

#include "../../mm/rammap.h"

#include <thylacine/types.h>

// All below 512 GiB (DIRECTMAP_REACH). One table for that, one for each GiB that the image
// or the tree has a page in, and one for each 2 MiB of the tree: both are shorter than what
// one table of the next level maps, so each lies in two at most.
#define FIRSTMAP_TABLES (1u + 4u + 2u)

struct firstmap {
    u64 *root;
    // The image, whole pages, and the tables that map it by pages, from the 2 MiB block that
    // it starts in. The high mapping has the same tables, so nothing is ever added to them.
    struct ram_range image;
    u64 *image_tables;
    u64 (*tables)[ENTRIES_PER_TABLE];       // FIRSTMAP_TABLES of them, all zero
    u32 used;
};

// The image goes in first. False when a table is missing or an entry is there already.
bool firstmap_image(struct firstmap *f);
bool firstmap_page(struct firstmap *f, paddr_t pa, u64 attributes);

#endif // THYLACINE_ARCH_ARM64_FIRSTMAP_H

// The map of a board's memory, filled from its device tree and from where the loader
// put things.

#ifndef THYLACINE_MM_RAMTREE_H
#define THYLACINE_MM_RAMTREE_H

#include "rammap.h"

struct ram_boot {
    struct ram_range image;         // the kernel with its BSS, whole pages
    paddr_t tree;                   // the firmware's blob
    u64 tree_size;
    paddr_t reach;                  // no RAM at or above it is used
};

// What a board says that cannot be: `who`, at start + size, `why`.
struct ram_fault {
    const char *who, *why;
    u64 start, size;
    bool known;     // the banks, all that firmware keeps and all that was loaded are in the
                    // map: whether a place is somebody's can be asked of it
};

// Banks, the limits, all that firmware keeps, and what was loaded. False when the tree
// contradicts itself or something was loaded over something: the boot must not go on
// then, and *f says why. Things that the tree names and we do not know are passed over.
bool ram_from_tree(struct ram_map *m, const struct ram_boot *b, struct ram_fault *f);

// Where a bus says that its devices do not reach all of memory (`dma-ranges`), their buffers have a
// piece of RAM of their own, in m->devices: held, on a multiple of DEVICES_ALIGN, and within one window
// of each such bus. There is none on a board without such a bus. On one that has it and no room
// for it, or that says something of it that cannot be, the boot goes on, and no device gets a buffer.
#define DEVICES_SIZE  (64ull << 20)
#define DEVICES_ALIGN (4ull << 20)
enum ram_devices {
    RAM_DEVICES_ANYWHERE,       // no bus is limited
    RAM_DEVICES_PLACED,
    RAM_DEVICES_NO_ROOM,
    RAM_DEVICES_CONTRADICTS,    // the tree contradicts itself
};
enum ram_devices ram_place_for_devices(struct ram_map *m);

#endif // THYLACINE_MM_RAMTREE_H

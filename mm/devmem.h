// The memory for the buffers of devices, on a board whose devices do not reach all of it
// (ramtree.h, ram_place_for_devices; docs/BOARD-MEMORY-DESIGN.md, section 20).
//
// What a device may still go to is given to nobody again: that a driver has died, or says that it
// is done, stops no device. So each piece of the region is given out once, and it is used up
// some time. It is not cacheable in any map, for nobody says that these devices see the caches.

#ifndef THYLACINE_MM_DEVMEM_H
#define THYLACINE_MM_DEVMEM_H

#include "rammap.h"

struct page;

// The one large buffer there is: a frame of a panel, in one piece.
#define DEVMEM_FRAME      (4ull << 20)
// The end of the region is for those alone.
#define DEVMEM_FOR_FRAMES (16ull << 20)

struct devmem {
    struct ram_range all;
    paddr_t low, high;      // what lies between the two is free
};

void devmem_begin(struct devmem *d, struct ram_range all);
// The place for so many bytes, whole pages: DEVMEM_FRAME of them from above, anything less from below,
// on a multiple of its size rounded up to a power of two. 0 when there is no room.
paddr_t devmem_place(struct devmem *d, u64 bytes);

// Whether this board's buffers for devices come from the region, or, where it finds no place for
// one, from nowhere. Else from the page allocator.
bool devmem_rules(void);
void devmem_init(void);                     // in phys_init
// Zeroes, in memory and not in a cache. NULL when there is no room.
struct page *devmem_alloc(u64 bytes);

// Buffers that nobody holds any more and that a device may still go to, from the region or, on
// a board without one, from the page allocator. Counted under the name of the program that made them;
// devmem_say puts the last one's on the console, in one line. Neither waits nor takes a lock of anybody.
void devmem_left_behind(const char *who, u64 bytes);
void devmem_say(void);

struct devmem_count { u64 all, given, left; };      // bytes
struct devmem_count devmem_counts(void);

#endif // THYLACINE_MM_DEVMEM_H

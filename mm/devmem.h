// The memory for the buffers of devices, on a board whose devices do not reach all of it
// (ramtree.h, ram_place_for_devices; docs/BOARD-MEMORY-DESIGN.md, section 20).
//
// What a device may still go to is given to nobody again: that a driver has died, or says that it
// is done, stops no device. So a piece of the region whose address a driver has learned is given out
// once, and the region is used up some time. It is not cacheable in any map, for nobody says that
// these devices see the caches.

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
// The piece that devmem_place gave last from its side goes back. False when it is not that one.
bool devmem_take_back(struct devmem *d, paddr_t at, u64 bytes);

// Whether this board's buffers for devices come from the region, or, where it finds no place for
// one, from nowhere. Else from the page allocator.
bool devmem_rules(void);
void devmem_init(void);                     // in phys_init
// Zeroes, in memory and not in a cache. NULL when there is no room. The caller holds no lock.
struct page *devmem_alloc(u64 bytes);
// One of its pieces whose address nobody has learned: the last one is there for the next
// caller, any other is lost.
void devmem_unused(struct page *p, u64 bytes);

// Without a region the buffers that a device may still go to are the page allocator's, and as many
// bytes as the region would have are the bound of them, alive and lost. *is says of one buffer that it is
// among them, once and for good, and both change together: whoever asks for it next finds it so.
enum devmem_mark { DEVMEM_NO_ROOM, DEVMEM_FIRST, DEVMEM_BEFORE };
enum devmem_mark devmem_mark(bool *is, u64 bytes);

// Buffers that nobody holds any more and that a device may still go to, from the region or, on
// a board without one, from the page allocator. Counted under the name of the program that sent it there.
// devmem_say puts them on the console, in one line; its caller holds no lock.
void devmem_left_behind(const char *who, u64 bytes);
void devmem_say(void);
#ifdef KERNEL_TESTS
void devmem_unmark_for_test(u64 bytes);
struct cons_diag_line;
bool devmem_say_into(struct cons_diag_line *l);     // there and not on the console; false when there is nothing
#endif

// Bytes. Without a region `all` is 0 and `given` is what is marked.
struct devmem_count { u64 all, given, left; };
struct devmem_count devmem_counts(void);

#endif // THYLACINE_MM_DEVMEM_H

// The waterhole: a block of memory that is an open file (ARCH 18.6;
// docs/BROWSER-IPC-DESIGN.md section 5).
//
// It backs SYS_WATERHOLE. Processes that hold the file map its memory and see each
// other's writes. It has no name, so nothing can open it again with other rights.
//
//   - Its size is set once: at creation, or by one SYS_WSTAT of the size when it was
//     created with 0. Every page exists from then on, zeroed, so neither a reader nor
//     a mapping can find one missing.
//   - A process maps it with SYS_BURROW_MAP_FILE and BURROW_MAP_SHARED, writable only
//     through a handle with the write right, and never executable.
//   - Reads and writes at an offset work too. A read ends at the size; a write past
//     it is short, then -T_E_NOSPC.
//
// Lifecycle: the file holds one handle reference to its Burrow until its last
// descriptor closes (Dev.fd_close), each mapping holds its own, and a read or write
// in flight one more. The memory goes with the last of them (I-7).

#ifndef THYLACINE_WATERHOLE_H
#define THYLACINE_WATERHOLE_H

#include <thylacine/types.h>

struct Burrow;
struct Dev;
struct Spoor;

extern struct Dev devwaterhole;

#define DEVWATERHOLE_DC  'w'
#define WATERHOLE_MAGIC  0x4C484157u     // "WAHL" little-endian

// Registers devwaterhole. Called from kernel/main.c beside hypha_init.
void waterhole_init(void);

// Whole pages for `size` bytes in *pages (0 for 0). -T_E_INVAL past the largest.
int waterhole_pages(u64 size, u32 *pages);

// A new waterhole of `size` bytes, 0 for one to be sized later. 0 with the caller
// owning the Spoor, or -T_E_INVAL / -T_E_NOMEM with *out NULL and nothing held. The
// caller has the pages counted already (handle_held_reserve).
int waterhole_create(u64 size, bool exempt, struct Spoor **out);

// Gives a waterhole created with 0 its size: handle_held_give's `give`, whose arg is
// this. Takes over `memory`'s one reference on success. -T_E_INVAL when it has a size
// already, -T_E_BADF when its last descriptor has closed.
struct waterhole_gift {
    u64            size;
    struct Burrow *memory;
};
int waterhole_give(struct Spoor *c, void *gift);

// Is c a waterhole; its size in *size if so (0: none yet).
bool waterhole_is(struct Spoor *c, u64 *size);

// Its memory, with a handle reference the caller drops by burrow_unref; NULL while it
// has no size or once its last descriptor has closed.
struct Burrow *waterhole_memory(struct Spoor *c);

#ifdef KERNEL_TESTS
u64 waterhole_total_allocated(void);
u64 waterhole_total_freed(void);
#endif

#endif  // THYLACINE_WATERHOLE_H

// Where a Raspberry Pi's firmware is asked for a picture, by the device tree, and which registers are the display's.
// docs/BOARD-SCREEN-DESIGN.md 4 and 6.

#ifndef THYLACINE_ARCH_ARM64_FWSCREEN_TREE_H
#define THYLACINE_ARCH_ARM64_FWSCREEN_TREE_H

#include "../../mm/rammap.h"

#include <thylacine/types.h>

#define FWSCREEN_MAILBOX 0x40u  // bytes of its registers

struct fwscreen_regs {
    paddr_t mailbox;            // of the first register; all of them lie in one page
    u32 page_bus;               // where the firmware has the page of the questions
    u32 ram_bus;                // the one window in which that page is: from here,
    paddr_t ram_pa;             // to there,
    u64 ram_size;               // so long
};

// `page` is that page, whole. 0 and *r, or what is missing. No register lies at or above `reach`.
const char *fwscreen_from_tree(const struct ram_map *m, paddr_t reach, paddr_t page, struct fwscreen_regs *r);

// The kinds of node that are the display's, one after the other, on or off; 0 behind the last. A tree without the first of
// them gets no picture: who else is there would not be known.
const char *fwscreen_display(u32 i);

#endif // THYLACINE_ARCH_ARM64_FWSCREEN_TREE_H

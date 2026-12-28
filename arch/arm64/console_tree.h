// Which registers the kernel's console has on this board, by its device tree. The one that
// firmware names (`stdout-path`), a PL011 or the BCM2835's AUX UART, or, where it names none,
// the first PL011 that is on.
// Never another one than was named: that would be somebody else's.

#ifndef THYLACINE_ARCH_ARM64_CONSOLE_TREE_H
#define THYLACINE_ARCH_ARM64_CONSOLE_TREE_H

#include "../../mm/rammap.h"

#include "uart.h"

#include <thylacine/types.h>

enum console_state {
    CONSOLE_FOUND,
    CONSOLE_NONE,           // the tree names none and has no PL011 that is on
    CONSOLE_NOWHERE,        // it names what is not there
    CONSOLE_OFF,            // that node is not on
    CONSOLE_UNKNOWN,        // it is of a kind that we have no driver for
    CONSOLE_NO_REGISTERS,   // its registers cannot be read, or are fewer than we use
    CONSOLE_OVER_MEMORY,    // they share a page with RAM, or with what firmware keeps
    CONSOLE_ASLEEP,         // firmware left it switched off (uart_use says so)
};

struct console_regs {
    u32 node;
    enum uart_kind kind;
    paddr_t pa;             // of the first register; not always at the start of a page
    paddr_t power;          // UART_AUX: the word whose lowest bit says that it is on
};

// Asked before the first access to any register of it. `m` has the banks and all that
// firmware keeps; no register lies at or above `reach`. *c is set when it is FOUND.
enum console_state console_from_tree(const struct ram_map *m, paddr_t reach, struct console_regs *c);

// Why there is none. Not before the MMU is on: it may read a pointer from the image.
const char *console_state_str(enum console_state s);

#endif // THYLACINE_ARCH_ARM64_CONSOLE_TREE_H

// See console_tree.h.

#include "console_tree.h"
#include "uart.h"

#include <thylacine/dtb.h>
#include <thylacine/page.h>

static const char PL011[] = "arm,pl011";

static bool first_pl011(u32 *node) {
    for (*node = DTB_NODE_NONE; dtb_next_compat(PL011, node); )
        if (dtb_node_enabled(*node)) return true;
    return false;
}

enum console_state console_from_tree(const struct ram_map *m, paddr_t reach, struct console_regs *c) {
    u32 node;
    const enum dtb_reg named = dtb_stdout(&node);
    if (named == DTB_REG_BAD) return CONSOLE_NOWHERE;
    if (named == DTB_REG_NONE && !first_pl011(&node)) return CONSOLE_NONE;
    if (!dtb_node_enabled(node)) return CONSOLE_OFF;
    if (!dtb_node_compat(node, PL011)) return CONSOLE_UNKNOWN;

    u64 pa, size;
    if (dtb_node_reg(node, 0, &pa, &size) != DTB_REG_OK || size < UART_PL011_SPAN || (pa & 3u) != 0)
        return CONSOLE_NO_REGISTERS;
    const paddr_t start = pa & ~(paddr_t)(PAGE_SIZE - 1);
    if (reach < PAGE_SIZE || pa > reach - PAGE_SIZE) return CONSOLE_NO_REGISTERS;
    const paddr_t end = (pa + UART_PL011_SPAN + PAGE_SIZE - 1) & ~(paddr_t)(PAGE_SIZE - 1);
    if (end > reach) return CONSOLE_NO_REGISTERS;
    // Whole pages, for that is what the mapping takes.
    if (ram_touches(m, start, end - start)) return CONSOLE_OVER_MEMORY;
    c->node = node;
    c->pa = pa;
    return CONSOLE_FOUND;
}

const char *console_state_str(enum console_state s) {
    switch (s) {
    case CONSOLE_FOUND:        return "found";
    case CONSOLE_NONE:         return "the device tree names none";
    case CONSOLE_NOWHERE:      return "the device tree names one that is not there";
    case CONSOLE_OFF:          return "the one that the device tree names is not on";
    case CONSOLE_UNKNOWN:      return "no driver for the one that the device tree names";
    case CONSOLE_NO_REGISTERS: return "its registers cannot be used";
    case CONSOLE_OVER_MEMORY:  return "its registers lie over memory";
    }
    return "?";
}

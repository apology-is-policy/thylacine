// See console_tree.h.

#include "console_tree.h"
#include "uart.h"

#include <thylacine/dtb.h>
#include <thylacine/page.h>

static const char PL011[] = "arm,pl011";
static const char AUX_UART[] = "brcm,bcm2835-aux-uart";
static const char AUX[] = "brcm,bcm2835-aux";

#define AUX_CLOCK_UART 0u       // the first of the three ports that the switch is for
#define AUX_POWER      4u       // where in its registers the switch is

static bool first_pl011(u32 *node) {
    for (*node = DTB_NODE_NONE; dtb_next_compat(PL011, node); )
        if (dtb_node_enabled(*node)) return true;
    return false;
}

// The switch of an AUX UART whose registers begin at `pa`. It has to be in their page, which is
// the one that the kernel holds.
static bool aux_power(u32 uart, paddr_t pa, paddr_t *power) {
    u32 node, which;
    u64 at, size;
    if (!dtb_node_clock(uart, &node, &which) || which != AUX_CLOCK_UART) return false;
    if (!dtb_node_enabled(node) || !dtb_node_compat(node, AUX)) return false;
    if (dtb_node_reg(node, 0, &at, &size) != DTB_REG_OK || size < AUX_POWER + 4u || (at & 3u) != 0) return false;
    *power = at + AUX_POWER;
    return (*power ^ pa) < PAGE_SIZE;
}

enum console_state console_from_tree(const struct ram_map *m, paddr_t reach, struct console_regs *c) {
    u32 node;
    const enum dtb_reg named = dtb_stdout(&node);
    if (named == DTB_REG_BAD) return CONSOLE_NOWHERE;
    if (named == DTB_REG_NONE && !first_pl011(&node)) return CONSOLE_NONE;
    if (!dtb_node_enabled(node)) return CONSOLE_OFF;
    const bool aux = dtb_node_compat(node, AUX_UART);
    if (!aux && !dtb_node_compat(node, PL011)) return CONSOLE_UNKNOWN;
    const u64 span = aux ? UART_AUX_SPAN : UART_PL011_SPAN;

    u64 pa, size;
    paddr_t power = 0;
    if (dtb_node_reg(node, 0, &pa, &size) != DTB_REG_OK || size < span || (pa & 3u) != 0)
        return CONSOLE_NO_REGISTERS;
    if (pa >= reach || span > reach - pa) return CONSOLE_NO_REGISTERS;
    if (aux && !aux_power(node, pa, &power)) return CONSOLE_NO_REGISTERS;
    // The mapping takes whole pages, and what the map has are whole pages too: to share a
    // page with one of them is to touch it.
    if (ram_touches(m, pa, span)) return CONSOLE_OVER_MEMORY;
    *c = (struct console_regs){ .node = node, .kind = aux ? UART_AUX : UART_PL011, .pa = pa, .power = power };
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
    case CONSOLE_ASLEEP:       return "firmware left the one that the device tree names switched off";
    }
    return "?";
}

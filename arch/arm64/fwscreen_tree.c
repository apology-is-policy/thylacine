// See fwscreen_tree.h.

#include "fwscreen_tree.h"

#include <thylacine/dtb.h>
#include <thylacine/page.h>

static const char FIRMWARE[] = "raspberrypi,bcm2835-firmware";
static const char MAILBOX[] = "brcm,bcm2835-mbox";

// The window of `bus` that has all of the page, which has to be the only one.
static bool window(u32 bus, paddr_t page, struct fwscreen_regs *r) {
    bool found = false;
    enum dtb_reg got;
    u64 dev, pa, size;
    for (u32 i = 0; (got = dtb_dma_window(bus, i, &dev, &pa, &size)) != DTB_REG_NONE; i++) {
        if (got == DTB_REG_BAD) return false;
        // Its length first: an address of the firmware has 32 bits.
        if (size < PAGE_SIZE || size > 1ull << 32 || dev > (1ull << 32) - size) continue;
        if (page - pa > size - PAGE_SIZE) continue;             // it wraps where the page lies before it
        if (found) return false;
        found = true;
        r->ram_bus = (u32)dev;
        r->ram_pa = pa;
        r->ram_size = size;
        r->page_bus = (u32)(dev + (page - pa));
    }
    return found;
}

// The kernel holds what has a place (mmio_handle.c). A program could have the rest of the display while it draws.
static bool all_placed(void) {
    u64 pa, size;
    for (u32 i = 0; fwscreen_display(i); i++)
        for (u32 node = DTB_NODE_NONE; dtb_next_compat(fwscreen_display(i), &node); ) {
            const int regs = dtb_node_regs(node);
            if (regs < 0) return false;
            for (int at = 0; at < regs; at++) if (dtb_node_reg(node, (u32)at, &pa, &size) == DTB_REG_BAD) return false;
        }
    return true;
}

const char *fwscreen_from_tree(const struct ram_map *m, paddr_t reach, paddr_t page, struct fwscreen_regs *r) {
    u32 firmware, mailbox, bus, other = DTB_NODE_NONE;
    u64 pa, size;
    if (!dtb_first_enabled(FIRMWARE, &firmware)) return "this board has no such firmware";
    for (u32 node = firmware; dtb_next_compat(FIRMWARE, &node); )
        if (dtb_node_enabled(node)) return "the device tree has two such firmwares";
    if (!dtb_next_compat(fwscreen_display(0), &other) || dtb_node_reg(other, 0, &pa, &size) != DTB_REG_OK) return "no display that we know";
    if (!all_placed()) return "the device tree does not place all of the display's registers";

    if (!dtb_node_mailbox(firmware, &mailbox) || !dtb_node_enabled(mailbox) || !dtb_node_compat(mailbox, MAILBOX))
        return "the device tree does not say which mailbox is the firmware's";
    if (dtb_node_reg(mailbox, 0, &pa, &size) != DTB_REG_OK || size < FWSCREEN_MAILBOX || (pa & 3u) != 0) return "the mailbox's registers cannot be used";
    const paddr_t first = pa & ~(paddr_t)(PAGE_SIZE - 1);
    if (pa - first > PAGE_SIZE - FWSCREEN_MAILBOX || first >= reach || PAGE_SIZE > reach - first) return "the mailbox's registers cannot be used";
    // What the map has are whole pages: to share a page with one of them is to touch it.
    if (ram_touches(m, pa, FWSCREEN_MAILBOX)) return "the mailbox's registers lie over memory";

    // Both on one bus, and that says how its devices see our memory.
    if (!dtb_node_parent(mailbox, &bus) || !dtb_node_parent(firmware, &other) || bus != other || !window(bus, page, r))
        return "the device tree does not say where the firmware has our memory";
    r->mailbox = pa;
    return 0;
}

const char *fwscreen_display(u32 i) {
    static const char *const kinds[] = {
        "brcm,bcm2711-hvs",         // makes the picture's lines, for all of these
        "brcm,bcm2711-pixelvalve0", "brcm,bcm2711-pixelvalve1", "brcm,bcm2711-pixelvalve2", "brcm,bcm2711-pixelvalve3", "brcm,bcm2711-pixelvalve4",
        "brcm,bcm2835-dsi0", "brcm,bcm2711-dsi1", "brcm,bcm2835-dpi", "brcm,bcm2711-vec",
        "brcm,bcm2835-txp",         // writes a picture to memory
        "brcm,bcm2711-hdmi0", "brcm,bcm2711-hdmi1", "brcm,bcm2711-hdmi-i2c",
        "brcm,brcm2711-dvp",        // both HDMIs' clocks and resets; the name is spelled so
        "brcm,bcm2711-l2-intc",     // and their interrupts
    };
    return i < sizeof(kinds) / sizeof(kinds[0]) ? kinds[i] : 0;
}

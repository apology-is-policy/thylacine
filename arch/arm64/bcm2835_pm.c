// The BCM2835's power block. See bcm2835_pm.h.
//
// It is in no public manual. What is used here is what the vendor's Linux, U-Boot and QEMU
// agree on; docs/BOARD-MEMORY-DESIGN.md section 18 has it.

#include "bcm2835_pm.h"

#include "mmio.h"
#include "timer.h"

#include <thylacine/dtb.h>
#include <thylacine/mmio_handle.h>

#define PM_RSTC           0x1cu
#define PM_RSTC_AT_END    (3u << 4)        // what the watchdog does when it runs out
#define PM_RSTC_RESET     (2u << 4)        // that: everything starts anew
#define PM_RSTS           0x20u
#define PM_RSTS_PARTITION 0x555u           // what firmware starts from; all six bits: nothing, it halts
#define PM_WDOG           0x24u
#define PM_SPAN           (PM_WDOG + 4u)

#define PM_PASSWORD       0x5a000000u      // a write without it is ignored
#define PM_VALUE          0x00ffffffu

#define PM_TICKS          10u              // of 65536 a second
#define PM_WAIT_NS        100000000ull
#define PM_ROUNDS_MAX     (1u << 24)       // for a clock that stands; each round reads a register

static volatile u8 *g_pm;

static u32 pm_read(u32 reg) { return io_read32(g_pm + reg) & PM_VALUE; }

static void pm_write(u32 reg, u32 value) { io_write32(g_pm + reg, PM_PASSWORD | value); }

void bcm2835_pm_init(void) {
    u32 node;
    u64 pa, size;
    if (!dtb_first_enabled(BCM2835_PM_COMPAT, &node)) return;
    if (dtb_node_reg(node, 0, &pa, &size) != DTB_REG_OK || size < PM_SPAN || (pa & 3u) != 0) return;
    g_pm = kobj_mmio_map_kernel(pa, PM_SPAN);
}

bool bcm2835_pm_present(void) { return g_pm != NULL; }

void bcm2835_pm_end(bool reboot) {
    if (!g_pm) return;
    const u32 kept = pm_read(PM_RSTS) & ~PM_RSTS_PARTITION;
    pm_write(PM_RSTS, reboot ? kept : kept | PM_RSTS_PARTITION);
    pm_write(PM_WDOG, PM_TICKS);
    pm_write(PM_RSTC, (pm_read(PM_RSTC) & ~PM_RSTC_AT_END) | PM_RSTC_RESET);
    const u64 start = timer_now_ns();
    for (u32 i = 0; i < PM_ROUNDS_MAX && timer_now_ns() - start < PM_WAIT_NS; i++) (void)pm_read(PM_WDOG);
}

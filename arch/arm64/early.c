// See early.h, and docs/BOARD-MEMORY-DESIGN.md, section 13.

#include "early.h"

#include "directmap.h"
#include "gic.h"
#include "mmu.h"
#include "sections.h"
#include "uart.h"

#include "../../mm/phys.h"
#include "../../mm/ramtree.h"

#include <thylacine/dtb.h>
#include <thylacine/extinction.h>
#include <thylacine/page.h>

static enum console_state g_console;
static struct console_regs g_console_regs;

// Raw counts, for no emulator says what an access to memory costs with the MMU off.
static u64 g_ticks[5];
// start.S: before and after the caches are swept and the MMU is on.
u64 g_early_sweep[2];

static void stamp(u32 i) {
    u64 now;
    __asm__ __volatile__("isb\n mrs %0, cntvct_el0" : "=r"(now));
    g_ticks[i] = now;
}

static void find_console(void) {
    g_console = console_from_tree(phys_map(), 1ull << mmu_pa_bits(), &g_console_regs);
    if (g_console == CONSOLE_FOUND && !uart_use(g_console_regs.kind, g_console_regs.pa, g_console_regs.power))
        g_console = CONSOLE_ASLEEP;
}

void early_inventory(void) {
    stamp(0);
    const paddr_t tree = (paddr_t)_saved_dtb_ptr;
    // No console can be known yet, so this line stays in memory (uart.h).
    if (!dtb_init(tree)) extinction_with_addr("the device tree cannot be read, for the reason", dtb_health());
    stamp(1);

    const struct ram_boot boot = {
        .image = { (paddr_t)(uintptr_t)_kernel_start,
                   ((paddr_t)(uintptr_t)_kernel_end + PAGE_SIZE - 1) & ~(paddr_t)(PAGE_SIZE - 1) },
        .tree = tree,
        .tree_size = dtb_get_total_size(),
        .reach = DIRECTMAP_REACH,
    };
    struct ram_fault f;
    const bool laid = phys_discover(&boot, &f);
    stamp(2);
    // The console is asked for against the banks and firmware's own; without all of them it
    // could be RAM that we would write to.
    if (laid || f.known) find_console();
    else g_console = CONSOLE_OVER_MEMORY;
    stamp(3);
    if (laid) return;
    uart_puts("  mem:  ");
    uart_puts(f.who);
    uart_puts(" ");
    uart_puts(f.why);
    uart_puts(" (");
    uart_puthex64(f.start);
    uart_puts(" + ");
    uart_puthex64(f.size);
    uart_puts(")\n");
    extinction("this board's memory cannot be laid out");
}

void early_tables(u64 slide) {
    mmu_build_first(slide, (paddr_t)_saved_dtb_ptr, dtb_get_total_size());
    uart_map();
    stamp(4);
}

enum console_state early_console(void) {
    return g_console;
}

bool early_console_spi(u32 *intid, bool *level) {
    return g_console == CONSOLE_FOUND && dtb_node_spi(g_console_regs.node, gic_node(), intid, level);
}

void early_print_times(void) {
    static const char *const names[] = { "tree ", ", memory ", ", console ", ", tables ", ", caches " };
    u64 hz;
    __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(hz));
    if (hz == 0) return;
    uart_puts("  early: ");
    for (u32 i = 0; i < 5; i++) {
        // The slide is chosen between the console and the tables, and counted with these.
        const u64 ticks = i < 4 ? g_ticks[i + 1] - g_ticks[i] : g_early_sweep[1] - g_early_sweep[0];
        uart_puts(names[i]);
        uart_putdec(ticks * 1000000ull / hz);
    }
    uart_puts(" us before the MMU was on\n");
}

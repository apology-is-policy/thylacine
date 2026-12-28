// What the boot CPU does in C before the MMU is on (start.S): it reads the device tree,
// makes the map of memory, finds the console, and builds the first page tables.
//
// The rules of that time, for every file with code that runs then:
//   - Memory is Device memory. No access that is not aligned to its own size: such files
//     are built with -mstrict-align (kernel/CMakeLists.txt). No exclusive.
//   - A pointer that the image holds ready (a table of strings, a function's address in an
//     initializer) is the link address, and after kaslr_init a high one. Neither can be
//     followed. An address that the code itself works out is a physical one and can.
//   - Every store goes past the cache, so start.S discards the image's lines after the
//     last one, and no C runs between that and the MMU.

#ifndef THYLACINE_ARCH_ARM64_EARLY_H
#define THYLACINE_ARCH_ARM64_EARLY_H

#include "console_tree.h"

#include <thylacine/types.h>

// Stops the boot, with a line where there is a console to say it on, when the tree is not
// whole, when it contradicts itself, or when something was loaded over something.
void early_inventory(void);

// The page tables, for the slide that kaslr_init chose, and the console's high address.
void early_tables(u64 slide);

enum console_state early_console(void);
// The console's interrupt line, by the device tree. False without a console, or when it has
// no line that the kernel can take. After gic_init.
bool early_console_spi(u32 *intid, bool *level);

// The banner's line on how long each part took.
void early_print_times(void);

#endif // THYLACINE_ARCH_ARM64_EARLY_H

// What the kernel prints, on a monitor, in a picture that a Raspberry Pi's firmware gives: when the card's boot settings
// ask for it, for a board of which nobody can reach the wire. Output only, and no trusted path.
// docs/BOARD-SCREEN-DESIGN.md.

#ifndef THYLACINE_ARCH_ARM64_FWSCREEN_H
#define THYLACINE_ARCH_ARM64_FWSCREEN_H

#include <thylacine/types.h>

// Asks the firmware, once, and paints what was printed so far. On the boot CPU with the MMU on and interrupts off, before
// phys_init: nobody else talks to the firmware then, and no program has a secret in memory yet. The kernel has some (the
// stack's guard, the slide, the tree's seeds). So it ends the boot when nobody can say what the monitor shows.
void fwscreen_init(void);

// Whether there is a picture. All of the below is nothing without one.
bool fwscreen_on(void);

// Paints what was printed since. By the boot CPU before whatever may never come back, until fwscreen_start gives that to a
// thread.
void fwscreen_turn(void);
void fwscreen_start(void);

// The last words of a kernel that ends: what was printed from byte `from` on, without the registers' values, in lines that
// are kept for them; and in the log what came before them, unless somebody else is painting there. Behind all that goes over the wire. From any CPU,
// with whatever lock held.
void fwscreen_last(u64 from);

// What no program may have, piece by piece: the picture's memory, or the mailbox when the firmware may still write
// behind a question of ours. False behind the last.
bool fwscreen_held(u32 i, u64 *pa, u64 *size, const char **what);

#if defined(KERNEL_TESTS) || defined(THYLACINE_FAULT_TEST_screen_gone)
// Memory of ours as the picture, painted anew, on a machine without one; without one, what was before.
void fwscreen_show_for_test(u32 *px, u32 pitch);
// The picture's address leads nowhere from now on.
void fwscreen_lose_for_test(void);
#endif

#endif // THYLACINE_ARCH_ARM64_FWSCREEN_H

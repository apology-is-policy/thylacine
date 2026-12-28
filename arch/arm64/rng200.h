// The random number generator of the BCM2711 (Raspberry Pi 4 and CM4), "RNG200" -- the strong
// source of a machine whose CPU has no RNDR. kernel/random.c is its one user and calls it
// under one lock.
#ifndef THYLACINE_ARCH_ARM64_RNG200_H
#define THYLACINE_ARCH_ARM64_RNG200_H

#include <thylacine/types.h>

#define RNG200_COMPAT "brcm,bcm2711-rng200"

// Finds the one that the device tree names and starts it when it is off: its first quarter of
// a second passes while the boot goes on. One that already runs is taken as it is, since
// firmware may be using it.
void rng200_init(void);

bool rng200_present(void);

// `words` words, one at least, all of them or none, within `wait_ms`. None are given when the
// generator says that it has failed, or when a word comes again. After a false nothing of them
// is left in `out`, and the generator has been started anew, unless it is still warming up from
// the last time: a later call may find it well.
bool rng200_read(u32 *out, u32 words, u32 wait_ms);

#endif

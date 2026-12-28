// Registers and a clock of tools/host-tests/rng200.c, in place of the machine's.
#ifndef RNG200_FIRST_H
#define RNG200_FIRST_H
#define THYLACINE_ARM64_MMIO_H
#define THYLACINE_ARCH_ARM64_TIMER_H
#include <thylacine/types.h>
u32 io_read32(const volatile void *address);
void io_write32(volatile void *address, u32 value);
u64 timer_now_ns(void);
#endif

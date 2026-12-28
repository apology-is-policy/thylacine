// Registers and a clock of a test's own, in place of the machine's.
#ifndef DEVICE_FIRST_H
#define DEVICE_FIRST_H
#define THYLACINE_ARM64_MMIO_H
#define THYLACINE_ARCH_ARM64_TIMER_H
#include <thylacine/types.h>
u32 io_read32(const volatile void *address);
void io_write32(volatile void *address, u32 value);
u64 timer_now_ns(void);
#endif

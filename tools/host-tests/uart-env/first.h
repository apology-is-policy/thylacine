// Registers, a clock and locks of tools/host-tests/uart.c, in place of the machine's.
#ifndef UART_FIRST_H
#define UART_FIRST_H
#define THYLACINE_ARM64_MMIO_H
#define THYLACINE_ARCH_ARM64_TIMER_H
#define THYLACINE_ARCH_ARM64_CACHE_H
#define THYLACINE_SPINLOCK_H
#define THYLACINE_SMP_H
#include <thylacine/types.h>
u32 io_read32(const volatile void *address);
void io_write32(volatile void *address, u32 value);
u64 timer_now_ns(void);
u64 timer_get_counter(void);
unsigned smp_cpu_idx_self(void);
typedef struct spin_lock { u32 value; } spin_lock_t;
typedef u64 irq_state_t;
#define SPIN_LOCK_INIT ((spin_lock_t){ 0 })
irq_state_t spin_lock_irqsave(spin_lock_t *lock);
void spin_unlock_irqrestore(spin_lock_t *lock, irq_state_t state);
bool spin_trylock_raw(spin_lock_t *lock);
void spin_unlock_raw(spin_lock_t *lock);
void dc_cvac(const volatile void *address);
void dsb_sy(void);
#endif

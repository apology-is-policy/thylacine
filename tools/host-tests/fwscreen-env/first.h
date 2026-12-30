// What arch/arm64/fwscreen.c asks of the rest of the kernel, for tools/host-tests/fwscreen.c, in place of the kernel's.
#ifndef FWSCREEN_FIRST_H
#define FWSCREEN_FIRST_H
#define THYLACINE_ARCH_ARM64_CACHE_H
#define THYLACINE_ARM64_MMIO_H
#define THYLACINE_ARCH_ARM64_TIMER_H
#define THYLACINE_PROC_H
#define THYLACINE_RENDEZ_H
#define THYLACINE_SCHED_H
#define THYLACINE_THREAD_H
#include <thylacine/types.h>
u32 io_read32(const volatile void *address);
void io_write32(volatile void *address, u32 value);
void dc_civac_range(const volatile void *address, unsigned long bytes);
void dsb_sy(void);
u64 timer_now_ns(void);
u64 timer_get_counter(void);
u64 timer_read_hz(void);
struct Rendez { int nobody; };
#define RENDEZ_INIT { 0 }
int tsleep(struct Rendez *r, int (*cond)(void *), void *arg, u64 deadline);
struct Proc;
struct Thread;
struct Proc *kproc(void);
struct Thread *thread_create(struct Proc *p, void (*entry)(void));
void ready(struct Thread *t);
#endif

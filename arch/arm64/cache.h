// Cache maintenance by address, to the point of coherency: for what somebody reads or writes
// past the caches. Each needs a dsb_sy behind the last of them.
#ifndef THYLACINE_ARCH_ARM64_CACHE_H
#define THYLACINE_ARCH_ARM64_CACHE_H

static inline void dc_cvac(const volatile void *p) {
    __asm__ __volatile__("dc cvac, %0" :: "r"(p) : "memory");
}

// Cleaned and invalidated: a stray dirty copy goes to memory and is not lost.
static inline void dc_civac(const volatile void *p) {
    __asm__ __volatile__("dc civac, %0" :: "r"(p) : "memory");
}

// Every line of [at, at + bytes), by the shortest that any cache on the way has.
static inline void dc_civac_range(const volatile void *at, unsigned long bytes) {
    unsigned long ctr;
    __asm__ __volatile__("mrs %0, ctr_el0" : "=r"(ctr));
    const unsigned long line = 4ul << ((ctr >> 16) & 0xf), end = (unsigned long)at + bytes;
    for (unsigned long p = (unsigned long)at & ~(line - 1); p < end; p += line) dc_civac((const volatile void *)p);
}

static inline void dsb_sy(void) { __asm__ __volatile__("dsb sy" ::: "memory"); }

#endif

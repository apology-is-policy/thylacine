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

static inline void dsb_sy(void) { __asm__ __volatile__("dsb sy" ::: "memory"); }

#endif

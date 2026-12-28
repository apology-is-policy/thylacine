// The kernel's spinlock for a host program with one thread: mm/buddy.c masks interrupts
// with instructions that a program may not run.
#ifndef THYLACINE_SPINLOCK_H
#define THYLACINE_SPINLOCK_H

typedef struct { int held; } spin_lock_t;
typedef int irq_state_t;

static inline void spin_lock_init(spin_lock_t *l) { l->held = 0; }
static inline irq_state_t spin_lock_irqsave(spin_lock_t *l) {
    if (l->held++) __builtin_trap();
    return 0;
}
static inline void spin_unlock_irqrestore(spin_lock_t *l, irq_state_t s) {
    (void)s;
    if (--l->held) __builtin_trap();
}

#endif // THYLACINE_SPINLOCK_H

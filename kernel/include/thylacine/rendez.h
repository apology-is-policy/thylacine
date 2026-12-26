// Rendez — Plan 9 single-waiter rendezvous (P2-Bb).
//
// Per ARCH §8.5 (wakeup atomicity, invariant I-9) and §8.8 (Plan 9
// idiom layer). A Rendez pairs one waiter with one waker over a
// caller-supplied condition; sleep(r, cond, arg) blocks until cond
// returns true, wakeup(r) wakes the waiting thread.
//
// Atomicity comes from r->lock: cond is checked under the lock, and
// any sleep transition happens before the lock is released. wakeup
// holds the lock while clearing the waiter and transitioning the
// thread back to RUNNABLE. The discipline maps directly to the
// scheduler.tla actions:
//
//   sleep   ↔ WaitOnCond   (atomic cond-check + sleep + enqueue).
//   wakeup  ↔ WakeAll      (atomic clear + RUNNABLE transition).
//
// scheduler.tla NoMissedWakeup proves that under this protocol, a
// wakeup cannot be lost between the cond check and the sleep
// transition. The buggy variant (BuggyCheck + BuggySleep splitting
// the protocol) produces a counterexample at depth 4.
//
// Single-waiter: at most one thread may sleep on a Rendez at a time.
// Multi-waiter wait queues are a Phase 5 addition (poll, futex). The
// single-waiter restriction is structurally a special case of the
// scheduler.tla multi-waiter spec — invariants carry over (a
// singleton-or-empty waiters set still satisfies "cond=TRUE ⇒
// waiters={}" under the same protocol).

#ifndef THYLACINE_RENDEZ_H
#define THYLACINE_RENDEZ_H

#include <thylacine/spinlock.h>

struct Thread;

struct Rendez {
    spin_lock_t    lock;
    struct Thread *waiter;     // NULL or the single sleeper
};

// Static initializer for file-scope or struct-embedded Rendez.
#define RENDEZ_INIT  ((struct Rendez){ SPIN_LOCK_INIT, NULL })

// Initialize a Rendez at runtime (e.g., for kmem-allocated objects
// that contain one).
static inline void rendez_init(struct Rendez *r) {
    spin_lock_init(&r->lock);
    r->waiter = NULL;
}

// Sleep until cond(arg) returns nonzero. Atomic with respect to a
// concurrent wakeup(r): if cond is already true at sleep entry,
// returns immediately without state transition (fast path); otherwise
// transitions current thread to SLEEPING under r->lock, drops the
// lock, calls sched() to switch out, and on resume re-checks cond.
//
// Preconditions:
//   - r is initialized (rendez_init / RENDEZ_INIT).
//   - cond is a side-effect-free predicate that may be evaluated
//     multiple times. cond is called under r->lock; cond's reads of
//     the producer's state must therefore be paired with a producer
//     write that also holds r->lock (or is followed by wakeup(r)
//     which takes r->lock).
//   - Caller is NOT in IRQ context; sleep() may yield indefinitely.
//   - At most one thread may sleep on a given Rendez at a time
//     (single-waiter convention). Extincts on second sleeper.
//
// Returns SLEEP_OK when cond became true (the normal wake), or SLEEP_INTR
// when the caller's Proc is group-terminating (ARCH §7.9.1 / §8.8.1, task
// #811): the sleep was death-interrupted and the caller MUST unwind (release
// locks, free transient state) and return -- the Thread then dies at its
// EL0-return die-check (`el0_return_die_check`). The value the caller
// ultimately returns to userspace is immaterial; a group-flagged Thread never
// re-enters EL0. Callers that have nothing to unwind may ignore the return.
//
// SLEEP_NOTEINTR (item 11, ARCH §8.8.3) is the NON-death sibling: the wait was
// interrupted by a deliverable CAUGHT note (a handler is installed, or the Proc
// self-manages its notes fd), so the Thread must unwind BUT LIVES -- it returns
// to userspace and CONTINUES. The caller returns -T_E_INTR and the queued note
// is delivered at the EL0-return tail. Because the Thread continues, the unwind
// on SLEEP_NOTEINTR must be FULLY EINTR-safe (no half-held lock, no leaked
// ref/fid, no half-applied side effect a retry would double) -- stronger than
// the death-unwind's obligation, which is why it is a DISTINCT code each site
// opts into rather than a widening of SLEEP_INTR. A site that has not opted in
// never receives it (the sleep primitives gate the caught-note check).
#define SLEEP_OK        0   // cond satisfied -- normal return
#define SLEEP_INTR      1   // group-terminate death-interrupt -- caller unwinds + dies
#define SLEEP_NOTEINTR  2   // caught-note interrupt (item 11) -- caller unwinds + returns -EINTR, LIVES
int sleep(struct Rendez *r, int (*cond)(void *arg), void *arg);

// item 11 (ARCH §8.8.3): the caught-note-interruptible variant of sleep().
// Identical to sleep() except it ALSO returns SLEEP_NOTEINTR when a deliverable
// caught note interrupts the wait (a handler is installed / the Proc self-
// manages its notes fd). Death is still checked first (SLEEP_INTR wins). Only a
// site whose unwind is FULLY EINTR-safe may call this; it maps SLEEP_NOTEINTR
// to -T_E_INTR. sleep() (above) never returns SLEEP_NOTEINTR.
int sleep_noteintr(struct Rendez *r, int (*cond)(void *arg), void *arg);

// The narrower variant (DEBUG-FS-DESIGN §5g): returns SLEEP_INTR for group death
// alone. A terminate latch and a caught note wake it and are absorbed -- it
// re-checks cond and sleeps again. For the waits a latch must not end: the three
// stop parks and the two parent suspends.
int sleep_death_only(struct Rendez *r, int (*cond)(void *arg), void *arg);

// For a wait that nothing but CPUs bounds: no server, no peer's pace, no person. To the pick
// of a caught note (ARCH 8.8.3) the thread is in no wait: it may be designated and keeps what
// it is designated for, since it reaches its tail soon. SLEEP_INTR is a death that is decided,
// group death or a committed one, or a stop, where the caller has set stop_unwinds. A terminate
// latch does not end it: at the tail the note waits its turn behind a handler that comes first,
// and a wait must not decide otherwise.
int sleep_brief(struct Rendez *r, int (*cond)(void *arg), void *arg);

// Wake the (at most one) thread sleeping on r. If no thread is
// sleeping, wakeup is a no-op. Returns 1 if a waiter was woken,
// 0 otherwise.
//
// The caller is expected to have made cond's predicate true BEFORE
// calling wakeup — sleep's resume re-checks cond under r->lock and
// loops back if it's still false. The scheduler.tla WakeAll model
// is "set cond := TRUE atomically with waking the waiters"; the
// impl achieves the same atomicity by holding r->lock during both
// the producer's state mutation (caller-side) and the wakeup's
// waiter-clear (here). Concretely: producer must take r->lock, set
// the condition, wakeup(r) (which re-takes r->lock — re-entrancy not
// supported; the lock is dropped between).
//
// May be called from IRQ context (the lock is irqsave).
int wakeup(struct Rendez *r);

// P5-tsleep return values.
#define TSLEEP_AWOKEN     1     // cond became true (a wakeup, or cond
                                //   already true at entry / on resume).
#define TSLEEP_TIMEDOUT   0     // the deadline passed; cond never true.
#define TSLEEP_INTR     (-1)    // group-terminate death-interrupt (ARCH §8.8.1,
                                //   task #811): caller unwinds + returns; the
                                //   Thread dies at its EL0-return die-check.
                                //   Distinct from AWOKEN/TIMEDOUT so a caller's
                                //   `== TSLEEP_TIMEDOUT` test never mistakes it.
#define TSLEEP_NOTEINTR (-2)    // caught-note interrupt (item 11, ARCH §8.8.3):
                                //   the tsleep twin of SLEEP_NOTEINTR -- caller
                                //   unwinds + returns -T_E_INTR, the Thread
                                //   LIVES. Distinct from _INTR/_TIMEDOUT so a
                                //   caller can route it to EINTR, not death.

// sleep, bounded by an absolute deadline. Identical to sleep() except
// the wait ALSO ends when monotonic time (timer_now_ns) reaches
// `deadline_ns`: the waiter is then woken with TSLEEP_TIMEDOUT even
// though cond never became true.
//
// `deadline_ns` is an ABSOLUTE timestamp on the timer_now_ns() timebase
// — a caller computes it as `timer_now_ns() + timeout_ns` and must keep
// that sum from wrapping u64 (a wrapped, now-in-the-past deadline times
// out at once; a wrap to exactly 0 reads as "no deadline"). `deadline_ns
// == 0` means "no deadline": tsleep is then exactly sleep() and returns
// TSLEEP_AWOKEN.
//
// The deadline is delivered off the 1 kHz scheduler tick, so it is
// observed at ~1 ms granularity — a tsleep may overshoot its deadline by
// up to one tick. tsleep is a coarse backstop (a hung-server timeout;
// poll / futex deadlines), not a high-resolution timer.
//
// Returns TSLEEP_AWOKEN if the wait ended on the condition, or
// TSLEEP_TIMEDOUT if it ended on the deadline. cond has precedence: a
// wait satisfied right as the deadline lapses returns TSLEEP_AWOKEN.
//
// Same preconditions as sleep() (single-waiter, not IRQ context). cond
// is evaluated under r->lock AND the global timer-wait lock — keep it
// quick. Modeled by specs/tsleep.tla.
int tsleep(struct Rendez *r, int (*cond)(void *arg), void *arg,
           u64 deadline_ns);

// item 11 (ARCH §8.8.3): the caught-note-interruptible variant of tsleep().
// Adds TSLEEP_NOTEINTR to tsleep()'s outcomes; same opt-in/EINTR-safety
// contract as sleep_noteintr(). tsleep() never returns TSLEEP_NOTEINTR.
int tsleep_noteintr(struct Rendez *r, int (*cond)(void *arg), void *arg,
                    u64 deadline_ns);

#endif // THYLACINE_RENDEZ_H

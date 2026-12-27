// poll — kernel-side mechanism + the SYS_POLL testable core.
//
// Per ARCHITECTURE.md §23.3 + specs/poll.tla. See <thylacine/poll.h>
// for the design preamble (single-waiter Rendez constraint; the
// register-then-observe discipline; per-list lock with object → list
// → rendez ordering; stack-allocated hook lifetime).
//
// SPEC-TO-CODE mapping (specs/poll.tla; the remote half is specs/net_poll.tla):
//
//   Register / Resample  ↔ a pass's scan: `dev->poll(c, events, pw)` installs
//                          and samples each local fd in one step; each remote
//                          fd's `dev->poll_snapshot` sends its snapshot. A
//                          pass that begins past the deadline passes pw = NULL
//                          and hooks nothing (ScanHooks).
//   SnapshotAnswer       ↔ the Dev's completion writing the slot (ANSWERED)
//                          and waking the poller; `poll_settle` waits for
//                          every snapshot of the pass, resending an UNSENT one
//                          and taking back one unanswered for the fixed bound.
//   SettleDeath          ↔ poll_settle's TSLEEP_INTR -> the sweep, which
//                          releases (flushes) every snapshot before anything.
//   EvaluateFirst /      ↔ the verdict after `poll_collect`: ready returns;
//   EvaluateWake /         nothing ready returns 0 once the CLOCK says the
//   EvaluateFinal          deadline has passed; otherwise the call arms.
//   Arm                  ↔ `poll_arm_remote`: `dev->poll_arm` per remote fd,
//                          hook first; an uncovered fd sets the retry timer.
//   TSleepCommit /       ↔ the park's `tsleep` (cond `poll_cond_any_flagged`,
//   Timeout / RetryWake    under the poller's rendez lock) against the
//                          earlier of the call's deadline and the retry timer.
//   Rearm / LoopCheck    ↔ after the park, whatever tsleep returned: the
//                          pass's `poll_sweep`, the refs dropped by the caller,
//                          the loop's own die-check + stop park, the next pass.
//   MakeReady(f)         ↔ a producer's `poll_waiter_list_wake` (devpipe,
//                          devsrv, ...; for a remote fd, the poll-pump
//                          kthread's walk after an arm's answer). Sets
//                          `pw->ready = true` AND signals `pw->rendez`.
//   Unregister sweep     ↔ `poll_sweep`, which ends every pass: release every
//                          snapshot, THEN unhook every waiter.

#include <thylacine/poll.h>

#include <thylacine/cons.h>       // cons_diag_line -- the fail-safe's line
#include <thylacine/dev.h>
#include <thylacine/devsrv.h>      // srv_handle_poll — KObj_Srv dispatch
#include <thylacine/errno.h>       // T_E_INTR
#include <thylacine/extinction.h>
#include <thylacine/handle.h>
#include <thylacine/irqfwd.h>    // kobj_irq_poll -- KObj_IRQ .poll
#include <thylacine/loom.h>       // loom_poll -- KObj_Loom .poll (KT-1.5)
#include <thylacine/memaccount.h> // account_poll -- KObj_Account
#include <thylacine/notes.h>      // thread_die_pending
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>      // sched_yield_hint
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

#include "../mm/slub.h"
#include "../arch/arm64/timer.h"   // timer_now_ns — deadline conversion

// =============================================================================
// Diagnostics.
// =============================================================================

static u64 g_poll_slept;
static u64 g_poll_resleeps;

#ifdef KERNEL_TESTS
// g_poll_slept counts callers that ENTERED the slow path — incremented
// just before `tsleep`. The counter is "slow path entered" rather than
// "actually parked": if a producer races the first scan + register and
// flips a `pw->ready=true` between register-and-tsleep, tsleep's pre-sleep
// cond-check returns TSLEEP_AWOKEN without ever transitioning the thread
// to SLEEPING. The counter still increments — its semantic is "we
// committed to the slow path," useful for test assertions like
// "timeout=10ms with no immediate ready took the tsleep branch."
u64 poll_total_slept(void) {
    return __atomic_load_n(&g_poll_slept, __ATOMIC_RELAXED);
}

// Wakes whose re-sample found nothing asked-about ready, so the poller slept
// again. The witness that a wake for someone else's event does not end a poll.
u64 poll_total_resleeps(void) {
    return __atomic_load_n(&g_poll_resleeps, __ATOMIC_RELAXED);
}
#endif // KERNEL_TESTS

static u64 g_poll_snap_failsafes;
static u64 g_poll_arm_retries;
static u64 g_poll_snap_bound_ns;    // 0 = POLL_SNAP_BOUND_NS; a test's bound is silent

#ifdef KERNEL_TESTS
u64 poll_total_snap_failsafes(void) {
    return __atomic_load_n(&g_poll_snap_failsafes, __ATOMIC_RELAXED);
}

u64 poll_total_arm_retries(void) {
    return __atomic_load_n(&g_poll_arm_retries, __ATOMIC_RELAXED);
}

void poll_test_set_snap_bound_ns(u64 bound_ns) {
    __atomic_store_n(&g_poll_snap_bound_ns, bound_ns, __ATOMIC_RELAXED);
}

bool poll_test_snap_bound_release(void) {
    return __atomic_exchange_n(&g_poll_snap_bound_ns, 0ull, __ATOMIC_RELAXED) != 0;
}
#endif

// Only the first few are printed: the first one already fails every gate, and a
// hung server would otherwise print one line per polled fd per second.
#define POLL_FAILSAFE_PRINTS 16u

static void poll_note_failsafe(u64 waited_ns, bool quiet) {
    u64 n = __atomic_add_fetch(&g_poll_snap_failsafes, 1u, __ATOMIC_RELAXED);
    if (quiet || n > POLL_FAILSAFE_PRINTS) return;
    u8 bytes[CONS_DIAG_LINE_MAX];
    struct cons_diag_line l;
    cons_diag_line_init(&l, bytes, sizeof(bytes));
    cons_diag_line_puts(&l, "poll: FAILSAFE a readiness snapshot went unanswered for ");
    cons_diag_line_putdec(&l, waited_ns / 1000000u);
    cons_diag_line_puts(&l, " ms and was reported not ready (count=");
    cons_diag_line_putdec(&l, n);
    cons_diag_line_puts(&l, n == POLL_FAILSAFE_PRINTS ? "; further ones are counted only)\n"
                                                      : ")\n");
    cons_diag_line_emit(&l);
}


// =============================================================================
// poll_waiter + poll_waiter_list — the kernel-side hook mechanism.
// =============================================================================

void poll_waiter_init(struct poll_waiter *pw, struct Rendez *r) {
    if (!pw || !r) extinction("poll_waiter_init: NULL");
    pw->magic  = POLL_WAITER_MAGIC;
    pw->ready  = false;
    pw->parks  = false;
    pw->rendez = r;
    pw->list   = NULL;
    pw->next   = NULL;
    pw->prev   = NULL;
}

void poll_waiter_init_park(struct poll_waiter *pw, struct poll_park *k) {
    if (!k) extinction("poll_waiter_init_park: NULL");
    poll_waiter_init(pw, &k->rendez);
    pw->parks = true;
}

void poll_waiter_list_init(struct poll_waiter_list *l) {
    if (!l) extinction("poll_waiter_list_init: NULL");
    spin_lock_init(&l->lock);
    l->head = NULL;
}

// Every operation on a hook list takes its lock IRQSAVE. The list lock nests
// under Dev object locks that IRQ handlers take (g_cons.lock and
// g_cons_drain.lock, taken by the UART RX IRQ): a holder with IRQs on --
// console_mgr is a kthread -- could be interrupted by an IRQ spinning on the
// object lock that another CPU holds while it spins on this list lock, a
// deadlock through the IRQ edge (B-0 audit round 4 F3). A lock acquired while
// holding an IRQ-taken lock must itself be taken with IRQs masked, everywhere.
static void poll_list_push(struct poll_waiter_list *l, struct poll_waiter *pw) {
    pw->prev = NULL;
    pw->next = l->head;
    if (l->head) l->head->prev = pw;
    pw->list = l;
    l->head  = pw;
}

static void poll_register_check(struct poll_waiter_list *l, struct poll_waiter *pw) {
    if (!l || !pw)                            extinction("pw_register: NULL");
    if (pw->magic != POLL_WAITER_MAGIC)       extinction("pw_register: bad magic");
    if (pw->list != NULL)                     extinction("pw_register: double register");
}

void poll_waiter_list_register(struct poll_waiter_list *l,
                               struct poll_waiter *pw) {
    poll_register_check(l, pw);
    irq_state_t s = spin_lock_irqsave(&l->lock);
    poll_list_push(l, pw);
    spin_unlock_irqrestore(&l->lock, s);
}

// One hook is less than a batch, so no walk of such a list ever parks and the
// head is the hook or nothing. The Rendez names the call: each has its own.
bool poll_waiter_list_register_sole(struct poll_waiter_list *l,
                                    struct poll_waiter *pw) {
    poll_register_check(l, pw);
    irq_state_t s = spin_lock_irqsave(&l->lock);
    bool ours = !l->head || l->head->rendez == pw->rendez;
    if (!l->head) poll_list_push(l, pw);
    spin_unlock_irqrestore(&l->lock, s);
    return ours;
}

// Unlink `pw` (a hook or a bookmark) from `l`, whose lock the caller holds.
static void poll_list_unlink(struct poll_waiter_list *l, struct poll_waiter *pw) {
    if (pw->prev ? pw->prev->next != pw : l->head != pw)
        extinction("pw_unregister: the hook's predecessor does not lead to it (corruption)");
    if (pw->next && pw->next->prev != pw)
        extinction("pw_unregister: the hook's successor does not lead back to it (corruption)");
    if (pw->prev) pw->prev->next = pw->next;
    else          l->head        = pw->next;
    if (pw->next) pw->next->prev = pw->prev;
    pw->next = NULL;
    pw->prev = NULL;
}

void poll_waiter_list_unregister(struct poll_waiter *pw) {
    if (!pw) return;
    struct poll_waiter_list *l = pw->list;
    if (!l) return;   // already unregistered — idempotent no-op.

    // No concurrent unregister of this pw is possible (it belongs to the
    // calling poller); its neighbours may be anyone's, a walk's bookmark
    // included, and the unlink checks both point back at it.
    irq_state_t s = spin_lock_irqsave(&l->lock);
    poll_list_unlink(l, pw);
    pw->list = NULL;
    spin_unlock_irqrestore(&l->lock, s);
}

// Whether the list currently has no registered hooks. Under the list lock (a
// momentary snapshot). The dev9p_poll GC (net-6b-2b) calls this while holding
// g_dev9p_poll_lock to decide, atomically with the unlink, whether an outstanding
// readiness op is stranded (no poller cares) -- so the check + the unlink + the
// ps->op clear are one critical section vs a concurrent reuse that registers its
// hook BEFORE taking g_dev9p_poll_lock.
// Bookmarks are skipped: a list holding only parked walks has no hook.
bool poll_waiter_list_empty(struct poll_waiter_list *l) {
    if (!l) return true;
    irq_state_t s = spin_lock_irqsave(&l->lock);
    struct poll_waiter *pw = l->head;
    while (pw && pw->magic == POLL_MARK_MAGIC) pw = pw->next;
    bool empty = (pw == NULL);
    spin_unlock_irqrestore(&l->lock, s);
    return empty;
}

// The wake set `ready` under the list's lock and then called wakeup() on this
// hook's Rendez, whose lock sleep() evaluates this under: that pair orders the
// store before this read, so a plain load will do.
static int poll_waiter_ready(void *arg) {
    const struct poll_waiter *pw = (const struct poll_waiter *)arg;
    return pw->ready ? 1 : 0;
}

enum block_kind { BLOCK_PLAIN, BLOCK_NOTEINTR, BLOCK_BRIEF };

static int poll_block_as(struct poll_waiter_list *l, spin_lock_t *lock, enum block_kind kind) {
    struct Rendez      priv;
    struct poll_waiter pw;
    rendez_init(&priv);
    poll_waiter_init(&pw, &priv);
    poll_waiter_list_register(l, &pw);
    spin_unlock(lock);
    int rc = kind == BLOCK_BRIEF    ? sleep_brief(&priv, poll_waiter_ready, &pw)
           : kind == BLOCK_NOTEINTR ? sleep_noteintr(&priv, poll_waiter_ready, &pw)
                                    : sleep(&priv, poll_waiter_ready, &pw);
    poll_waiter_list_unregister(&pw);
    return rc;
}

int poll_block_locked(struct poll_waiter_list *l, spin_lock_t *lock) {
    struct Thread *t = current_thread();
    bool caught_ok = !(t && t->stop_no_park) || t->recv_caught_ok;
    return poll_block_as(l, lock, caught_ok ? BLOCK_NOTEINTR : BLOCK_PLAIN);
}

int poll_block_brief_locked(struct poll_waiter_list *l, spin_lock_t *lock) {
    return poll_block_as(l, lock, BLOCK_BRIEF);
}

#ifdef KERNEL_TESTS
void (*volatile g_poll_wake_batch_hook)(struct poll_waiter_list *l);
void (*volatile g_poll_scan_hook)(u64 i);

bool poll_test_wake_hook_release(void) {
    bool left = g_poll_wake_batch_hook != NULL || g_poll_scan_hook != NULL;
    g_poll_wake_batch_hook = NULL;
    g_poll_scan_hook = NULL;
    return left;
}

u32 poll_waiter_list_count_for_test(struct poll_waiter_list *l) {
    irq_state_t s = spin_lock_irqsave(&l->lock);
    u32 n = 0;
    for (struct poll_waiter *pw = l->head; pw; pw = pw->next)
        if (pw->magic != POLL_MARK_MAGIC) n++;
    spin_unlock_irqrestore(&l->lock, s);
    return n;
}

u32 poll_waiter_list_marks_for_test(struct poll_waiter_list *l) {
    irq_state_t s = spin_lock_irqsave(&l->lock);
    u32 n = 0;
    for (struct poll_waiter *pw = l->head; pw; pw = pw->next)
        if (pw->magic == POLL_MARK_MAGIC) n++;
    spin_unlock_irqrestore(&l->lock, s);
    return n;
}
#endif

// specs/poll_walk.tla Batch: each hold of the lock reaches up to
// POLL_WAKE_BATCH hooks from the head (an unparked walk's first) or from the
// element after the bookmark (every later one), stepping over other walks'
// bookmarks. Past the last hook the walk is over; otherwise the bookmark goes
// back in right behind the last hook reached.
static void poll_walk(struct poll_waiter_list *l, struct poll_waiter *mark,
                      bool parked) {
    for (;;) {
        irq_state_t s = spin_lock_irqsave(&l->lock);
        struct poll_waiter *pw = l->head;
        if (parked) {
            pw = mark->next;
            poll_list_unlink(l, mark);
            parked = false;
        }
        struct poll_waiter *last = NULL;
        u32 reached = 0;
        for (; pw; pw = pw->next) {
            if (pw->magic == POLL_MARK_MAGIC) continue;
            if (pw->magic != POLL_WAITER_MAGIC) {
                // The walker mid-iteration found a corrupted link. A
                // stack-lifetime'd hook leaked past its poll call's
                // return would dereference clobbered stack memory here.
                extinction("pw_wake: corrupted waiter magic (stale hook / UAF)");
            }
            if (reached == POLL_WAKE_BATCH) {
                // A hook is left: park the walk right behind `last`.
                mark->prev = last;
                mark->next = last->next;
                last->next->prev = mark;
                last->next = mark;
                parked = true;
                break;
            }
            // Order matters: write `ready` FIRST, then call `wakeup`.
            // wakeup acquires the rendez's lock — the release/acquire pair
            // makes pw->ready=true visible to the woken poller's cond
            // re-check (which runs under the same rendez lock).
            pw->ready = true;
            (void)wakeup(pw->rendez);
            last = pw;
            reached++;
        }
        spin_unlock_irqrestore(&l->lock, s);
        if (!parked) return;
#ifdef KERNEL_TESTS
        void (*hook)(struct poll_waiter_list *) = g_poll_wake_batch_hook;
        if (hook) hook(l);
#endif
    }
}

void poll_waiter_list_wake(struct poll_waiter_list *l) {
    if (!l) return;
    struct poll_waiter mark = { .magic = POLL_MARK_MAGIC };
    poll_walk(l, &mark, false);
}

void poll_waiter_list_wake_from(struct poll_waiter_list *l,
                                struct poll_waiter *mark) {
    if (!l || !mark || mark->magic != POLL_MARK_MAGIC)
        extinction("pw_wake_from: no bookmark to walk from");
    poll_walk(l, mark, true);
}

// =============================================================================
// Owed walks (specs/poll_owed.tla). Every function here but the wait runs
// under the caller's lock, the one that serializes the chains and records.
// =============================================================================

// A walk begins here: every hook listed now is behind the bookmark. l->lock HELD.
static void poll_list_push_mark(struct poll_waiter_list *l,
                                struct poll_waiter *mark) {
    mark->prev = NULL;
    mark->next = l->head;
    if (l->head) l->head->prev = mark;
    l->head = mark;
}

void poll_owed_init(struct poll_owed *o, struct poll_waiter_list *l) {
    if (!o || !l) extinction("poll_owed_init: NULL");
    o->list  = l;
    o->chain = NULL;
    o->next  = NULL;
    o->prev  = NULL;
}

void poll_owe(struct poll_owed_chain *c, struct poll_owed *o) {
    if (o->chain) return;
    o->prev = NULL;
    o->next = c->head;
    if (c->head) c->head->prev = o;
    c->head  = o;
    o->chain = c;
}

void poll_owed_cancel(struct poll_owed *o) {
    struct poll_owed_chain *c = o->chain;
    if (!c) return;
    if (o->prev) o->prev->next = o->next;
    else         c->head       = o->next;
    if (o->next) o->next->prev = o->prev;
    o->next  = NULL;
    o->prev  = NULL;
    o->chain = NULL;
}

struct poll_waiter_list *poll_owed_begin(struct poll_owed_chain *c,
                                         struct poll_waiter *mark) {
    struct poll_owed *o = c->head;
    if (!o) return NULL;
    poll_owed_cancel(o);

    struct poll_waiter_list *l = o->list;
    *mark = (struct poll_waiter){ .magic = POLL_MARK_MAGIC };
    irq_state_t s = spin_lock_irqsave(&l->lock);
    poll_list_push_mark(l, mark);
    spin_unlock_irqrestore(&l->lock, s);
    return l;
}

// The holder of a bookmark (or of a record not yet begun) is between two
// batches of a walk no lock of the owner's covers, and may be preempted -- onto
// THIS CPU's run tree. A syscall body is never preempted, so an awaiter there
// that only spun would never let it back on (audit r1 F1): yield the CPU while
// anything else can run on it. Every caller holds no spinlock.
static void poll_await_pause(void) {
    if (!sched_yield_hint()) __asm__ __volatile__("yield" ::: "memory");
}

static void poll_list_await_no_mark(struct poll_waiter_list *l, bool hook_fatal) {
    for (;;) {
        bool marked = false;
        irq_state_t s = spin_lock_irqsave(&l->lock);
        for (struct poll_waiter *pw = l->head; pw; pw = pw->next) {
            if (pw->magic == POLL_MARK_MAGIC) marked = true;
            else if (hook_fatal)
                extinction("pw_await: a hook outlived its list's owner");
        }
        spin_unlock_irqrestore(&l->lock, s);
        if (!marked) return;
        poll_await_pause();
    }
}

void poll_waiter_list_await_unmarked(struct poll_waiter_list *l) {
    poll_list_await_no_mark(l, true);
}

// =============================================================================
// Walks deferred past a deferring lock (specs/poll_defer.tla). A thread's
// lock_owed chain and defer_depth are its own: only it pushes and pops. An IRQ
// handler never owes -- it would be touching the interrupted thread's chain --
// and neither does a section with IRQs masked under the lock: both walk at
// once.
// =============================================================================

void poll_deferred_init(struct poll_deferred *d, struct poll_waiter_list *l,
                        const struct poll_defer_ops *ops, void *owner) {
    if (!d || !l) extinction("poll_deferred_init: NULL");
    if (ops && (!ops->tryget || !ops->put))
        extinction("poll_deferred_init: a ref owner without tryget and put");
    d->list  = l;
    d->ops   = ops;
    d->owner = owner;
    d->chain = NULL;
    d->next  = NULL;
}

void poll_defer_enter(void) {
    struct Thread *t = current_thread();
    if (t) t->defer_depth++;
}

void poll_defer_exit(void) {
    struct Thread *t = current_thread();
    if (!t) return;
    if (t->defer_depth == 0)
        extinction("poll_defer_exit: no deferring lock held");
    if (--t->defer_depth) return;

    struct poll_deferred *d;
    while ((d = t->lock_owed.head) != NULL) {
        struct poll_waiter_list *l = d->list;
        // A WAIT owner may be freed the moment the bookmark leaves its list,
        // and the record with it: read what the put needs first.
        const struct poll_defer_ops *ops = d->ops;
        void *owner = d->owner;
        struct poll_waiter mark = { .magic = POLL_MARK_MAGIC };
        irq_state_t s = spin_lock_irqsave(&l->lock);
        t->lock_owed.head = d->next;
        d->next  = NULL;
        d->chain = NULL;
        poll_list_push_mark(l, &mark);
        spin_unlock_irqrestore(&l->lock, s);
        poll_walk(l, &mark, true);
        if (ops) ops->put(owner);
    }
}

void poll_wake_deferred(struct poll_deferred *d) {
    struct Thread *t = current_thread();
    struct poll_waiter_list *l = d->list;
    if (!t || t->defer_depth == 0 || irqs_masked()) {
        poll_waiter_list_wake(l);
        return;
    }
    irq_state_t s = spin_lock_irqsave(&l->lock);
    // Owed already (its walk has not begun), or nothing listed to owe: a hook
    // that registers after this samples the condition itself.
    if (d->chain || !l->head) {
        spin_unlock_irqrestore(&l->lock, s);
        return;
    }
    if (d->ops && !d->ops->tryget(d->owner)) {
        spin_unlock_irqrestore(&l->lock, s);
        poll_waiter_list_wake(l);
        return;
    }
    d->chain = &t->lock_owed;
    d->next  = t->lock_owed.head;
    t->lock_owed.head = d;
    spin_unlock_irqrestore(&l->lock, s);
}

void poll_deferred_await(struct poll_deferred *d) {
    struct Thread *t = current_thread();
    struct poll_waiter_list *l = d->list;
    if (t && t->defer_depth)
        extinction("poll_deferred_await inside a deferring lock");
    for (;;) {
        irq_state_t s = spin_lock_irqsave(&l->lock);
        struct poll_defer_chain *c = d->chain;
        spin_unlock_irqrestore(&l->lock, s);
        if (!c) break;
        if (t && c == &t->lock_owed)
            extinction("poll_deferred_await: the freeing thread owes the walk itself");
        poll_await_pause();
    }
    // Off every chain, so each walk owed to it has its bookmark listed or is
    // over (the drain clears `chain` and lists the bookmark in one hold). Its
    // hooks are the owner's to account for (specs/poll_defer.tla Free waits on
    // the record and the bookmarks only).
    poll_list_await_no_mark(l, false);
}

// =============================================================================
// SYS_POLL — the testable core.
// =============================================================================

_Static_assert(POLL_MAX_NFDS >= PROC_HANDLE_LIMIT_LINUX && POLL_MAX_NFDS <= PROC_HANDLE_LIMIT,
               "one call can ask about every descriptor a Linux Proc can have, and about no "
               "more than a native one may");

// What a pass keeps for each entry beside its pollfd: live from its scan to its sweep.
struct poll_slot {
    struct poll_waiter waiter;
    struct poll_snap   snap;
};

// An entry past the first POLL_FEW_NFDS: in single pages, which need no run of free
// pages, paid for by the user pool, for the call may sleep for ever.
struct poll_far {
    struct poll_slot slot;
    struct Handle    held;
};
#define POLL_FAR_A_PAGE    ((u64)PAGE_SIZE / sizeof(struct poll_far))
#define POLL_FAR_PAGES     ((POLL_MAX_NFDS - POLL_FEW_NFDS + POLL_FAR_A_PAGE - 1) / \
                            POLL_FAR_A_PAGE)
_Static_assert(POLL_FAR_PAGES * sizeof(struct poll_far *) <= PAGE_SIZE,
               "one page names all of them");

// What lives as long as the call. The slots of the first `nfew` entries stand in the
// frame of a pass (pass_few, pass_one) and not here, because of what a dropped ref can
// cost: the last one of an object closes it, and a close that writes a file back goes
// deep. With the slots under it, a poll took more of the kernel stack than any other call.
struct poll_call {
    struct Proc          *p;
    struct pollfd        *kfds;
    u64                   nfds;
    u64                   nfew;         // POLL_FEW_NFDS, or 1 with one entry
    s64                   timeout_ms;
    u64                   deadline_ns;  // on timer_now_ns's timebase; 0: none
    bool                  parked;
    struct poll_park      park;         // the call's own; due_ns is the pass's
    struct Thread        *until_cont;   // the wait ends at this thread's job_continued too
    struct poll_far     **far;          // NULL up to `nfew` entries
    // RW-2 2C-F1: the ref a pass has on each object it polls (zeroed: none), taken
    // before the pass and dropped after it, when no hook or snapshot is left.
    struct Handle        *few_held;     // `nfew` of them, the caller's frame
};

struct poll_slots {
    struct poll_call *c;
    struct poll_slot *few;
};

static struct poll_far *far_of(const struct poll_call *c, u64 i) {
    i -= c->nfew;
    return &c->far[i / POLL_FAR_A_PAGE][i % POLL_FAR_A_PAGE];
}

static struct poll_slot *slot_of(struct poll_slots *s, u64 i) {
    return i < s->c->nfew ? &s->few[i] : &far_of(s->c, i)->slot;
}

static struct Handle *held_of(struct poll_call *c, u64 i) {
    return i < c->nfew ? &c->few_held[i] : &far_of(c, i)->held;
}

static u64 far_pages(const struct poll_call *c) {
    if (c->nfds <= c->nfew) return 0;
    return (c->nfds - c->nfew + POLL_FAR_A_PAGE - 1) / POLL_FAR_A_PAGE;
}

static bool call_continued(const struct poll_call *c) {
    return c->until_cont && __atomic_load_n(&c->until_cont->job_continued, __ATOMIC_ACQUIRE);
}

static void far_free(struct poll_call *c, u64 pages) {
    if (!c->far) return;
    while (pages-- > 0) proc_call_free(c->p, c->far[pages], PAGE_SIZE);
    proc_call_free(c->p, c->far, PAGE_SIZE);
    c->far = NULL;
}

// False, with nothing held, without memory.
static bool far_alloc(struct poll_call *c) {
    const u64 pages = far_pages(c);
    c->far = NULL;
    if (pages == 0) return true;
    c->far = proc_call_alloc(c->p, PAGE_SIZE);
    if (!c->far) return false;
    for (u64 k = 0; k < pages; k++) {
        c->far[k] = proc_call_alloc(c->p, PAGE_SIZE);
        if (!c->far[k]) { far_free(c, k); return false; }
    }
    return true;
}

static void slots_init(struct poll_slots *s, struct poll_call *c) {
    s->c = c;
    c->park.due_ns = 0;
    for (u64 i = 0; i < c->nfds; i++) {
        struct poll_slot *e = slot_of(s, i);
        poll_waiter_init_park(&e->waiter, &c->park);
        e->snap = (struct poll_snap){ .rendez = &c->park.rendez };
    }
}

// poll_cond — `tsleep`'s wait predicate. Returns 1 iff any of the
// poller's waiters has its `ready` flag set. Called under the poller's
// PRIVATE rendez lock (sleep's discipline); reads pw->ready without
// taking each fd's object lock — see <thylacine/poll.h>'s preamble for
// the release/acquire chain that makes the read sound.
static int poll_cond_any_flagged(void *arg) {
    struct poll_slots *s = (struct poll_slots *)arg;
    for (u64 i = 0; i < s->c->nfds; i++) {
        if (slot_of(s, i)->waiter.ready) return 1;
    }
    return call_continued(s->c) ? 1 : 0;
}

// A cond that is never true, so a wait on it can only end on its deadline, a
// stop, or a death-interrupt: the zero-fd sleep at the bottom of this file,
// which is its only caller. There is nothing to be ready.
static int poll_never(void *arg) {
    (void)arg;
    return 0;
}

// Before a pass: take a ref on the object an entry names, into `held`. An entry that
// names nothing a poll can wait for is answered here and holds nothing.
//
// The ref is held for the whole pass, the sleep included (RW-2 2C-F1): a sibling
// thread that closes the last handle would otherwise free the object with the list our
// hook is on, or clunk the fid a snapshot asks about. A Dev that answers without a hook
// (a server's plain file, /dev/null) is held as long, for only its own `.poll` says so.
//
// We deliberately do NOT require RIGHT_READ/RIGHT_WRITE: poll's
// semantics are "is this fd ready for the requested event", and a
// reader without RIGHT_READ can still observe POLLHUP/POLLERR (POSIX
// permits polling a write-only fd for POLLIN — revents=0).
static void poll_resolve_one(struct Proc *p, struct pollfd *pfd, struct Spoor *pre,
                             struct Handle *held) {
    *held = (struct Handle){0};
    pfd->revents = POLLNVAL;
    if (pfd->fd < 0) return;
    // A pre-resolved entry is polled through the same snapshot a table lookup
    // would give, so everything after is the same for both.
    if (pre) {
        handle_snapshot_spoor(held, pre);
    } else if (handle_get(p, (hidx_t)pfd->fd, held) < 0) {
        *held = (struct Handle){0};
        return;
    }

    switch (held->kind) {
    case KOBJ_SPOOR: {
        // A Spoor without a Dev is a buggy caller's (test path or wild slot):
        // POLLNVAL, not "always ready", so that it does not spin on it.
        const struct Spoor *sp = (const struct Spoor *)held->obj;
        if (!sp || !sp->dev) break;
        if (sp->dev->poll_snapshot || sp->dev->poll) return;
        // Dev with NO .poll slot is POSIX-regular-file (read/write
        // never blocks). Return only the requested POLLIN/POLLOUT;
        // output-only POLLHUP/POLLERR/POLLNVAL are meaningless here.
        pfd->revents = (s16)(pfd->events & POLL_REQUESTABLE);
        break;
    }
    case KOBJ_IRQ:
        // To poll it is to wait on it, so it asks for WAIT's right.
        if (held->rights & RIGHT_SIGNAL) return;
        break;
    case KOBJ_SRV:
    case KOBJ_LOOM:
    case KOBJ_ACCOUNT:             // its list is everybody's and is never freed
    case KOBJ_ACCOUNT_WATCH:
        return;
    default:
        // Every other kobj kind (Burrow / Mmio / Dma / Interrupt / Process /
        // Thread) has no readiness.
        break;
    }
    handle_put(held);              // zeroes it
}

// Per-fd scan step. A LOCAL fd REGISTERS + SAMPLES: `dev->poll(c, events, pw)`
// installs the hook and samples readiness in one step under the object's lock
// (specs/poll.tla Register / Resample). A REMOTE fd -- a Dev with
// `.poll_snapshot` -- is sent a snapshot and hooks nothing (net_poll.tla Scan):
// its answer is collected after the settle, and its hook waits for the arm.
// `pw_or_null` is NULL on a pass that begins past the deadline, which hooks
// nothing (ScanHooks). Sets `pfd->revents`; a remote fd reads 0 until
// `poll_collect` fills it in. An entry poll_resolve_one answered has its own.
static void poll_scan_one(struct pollfd *pfd, const struct Handle *held,
                          struct poll_waiter *pw_or_null, struct poll_snap *snap) {
    switch (held->kind) {
    case KOBJ_SPOOR: {
        struct Spoor *sp = (struct Spoor *)held->obj;
        if (sp->dev->poll_snapshot) {
            // Readiness that lives in a server. The Dev either answers here
            // (a file with none to ask about) or sends the snapshot.
            sp->dev->poll_snapshot(sp, pfd->events, snap);
            pfd->revents = snap->remote ? 0 : (s16)snap->revents;
        } else {
            pfd->revents = (s16)sp->dev->poll(sp, pfd->events, pw_or_null);
        }
        break;
    }
    case KOBJ_SRV:
        // The KObj_Srv flavor (listener SrvService vs client SrvConn) is
        // discriminated inside srv_handle_poll via the obj's magic.
        pfd->revents = (s16)srv_handle_poll(held->obj, pfd->events, pw_or_null);
        break;
    case KOBJ_LOOM:
        // KT-1.5: a Loom ring folds into a poll(2) set (KObj_Loom.poll).
        // Meaningful on an SQPOLL ring, whose kthread posts CQEs without ENTER.
        pfd->revents = (s16)loom_poll((struct Loom *)held->obj, pfd->events, pw_or_null);
        break;
    case KOBJ_IRQ:
        pfd->revents = (s16)kobj_irq_poll((struct KObj_IRQ *)held->obj, pfd->events, pw_or_null);
        break;
    case KOBJ_ACCOUNT: {
        struct MemoryAccount *a = (struct MemoryAccount *)held->obj;
        pfd->revents = account_poll(a, &a->control, pfd->events, pw_or_null);
        break;
    }
    case KOBJ_ACCOUNT_WATCH: {
        struct account_watch *w = (struct account_watch *)held->obj;
        pfd->revents = account_poll(w->account, &w->read, pfd->events, pw_or_null);
        break;
    }
    default:
        break;                     // nothing held: answered already
    }
}

// One hook per list per call (vote 12): every wake re-samples every fd, so a
// second hook of this call on a list it is already on only lengthens the
// producers' walk. The earlier hook went on before this one's sample (or its
// arm), so every walk of a mutation the sample did not see reaches it. The
// flag this one may have caught stays readable: the cond reads every slot.
static void poll_hook_once(struct poll_slots *s, u64 i) {
    struct poll_waiter      *pw = &slot_of(s, i)->waiter;
    struct poll_waiter_list *l  = pw->list;
    if (!l) return;
    for (u64 j = 0; j < i; j++) {
        if (slot_of(s, j)->waiter.list == l) {
            poll_waiter_list_unregister(pw);
            return;
        }
    }
}

// Release every snapshot that still holds a request. A slot with no `op` holds
// nothing (never sent for want of memory, or already released), and is skipped
// without touching the Dev.
static void poll_release_snaps(struct poll_slots *s) {
    for (u64 i = 0; i < s->c->nfds; i++) {
        struct poll_slot *e = slot_of(s, i);
        if (!e->snap.op) continue;
        struct Spoor *sp = (struct Spoor *)held_of(s->c, i)->obj;
        sp->dev->poll_snapshot_release(sp, &e->snap);
    }
}

// The end of every pass (specs/poll.tla Rearm and the sweep: NoStaleHook,
// NoSnapshotOutlivesCall), before its slots go: the snapshots first -- a death
// mid-settle leaves some out, and no answer may land in a frame that is gone --, then
// every hook off its list. Off it no producer can reach a hook. The object refs are
// the caller's to drop, after this (RW-2 2C-F1): the last one may run an object's
// close against its embedded list, which must no longer hold a hook of ours.
static void poll_sweep(struct poll_slots *s) {
    poll_release_snaps(s);
    for (u64 i = 0; i < s->c->nfds; i++) {
        struct poll_waiter *pw = &slot_of(s, i)->waiter;
        poll_waiter_list_unregister(pw);
        pw->magic = 0;   // defense-in-depth: only now, or a walk would extinct on it
    }
}

// The settle's wait predicate: no snapshot of the pass is still out. Runs
// under the poller's rendez lock; an answer stores its state (RELEASE) before
// it wakes the rendez, so a wake is never missed between this check and the
// sleep. A local fd's flag does not end the settle -- it waits for the park.
static int poll_cond_settled(void *arg) {
    struct poll_slots *s = (struct poll_slots *)arg;
    for (u64 i = 0; i < s->c->nfds; i++) {
        u8 st = __atomic_load_n(&slot_of(s, i)->snap.state, __ATOMIC_ACQUIRE);
        if (st == POLL_SNAP_SENT || st == POLL_SNAP_UNSENT) return 0;
    }
    return 1;
}

// SETTLE (specs/poll.tla MayDecide; net_poll.tla SnapshotReply /
// SnapshotFailSafe): wait until every snapshot the scan sent at `sent_ns` is
// answered. One a shortage kept off the wire is resent every
// POLL_SNAP_RESEND_NS. One still out a fixed bound after the scan is released
// -- flushed at its server -- and, unless its answer beat the release, reported
// not ready and counted. The call's own deadline plays no part: cutting the
// settle at it would report a healthy server's socket not-ready on a guess
// (net_poll buggy_settle_cut_by_deadline). Returns -1 on a death-interrupt
// (the caller sweeps: SettleDeath), else 0.
static int poll_settle(struct poll_slots *slots, u64 sent_ns) {
    struct poll_call *c = slots->c;
    u64 bound = __atomic_load_n(&g_poll_snap_bound_ns, __ATOMIC_RELAXED);
    bool quiet = bound != 0;
    if (!quiet) bound = POLL_SNAP_BOUND_NS;
    u64 limit     = sent_ns + bound;
    u64 resend_at = sent_ns + POLL_SNAP_RESEND_NS;

    for (;;) {
        u64 now = timer_now_ns();
        bool resend = now >= resend_at;
        if (resend) resend_at = now + POLL_SNAP_RESEND_NS;
        bool out = false, unsent = false;
        for (u64 i = 0; i < c->nfds; i++) {
            struct poll_snap *s = &slot_of(slots, i)->snap;
            u8 st = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);
            if (st != POLL_SNAP_SENT && st != POLL_SNAP_UNSENT) continue;
            struct Spoor *sp = (struct Spoor *)held_of(c, i)->obj;
            if (now >= limit) {
                if (s->op) sp->dev->poll_snapshot_release(sp, s);
                if (__atomic_load_n(&s->state, __ATOMIC_ACQUIRE) != POLL_SNAP_ANSWERED) {
                    __atomic_store_n(&s->state, (u8)POLL_SNAP_EXPIRED, __ATOMIC_RELAXED);
                    poll_note_failsafe(now - sent_ns, quiet);
                }
                continue;
            }
            if (st == POLL_SNAP_UNSENT && resend) {
                sp->dev->poll_snapshot(sp, c->kfds[i].events, s);
                st = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);
            }
            if (st == POLL_SNAP_UNSENT)    unsent = true;
            else if (st == POLL_SNAP_SENT) out = true;
        }
        if (!out && !unsent) return 0;
        u64 wake = (unsent && resend_at < limit) ? resend_at : limit;
        if (tsleep(&c->park.rendez, poll_cond_settled, slots, wake) == TSLEEP_INTR) return -1;
    }
}

// Take in the pass's answers: release each snapshot -- the release is the
// barrier after which no answer can touch the slot -- then read what it
// answered (an expired one reports not ready), and count the ready fds. Runs
// before any of the pass's object refs is dropped, so a close that follows
// never overtakes a read still out on the same fid.
static s64 poll_collect(struct poll_slots *slots) {
    struct pollfd *kfds = slots->c->kfds;
    poll_release_snaps(slots);
    s64 ready_count = 0;
    for (u64 i = 0; i < slots->c->nfds; i++) {
        struct poll_snap *s = &slot_of(slots, i)->snap;
        if (s->remote) {
            u8 st = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);
            kfds[i].revents = (st == POLL_SNAP_ANSWERED) ? (s16)s->revents : 0;
        }
        if (kfds[i].revents != 0) ready_count++;
    }
    return ready_count;
}

// ARM (specs/poll.tla Arm; net_poll.tla PollerArm / PollerArmFails): the call
// will park, so each remote fd's hook goes on its list and its arm on the
// wire, hook first. Returns false when a shortage left any fd uncovered.
static bool poll_arm_remote(struct poll_slots *s) {
    struct poll_call *c = s->c;
    bool covered = true;
    for (u64 i = 0; i < c->nfds; i++) {
        struct poll_slot *e = slot_of(s, i);
        if (!e->snap.remote) continue;
        struct Spoor *sp = (struct Spoor *)held_of(c, i)->obj;
        if (!sp->dev->poll_arm(sp, c->kfds[i].events, &e->waiter)) covered = false;
        poll_hook_once(s, i);
    }
    return covered;
}

// The deadline has passed -- the CLOCK's answer, the only one the loop takes.
// Timeout 0 has always passed; a negative timeout never does.
static bool poll_expired(s64 timeout_ms, u64 deadline_ns) {
    if (timeout_ms == 0) return true;
    return deadline_ns != 0 && timer_now_ns() >= deadline_ns;
}

u64 poll_deadline_at(u64 now_ns, s64 timeout_ms) {
    if (timeout_ms <= 0) return 0;
    if ((u64)timeout_ms > (~0ull - now_ns) / 1000000ull) return ~0ull;
    return now_ns + (u64)timeout_ms * 1000000ull;
}

// One pass, from the scan to the sweep, with its park where nothing is ready. True:
// the call is over, with *out. False: something woke it, so go round. Nothing here
// drops an object ref.
static bool poll_pass(struct poll_call *c, struct poll_slot *few, s64 *out) {
    struct pollfd *kfds = c->kfds;
    struct poll_slots slots = { .few = few };
    slots_init(&slots, c);
    struct Thread *t = current_thread();
    bool over = true;
    *out = 0;

    // SCAN (Register / Resample). Local fds register + sample; remote fds
    // are sent their snapshots. A pass that begins past the deadline --
    // timeout 0, or the pass after the park timed out -- returns whatever
    // it finds, so it hooks nothing.
    bool expired    = poll_expired(c->timeout_ms, c->deadline_ns);
    bool any_remote = false;
    for (u64 i = 0; i < c->nfds; i++) {
        struct poll_slot *e = slot_of(&slots, i);
        poll_scan_one(&kfds[i], held_of(c, i), expired ? NULL : &e->waiter, &e->snap);
        poll_hook_once(&slots, i);
        if (e->snap.remote) any_remote = true;
#ifdef KERNEL_TESTS
        void (*scan_hook)(u64) = g_poll_scan_hook;
        if (scan_hook) scan_hook(i);
#endif
    }

    // SETTLE, then take in the answers. The verdict waits for every
    // snapshot of the pass (poll buggy_verdict_before_settle): an fd ready
    // at once must not be reported not-ready because its server had not
    // answered yet, nor the one beside it left out of the count.
    if (any_remote && poll_settle(&slots, timer_now_ns()) < 0)
        goto sweep;                    // SettleDeath: the sweep flushes
    s64 ready_count = poll_collect(&slots);

    // VERDICT (EvaluateFirst / EvaluateWake). Ready returns. Nothing ready
    // returns 0 only at the deadline (ARCH 23.3; NoSpuriousZero) -- asked of
    // the clock NOW, so a deadline that lapsed during the settle ends the
    // call on this pass's answers, and a retry timer that ended the park
    // early (below) never does.
    if (ready_count > 0) {
        *out = ready_count;
        goto sweep;
    }

    // A caught note ends a pass that found nothing (ARCH 8.8.3), ahead of
    // the deadline: Linux's do_poll asks signal_pending before timed_out,
    // so a note pending at a lapsed or zero timeout is EINTR, not 0 (poll
    // NoZeroOverCaught). tsleep's own caught arm sits behind its cond test,
    // so a producer that keeps a flag set would keep a pause()-like poller
    // from ever reaching it (poll CaughtTerminates).
    if (thread_caught_note_unwinds(t)) {
        *out = -(s64)T_E_INTR;
        goto sweep;
    }
    if (poll_expired(c->timeout_ms, c->deadline_ns)) goto sweep;

    if (c->parked) {
        // Woken for nothing we asked about: this pass cost the CPU and
        // bought nothing, so let queued work run before parking again. The
        // INTERRUPT bound is not this file's to make (ARCH 8.12 runs the
        // syscall body unmasked); what remains is FAIRNESS to peers on this
        // CPU, load-bearing because interrupts-on is NOT preemption.
        __atomic_fetch_add(&g_poll_resleeps, 1u, __ATOMIC_RELAXED);
        (void)sched_yield_hint();
    }

    // ARM, then PARK against the SAME absolute deadline. A remote fd a
    // shortage left without an arm has nothing to wake us for its own
    // readiness, so the park is bounded by the retry timer (poll
    // buggy_no_retry); its expiry is a wake like any other.
    u64 park_dl = c->deadline_ns;
    // What falls due by the clock has no producer to walk its list: the park
    // ends then, and the pass after it samples (specs/poll_due.tla Park).
    u64 due = c->park.due_ns;
    if (due != 0 && (park_dl == 0 || due < park_dl)) park_dl = due;
    if (any_remote && !poll_arm_remote(&slots)) {
        u64 retry = timer_now_ns() + POLL_ARM_RETRY_NS;
        if (park_dl == 0 || retry < park_dl) park_dl = retry;
        __atomic_fetch_add(&g_poll_arm_retries, 1u, __ATOMIC_RELAXED);
    }
    if (!c->parked) {
        __atomic_fetch_add(&g_poll_slept, 1u, __ATOMIC_RELAXED);
        c->parked = true;
    }
    int ts = tsleep_noteintr(&c->park.rendez, poll_cond_any_flagged, &slots, park_dl);

    // #811 (ARCH §8.8.1): death-interrupted -> the Proc is group-
    // terminating. No re-sample (the Thread dies at its EL0-return
    // die-check; the result is immaterial), but the sweep, which is
    // REQUIRED -- the hooks are this call's memory and still listed.
    if (ts == TSLEEP_INTR) goto sweep;
    // A caught note unwound the park with no flag set (ARCH 8.8.3): EINTR,
    // through the same sweep. Never round again -- this thread holds the
    // note's claim, so the next park would unwind at once.
    if (ts == TSLEEP_NOTEINTR) {
        *out = -(s64)T_E_INTR;
        goto sweep;
    }

    // Whatever tsleep returned, go round: a flag is a HINT (the list it
    // sits on is walked for every event on the object, asked-about or not,
    // and a competing reader can drain what readied it before we look),
    // and TIMEDOUT may be the retry timer's or a due time's rather than the call's (poll
    // buggy_retry_is_timeout) -- whether the call has timed out is the next
    // pass's `expired`, read off the clock. Every pass RE-REGISTERS: every
    // hook comes off its list, then each local fd's .poll runs with a clear
    // one again (Rearm -> Resample). An event before an fd's install is
    // seen by its sample; one after reaches the fresh hook. Re-registering,
    // not merely re-sampling, is what lets a Dev that chooses its list by
    // state re-choose it: the console files a frozen poller on its episode
    // list, and a hook left there after the episode ended never saw another
    // keystroke (cons_poll.tla BUGGY_NO_REREGISTER). It also re-resolves
    // the fd, so a closed fd reports POLLNVAL.
    over = false;
sweep:
    poll_sweep(&slots);
    return over;
}

// The slots stand in these two frames, so neither is ever inlined. The second is for a
// wait at the bottom of a read, which has no room for the slots of the first.
static __attribute__((noinline)) bool pass_few(struct poll_call *c, s64 *out) {
    struct poll_slot few[POLL_FEW_NFDS];
    return poll_pass(c, few, out);
}
static __attribute__((noinline)) bool pass_one(struct poll_call *c, s64 *out) {
    struct poll_slot one;
    return poll_pass(c, &one, out);
}

s64 sys_poll_for_proc(struct Proc *p, struct pollfd *kfds, u64 nfds,
                      s64 timeout_ms) {
    return sys_poll_for_proc_spoors(p, kfds, nfds, timeout_ms, NULL);
}

// The caller has filled in p, kfds, nfds, nfew, few_held, timeout_ms and until_cont. A copy
// for each, with the one pass it uses: a call of either from here would put the slots of
// pass_few on the chain of a read.
static inline __attribute__((always_inline))
s64 poll_run(struct poll_call *c, struct Spoor *const *pre, const bool one) {
    c->parked = false;
    rendez_init(&c->park.rendez);
    if (!far_alloc(c)) return -(s64)T_E_NOMEM;

    c->deadline_ns = poll_deadline_at(timer_now_ns(), c->timeout_ms);

    struct Thread *t = current_thread();
    s64 result = 0;
    for (;;) {
        for (u64 i = 0; i < c->nfds; i++)
            poll_resolve_one(c->p, &c->kfds[i], pre ? pre[i] : NULL, held_of(c, i));
        const bool over = one ? pass_one(c, &result) : pass_few(c, &result);
        for (u64 i = 0; i < c->nfds; i++) handle_put(held_of(c, i));
        if (over) break;

        // tsleep's own die-check and stop detour sit BEHIND its cond test: a
        // producer that keeps a flag set in every re-sample window keeps every
        // tsleep returning AWOKEN without reaching either. So the loop makes
        // both itself, with no hook listed -- a parked poller is walked by no
        // producer for as long as the stop lasts (DeathTerminates /
        // StopHonoured; DEATH WINS: the park returns SLEEP_INTR on death).
        if (thread_die_pending(t)) break;
        if (t->proc && proc_stop_requested(t->proc) &&
            proc_stop_sleeper_park(t) == SLEEP_INTR)
            break;
        // Behind the stop, which it would otherwise be asked before.
        if (call_continued(c)) break;
    }
    far_free(c, far_pages(c));
    return result;
}

s64 sys_poll_for_proc_spoors(struct Proc *p, struct pollfd *kfds, u64 nfds,
                             s64 timeout_ms, struct Spoor *const *pre) {
    if (!p)                                   return -1;
    if (nfds == 0 || nfds > POLL_MAX_NFDS)    return -1;
    if (!kfds)                                return -1;
    struct Handle    held[POLL_FEW_NFDS];
    struct poll_call c;
    c.p = p; c.kfds = kfds; c.nfds = nfds; c.nfew = POLL_FEW_NFDS; c.few_held = held;
    c.timeout_ms = timeout_ms; c.until_cont = NULL;
    return poll_run(&c, pre, false);
}

s64 poll_readable(struct Spoor *sp) {
    struct Thread   *t   = current_thread();
    struct pollfd    one = { .fd = 0, .events = POLLIN };
    struct Handle    held;
    struct poll_call c;
    c.p = t->proc; c.kfds = &one; c.nfds = 1; c.nfew = 1; c.few_held = &held;
    c.timeout_ms = -1; c.until_cont = t;
    return poll_run(&c, &sp, true);
}

s64 sys_poll_sleep_for(s64 timeout_ms) {
    // A zero-length sleep is not a trip through the scheduler; it only asks for
    // a pending note, below.
    if (timeout_ms != 0) {
        struct Rendez r;
        rendez_init(&r);

        u64 deadline_ns = poll_deadline_at(timer_now_ns(), timeout_ms);

        // Nothing will ever signal `r`, so this returns TSLEEP_TIMEDOUT on the
        // deadline, TSLEEP_INTR if the Proc is being terminated (#811), or
        // TSLEEP_NOTEINTR for a caught note (ARCH 8.8.3), which is EINTR: pause()
        // -- ppoll with no fds -- returns once its handler ran. Death ends the
        // call at the EL0 return tail; its result is immaterial.
        int ts = tsleep_noteintr(&r, poll_never, NULL, deadline_ns);
        if (ts == TSLEEP_NOTEINTR) return -(s64)T_E_INTR;
        if (ts == TSLEEP_INTR)     return 0;
    }
    // The deadline passed, or there was none to wait for. tsleep asks the clock
    // before the note, Linux asks the signal first: a note pending now is EINTR.
    return thread_caught_note_unwinds(current_thread()) ? -(s64)T_E_INTR : 0;
}

// In-kernel test harness — runner + registry.
//
// The g_tests[] array is the single registration site. New tests
// are added by:
//   1. Writing a `void test_<name>(void)` function in some
//      kernel/test/test_<subsystem>.c file.
//   2. Adding a `{ "<name>", test_<name>, false, NULL }` entry to
//      g_tests[] below, before its last entry, which looks at what all
//      the others have left (tools/check-test-registry.py holds it there).
//   3. Declaring `void test_<name>(void)` in test_registry.h, which
//      test.h includes -- so the definition is compiled against the
//      declaration this registry calls through.
//
// The harness is freestanding-friendly: no constructors, no linker
// sections, no host runtime. Reports each test's outcome on UART
// before continuing to the next.

#include "test.h"

#include <thylacine/smp.h>

#include "../../arch/arm64/uart.h"
#include "../../arch/arm64/gic.h"     // a witness wakes a parked peer

#include <thylacine/cons.h>         // #130-R2 F2: the leaked-global-state backstop
#include <thylacine/dev9p.h>        // the poll collector's test mode, released per test
#include <thylacine/9p_attach.h>    // the closer's test knobs, released per test
#include <thylacine/9p_client.h>    // the back-pressure window hook, released per test
#include <thylacine/devramfs.h>     // test_probe_lookup: the probe and bin/joey
#include <thylacine/dtb.h>          // test_virtio_device: the launcher's declaration
#include <thylacine/virtio.h>       // test_virtio_device: the slot lookup
#include <thylacine/random.h>       // test_strong_entropy: the CSPRNG's sources
#include <thylacine/extinction.h>   // #109: terminal-park safety net
#include <thylacine/pressure.h>
#include <thylacine/sched.h>   // DEBUG (#857): sched_dump_runnable on any test failure
#include <thylacine/spinlock.h>     // #109: preempt-mask across the terminal-park handshake
#include <thylacine/spoor.h>
#include <thylacine/territory.h>    // test_caught_root
#include "../../mm/magazines.h"  // test_free_pages_settled
#include "../../mm/phys.h"   // the pool park a failing test leaves behind
#include <thylacine/memaccount.h>   // the ledger reddens a test that breaks its pairing
#include <thylacine/retain.h>
#include <thylacine/torpor.h>       // a stall a failing test left armed
#include <thylacine/devsrv.h>       // the poll hook a failing test left set
#include <thylacine/srvconn.h>      // the connections a test left listed
#include <thylacine/pts.h>          // the terminals a test left minted
#include <thylacine/burrow.h>
#include <thylacine/image.h>        // the images a test left held in the cache
#include <thylacine/allowance.h>    // the allowance a test left on kproc
#include <thylacine/irqfwd.h>       // the claims on hardware a test left
#include <thylacine/mmio_handle.h>
#include <thylacine/pci_handle.h>
#include <thylacine/weft.h>
#include <thylacine/handle.h>       // the growth hooks a failing test left armed
#include <thylacine/poll.h>         // the snapshot bound's test knob, released per test
#include <thylacine/notes.h>        // test_caught: the interrupt post
#include <thylacine/proc.h>         // test_dying: a fresh Proc, freed as a ZOMBIE
#include <thylacine/rendez.h>       // test_dying_kill: the cascade's wake
#include <thylacine/thread.h>       // #109: THREAD_EXITING / current_thread / thread_free
#include <thylacine/types.h>
#include <thylacine/vivarium.h>     // test_caught: a Linux Proc's handler row
#include "../../mm/slub.h"          // test_caught: the sigtab proc_free frees
#include "../../arch/arm64/uaccess.h"   // a caller's memory, by its own rights
#include "../../arch/arm64/mmu.h"       // the kernel's user-half root
#include "../../arch/arm64/fwscreen.h"
#include "../../arch/arm64/halls.h"        // the name of a rescued sleep's condition
#include "../../arch/arm64/halls_symtab.h"
#include "../../arch/arm64/kaslr.h"

// ---------------------------------------------------------------------------
// Terminal park + reap for in-kernel test kthreads (#108/#109).
//
// A helper kthread created with thread_create()/thread_create_with_arg() in
// kproc CANNOT exits()/thread_exit_self (those extinct from kproc) and must not
// bare-return (the trampoline WFE-spins). The historical park was
// `for (;;) sched()` -- but that leaves the thread RUNNABLE forever: if the
// test forgets to reap it (the #108 bug) the scheduler runs it on every CPU
// (work-steal bounces it), pinning all cores at idle; even when reaped it
// churns the SMP run trees up to the free and leans on thread_free's
// RUNNABLE-removal race machinery. These two helpers are the loom_sqpoll_main /
// #108 idiom: the kthread goes THREAD_EXITING (never re-enqueued -> never
// RUNNABLE -> never stolen -> never spins) before the joiner reclaims it, so a
// forgotten reap degrades from an idle-spin to a bounded (leak-checked) slot
// leak.
// ---------------------------------------------------------------------------

// The exit flag of the one terminal park that holds between its EXITING commit
// and its store, so a witness can read a thread in that window; NULL for none.
static volatile bool *volatile g_park_hold_for;

static void test_park_terminal(volatile bool *exited) {
    // Mask preempt across the state-set..RELEASE..sched window so no IRQ-driven
    // reschedule fires between marking EXITING and switching away. The masked
    // DAIF is discarded when sched() resumes the next thread (it restores its
    // own DAIF) -- this thread never runs again, so there is nothing to undo.
    (void)spin_lock_irqsave(NULL);
    thread_kthread_retire();   // the EXITING commit, under its Proc's threads_lock
    while (__atomic_load_n(&g_park_hold_for, __ATOMIC_ACQUIRE) == exited)
        __asm__ __volatile__("yield" ::: "memory");
    __atomic_store_n(exited, true, __ATOMIC_RELEASE);   // joiner's ACQUIRE pair
    sched();                                            // switch away permanently
    extinction("test park: returned from terminal sched");
}

void test_kthread_park_terminal(volatile bool *exited) {
    if (current_thread()->proc != kproc())
        extinction("test_kthread_park_terminal from a user Proc's thread (use test_thread_park_terminal)");
    test_park_terminal(exited);
}

void test_thread_park_terminal(volatile bool *exited) {
    if (current_thread()->proc == kproc())
        extinction("test_thread_park_terminal from a kernel thread (use test_kthread_park_terminal)");
    test_park_terminal(exited);
}

static const volatile u32 *volatile g_stop_until;
static unsigned                     g_stop_cpu;
static u32                          g_stops, g_stops_in_vain;

static bool stop_at_call(u32 cpus, u32 sgi_intid) {
    bool sent = gic_send_ipis(cpus, sgi_intid);
    const volatile u32 *until = g_stop_until;
    if (!until || smp_cpu_idx_self() != g_stop_cpu) return sent;
    g_stops++;
    struct test_limit l = test_limit(2ull * 1000 * 1000 * 1000);
    while (!__atomic_load_n(until, __ATOMIC_ACQUIRE) && test_limit_left(&l)) { }
    g_stops_in_vain += !__atomic_load_n(until, __ATOMIC_ACQUIRE);
    return sent;
}

void test_stop_at_calls(const volatile u32 *until) {
    if (until) {
        g_stop_cpu = smp_cpu_idx_self();
        g_stops = g_stops_in_vain = 0;
    }
    g_stop_until = until;
    (void)sched_sender_for_test(until ? stop_at_call : NULL);
}

u32 test_stops(bool in_vain) { return in_vain ? g_stops_in_vain : g_stops; }

bool test_proc_holds_tid(struct Proc *p, int tid) {
    bool held = false;
    irq_state_t s = proc_threads_lock(p);
    for (const struct Thread *x = p->threads; x; x = x->next_in_proc)
        if (x->tid == tid) { held = true; break; }
    proc_threads_unlock(p, s);
    return held;
}

bool test_proc_threads_freed(struct Proc *p) {
    irq_state_t s = proc_threads_lock(p);
    int n = __atomic_load_n(&p->thread_count, __ATOMIC_RELAXED);
    proc_threads_unlock(p, s);
    return n == 0;
}

struct Thread *test_thread_by_tid_locked(struct Proc *p, int tid) {
    for (struct Thread *x = p->threads; x; x = x->next_in_proc)
        if (x->tid == tid) return x;
    return NULL;
}

struct test_thread_view test_thread_view(struct Proc *p, int tid) {
    struct test_thread_view v = { 0 };
    irq_state_t s = proc_threads_lock(p);
    struct Thread *x = test_thread_by_tid_locked(p, tid);
    if (x) {
        v.present         = true;
        v.state           = (int)__atomic_load_n(&x->state, __ATOMIC_ACQUIRE);
        v.blocked_on      = __atomic_load_n(&x->rendez_blocked_on, __ATOMIC_ACQUIRE);
        v.on_debug_rendez = v.blocked_on == &x->debug_rendez;
        v.nsched          = __atomic_load_n(&x->nsched, __ATOMIC_RELAXED);
        v.sleep_deadline  = __atomic_load_n(&x->sleep_deadline, __ATOMIC_RELAXED);
    }
    proc_threads_unlock(p, s);
    return v;
}

void test_thread_wake(struct Proc *p, int tid, bool debug) {
    irq_state_t s = proc_threads_lock(p);
    struct Thread *x = test_thread_by_tid_locked(p, tid);
    if (x && debug) {
        (void)wakeup(&x->debug_rendez);
    } else if (x) {
        irq_state_t ws = spin_lock_irqsave(&x->wait_lock);
        struct Rendez *r = x->rendez_blocked_on;
        if (r) (void)wakeup(r);
        spin_unlock_irqrestore(&x->wait_lock, ws);
    }
    proc_threads_unlock(p, s);
}

bool test_thread_sleeping(struct Proc *p, int tid) {
    struct test_thread_view v = test_thread_view(p, tid);
    return v.present && v.state == THREAD_SLEEPING;
}

// Bounded like the kernel-thread join: on expiry TEST_ASSERT returns and the
// caller must not free the Proc.
void test_thread_join_reaped(struct Proc *p, int tid, volatile bool *exited) {
    TEST_YIELD_UNTIL(__atomic_load_n(exited, __ATOMIC_ACQUIRE));
    TEST_YIELD_UNTIL(!test_proc_holds_tid(p, tid));
}

void test_thread_join_last(struct Proc *p, volatile bool *exited) {
    TEST_YIELD_UNTIL(__atomic_load_n(exited, __ATOMIC_ACQUIRE));
    TEST_YIELD_UNTIL(test_proc_threads_freed(p));
}

bool test_kthread_join_free(struct Thread *t, volatile bool *exited) {
    // ACQUIRE pairs with the park's RELEASE: once observed, t is provably
    // THREAD_EXITING (not RUNNING), so thread_free's not-RUNNING gate holds; its
    // on_cpu spin covers the in-flight switch-away.
    //
    // Bounded (#134). On expiry nothing is freed: *exited is what proves t is
    // not RUNNING, so freeing it after an expiry would be the UAF this ACQUIRE
    // exists to prevent. t stays on the runner's list for its sweep, and the
    // false answer tells the caller to free nothing t uses.
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(exited, __ATOMIC_ACQUIRE));
    if (!__atomic_load_n(exited, __ATOMIC_ACQUIRE)) {
        test_fail("a kernel thread's join timed out: it may still run, so nothing it uses is freed");
        return false;
    }
    thread_free(t);
    return true;
}

bool test_kthread_claim_free(struct Thread *t) {
    (void)sched_claim_for_test(t);
    if (!thread_free_allowed(t)) {
        test_fail("a readied kernel thread is in no run tree and has not exited: nothing is freed");
        return false;
    }
    thread_free(t);
    return true;
}

static struct test_case *current_test;   // defined with the runner, below

// The kernel threads tests make (test_kthread_create*), for the runner's check
// after every test. kproc never dies, so none can be killed: the sweep lets one
// go only once it is provably off every CPU and run tree for good, and
// otherwise stops the suite. Every free of a kproc thread takes the lock
// (test_kthread_forget, from thread_release before the Thread can be
// recycled), so a Thread read under it is not a freed one. It nests outside a
// CPU's run-tree lock (the sweep's walk), and inside whatever an allocation of
// user pages is made under (test_kthread_is_listed).
#define TEST_KTHREADS_MAX 256u      // above test_kstack's largest batch (KST_N, 130)
static spin_lock_t g_kthreads_lock = SPIN_LOCK_INIT;
static struct {
    struct Thread *t;
    const char    *owner;           // the test that made it, for the sweep's report
} g_kthreads[TEST_KTHREADS_MAX];
static u32 g_nkthreads;

static struct Thread *test_kthread_enter(struct Thread *t) {
    if (!t) return NULL;
    const char *owner = current_test ? current_test->name : "(no test)";
    irq_state_t s = spin_lock_irqsave(&g_kthreads_lock);
    bool room = g_nkthreads < TEST_KTHREADS_MAX;
    if (room) {
        g_kthreads[g_nkthreads].t     = t;
        g_kthreads[g_nkthreads].owner = owner;
        g_nkthreads++;
    }
    spin_unlock_irqrestore(&g_kthreads_lock, s);
    if (room) return t;
    thread_free(t);                         // never readied: nothing else holds it
    test_fail("more kernel test threads at once than the runner lists (TEST_KTHREADS_MAX)");
    return NULL;
}

struct Thread *test_kthread_create(void (*entry)(void)) {
    return test_kthread_enter(thread_create(kproc(), entry));
}

struct Thread *test_kthread_create_with_arg(void (*entry)(void *), void *arg) {
    return test_kthread_enter(thread_create_with_arg(kproc(), entry, arg));
}

struct Thread *test_kthread_create_for(struct Proc *owner, void (*entry)(void *),
                                       void *arg) {
    return test_kthread_enter(thread_create_kthread_for(owner, entry, arg));
}

// The count is the thread's own to change, and it is not running yet (or is the caller).
void test_thread_direct(struct Thread *t) {
    t->preempt_count = 1;
}

struct test_lent test_lend(struct Proc *p) {
    irq_state_t s = spin_lock_irqsave(NULL);
    struct test_lent l = { current_thread()->proc, s };
    current_thread()->proc = p;
    return l;
}

void test_back(struct test_lent l) {
    current_thread()->proc = l.own;
    spin_unlock_irqrestore(NULL, l.irq);
}

// Is the runner still on the kernel's page tables? If not, it is put back.
static bool runner_kept_its_root(void) {
    u64 want = (u64)mmu_kernel_ttbr0_pa(), live;
    __asm__ __volatile__("mrs %0, ttbr0_el1" : "=r"(live));
    if (live == want) return true;
    __asm__ __volatile__("msr ttbr0_el1, %0\n\tisb" : : "r"(want) : "memory");
    return false;
}

void test_kthread_forget(struct Thread *t) {
    irq_state_t s = spin_lock_irqsave(&g_kthreads_lock);
    for (u32 i = 0; i < g_nkthreads; i++) {
        if (g_kthreads[i].t != t) continue;
        g_kthreads[i] = g_kthreads[--g_nkthreads];
        break;
    }
    spin_unlock_irqrestore(&g_kthreads_lock, s);
}

bool test_kthread_is_listed(const struct Thread *t) {
    bool found = false;
    irq_state_t s = spin_lock_irqsave(&g_kthreads_lock);
    for (u32 i = 0; i < g_nkthreads && !found; i++) found = g_kthreads[i].t == t;
    spin_unlock_irqrestore(&g_kthreads_lock, s);
    return found;
}

u32 test_kthreads_listed(void) {
    irq_state_t s = spin_lock_irqsave(&g_kthreads_lock);
    u32 n = g_nkthreads;
    spin_unlock_irqrestore(&g_kthreads_lock, s);
    return n;
}

// EXITED: committed EXITING and off its CPU. A terminal park commits EXITING
// before its last stores (the flag its joiner reads), and only its switch away
// completes them, so one still on its CPU is running. UNRUN: runnable, off
// every CPU and never dispatched (nsched counts every switch-in, a direct
// thread_switch's too) -- never readied, or readied and not yet picked. Read
// under g_kthreads_lock.
enum test_kthread_end { KT_EXITED, KT_UNRUN, KT_ASLEEP, KT_RUNNING };
static enum test_kthread_end test_kthread_end_locked(const struct Thread *t) {
    int st = (int)__atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
    if (st == THREAD_EXITING)
        return __atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) ? KT_RUNNING : KT_EXITED;
    if (st == THREAD_SLEEPING) return KT_ASLEEP;
    if (st == THREAD_RUNNABLE && !__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&t->nsched, __ATOMIC_RELAXED) == 0)
        return KT_UNRUN;
    return KT_RUNNING;
}

// The test that made the first thread listed that is neither exited nor unrun,
// with *why; NULL when there is none. Under g_kthreads_lock.
static const char *test_kthreads_live_locked(const char **why) {
    const char *owner = NULL;
    for (u32 i = 0; i < g_nkthreads && !owner; i++) {
        enum test_kthread_end e = test_kthread_end_locked(g_kthreads[i].t);
        if (e == KT_EXITED || e == KT_UNRUN) continue;
        owner = g_kthreads[i].owner;
        if (why) *why = e == KT_ASLEEP
                        ? "is a kernel thread asleep in a wait, which nothing can kill"
                        : "is a kernel thread still running, which nothing can kill";
    }
    return owner;
}

static const char *test_kthreads_live(const char **why) {
    irq_state_t s = spin_lock_irqsave(&g_kthreads_lock);
    const char *owner = test_kthreads_live_locked(why);
    spin_unlock_irqrestore(&g_kthreads_lock, s);
    return owner;
}

const char *test_kthread_sweep(const char **why, const char **swept) {
    if (swept) *swept = NULL;
    // Soft, as test_dying_sweep's waits are: this runs between tests.
    TEST_YIELD_UNTIL_SOFT(test_kthreads_live(NULL) == NULL);
    // Nothing is touched while one runs: it could ready or free another.
    const char *live = test_kthreads_live(why);
    if (live) return live;
    // An unrun thread may be readied and not yet picked: each is claimed off the
    // run tree that holds it, and all are judged again. The claim takes that
    // tree's lock, under which a pick or a steal marks its thread on_cpu, so one still
    // runnable, off every CPU and never dispatched after it can never run. The
    // walk, the judging and the clearing hold the list's lock: a listed thread
    // is freed only after its forget takes it, and a failed test's rfork child
    // may still be freeing its own, so none is freed or moved under them.
    irq_state_t s = spin_lock_irqsave(&g_kthreads_lock);
    for (u32 i = 0; i < g_nkthreads; i++) (void)sched_claim_for_test(g_kthreads[i].t);
    live = test_kthreads_live_locked(why);
    // Each is exited or can never run: off the list, and not freed. A fixture's
    // release may still hold one and free it (the dev9p readiness poller), so a
    // free here could be a second one; a thread that can never run again is a
    // leak, which is the safe residue.
    if (!live) {
        if (g_nkthreads && swept) *swept = g_kthreads[0].owner;
        g_nkthreads = 0;
    }
    spin_unlock_irqrestore(&g_kthreads_lock, s);
    return live;
}

// Every listed thread queued and never dispatched is claimed off its run tree, as the
// sweep would take it, before any ender runs: a test may hold one that must never
// run, on a CPU an ender lets go. A thread an ender wakes needs nothing more to
// run: wakeup places a pinned thread on its own CPU with an IPI (ready_on), and,
// on a uniform topology, an unpinned one on the waking CPU.
static u32 test_kthreads_take_unrun(void) {
    u32 off = 0;
    irq_state_t s = spin_lock_irqsave(&g_kthreads_lock);
    for (u32 i = 0; i < g_nkthreads; i++) {
        struct Thread *t = g_kthreads[i].t;
        if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_RUNNABLE &&
            __atomic_load_n(&t->nsched, __ATOMIC_RELAXED) == 0) {
            (void)sched_claim_for_test(t);
            off++;
        }
    }
    spin_unlock_irqrestore(&g_kthreads_lock, s);
    return off;
}

// Each suite's ender lets go the waits its kernel threads park in.
static void (*const g_kthread_enders[])(void) = {
    sched_test_end_kthreads,
    timerbase_test_end_kthreads,
    timerwait_test_end_kthreads,
    smp_test_end_kthreads,
    rendez_test_end_kthreads,
};

u32 test_kthreads_end(void) {
    u32 off = test_kthreads_take_unrun();
    for (u32 i = 0; i < sizeof g_kthread_enders / sizeof g_kthread_enders[0]; i++)
        g_kthread_enders[i]();
    return off;
}

static u32 g_pool_was;
// Every block of `least` and more there is, chained through its own first words, so that the
// next one that is asked for is there only if something gives it back.
struct page *test_hoard(unsigned least) {
    struct page *all = NULL, *p;
    for (unsigned o = MAX_ORDER + 1u; o-- > least;)
        while ((p = alloc_pages(o, 0)) != NULL) {
            u64 *w = pa_to_kva(page_to_pa(p));
            w[0] = (u64)(uintptr_t)all;
            w[1] = o;
            all = p;
        }
    return all;
}

void test_hoard_back(struct page *all) {
    while (all) {
        const u64 *w = pa_to_kva(page_to_pa(all));
        struct page *next = (struct page *)(uintptr_t)w[0];
        free_pages(all, (unsigned)w[1]);
        all = next;
    }
}

// Whose steps are counted apart, and what the pool had when they began if somebody asked for it.
static struct { bool based; u32 base; } g_pool_own;
static void pool_alone(bool on) {
    capacity_pool_alone_for_test(on);
    g_pool_own.based = false;
}
u32 test_pool_own(void) {
    if (!capacity_pool_counted_for_test(true) && !capacity_pool_helps_for_test(false)) pool_alone(true);
    if (capacity_pool_lost_for_test()) test_fail("more threads than a test's own count of the pool can follow");
    const u32 steps = (u32)(capacity_pool_own_steps_for_test().charged + capacity_pool_helped_for_test());
    if (!g_pool_own.based) g_pool_own.base = capacity_pool_charged() - steps;
    g_pool_own.based = true;
    return g_pool_own.base + steps;
}
u32 test_pool_room(void) { return capacity_pool_pages() - capacity_pool_charged(); }
void pool_own_helps(void) {
    if (!capacity_pool_helps_for_test(true)) test_fail("a thread that works for a test nobody counts, or one too many");
}

void pool_own_helps_who_counts(void) {
    if (capacity_pool_counted_for_test(false)) pool_own_helps();
}

void test_pool_leave(u32 pages) {
    pool_alone(true);
    g_pool_was = capacity_pool_charged();
    const u32 room = capacity_pool_pages() - g_pool_was;
    if (room > pages) capacity_pool_park_for_test(room - pages);
}
u32 test_pool_back_moves(void) {
    (void)capacity_pool_unpark_all_for_test();
    const u32 moves = capacity_pool_beside_for_test();
    pool_alone(false);
    return moves;
}
bool test_pool_back(void) {
    (void)capacity_pool_unpark_all_for_test();
    const bool same = capacity_pool_charged() == g_pool_was;
    return test_pool_back_moves() == 0u && same;
}

static struct Thread *g_beside;
static volatile bool  g_beside_ran, g_beside_exited;
static void         (*g_beside_does)(void);

void test_beside_does(void (*does)(void)) { g_beside_does = does; }

// It says that it ran before it does anything: a loop in what it does may offer the CPU, and its caller is
// through first then. Both are pinned, and no tick takes the CPU from either: only an offer changes them over.
static void test_beside_entry(void) {
    current_thread()->in_syscall = 1u;
    __atomic_store_n(&g_beside_ran, true, __ATOMIC_RELEASE);
    if (g_beside_does) g_beside_does();
    current_thread()->in_syscall = 0u;
    test_kthread_park_terminal(&g_beside_exited);
}

bool test_beside_start(void) {
    if (g_beside) return false;
    g_beside_ran = g_beside_exited = false;
    g_beside = test_kthread_create(test_beside_entry);
    if (!g_beside) return false;
    g_beside->cpu_pinned = true;
    current_thread()->cpu_pinned = true;
    current_thread()->in_syscall = 1u;
    ready_on(smp_cpu_idx_self(), g_beside);
    sched_set_need_resched_for_test(smp_cpu_idx_self());
    return true;
}

bool test_beside_ran(void) {
    return __atomic_load_n(&g_beside_ran, __ATOMIC_ACQUIRE);
}

bool test_beside_end(void) {
    struct Thread *t = g_beside;
    g_beside = NULL;
    g_beside_does = NULL;
    return t && test_kthread_join_free(t, &g_beside_exited);
}

// Every slot ever started, for the runner's sweep. Static storage (test.h).
#define TEST_DYING_SLOTS 64u
static struct test_dying *g_dying_slots[TEST_DYING_SLOTS];
static u32                g_dying_nslots;

static void test_dying_entry(void *arg) {
    struct test_dying *d = (struct test_dying *)arg;
    d->fn(d->arg);
    d->kstack = thread_kstack_used(current_thread(), NULL);
    __atomic_store_n(&d->done, true, __ATOMIC_RELEASE);
    test_thread_park_terminal(&d->exited);
}

bool test_dying_start(struct test_dying *d, void (*fn)(void *arg), void *arg,
                      bool dead_now) {
    // A slot whose last thread was never reaped may still be running it: a
    // restart would orphan that thread, and its late done/exited stores would
    // land on this run's fields. Refused, so the caller's premise fails instead.
    if (d->proc) return false;
    u32 i = 0;
    while (i < g_dying_nslots && g_dying_slots[i] != d) i++;
    if (i == g_dying_nslots) {
        if (g_dying_nslots == TEST_DYING_SLOTS) {
            test_fail("more test_dying slots than the runner sweeps (TEST_DYING_SLOTS)");
            return false;
        }
        g_dying_slots[g_dying_nslots++] = d;
    }
    d->owner  = current_test ? current_test->name : "(no test)";
    d->fn     = fn;
    d->arg    = arg;
    d->done   = false;
    d->exited = false;
    d->kstack = 0;
    d->tid    = 0;
    d->proc   = proc_alloc();
    if (!d->proc) return false;
    if (dead_now)
        __atomic_store_n(&d->proc->group_exit_msg, "killed", __ATOMIC_RELEASE);
    struct Thread *t = thread_create_with_arg(d->proc, test_dying_entry, d);
    if (!t) {
        d->proc->state = PROC_STATE_ZOMBIE;
        proc_free(d->proc);
        d->proc = NULL;
        return false;
    }
    d->tid = t->tid;
    ready(t);
    return true;
}

bool test_dying_parked(const struct test_dying *d) {
    return test_thread_sleeping(d->proc, d->tid);
}

bool test_dying_is(const struct test_dying *d, const struct Thread *t) {
    if (!d->proc || !t) return false;
    irq_state_t s = proc_threads_lock(d->proc);
    bool is = test_thread_by_tid_locked(d->proc, d->tid) == t;
    proc_threads_unlock(d->proc, s);
    return is;
}

struct test_thread_view test_dying_view(const struct test_dying *d) {
    if (!d->proc) return (struct test_thread_view){ 0 };
    return test_thread_view(d->proc, d->tid);
}

bool test_dying_done(const struct test_dying *d) {
    return __atomic_load_n(&d->done, __ATOMIC_ACQUIRE);
}

void test_dying_kill(struct test_dying *d) {
    __atomic_store_n(&d->proc->group_exit_msg, "killed", __ATOMIC_RELEASE);
    test_thread_wake(d->proc, d->tid, false);
}

// On expiry TEST_ASSERT returns with d->proc still set: the thread may still be
// running, so nothing it uses may be freed.
void test_dying_reap(struct test_dying *d) {
    test_thread_join_reaped(d->proc, d->tid, &d->exited);
    TEST_YIELD_UNTIL(test_proc_threads_freed(d->proc));
    d->proc->state = PROC_STATE_ZOMBIE;         // proc_free precondition
    proc_free(d->proc);
    d->proc = NULL;
}

// What test_dying_reap waits for, read without waiting.
static bool test_dying_reapable(const struct test_dying *d) {
    return __atomic_load_n(&d->exited, __ATOMIC_ACQUIRE) &&
           !test_proc_holds_tid(d->proc, d->tid) && test_proc_threads_freed(d->proc);
}

// The suites that claim their slots. A slot one owns that its test left
// unreaped is ended and reaped here; the suite's release, where it has one,
// then frees what its thread used (the runner calls it after this sweep), and a
// suite whose threads leave nothing a later test initialises over has none.
// end_waits, where a suite has one, ends the waits such a thread sleeps in -- a
// second ender, for a thread its kill does not end (a lost death check); with
// none, such a thread is stranded and the suite stops. A slot no suite owns,
// left unreaped, halts the suite even once ended: its fixture has no release,
// and its test skipped the teardown that thread could reach, which the next
// test would initialise over.
static const struct {
    bool (*owns)(const struct test_dying *d);
    void (*end_waits)(const struct test_dying *d);
} g_dying_suites[] = {
    { test_9p_client_owns_thread,     test_9p_client_end_waits },
    { test_pipe_blocking_owns_thread, test_pipe_blocking_end_waits },
    { test_hypha_owns_thread,         test_hypha_end_waits },
    { test_poll_owns_thread,          NULL },
    { test_srvconn_owns_thread,       NULL },
    { test_cons_owns_thread,          NULL },
    { test_tsleep_owns_thread,        NULL },
};

const char *test_dying_sweep(const char **why, const char **swept) {
    if (swept) *swept = NULL;
    for (u32 i = 0; i < g_dying_nslots; i++) {
        struct test_dying *d = g_dying_slots[i];
        if (!d->proc) continue;
        int s = -1;
        for (u32 k = 0; k < sizeof(g_dying_suites) / sizeof(g_dying_suites[0]); k++) {
            if (g_dying_suites[k].owns(d)) { s = (int)k; break; }
        }
        // Soft waits: this runs between tests, where an early return would skip
        // the rest of the runner's releases.
        if (!test_dying_done(d)) {
            test_dying_kill(d);
            TEST_YIELD_UNTIL_SOFT(test_dying_done(d));
        }
        if (!test_dying_done(d) && s >= 0 && g_dying_suites[s].end_waits) {
            g_dying_suites[s].end_waits(d);
            // A full wait, for this has to end the thread, also where a test let the one above run out.
            g_test_yield_budget_ns = TEST_YIELD_BUDGET_NS;
            TEST_YIELD_UNTIL_SOFT(test_dying_done(d));
        }
        // Its exit too: test_dying_reap's own waits are hard, and an expiry
        // there would put its message over the test's own.
        if (test_dying_done(d)) TEST_YIELD_UNTIL_SOFT(test_dying_reapable(d));
        if (test_dying_reapable(d)) test_dying_reap(d);
        if (d->proc || s < 0) {
            if (why) *why = d->proc ? "is stranded" : "was left unreaped, and nothing releases what it used";
            return d->owner;
        }
        if (swept) *swept = d->owner;
    }
    return NULL;
}

// The start guard, driven with a thread that waits for a flag: a second start
// while it runs must be refused, and the slot starts again once it is reaped.
static struct test_dying g_harness_slot;
static volatile bool     g_harness_slot_go;
static void harness_slot_waiter(void *arg) {
    (void)arg;
    while (!__atomic_load_n(&g_harness_slot_go, __ATOMIC_ACQUIRE)) sched();
}

static void test_harness_dying_start_refuses_an_unreaped_slot(void) {
    __atomic_store_n(&g_harness_slot_go, false, __ATOMIC_RELEASE);
    bool started = !g_harness_slot.proc &&
                   test_dying_start(&g_harness_slot, harness_slot_waiter, NULL, /*dead_now=*/false);
    struct Proc *first = started ? g_harness_slot.proc : NULL;
    bool again = started &&
                 test_dying_start(&g_harness_slot, harness_slot_waiter, NULL, /*dead_now=*/false);
    bool kept  = started && g_harness_slot.proc == first;
    __atomic_store_n(&g_harness_slot_go, true, __ATOMIC_RELEASE);
    if (started) {
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_harness_slot));
        if (test_dying_done(&g_harness_slot)) test_dying_reap(&g_harness_slot);
    }
    if (again && first) {                       // a restart went through: free the orphan too
        TEST_YIELD_UNTIL_SOFT(test_proc_threads_freed(first));
        test_proc_free_drained(first);
    }
    bool reaped  = started && !g_harness_slot.proc;
    bool restart = reaped &&
                   test_dying_start(&g_harness_slot, harness_slot_waiter, NULL, /*dead_now=*/false);
    if (restart) {                              // the flag is still set: it returns at once
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_harness_slot));
        if (test_dying_done(&g_harness_slot)) test_dying_reap(&g_harness_slot);
    }

    TEST_ASSERT(started, "premise: the first start ran its thread");
    TEST_ASSERT(!again, "a second start while the first thread runs was refused");
    TEST_ASSERT(kept, "the slot still names its first thread");
    TEST_ASSERT(reaped, "premise: the first thread was reaped");
    TEST_ASSERT(restart, "control: a reaped slot starts again");
    TEST_ASSERT(!g_harness_slot.proc, "and that thread was reaped too");
}

// The by-tid reads of a slot's thread, driven with one asleep on a rendez:
// test_dying_is names that thread and no other, test_dying_view sees its sleep,
// and both read nothing once it is reaped. Asserts after the reap, so a red
// leaves no thread asleep.
static struct test_dying g_harness_read_slot;
static struct Rendez     g_harness_read_rendez;
static volatile bool     g_harness_read_go;
static int harness_read_cond(void *arg) {
    (void)arg;
    return __atomic_load_n(&g_harness_read_go, __ATOMIC_ACQUIRE);
}
static void harness_read_sleeper(void *arg) {
    (void)arg;
    (void)sleep(&g_harness_read_rendez, harness_read_cond, NULL);
}

static void test_harness_dying_reads_name_only_its_thread(void) {
    rendez_init(&g_harness_read_rendez);
    __atomic_store_n(&g_harness_read_go, false, __ATOMIC_RELEASE);
    struct test_dying *d = &g_harness_read_slot;
    bool started = !d->proc &&
                   test_dying_start(&g_harness_read_slot, harness_read_sleeper, NULL,
                                    /*dead_now=*/false);
    if (started) TEST_YIELD_UNTIL_SOFT(test_dying_parked(d));
    bool parked = started && test_dying_parked(d);
    struct Thread *waiter = g_harness_read_rendez.waiter;       // compared, never read
    bool is      = parked && test_dying_is(d, waiter);
    bool not_me  = test_dying_is(d, current_thread());
    bool not_nil = test_dying_is(d, NULL);
    struct test_thread_view v = test_dying_view(d);
    bool seen = parked && v.present && v.state == THREAD_SLEEPING &&
                v.blocked_on == &g_harness_read_rendez;
    __atomic_store_n(&g_harness_read_go, true, __ATOMIC_RELEASE);
    (void)wakeup(&g_harness_read_rendez);
    if (started) {
        TEST_YIELD_UNTIL_SOFT(test_dying_done(d));
        if (test_dying_done(d)) test_dying_reap(d);
    }
    bool reaped    = started && !d->proc;
    bool gone_is   = test_dying_is(d, waiter);
    bool gone_seen = test_dying_view(d).present;

    TEST_ASSERT(parked, "premise: the slot's thread slept on the rendez");
    TEST_ASSERT(waiter != NULL && is, "test_dying_is names the slot's thread");
    TEST_ASSERT(!not_me && !not_nil, "and no other thread, nor NULL");
    TEST_ASSERT(seen, "test_dying_view sees it asleep on that rendez");
    TEST_ASSERT(reaped, "premise: it was reaped");
    TEST_ASSERT(!gone_is && !gone_seen, "a reaped slot names and shows no thread");
}

// A limit looked at all the time is over when that much of the counter has gone by, and a stop between
// two looks, played by an older look, takes one look's most off it.
static void test_harness_limit_leaves_a_stop_out(void) {
    const u64 ns = 5ull * 1000ull * 1000ull, stop = 3000000000ull;
    struct test_limit l = test_limit(ns);
    const u64 from = l.last_ns;
    while (test_limit_left(&l)) { }
    const u64 took = l.last_ns - from;
    const bool stays_over = !test_limit_left(&l);

    struct test_limit s = test_limit(2u * TEST_LOOK_MAX_NS);
    s.last_ns -= stop;
    const bool after_one = test_limit_left(&s);
    const u64  left      = s.left_ns;
    s.last_ns -= stop;
    const bool after_two = test_limit_left(&s);

    TEST_ASSERT(took >= ns, "no limit is over before its time");
    TEST_ASSERT(stays_over, "and one that is over stays so");
    TEST_ASSERT(after_one, "a stop of 3 s does not end a limit of 40 ms");
    TEST_EXPECT_EQ(left, TEST_LOOK_MAX_NS, "it takes what one look may take");
    TEST_ASSERT(!after_two, "a second one ends it");
}

// What the runner prints as CPU0-STOOD: here interrupts are masked, as they are for this CPU when the
// host has it stopped.
static void test_harness_a_time_without_a_tick_is_seen(void) {
    const u64 ms = 20;
    (void)timer_longest_gap_ms_for_test();
    const irq_state_t s = spin_lock_irqsave(NULL);
    const u64 from = timer_now_ns();
    while (timer_now_ns() - from < ms * 1000000ull) { }
    const u64 during = timer_longest_gap_ms_for_test();
    spin_unlock_irqrestore(NULL, s);
    TEST_YIELD_UNTIL(timer_now_ns() - from > (ms + 5u) * 1000000ull);
    const u64 behind = timer_longest_gap_ms_for_test();
    TEST_ASSERT(during >= ms, "it is seen while it lasts");
    TEST_ASSERT(behind >= ms, "and by the tick that ends it");
}

static u64 g_stop_met_ms;       // what a test that looks for itself found, for say_a_stop

// Ticks come while that time is worked out, some of them between its two reads. None may be taken
// for a stop, least of all for one of 2^64 counts.
static void test_harness_a_tick_beside_the_look_is_no_stop(void) {
    // By ticks and not by the clock: the host may have this CPU stopped for all of a time that is set.
    struct test_limit s = test_limit(TEST_YIELD_BUDGET_NS);
    const u64 ticks = timer_get_ticks();
    u64 most = 0;
    while (timer_get_ticks() - ticks < 200u && test_limit_left(&s)) {
        for (u32 i = 0; i < 16u; i++) {
            const u64 ms = timer_longest_gap_ms_for_test();
            if (ms > most) most = ms;
        }
    }
    g_stop_met_ms = most;       // the looks above have taken it from the runner
    TEST_ASSERT(timer_get_ticks() - ticks >= 200u, "premise: ticks came meanwhile");
    TEST_ASSERT(most <= timer_now_ns() / 1000000ull, "no time without a tick is longer than the clock has run");
}

// The kernel-thread list and its sweep, driven with a thread of each end the
// sweep tells apart, and the join that frees nothing on an expiry.
static volatile bool  g_hk_exited;
static volatile bool  g_hk_go;
static volatile bool  g_hk_after_join;
static struct Rendez  g_hk_rendez;

static int hk_go(void *arg) {
    (void)arg;
    return __atomic_load_n(&g_hk_go, __ATOMIC_ACQUIRE);
}

static void hk_parks(void) {
    test_kthread_park_terminal(&g_hk_exited);
}

static void hk_never_runs(void) {
    extinction("harness: a kernel thread the sweep freed as never run ran");
}

static void hk_sleeps(void) {
    (void)sleep(&g_hk_rendez, hk_go, NULL);
    test_kthread_park_terminal(&g_hk_exited);
}

static void hk_reset(void) {
    __atomic_store_n(&g_hk_exited, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_hk_go, false, __ATOMIC_RELEASE);
    g_hk_after_join = false;
    rendez_init(&g_hk_rendez);
}

static void test_harness_kthread_free_leaves_the_list(void) {
    u32 before = test_kthreads_listed();
    struct Thread *t = test_kthread_create(hk_never_runs);
    TEST_ASSERT(t != NULL, "premise: the thread was made");
    bool listed = test_kthreads_listed() == before + 1u;
    thread_free(t);                             // never readied
    TEST_ASSERT(listed, "the create listed it");
    TEST_ASSERT(test_kthreads_listed() == before, "a plain thread_free took it off the list");
}

static void test_harness_kthread_sweep_lets_an_exited_thread_go(void) {
    hk_reset();
    u32 before = test_kthreads_listed();
    struct Thread *t = test_kthread_create(hk_parks);
    TEST_ASSERT(t != NULL, "premise: the thread was made");
    ready(t);
    TEST_YIELD_UNTIL(__atomic_load_n(&g_hk_exited, __ATOMIC_ACQUIRE));
    const char *why = NULL, *swept = NULL;
    const char *left = test_kthread_sweep(&why, &swept);
    bool off = test_kthreads_listed() == before;
    thread_free(t);                             // the sweep frees none
    TEST_ASSERT(left == NULL, "an exited thread does not stop the suite");
    TEST_ASSERT(swept != NULL && swept == current_test->name,
                "the sweep let it go and named this test");
    TEST_ASSERT(off, "and it is off the list");
}

static void test_harness_kthread_sweep_lets_an_unrun_thread_go(void) {
    u32 before = test_kthreads_listed();
    struct Thread *t = test_kthread_create(hk_never_runs);
    TEST_ASSERT(t != NULL, "premise: the thread was made");
    const char *why = NULL, *swept = NULL;
    const char *left = test_kthread_sweep(&why, &swept);
    bool off = test_kthreads_listed() == before;
    thread_free(t);                             // the sweep frees none
    TEST_ASSERT(left == NULL, "a thread never readied does not stop the suite");
    TEST_ASSERT(swept != NULL && swept == current_test->name,
                "the sweep let it go and named this test");
    TEST_ASSERT(off, "and it is off the list");
}

static void test_harness_kthread_sweep_stops_at_a_sleeping_thread(void) {
    hk_reset();
    u32 before = test_kthreads_listed();
    struct Thread *t = test_kthread_create(hk_sleeps);
    TEST_ASSERT(t != NULL, "premise: the thread was made");
    ready(t);
    // Soft, and the thread let go on every path: one left asleep stops the suite.
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING);
    bool asleep = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING;
    const char *why = NULL, *swept = NULL;
    g_test_yield_budget_ns = TEST_RUNS_OUT_NS;
    const char *left = asleep ? test_kthread_sweep(&why, &swept) : NULL;
    g_test_yield_budget_ns = TEST_YIELD_BUDGET_NS;
    bool kept = test_kthreads_listed() == before + 1u;
    __atomic_store_n(&g_hk_go, true, __ATOMIC_RELEASE);
    (void)wakeup(&g_hk_rendez);
    TEST_KTHREAD_JOIN(t, &g_hk_exited);
    TEST_ASSERT(asleep, "premise: the thread slept");
    TEST_ASSERT(left != NULL && left == current_test->name,
                "a sleeping thread stops the suite, naming this test");
    TEST_ASSERT(why != NULL, "with a reason");
    TEST_ASSERT(swept == NULL, "and the sweep let nothing go");
    TEST_ASSERT(kept, "the thread stayed on the list");
    TEST_ASSERT(test_kthreads_listed() == before, "until its own join freed it");
}

// What a test does after its join: free what the thread used.
static void hk_join_then_mark(struct Thread *t) {
    TEST_KTHREAD_JOIN(t, &g_hk_exited);
    g_hk_after_join = true;
}

static void test_harness_kthread_join_expiry_frees_nothing(void) {
    hk_reset();
    u32 before = test_kthreads_listed();
    struct Thread *t = test_kthread_create(hk_sleeps);
    TEST_ASSERT(t != NULL, "premise: the thread was made");
    ready(t);
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING);
    bool asleep = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING;
    bool expired = false;
    if (asleep) {
        g_test_yield_budget_ns = TEST_RUNS_OUT_NS;
        hk_join_then_mark(t);                   // its wait expires: t sleeps on
        g_test_yield_budget_ns = TEST_YIELD_BUDGET_NS;
        // The expiry was this test's own: its failure is taken back here.
        expired = current_test->failed;
        current_test->failed   = false;
        current_test->fail_msg = NULL;
    }
    bool kept = test_kthreads_listed() == before + 1u;
    __atomic_store_n(&g_hk_go, true, __ATOMIC_RELEASE);
    (void)wakeup(&g_hk_rendez);
    bool joined = test_kthread_join_free(t, &g_hk_exited);
    TEST_ASSERT(asleep, "premise: the thread slept");
    TEST_ASSERT(expired, "premise: the join's wait expired, and said so");
    TEST_ASSERT(!g_hk_after_join, "its caller returned before the step after the join");
    TEST_ASSERT(kept, "and the thread stayed on the list, unfreed");
    TEST_ASSERT(joined, "control: once it exits, the same join frees it");
}

// A thread committed EXITING but still on its CPU has a store left to make (its
// exit flag): the sweep reads it live until it has switched away.
static void test_harness_kthread_sweep_waits_out_an_exits_last_store(void) {
    if (!test_requires(smp_cpu_count() >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;
    hk_reset();
    unsigned self = smp_cpu_idx_self();
    unsigned peer = (self == 1) ? 0u : 1u;
    struct Thread *t = test_kthread_create(hk_parks);
    TEST_ASSERT(t != NULL, "premise: the thread was made");
    __atomic_store_n(&g_park_hold_for, &g_hk_exited, __ATOMIC_RELEASE);
    ready_on(peer, t);
    // Placed here instead, it would hold this CPU against its own pinned thread.
    if (sched_in_cpu_tree(self, t)) __atomic_store_n(&g_park_hold_for, NULL, __ATOMIC_RELEASE);
    (void)gic_send_ipi(peer, IPI_RESCHED);      // the parked peer runs it, to its hold
    // Soft, and the hold let go on every path: a thread held on its CPU stops the suite.
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_EXITING);
    bool held = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_EXITING &&
                !__atomic_load_n(&g_hk_exited, __ATOMIC_ACQUIRE);
    const char *live = test_kthreads_live(NULL);
    __atomic_store_n(&g_park_hold_for, NULL, __ATOMIC_RELEASE);
    TEST_KTHREAD_JOIN(t, &g_hk_exited);
    TEST_ASSERT(held, "premise: it committed EXITING and holds before its exit's store");
    TEST_ASSERT(live == current_test->name, "an exiting thread still on its CPU is live to the sweep");
    TEST_ASSERT(test_kthreads_live(NULL) == NULL, "and once it has switched away, nothing is");
}

// A readied thread no CPU has picked: the sweep takes it off its run tree, so it
// can never run, and lets it go. IRQs stay masked from its placement to its
// removal, so this CPU, whose tree holds it, cannot dispatch it, and it is pinned,
// so no peer's idle steals it.
static void test_harness_kthread_sweep_takes_a_queued_thread_off_its_tree(void) {
    u32 before = test_kthreads_listed();
    struct Thread *t = test_kthread_create(hk_never_runs);
    TEST_ASSERT(t != NULL, "premise: the thread was made");
    t->cpu_pinned = true;
    irq_state_t s = spin_lock_irqsave(NULL);
    unsigned self = smp_cpu_idx_self();
    ready_on(self, t);
    bool queued = sched_in_cpu_tree(self, t);
    const char *why = NULL, *swept = NULL;
    const char *left = test_kthread_sweep(&why, &swept);
    bool off = !sched_in_cpu_tree(self, t);
    if (!off) (void)sched_claim_for_test(t);    // left queued: off here, before IRQs return
    spin_unlock_irqrestore(NULL, s);
    bool unlisted = test_kthreads_listed() == before;
    thread_free(t);                             // never ran; the sweep frees none
    TEST_ASSERT(queued, "premise: it was queued on this CPU");
    TEST_ASSERT(left == NULL, "a queued, never-run thread does not stop the suite");
    TEST_ASSERT(swept != NULL && swept == current_test->name,
                "the sweep let it go and named this test");
    TEST_ASSERT(off, "and took it off its run tree");
    TEST_ASSERT(unlisted, "and off the list");
}

static const struct viv_ksigaction g_test_caught_hand = {
    .handler = 0x4000u, .flags = 0, .restorer = 0, .mask = 0 };

struct Proc *test_caught_proc(bool linux_pheno) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    p->state = PROC_STATE_ALIVE;
    if (!linux_pheno) {
        notes_mark_self_managing(p);
        return p;
    }
    // proc_free frees the sigtab.
    p->sigtab = (struct viv_sigtab *)kzalloc(sizeof(struct viv_sigtab), 0);
    if (!p->sigtab ||
        !viv_sigtab_set(p->sigtab, VIV_SIGNOTE_INTERRUPT, &g_test_caught_hand)) {
        p->state = PROC_STATE_ZOMBIE;
        proc_free(p);
        return NULL;
    }
    p->phenotype = PHENO_LINUX;
    return p;
}

u64 test_user_pages(struct Proc *p, u64 len) {
    s64 va = sys_burrow_attach_for_proc(p, (len + PAGE_SIZE - 1) & ~(u64)(PAGE_SIZE - 1));
    return va > 0 ? (u64)va : 0;
}

bool test_user_pages_in(u64 va, u64 len) {
    const u8 zero = 0;
    for (u64 at = 0; at < len; at += PAGE_SIZE)
        if (uaccess_copy_out(va + at, &zero, 1) != 0) return false;
    return true;
}

void test_proc_free_drained(struct Proc *p) {
    if (!p || !test_proc_threads_freed(p)) return;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

void test_proc_adopt(struct Proc *p, struct MemoryAccount *a) {
    account_ref(a);
    account_unref(p->account);
    p->account = a;
}

bool test_proc_own_account(struct Proc *p) {
    struct MemoryAccount *a = account_child(account_root());
    if (!a) return false;
    test_proc_adopt(p, a);
    account_unref(a);
    return true;
}

u64 test_proc_retains(struct Proc *p) {
    return account_used(p->account, CLASS_RETAIN);
}

struct test_retained test_retained_now(void) {
    struct test_retained l;
    retain_live_for_test(&l.units, &l.members, &l.holds);
    l.unpaired = account_unpaired();
    l.accounts = account_used(account_root(), CLASS_META);
    return l;
}

bool test_retained_same(const struct test_retained *was) {
    struct test_retained is = test_retained_now();
    return is.units == was->units && is.members == was->members && is.holds == was->holds &&
           is.unpaired == was->unpaired && is.accounts == was->accounts;
}

bool test_caught_root(struct Proc *p) {
    p->territory = territory_alloc();
    struct Spoor *root = territory_root_ref(current_thread()->proc->territory);
    const bool ok = p->territory && root && territory_chroot(p->territory, root) == 0;
    if (root) spoor_clunk(root);
    return ok;
}

void test_caught_proc_free(struct Proc *p, const struct test_caught_leg *leg) {
    if (!p || (leg && leg->stranded)) return;
    test_proc_free_drained(p);
}

bool test_caught_post(struct Proc *p) {
    irq_state_t s = proc_table_lock_acquire();
    int rc = notes_post(p, NOTE_NAME_INTERRUPT, 0u, NULL, true);
    proc_caught_note_wake(p);
    proc_table_lock_release(s);
    return rc == 0 && proc_caught_note_pending(p);
}

static long         (*g_tc_call)(void *arg);
static void          *g_tc_arg;
static volatile u32   g_tc_run;      // 1: in the call; 2: it returned (RELEASE)
static volatile long  g_tc_rc;
static volatile bool  g_tc_exited;

static void test_caught_entry(void) {
    struct Thread *t = current_thread();
    t->note_interruptible = true;      // the dispatcher, for a listed call
    __atomic_store_n(&g_tc_run, 1u, __ATOMIC_RELEASE);
    long rc = g_tc_call(g_tc_arg);
    t->note_interruptible = false;     // syscall_dispatch, on the way out
    g_tc_rc = rc;
    __atomic_store_n(&g_tc_run, 2u, __ATOMIC_RELEASE);
    test_thread_park_terminal(&g_tc_exited);
}

static bool test_caught_returned(void) {
    return __atomic_load_n(&g_tc_run, __ATOMIC_ACQUIRE) >= 2u;
}

static bool test_caught_blocked(struct Proc *p, int tid) {
    return __atomic_load_n(&g_tc_run, __ATOMIC_ACQUIRE) == 1u &&
           test_thread_sleeping(p, tid);
}

// Yield until the call returns or the thread sleeps -- with `seen` not 0, a
// sleep after a dispatch later than `seen`: the thread ran, and rode out what
// woke it. nsched moves at a switch-in and nowhere else (the switch-in stamp
// also moves at every tick the thread stays on its CPU), so that is a positive
// signal, not a quiet interval. Bounded; true iff it slept.
static bool test_caught_settle(struct Proc *p, int tid, u64 seen) {
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (!test_caught_returned() && test_limit_left(&dl)) {
        if (test_caught_blocked(p, tid) &&
            (seen == 0 || test_thread_view(p, tid).nsched != seen))
            return true;
        sched();
    }
    return false;
}

// Wake a thread blocked in a wait that holds through a caught note. The posting
// walk never wakes one (ARCH 8.8.3: it picks a thread that can take the note,
// and a native walk only kicks), so this stands in for the wake anything else
// might bring -- data, a timer, a spurious wake -- and the leg still shows the
// wait re-reading the pending note and riding it out. A wait that unwinds is
// left to the walk: waking it here would hide a walk that failed to.
static void test_caught_wake_holder(struct Proc *p, int tid) {
    irq_state_t s = proc_threads_lock(p);
    struct Thread *t = test_thread_by_tid_locked(p, tid);
    if (t) {
        irq_state_t ws = spin_lock_irqsave(&t->wait_lock);
        struct Rendez *r = t->rendez_blocked_on;
        if (r && r != &t->debug_rendez &&
            (__atomic_load_n(&t->caught_wait, __ATOMIC_RELAXED) == CAUGHT_WAIT_HOLDS ||
             !notes_table_governs(p)))
            wakeup(r);
        spin_unlock_irqrestore(&t->wait_lock, ws);
    }
    proc_threads_unlock(p, s);
}

struct test_caught_leg test_caught_run(struct Proc *p, long (*call)(void *arg),
                                       bool (*prep)(void *arg),
                                       void (*release)(void *arg), void *arg,
                                       bool pre_post) {
    struct test_caught_leg leg = { false, false, false, false, false, false,
                                   false, 0x7fffffff, 0 };
    g_tc_call = call;   g_tc_arg = arg;
    g_tc_run  = 0;      g_tc_rc  = 0x7fffffff;   g_tc_exited = false;
    if (!p) return leg;
    if (pre_post) leg.posted = test_caught_post(p);
    struct Thread *t = thread_create(p, test_caught_entry);
    if (!t) return leg;
    int tid = t->tid;
    ready(t);
    leg.parked = test_caught_settle(p, tid, 0);
    if (leg.parked) leg.until = test_thread_view(p, tid).sleep_deadline;
    if (pre_post) {
        leg.prepped  = true;
        leg.rode_out = leg.parked;
    } else if (leg.parked) {
        leg.prepped = !prep || (prep(arg) && test_caught_settle(p, tid, 0));
        if (leg.prepped) {
            u64 seen     = test_thread_view(p, tid).nsched;
            leg.posted   = test_caught_post(p);
            test_caught_wake_holder(p, tid);
            leg.rode_out = test_caught_settle(p, tid, seen);
        }
    }
    leg.on_post = test_caught_returned();
    if (!leg.on_post) {
        if (release) release(arg);
        struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
        while (!test_caught_returned() && test_limit_left(&dl)) sched();
        if (!test_caught_returned()) {   // never free a thread that is still asleep
            leg.stranded = true;
            return leg;
        }
    }
    leg.rc = g_tc_rc;
    test_thread_join_reaped(p, tid, &g_tc_exited);
    leg.joined = __atomic_load_n(&g_tc_exited, __ATOMIC_ACQUIRE) &&
                 !test_proc_holds_tid(p, tid);
    return leg;
}

// ---------------------------------------------------------------------------
// Every test is declared in test_registry.h (via test.h). This file's own
// static test is declared here, beside its composer below.
// ---------------------------------------------------------------------------

static void test_harness_skip_line_composes_clean(void);   // beside the composer, below
static void test_harness_scratch_is_runner_owned(void);     // beside test_scratch, below
static void test_harness_scratch_freed_after_its_test(void);
static void test_harness_scratch_held_while_a_child_may_read(void);
static void test_harness_fixture_made_once(void);           // beside test_fixture, below
static void test_harness_fixture_outlives_its_test(void);
static void test_harness_leftovers_are_put_back(void);       // beside test_release_leftovers, below
static void test_harness_a_child_that_stands_is_told_once(void);
static void test_harness_a_child_left_waiting_is_ended(void);
static void test_harness_a_strays_own_child_is_ended_too(void);
static void test_harness_a_strays_end_excuses_the_test_of_that_moment(void);
static void test_harness_a_thread_left_running_comes_to_rest(void);     // beside test_let_threads_rest, below
static void test_harness_dying_start_refuses_an_unreaped_slot(void);   // beside test_dying_start, above
static void test_harness_dying_reads_name_only_its_thread(void);
static void test_harness_limit_leaves_a_stop_out(void);
static void test_harness_a_time_without_a_tick_is_seen(void);
static void test_harness_a_tick_beside_the_look_is_no_stop(void);

// ---------------------------------------------------------------------------
// Registry. Sentinel-terminated.
// ---------------------------------------------------------------------------

struct test_case g_tests[] = {
    { "kaslr.mix64_avalanche",         test_kaslr_mix64_avalanche,         false, NULL },
    { "mmu.wxe_predicate",             test_mmu_wxe_predicate,             false, NULL },
    { "dtb.seeds_wiped",               test_dtb_seeds_wiped,               false, NULL },
    { "mmio.kernel_reservation_union", test_mmio_kernel_reservation_union, false, NULL },
    { "dtb.msi_map_bounds", test_dtb_msi_map_bounds, false, NULL },
    { "dtb.pci_msi_route", test_dtb_pci_msi_route, false, NULL },
    { "dtb.pci_intx_route",            test_dtb_pci_intx_route,            false, NULL },
    { "dtb.pci_intid_is_level",        test_dtb_pci_intid_is_level,        false, NULL },
    { "dtb.pci_mem_window",            test_dtb_pci_mem_window,            false, NULL },
    { "dtb.pci_mem_window64",          test_dtb_pci_mem_window64,          false, NULL },
    { "dtb.bootargs_whole_words",      test_dtb_bootargs_whole_words,      false, NULL },
    { "dtb.bootargs_number",           test_dtb_bootargs_number,           false, NULL },
    { "dtb.bootargs_word",             test_dtb_bootargs_word,             false, NULL },
    { "harness.skip_line_composes_clean", test_harness_skip_line_composes_clean, false, NULL },
    { "harness.scratch_is_runner_owned", test_harness_scratch_is_runner_owned, false, NULL },
    { "harness.scratch_freed_after_its_test", test_harness_scratch_freed_after_its_test, false, NULL },
    { "harness.scratch_held_while_a_child_may_read", test_harness_scratch_held_while_a_child_may_read, false, NULL },
    { "harness.fixture_made_once", test_harness_fixture_made_once, false, NULL },
    { "harness.fixture_outlives_its_test", test_harness_fixture_outlives_its_test, false, NULL },
    { "harness.leftovers_are_put_back", test_harness_leftovers_are_put_back, false, NULL },
    { "harness.a_child_that_stands_is_told_once", test_harness_a_child_that_stands_is_told_once, false, NULL },
    { "harness.a_strays_own_child_is_ended_too", test_harness_a_strays_own_child_is_ended_too, false, NULL },
    { "harness.a_strays_end_excuses_the_test_of_that_moment",
                                       test_harness_a_strays_end_excuses_the_test_of_that_moment, false, NULL },
    { "harness.a_child_left_waiting_is_ended", test_harness_a_child_left_waiting_is_ended, false, NULL },
    { "harness.a_thread_left_running_comes_to_rest",
                                       test_harness_a_thread_left_running_comes_to_rest, false, NULL },
    { "harness.dying_start_refuses_an_unreaped_slot", test_harness_dying_start_refuses_an_unreaped_slot, false, NULL },
    { "harness.dying_reads_name_only_its_thread", test_harness_dying_reads_name_only_its_thread, false, NULL },
    { "harness.limit_leaves_a_stop_out", test_harness_limit_leaves_a_stop_out, false, NULL },
    { "harness.a_time_without_a_tick_is_seen", test_harness_a_time_without_a_tick_is_seen, false, NULL },
    { "harness.a_tick_beside_the_look_is_no_stop", test_harness_a_tick_beside_the_look_is_no_stop, false, NULL },
    { "harness.kthread_free_leaves_the_list", test_harness_kthread_free_leaves_the_list, false, NULL },
    { "harness.kthread_sweep_lets_an_exited_thread_go", test_harness_kthread_sweep_lets_an_exited_thread_go, false, NULL },
    { "harness.kthread_sweep_lets_an_unrun_thread_go", test_harness_kthread_sweep_lets_an_unrun_thread_go, false, NULL },
    { "harness.kthread_sweep_stops_at_a_sleeping_thread", test_harness_kthread_sweep_stops_at_a_sleeping_thread, false, NULL },
    { "harness.kthread_join_expiry_frees_nothing", test_harness_kthread_join_expiry_frees_nothing, false, NULL },
    { "harness.kthread_sweep_waits_out_an_exits_last_store", test_harness_kthread_sweep_waits_out_an_exits_last_store, false, NULL },
    { "harness.kthread_sweep_takes_a_queued_thread_off_its_tree", test_harness_kthread_sweep_takes_a_queued_thread_off_its_tree, false, NULL },
    { "phys.alloc_smoke",              test_phys_alloc_smoke,              false, NULL },
    { "phys.leak_10k",                 test_phys_leak_10k,                 false, NULL },
    { "phys.parked_pages_come_back",   test_phys_parked_pages_come_back,   false, NULL },
    { "phys.big_blocks_are_never_parked", test_phys_big_blocks_are_never_parked, false, NULL },
    { "phys.drain_meets_live_owners",  test_phys_drain_meets_live_owners,  false, NULL },
    { "phys.a_peers_stock_is_free",    test_phys_a_peers_stock_is_free,    false, NULL },
    { "phys.idle_memory_goes_for_a_block", test_phys_idle_memory_goes_for_a_block, false, NULL },
    { "phys.a_block_that_cannot_be_made_is_given_up", test_phys_a_block_that_cannot_be_made_is_given_up, false, NULL },
    { "phys.what_comes_back_is_wiped", test_phys_what_comes_back_is_wiped, false, NULL },
    { "phys.a_wipe_is_exact", test_phys_a_wipe_is_exact, false, NULL },
    { "phys.the_block_of_every_cpu", test_phys_the_block_of_every_cpu, false, NULL },
    { "phys.whoever_is_refused_asks_once_more", test_phys_whoever_is_refused_asks_once_more, false, NULL },
    { "phys.a_block_that_came_back_is_had", test_phys_a_block_that_came_back_is_had, false, NULL },
    { "phys.a_search_in_vain_rests", test_phys_a_search_in_vain_rests, false, NULL },
    { "phys.a_block_that_is_found_ends_the_rest", test_phys_a_block_that_is_found_ends_the_rest, false, NULL },
    { "phys.a_rest_is_for_one_size", test_phys_a_rest_is_for_one_size, false, NULL },
    { "phys.who_search_side_by_side_count_once", test_phys_who_search_side_by_side_count_once, false, NULL },
    { "phys.a_rest_holds_for_a_gpu_buffer", test_phys_a_rest_holds_for_a_gpu_buffer, false, NULL },
    { "phys.a_rest_ends_by_the_timer", test_phys_a_rest_ends_by_the_timer, false, NULL },
    { "phys.a_long_search_offers_the_cpu", test_phys_a_long_search_offers_the_cpu, false, NULL },
    { "phys.who_finds_nothing_waits", test_phys_who_finds_nothing_waits, false, NULL },
    { "phys.a_search_looks_again", test_phys_a_search_looks_again, false, NULL },
    { "phys.a_caches_page_is_never_taken", test_phys_a_caches_page_is_never_taken, false, NULL },
    { "phys.a_look_is_of_one_moment", test_phys_a_look_is_of_one_moment, false, NULL },
    { "phys.a_charge_past_32_bits_is_refused", test_phys_a_charge_past_32_bits_is_refused, false, NULL },
    { "phys.a_return_too_many_takes_none_of_the_other", test_phys_a_return_too_many_takes_none_of_the_other, false, NULL },
    { "phys.a_page_on_its_way_out_is_had", test_phys_a_page_on_its_way_out_is_had, false, NULL },
    { "phys.who_waits_for_a_turn_keeps_no_cache_off", test_phys_who_waits_for_a_turn_keeps_no_cache_off, false, NULL },
    { "phys.a_wrong_order_wipes_nothing", test_phys_a_wrong_order_wipes_nothing, false, NULL },
    { "phys.a_page_keeps_its_word_through_blocks", test_phys_a_page_keeps_its_word_through_blocks, false, NULL },
    { "phys.a_clean_page_is_not_cleared_again", test_phys_a_clean_page_is_not_cleared_again, false, NULL },
    { "phys.a_block_in_pieces_is_not_cleared_again", test_phys_a_block_in_pieces_is_not_cleared_again, false, NULL },
    { "phys.a_doubt_sees_the_last_word", test_phys_a_doubt_sees_the_last_word, false, NULL },
    { "phys.what_a_device_knows_is_never_clean", test_phys_what_a_device_knows_is_never_clean, false, NULL },
    { "slub.kmem_smoke",               test_slub_kmem_smoke,               false, NULL },
    { "slub.leak_10k",                 test_slub_leak_10k,                 false, NULL },
    { "slub.kmalloc_overflow_guard",   test_slub_kmalloc_overflow_guard,   false, NULL },
    { "slub.cache_destroy_guards",     test_slub_cache_destroy_guards,     false, NULL },
    { "slub.what_comes_back_is_wiped", test_slub_what_comes_back_is_wiped, false, NULL },
    { "slab_refusal.proc",             test_slab_refusal_proc,             false, NULL },
    { "slab_refusal.territory",        test_slab_refusal_territory,        false, NULL },
    { "slab_refusal.thread",           test_slab_refusal_thread,           false, NULL },
    { "slab_refusal.thread_charge",    test_slab_refusal_thread_charge,    false, NULL },
    { "slab_refusal.vma",              test_slab_refusal_vma,              false, NULL },
    { "slab_refusal.clone",            test_slab_refusal_clone,            false, NULL },
    { "gic.its_commands", test_gic_its_commands, false, NULL },
    { "gic.irq_barrier", test_gic_irq_barrier, false, NULL },
    { "gic.init_smoke",                test_gic_init_smoke,                false, NULL },
    { "gic.two_cpus_set_two_lines",    test_gic_two_cpus_set_two_lines,    false, NULL },
    { "gic.cpu_irq_counter_geometry",  test_gic_cpu_irq_counter_geometry,  false, NULL },
    { "timer.tick_increments",         test_timer_tick_increments,         false, NULL },
    { "timer.oneshot_tval_clamps",     test_timer_oneshot_tval_clamps,     false, NULL },
    { "timer.ns_to_counter_saturates", test_timer_ns_to_counter_saturates, false, NULL },
    { "timer.arm_oneshot_restores",    test_timer_arm_oneshot_restores,    false, NULL },
    { "extinction.claim_word_exactly_one_winner", test_extinction_claim_word_exactly_one_winner, false, NULL },
    { "extinction.console_unclaimed_on_clean_boot", test_extinction_console_unclaimed_on_clean_boot, false, NULL },
    { "extinction.tx_gate_admits_only_the_owner_once_claimed", test_extinction_tx_gate_admits_only_the_owner_once_claimed, false, NULL },
    { "extinction.tx_gate_counts_nested_bytes", test_extinction_tx_gate_counts_nested_bytes, false, NULL },
    { "extinction.tx_enter_holds_the_thread_on_its_cpu", test_extinction_tx_enter_holds_the_thread_on_its_cpu, false, NULL },
    { "extinction.tx_exit_takes_a_pending_preempt", test_extinction_tx_exit_takes_a_pending_preempt, false, NULL },
    { "extinction.tx_wait_waits_out_a_peer_byte", test_extinction_tx_wait_waits_out_a_peer_byte, false, NULL },
    { "clock.monotonic_advances",      test_clock_monotonic_advances,      false, NULL },
    { "clock.realtime_anchored",       test_clock_realtime_anchored,       false, NULL },
    { "clock.wallclock_offset_math",   test_clock_wallclock_offset_math,   false, NULL },
    { "clock.identity_syscalls",       test_clock_identity_syscalls,       false, NULL },
    { "clock.gettime_errors",          test_clock_gettime_errors,          false, NULL },
    { "clock.settime_reanchors",       test_clock_settime_reanchors,       false, NULL },
    { "clock.settime_cap_gate",        test_clock_settime_cap_gate,        false, NULL },
    { "clock.nanosleep_caught_note",   test_clock_nanosleep_caught_note,   false, NULL },
    { "clock.nanosleep_wall_step",     test_clock_nanosleep_wall_step,     false, NULL },
    { "clock.chip_interrupt",          test_clock_chip_interrupt,          false, NULL },
    { "clock.look_steps_by_the_jump",  test_clock_look_steps_by_the_jump,  false, NULL },
    { "clock.look_adds_up_short_stops", test_clock_look_adds_up_short_stops, false, NULL },
    { "clock.look_leaves_a_set_clock", test_clock_look_leaves_a_set_clock, false, NULL },
    { "clock.anchor_marks_the_chip",   test_clock_anchor_marks_the_chip,   false, NULL },
    { "clock.look_invents_no_time",    test_clock_look_invents_no_time,    false, NULL },
    { "clock.alarm_rings_the_look",    test_clock_alarm_rings_the_look,    false, NULL },
    { "clock.polling_leaves_the_alarm_alone",
                                       test_clock_polling_leaves_the_alarm_alone,
                                                                           false, NULL },
    { "hardening.detect_smoke",        test_hardening_detect_smoke,        false, NULL },
    { "hardening.nothing_inherited", test_hardening_nothing_inherited, false, NULL },
    { "alternatives.patch_applied",    test_alternatives_patch_applied,    false, NULL },
    { "alternatives.atomics_correct",  test_alternatives_atomics_correct,  false, NULL },
    { "context.create_destroy",        test_context_create_destroy,        false, NULL },
    { "context.round_trip",            test_context_round_trip,            false, NULL },
    { "context.switch_irq_safe",       test_context_switch_irq_safe,       false, NULL },
    { "context.direct_not_preempted",  test_context_direct_not_preempted,  false, NULL },
    { "context.switch_cost",           test_context_switch_cost,           false, NULL },
    { "fp.cpacr_enabled",              test_fp_cpacr_enabled,              false, NULL },
    { "fp.round_trip_v_regs_fpsr_fpcr",
                                       test_fp_round_trip_v_regs_fpsr_fpcr, false, NULL },
    { "fp.note_area_round_trip",       test_fp_note_area_round_trip,       false, NULL },
    { "fp.kernel_thread_holds_no_v",   test_fp_kernel_thread_holds_no_v,   false, NULL },
    { "fp.user_v_survives_a_kernel_thread",
                                       test_fp_user_v_survives_a_kernel_thread, false, NULL },
    { "context.ttbr0_follows_next",    test_context_ttbr0_follows_next,    false, NULL },
    { "scheduler.dispatch_smoke",      test_sched_dispatch_smoke,          false, NULL },
    { "scheduler.runnable_count",      test_sched_runnable_count,          false, NULL },
    { "scheduler.run_counts_match_trees", test_sched_run_counts_match_trees, false, NULL },
    { "scheduler.runnable_count_excludes_idle",
                                       test_sched_runnable_count_excludes_idle, false, NULL },
    { "scheduler.preemption_smoke",    test_sched_preemption_smoke,        false, NULL },
    { "scheduler.preemption_judge",    test_sched_preemption_judge,        false, NULL },
    { "scheduler.idle_in_wfi_observability",
                                       test_sched_idle_in_wfi_observability,
                                                                           false, NULL },
    { "scheduler.notify_idle_peer_smoke",
                                       test_sched_notify_idle_peer_smoke,  false, NULL },
    { "scheduler.ready_here_kicks_an_idle_peer",
                                       test_sched_ready_here_kicks_an_idle_peer, false, NULL },
    { "scheduler.tick_kicks_an_idle_peer",
                                       test_sched_tick_kicks_an_idle_peer, false, NULL },
    { "scheduler.notify_disabled_no_ipi",
                                       test_sched_notify_disabled_no_ipi,  false, NULL },
    { "scheduler.idle_park_steals_before_parking",
                                       test_sched_idle_park_steals_before_parking, false, NULL },
    { "scheduler.a_deaf_peer_keeps_no_kick",
                                       test_sched_a_deaf_peer_keeps_no_kick, false, NULL },
    { "scheduler.a_deaf_peers_thread_is_fetched",
                                       test_sched_a_deaf_peers_thread_is_fetched, false, NULL },
    { "scheduler.a_deaf_peers_backlog_is_fetched",
                                       test_sched_a_deaf_peers_backlog_is_fetched, false, NULL },
    { "scheduler.nobody_comes_for_a_deaf_peers_own",
                                       test_sched_nobody_comes_for_a_deaf_peers_own, false, NULL },
    { "scheduler.a_busy_cpu_takes_a_deaf_peers_thread",
                                       test_sched_a_busy_cpu_takes_a_deaf_peers_thread, false, NULL },
    { "scheduler.a_busy_cpu_takes_it_when_nobody_comes",
                                       test_sched_a_busy_cpu_takes_it_when_nobody_comes, false, NULL },
    { "scheduler.the_idle_are_told_before_a_queue_is_taken",
                                       test_sched_the_idle_are_told_before_a_queue_is_taken, false, NULL },
    { "scheduler.a_second_late_queue_costs_one_look_more",
                                       test_sched_a_second_late_queue_costs_one_look_more, false, NULL },
    { "scheduler.one_that_has_been_by_is_told_again",
                                       test_sched_one_that_has_been_by_is_told_again, false, NULL },
    { "scheduler.a_held_lock_costs_a_look_alone",
                                       test_sched_a_held_lock_costs_a_look_alone, false, NULL },
    { "scheduler.a_pause_costs_no_look",
                                       test_sched_a_pause_costs_no_look, false, NULL },
    { "scheduler.one_that_was_called_just_now_is_waited_for",
                                       test_sched_one_that_was_called_just_now_is_waited_for, false, NULL },
    { "scheduler.a_called_cpu_gets_nothing_more",
                                       test_sched_a_called_cpu_gets_nothing_more, false, NULL },
    { "scheduler.a_late_cpu_takes_nothing_back",
                                       test_sched_a_late_cpu_takes_nothing_back, false, NULL },
    { "scheduler.a_cpu_that_comes_is_seen_to",
                                       test_sched_a_cpu_that_comes_is_seen_to, false, NULL },
    { "scheduler.a_long_past_deadline_is_anybodys",
                                       test_sched_a_long_past_deadline_is_anybodys, false, NULL },
    { "scheduler.a_busy_cpu_serves_a_long_past_deadline",
                                       test_sched_a_busy_cpu_serves_a_long_past_deadline, false, NULL },
    { "scheduler.an_idle_cpu_serves_a_long_past_deadline",
                                       test_sched_an_idle_cpu_serves_a_long_past_deadline, false, NULL },
    { "scheduler.a_called_idle_cpu_serves_a_long_past_deadline",
                                       test_sched_a_called_idle_cpu_serves_a_long_past_deadline, false, NULL },
    { "scheduler.no_sleeper_goes_to_a_cpu_that_is_late",
                                       test_sched_no_sleeper_goes_to_a_cpu_that_is_late, false, NULL },
    { "scheduler.a_cpu_whose_deadline_was_served_came_late",
                                       test_sched_a_cpu_whose_deadline_was_served_came_late, false, NULL },
    { "scheduler.a_look_in_time_keeps_when_a_cpu_came_late",
                                       test_sched_a_look_in_time_keeps_when_a_cpu_came_late, false, NULL },
    { "scheduler.a_long_sleep_may_end_later",
                                       test_sched_a_long_sleep_may_end_later, false, NULL },
    { "scheduler.a_tick_has_no_timer_to_allow_for",
                                       test_sched_a_tick_has_no_timer_to_allow_for, false, NULL },
    { "scheduler.a_waker_stopped_at_its_call_holds_up_nobody",
                                       test_sched_a_waker_stopped_at_its_call_holds_up_nobody, false, NULL },
    { "scheduler.a_handler_calls_under_an_interrupted_lock",
                                       test_sched_a_handler_calls_under_an_interrupted_lock, false, NULL },
    { "scheduler.who_waits_calls_first",       test_sched_who_waits_calls_first,           false, NULL },
    { "scheduler.calls_owed_together_are_one", test_sched_calls_owed_together_are_one,     false, NULL },
    { "scheduler.a_late_cpu_takes_a_busy_peers_backlog",
                                       test_sched_a_late_cpu_takes_a_busy_peers_backlog, false, NULL },
    { "scheduler.capacity_normalize_synthetic_dtb",
                                       test_sched_capacity_normalize_synthetic_dtb, false, NULL },
    { "scheduler.place_by_capacity_synthetic_dtb",
                                       test_sched_place_by_capacity_synthetic_dtb, false, NULL },
    { "scheduler.select_target_cpu_homogeneous_is_prev",
                                       test_sched_select_target_cpu_homogeneous_is_prev, false, NULL },
    { "scheduler.test_phase_placement_stays_home",
                                       test_sched_test_phase_placement_stays_home, false, NULL },
    { "scheduler.claim_frees_only_a_dead_thread",
                                       test_sched_claim_frees_only_a_dead_thread, false, NULL },
    { "scheduler.pinned_wake_goes_home", test_scheduler_pinned_wake_goes_home, false, NULL },
    { "scheduler.pinned_sleeper_on_a_peer_wakes", test_scheduler_pinned_sleeper_on_a_peer_wakes, false, NULL },
    { "scheduler.seat_client_takes_interactive",
                                       test_scheduler_seat_client_takes_interactive, false, NULL },
    { "scheduler.ready_on_cross_cpu_enqueue",
                                       test_sched_ready_on_cross_cpu_enqueue, false, NULL },
    { "scheduler.run_tree_match_is_exact", test_sched_run_tree_match_is_exact, false, NULL },
    { "scheduler.a_waking_peer_steals_only_an_unpinned_thread",
                                       test_sched_a_waking_peer_steals_only_an_unpinned_thread, false, NULL },
    { "scheduler.ender_lets_a_stranded_spinner_go",
                                       test_sched_ender_lets_a_stranded_spinner_go, false, NULL },
    { "scheduler.end_takes_an_unrun_thread_off_before_its_enders",
                                       test_sched_end_takes_an_unrun_thread_off_before_its_enders, false, NULL },
    { "scheduler.a_yielder_run_again_parks",
                                       test_sched_a_yielder_run_again_parks, false, NULL },
    { "scheduler.cpu_surplus_for_kick",
                                       test_sched_cpu_surplus_for_kick, false, NULL },
    { "scheduler.yield_fast_path_no_work",
                                       test_sched_yield_fast_path_no_work, false, NULL },
    { "scheduler.yield_dispatches_queued_work",
                                       test_sched_yield_dispatches_queued_work, false, NULL },
    { "scheduler.ready_on_keeps_a_granted_key",
                                       test_sched_ready_on_keeps_a_granted_key, false, NULL },
    { "scheduler.wake_preempts_policy",
                                       test_sched_wake_preempts_policy,    false, NULL },
    { "scheduler.wake_preempt_same_cpu",
                                       test_sched_wake_preempt_same_cpu,   false, NULL },
    { "spinlock.preempt_count_balance",
                                       test_spinlock_preempt_count_balance, false, NULL },
    { "scheduler.preempt_gate_defers_while_locked",
                                       test_sched_preempt_gate_defers_while_locked, false, NULL },
    { "sched_slice.a_pair_that_sleeps_is_charged",
                                       test_sched_slice_pair_is_charged,   false, NULL },
    { "sched_slice.a_spent_sleeper_goes_behind",
                                       test_sched_slice_spent_goes_behind, false, NULL },
    { "sched_slice.a_new_thread_waits_its_turn",
                                       test_sched_slice_new_thread_waits,  false, NULL },
    { "sched_slice.a_brief_sleeper_keeps_its_place",
                                       test_sched_slice_brief_sleeper,     false, NULL },
    { "sched_slice.all_the_time_is_charged",
                                       test_sched_slice_all_time_charged,  false, NULL },
    { "sched_slice.a_tick_ends_a_used_slice",
                                       test_sched_slice_tick_ends_it,      false, NULL },
    { "sched_slice.under_half_a_tick_is_over",
                                       test_sched_slice_spent_boundary,    false, NULL },
    { "rendez.sleep_immediate_cond_true",
                                       test_rendez_sleep_immediate_cond_true,
                                                                           false, NULL },
    { "rendez.basic_handoff",          test_rendez_basic_handoff,          false, NULL },
    { "rendez.ender_wakes_a_stranded_consumer",
                                       test_rendez_ender_wakes_a_stranded_consumer, false, NULL },
    { "rendez.death_interrupts_sleep", test_rendez_death_interrupts_sleep, false, NULL },
    { "rendez.wakeup_no_waiter",       test_rendez_wakeup_no_waiter,       false, NULL },
    { "rendez.intr_terminate_interrupts_sleep",
                                       test_rendez_intr_terminate_interrupts_sleep,  false, NULL },
    { "rendez.intr_terminate_register_observe",
                                       test_rendez_intr_terminate_register_observe,  false, NULL },
    { "rendez.intr_terminate_masked_sleeps_through",
                                       test_rendez_intr_terminate_masked_sleeps_through, false, NULL },
    { "rendez.intr_terminate_interrupts_tsleep",
                                       test_rendez_intr_terminate_interrupts_tsleep, false, NULL },
    { "rendez.death_only_absorbs_latch",
                                       test_rendez_death_only_absorbs_latch, false, NULL },
    { "rendez.death_only_sleeps_past_latch",
                                       test_rendez_death_only_sleeps_past_latch, false, NULL },
    { "rendez.stopped_sleeper_holds_latch",
                                       test_rendez_stopped_sleeper_holds_latch, false, NULL },
    { "rendez.a_held_stop_parks_no_sleep",
                                       test_rendez_a_held_stop_parks_no_sleep, false, NULL },
    { "rendez.latch_wake_skips_stop_park",
                                       test_rendez_latch_wake_skips_stop_park, false, NULL },
    { "rendez.stop_wake_skips_stop_park",
                                       test_rendez_stop_wake_skips_stop_park, false, NULL },
    { "rendez.exit_close_ignores_stop",
                                       test_rendez_exit_close_ignores_stop, false, NULL },
    { "rendez.exit_close_park_ends_on_death",
                                       test_rendez_exit_close_park_ends_on_death, false, NULL },
    { "rendez.reader_recv_unwinds_death",
                                       test_rendez_reader_recv_unwinds_death, false, NULL },
    { "rendez.reader_recv_unwinds_death_sleep",
                                       test_rendez_reader_recv_unwinds_death_sleep, false, NULL },
    { "rendez.reader_recv_unwinds_caught_note",
                                       test_rendez_reader_recv_unwinds_caught_note, false, NULL },
    { "rendez.caught_wake_child_exit", test_rendez_caught_wake_child_exit, false, NULL },
    { "rendez.caught_wake_tty_susp",   test_rendez_caught_wake_tty_susp,   false, NULL },
    { "rendez.caught_wake_tty_cont",   test_rendez_caught_wake_tty_cont,   false, NULL },
    { "rendez.caught_wake_orphan_hup_cont",
                                       test_rendez_caught_wake_orphan_hup_cont, false, NULL },
    { "rendez.each_post_wakes",        test_rendez_each_post_wakes,        false, NULL },
    { "rendez.caught_note_one_unwind", test_rendez_caught_note_one_unwind, false, NULL },
    { "rendez.caught_note_tail_discards_and_releases", test_rendez_caught_note_tail_discards_and_releases, false, NULL },
    { "rendez.restart_undone_on_refused_frame", test_rendez_restart_undone_on_refused_frame, false, NULL },
    { "rendez.tail_discards_dead_note", test_rendez_tail_discards_dead_note, false, NULL },
    { "rendez.native_tail_past_sak", test_rendez_native_tail_past_sak, false, NULL },
    { "rendez.tail_settles_an_unwound_call",
                                       test_rendez_tail_settles_an_unwound_call, false, NULL },
    { "rendez.reread_wakes_a_sleeper", test_rendez_reread_wakes_a_sleeper, false, NULL },
    { "rendez.tail_parks_for_the_stop_it_applies", test_rendez_tail_parks_for_the_stop_it_applies, false, NULL },
    { "rendez.caught_note_release_wakes_peer", test_rendez_caught_note_release_wakes_peer, false, NULL },
    { "rendez.caught_note_prefers_awake", test_rendez_caught_note_prefers_awake, false, NULL },
    { "rendez.caught_note_poster_first", test_rendez_caught_note_poster_first, false, NULL },
    { "rendez.caught_note_designee_keeps", test_rendez_caught_note_designee_keeps, false, NULL },
    { "rendez.caught_note_designation_closes_the_family", test_rendez_caught_note_designation_closes_the_family, false, NULL },
    { "rendez.caught_note_handoff", test_rendez_caught_note_handoff, false, NULL },
    { "rendez.caught_note_family_past_the_first_byte", test_rendez_caught_note_family_past_the_first_byte, false, NULL },
    { "rendez.caught_note_exit_drop", test_rendez_caught_note_exit_drop, false, NULL },
    { "rendez.direct_note_unwinds_only_its_target", test_rendez_direct_note_unwinds_only_its_target, false, NULL },
    { "rendez.direct_note_held_waits_ride_it_out", test_rendez_direct_note_held_waits_ride_it_out, false, NULL },
    { "rendez.direct_note_read_at_wait_entry", test_rendez_direct_note_read_at_wait_entry, false, NULL },
    { "rendez.direct_note_fatal_ends_any_wait", test_rendez_direct_note_fatal_ends_any_wait, false, NULL },
    { "rendez.direct_note_turns_fatal_when_the_handler_goes", test_rendez_direct_note_turns_fatal_when_the_handler_goes, false, NULL },
    { "rendez.direct_note_native_rides_it_out", test_rendez_direct_note_native_rides_it_out, false, NULL },
    { "rendez.caught_note_holder_rewake", test_rendez_caught_note_holder_rewake, false, NULL },
    { "rendez.caught_note_native_kicks_only", test_rendez_caught_note_native_kicks_only, false, NULL },
    { "rendez.caught_note_repick_fallback", test_rendez_caught_note_repick_fallback, false, NULL },
    { "rendez.caught_note_ends_wait4",         test_rendez_caught_note_ends_wait4,         false, NULL },
    { "tsleep.fast_path_cond_true",
                                       test_tsleep_fast_path_cond_true,
                                                                           false, NULL },
    { "tsleep.no_deadline_degrades",
                                       test_tsleep_no_deadline_degrades,
                                                                           false, NULL },
    { "tsleep.past_deadline_immediate",
                                       test_tsleep_past_deadline_immediate,
                                                                           false, NULL },
    { "tsleep.woken_before_deadline",
                                       test_tsleep_woken_before_deadline,
                                                                           false, NULL },
    { "tsleep.timeout_via_tick",
                                       test_tsleep_timeout_via_tick,
                                                                           false, NULL },
    { "tsleep.herd_timeout",
                                       test_tsleep_herd_timeout,
                                                                           false, NULL },
    { "timerwait.earliest_deadline",
                                       test_timerwait_earliest_deadline,
                                                                           false, NULL },
    { "timerwait.ender_wakes_a_stranded_consumer",
                                       test_timerwait_ender_wakes_a_stranded_consumer, false, NULL },
    { "timerbase.sorted_and_fifo",     test_timerbase_sorted_and_fifo,     false, NULL },
    { "timerbase.wake_takes_no_timer_lock",
                                       test_timerbase_wake_takes_no_timer_lock,
                                                                           false, NULL },
    { "timerbase.stale_entry_fires_no_wake",
                                       test_timerbase_stale_entry_fires_no_wake,
                                                                           false, NULL },
    { "timerbase.secondary_links_on_cpu0",
                                       test_timerbase_secondary_links_on_cpu0,
                                                                           false, NULL },
    { "timerbase.ender_wakes_a_stranded_consumer",
                                       test_timerbase_ender_wakes_a_stranded_consumer,
                                                                           false, NULL },
    { "timerbase.a_cpu_at_rest_runs_what_it_wakes",
                                       test_timerbase_a_cpu_at_rest_runs_what_it_wakes,
                                                                           false, NULL },
    { "timerbase.a_small_cpu_at_rest_runs_it_too",
                                       test_timerbase_a_small_cpu_at_rest_runs_it_too,
                                                                           false, NULL },
    { "timerbase.a_cpu_whose_timer_is_coarse_keeps_what_it_wakes",
                                       test_timerbase_a_cpu_whose_timer_is_coarse_keeps_what_it_wakes, false, NULL },
    { "timerbase.a_cpu_learns_that_its_timer_is_coarse",
                                       test_timerbase_a_cpu_learns_that_its_timer_is_coarse, false, NULL },
    { "timerbase.two_that_wake_at_once_run_at_once",
                                       test_timerbase_two_that_wake_at_once_run_at_once,
                                                                           false, NULL },
    { "timerbase.a_cpu_that_comes_late_gives_its_thread_away",
                                       test_timerbase_a_cpu_that_comes_late_gives_its_thread_away,
                                                                           false, NULL },
    { "timerbase.a_cpu_that_came_late_keeps_what_it_wakes_in_time",
                                       test_timerbase_a_cpu_that_came_late_keeps_what_it_wakes_in_time,
                                                                           false, NULL },
    { "tickless.target_cnt",           test_tickless_target_cnt,           false, NULL },
    { "tickless.idle_depth",           test_tickless_idle_depth,           false, NULL },
    { "tickless.coarse_timer",         test_tickless_coarse_timer,         false, NULL },
    { "tickless.a_doubt_ends",         test_tickless_a_doubt_ends,         false, NULL },
    { "tickless.idle_cpu_sleeps_longer",
                                       test_tickless_idle_cpu_sleeps_longer, false, NULL },
    { "tickless.idle_time_of_a_park",  test_tickless_idle_time_of_a_park,  false, NULL },
    { "smp.bringup_smoke",             test_smp_bringup_smoke,             false, NULL },
    { "smp.exception_stack_smoke",     test_smp_exception_stack_smoke,     false, NULL },
    { "smp.per_cpu_idle_smoke",        test_smp_per_cpu_idle_smoke,        false, NULL },
    { "smp.ipi_resched_smoke",         test_smp_ipi_resched_smoke,         false, NULL },
    { "smp.work_stealing_smoke",       test_smp_work_stealing_smoke,       false, NULL },
    { "smp.ender_lets_a_stranded_worker_go",
                                       test_smp_ender_lets_a_stranded_worker_go, false, NULL },
    { "smp.secondary_stack_guard_layout",
                                       test_smp_secondary_stack_guard_layout,
                                                                           false, NULL },
    { "smp.push_onto_unarmed_secondary_arms_first",
                                       test_smp_push_onto_unarmed_secondary_arms_first,
                                                                           false, NULL },
    { "proc.rfork_basic_smoke",        test_proc_rfork_basic_smoke,        false, NULL },
    { "proc.rfork_exits_status",       test_proc_rfork_exits_status,       false, NULL },
    { "proc.exec_turn_is_handed_on", test_proc_exec_turn_is_handed_on, false, NULL },
    { "proc.rfork_stress_1000",        test_proc_rfork_stress_1000,        false, NULL },
    { "proc.cascading_rfork_wait_smoke",
                                       test_proc_cascading_rfork_wait_smoke,
                                                                           false, NULL },
    { "proc.cascading_rfork_stress",   test_proc_cascading_rfork_stress,   false, NULL },
    { "proc.orphan_reparent_smoke",    test_proc_orphan_reparent_smoke,    false, NULL },
    { "proc.orphan_diag_uses_cons_path",
                                       test_proc_orphan_diag_uses_cons_path, false, NULL },
    { "proc.orphan_reparent_to_init",  test_proc_orphan_reparent_to_init,  false, NULL },
    { "proc.orphan_reparent_zombie_to_init",
                                       test_proc_orphan_reparent_zombie_to_init, false, NULL },
    { "proc.console_attached_smoke",   test_proc_console_attached_smoke,   false, NULL },
    { "proc.stripes_smoke",            test_proc_stripes_smoke,            false, NULL },
    { "proc.group_terminate_smoke",    test_proc_group_terminate_smoke,    false, NULL },
    { "proc.legate_scope_teardown",    test_proc_legate_scope_teardown,    false, NULL },
    { "proc.legate_teardown_except_and_zero",
                                       test_proc_legate_teardown_except_and_zero, false, NULL },
    { "pgrp.defaults_and_inherit",     test_pgrp_defaults_and_inherit,     false, NULL },
    { "pgrp.setsid_semantics",         test_pgrp_setsid_semantics,         false, NULL },
    { "pgrp.setpgid_rule_matrix",      test_pgrp_setpgid_rule_matrix,      false, NULL },
    { "pgrp.zombie_reads_alive_mutations",
                                       test_pgrp_zombie_reads_alive_mutations, false, NULL },
    { "tty.note_post_gate",            test_tty_note_post_gate,            false, NULL },
    { "tty.pgrp_fanout_exactly_once",  test_tty_pgrp_fanout_exactly_once,  false, NULL },
    { "tty.terminate_class_gate",      test_tty_terminate_class_gate,      false, NULL },
    { "pts.mint_bind_resolve_free",    test_pts_mint_bind_resolve_free,    false, NULL },
    { "pts.gen_guard_stale_id",        test_pts_gen_guard_stale_id,        false, NULL },
    { "pts.authority_minting_server_only",
                                       test_pts_authority_minting_server_only, false, NULL },
    { "pts.binding_dedup_bounds_uniqueness",
                                       test_pts_binding_dedup_bounds_uniqueness, false, NULL },
    { "pts.full_registry_torn_conn_gc",
                                       test_pts_full_registry_torn_conn_gc, false, NULL },
    { "pts.syscall_gates",             test_pts_syscall_gates,             false, NULL },
    { "pts.tty_acquire_matrix",        test_pts_tty_acquire_matrix,        false, NULL },
    { "pts.tty_set_get_fg_matrix",     test_pts_tty_set_get_fg_matrix,     false, NULL },
    { "pts.tty_groups_word",           test_pts_tty_groups_word,          false, NULL },
    { "pts.tty_signal_routing",        test_pts_tty_signal_routing,        false, NULL },
    { "pts.tty_tstp_stop_cont_seam",   test_pts_tty_tstp_stop_cont_seam,   false, NULL },
    { "pts.teardown_hup_cont",         test_pts_teardown_hup_cont,         false, NULL },
    { "pts.interaction_wakes_after_the_table_lock", test_pts_interaction_wakes_after_the_table_lock, false, NULL },
    { "pts.interaction_wakes_for_a_birth", test_pts_interaction_wakes_for_a_birth, false, NULL },
    { "pts.bind_weighs_shared_taint",  test_pts_bind_weighs_shared_taint,  false, NULL },
    { "pts.what_a_test_leaves_is_let_go", test_pts_what_a_test_leaves_is_let_go, false, NULL },
    { "proc.legate_teardown_from_zombie_chokepoint",
                                       test_proc_legate_teardown_from_zombie_chokepoint, false, NULL },
    { "proc.rfork_refused_while_terminating",
                                       test_proc_rfork_refused_while_terminating, false, NULL },
    { "proc.walk_deep_chain",          test_proc_walk_deep_chain,          false, NULL },
    { "proc.walk_preorder_and_early_exit",
                                       test_proc_walk_preorder_and_early_exit, false, NULL },
    { "proc.kill_forces_final_close", test_proc_kill_forces_final_close, false, NULL },
    { "proc.wait_pid_for_no_match",    test_proc_wait_pid_for_no_match,    false, NULL },
    { "proc.wait_pid_for_wnohang_alive_then_reap",
                                       test_proc_wait_pid_for_wnohang_alive_then_reap, false, NULL },
    { "proc.wait_pid_for_selects_target",
                                       test_proc_wait_pid_for_selects_target, false, NULL },
    { "proc.wait_pid_for_skips_adopted_orphan_zombie",
                                       test_proc_wait_pid_for_skips_adopted_orphan_zombie, false, NULL },
    { "proc.wait_pid_for_pgrp_selectors",
                                       test_proc_wait_pid_for_pgrp_selectors, false, NULL },
    { "proc.wait_pid_for_report_not_reap",
                                       test_proc_wait_pid_for_report_not_reap, false, NULL },
    { "proc.wait_pid_syscall_untraced_flag",
                                       test_proc_wait_pid_syscall_untraced_flag, false, NULL },
    { "proc.wait_packed_signalled",    test_proc_wait_packed_signalled,    false, NULL },
    { "proc.group_claim_decides_signal",
                                       test_proc_group_claim_decides_signal, false, NULL },
    { "proc.wait_pid_syscall_packed_flag",
                                       test_proc_wait_pid_syscall_packed_flag, false, NULL },
    { "proc.job_stop_owner_algebra",   test_proc_job_stop_owner_algebra,   false, NULL },
    { "proc.job_steps_tell_the_waiters", test_proc_job_steps_tell_the_waiters, false, NULL },
    { "proc.job_stop_park_report_cont_live",
                                       test_proc_job_stop_park_report_cont_live, false, NULL },
    { "proc.job_stop_recycle",         test_proc_job_stop_recycle,         false, NULL },
    { "proc.group_death_wakes_a_torpor_waiter",
                                       test_proc_group_death_wakes_a_torpor_waiter, false, NULL },
    { "proc.group_death_before_a_torpor_wait",
                                       test_proc_group_death_before_a_torpor_wait, false, NULL },
    { "proc.job_stop_preserves_torpor_wait",
                                       test_proc_job_stop_preserves_torpor_wait, false, NULL },
    { "proc.job_stop_orphan_rule",     test_proc_job_stop_orphan_rule,     false, NULL },
    { "proc.dying_takes_no_stop",      test_proc_dying_takes_no_stop,      false, NULL },
    { "proc.exec_reset_dispositions",  test_proc_exec_reset_dispositions,  false, NULL },
    { "proc.exec_drops_image_note_state", test_proc_exec_drops_image_note_state, false, NULL },
    { "resource.exempt_only_system",   test_resource_exempt_only_system,   false, NULL },
    { "resource.page_charge_caps",     test_resource_page_charge_caps,     false, NULL },
    { "resource.page_peak_high_water", test_resource_page_peak_high_water,  false, NULL },
    { "resource.spawn_budget_resolve", test_resource_spawn_budget_resolve,  false, NULL },
    { "resource.measured_compile_needs_raise", test_resource_measured_compile_needs_raise, false, NULL },
    { "resource.thread_cap_ok",        test_resource_thread_cap_ok,        false, NULL },
    { "resource.thread_admit_exact",   test_resource_thread_admit_exact,   false, NULL },
    { "resource.child_cap_ok",         test_resource_child_cap_ok,         false, NULL },
    { "resource.child_count_tracks_list",
                                       test_resource_child_count_tracks_list, false, NULL },
    { "resource.child_count_rfork_reap",
                                       test_resource_child_count_rfork_reap, false, NULL },
    { "exec_ns.resolve_absolute_ok",   test_exec_ns_resolve_absolute_ok,   false, NULL },
    { "exec_ns.resolve_relative_ok",   test_exec_ns_resolve_relative_ok,   false, NULL },
    { "exec_ns.miss_returns_null",     test_exec_ns_miss_returns_null,     false, NULL },
    { "exec_ns.non_executable_denied", test_exec_ns_non_executable_denied, false, NULL },
    { "exec_ns.noexec_mount_denied",   test_exec_ns_noexec_mount_denied,   false, NULL },
    { "exec_ns.pheno_mount_crossing",                   test_exec_ns_pheno_mount_crossing,                    false, NULL },
    { "mmap_file.noexec_mount_denied", test_mmap_file_noexec_mount_denied, false, NULL },
    { "mmap_file.devenv_never_exec_backs", test_mmap_file_devenv_never_exec_backs, false, NULL },
    { "map_file.native_arms", test_map_file_native_arms, false, NULL },
    { "map_file.native_refusals", test_map_file_native_refusals, false, NULL },
    { "map_file.native_noexec_denied", test_map_file_native_noexec_denied, false, NULL },
    { "namespace_layout.proc_ctl_cross", test_namespace_layout_proc_ctl_cross, false, NULL },
    { "resource.page_cap_attach_enforced",
                                       test_resource_page_cap_attach_enforced, false, NULL },
    { "resource.vma_cap",              test_resource_vma_cap,              false, NULL },
    { "resource.attach_charges_buddy_rounded",
                                       test_resource_attach_charges_buddy_rounded, false, NULL },
    { "resource.detach_shared_in_keeps_page_count",
                                       test_resource_detach_shared_in_keeps_page_count, false, NULL },
    { "resource.detach_retained_handle_keeps_page_count",
                                       test_resource_detach_retained_handle_keeps_page_count, false, NULL },
    { "burrow.backing_pages_matches_alloc",
                                       test_burrow_backing_pages_matches_alloc, false, NULL },
    { "proc_identity.kproc_is_system", test_proc_identity_kproc_is_system, false, NULL },
    { "proc_identity.rfork_inherits",  test_proc_identity_rfork_inherits,  false, NULL },
    { "proc_identity.apply_sets_fields",
                                       test_proc_identity_apply_sets_fields,
                                       false, NULL },
    { "proc_identity.spawn_set_rejected_without_cap",
                                       test_proc_identity_spawn_set_rejected_without_cap,
                                       false, NULL },
    { "proc_identity.spawn_set_accepted_with_cap",
                                       test_proc_identity_spawn_set_accepted_with_cap,
                                       false, NULL },
    { "proc_identity.set_rejects_reserved",
                                       test_proc_identity_set_rejects_reserved,
                                       false, NULL },
    { "proc_identity.set_rejects_system_supp_gid",
                                       test_proc_identity_set_rejects_system_supp_gid,
                                       false, NULL },
    { "proc_identity.peer_snapshot_by_stripes",
                                       test_proc_identity_peer_snapshot_by_stripes,
                                       false, NULL },
    { "proc_identity.umask_default_and_inherit",
                                       test_proc_identity_umask_default_and_inherit,
                                       false, NULL },
    { "proc_identity.umask_syscall",   test_proc_identity_umask_syscall,
                                       false, NULL },
    { "proc_identity.peer_snapshot_console_owner",
                                       test_proc_identity_peer_snapshot_console_owner,
                                       false, NULL },
    { "territory.bind_smoke",          test_namespace_bind_smoke,          false, NULL },
    { "territory.cycle_rejected",      test_namespace_cycle_rejected,      false, NULL },
    { "territory.fork_isolated",       test_namespace_fork_isolated,       false, NULL },
    { "territory.clone_copies_root_pheno", test_territory_clone_copies_root_pheno, false, NULL },
    { "territory.render_root_pheno", test_territory_render_root_pheno, false, NULL },
    { "territory.render_escapes_names", test_territory_render_escapes_names, false, NULL },
    { "territory.cwd_join",            test_territory_cwd_join,            false, NULL },
    { "territory.cwd_dot",             test_territory_cwd_dot,             false, NULL },
    { "territory_mount.smoke",                            test_territory_mount_smoke,                            false, NULL },
    { "territory_mount.idempotent_same_source",           test_territory_mount_idempotent_same_source,           false, NULL },
    { "territory_mount.idempotent_converges_flags",       test_territory_mount_idempotent_converges_flags,       false, NULL },
    { "territory_mount.mrepl_replaces",                   test_territory_mount_mrepl_replaces,                   false, NULL },
    { "territory_mount.mrepl_existing_replaces_group",    test_territory_mount_mrepl_existing_replaces_group,    false, NULL },
    { "territory_mount.mbefore_moves_existing",           test_territory_mount_mbefore_moves_existing,           false, NULL },
    { "territory_mount.unmount_missing_returns_error",    test_territory_mount_unmount_missing_returns_error,    false, NULL },
    { "territory_mount.table_full",                       test_territory_mount_table_full,                       false, NULL },
    { "territory_mount.clone_bumps_refs",                 test_territory_mount_clone_bumps_refs,                 false, NULL },
    { "territory_mount.destroy_drops_all_refs",           test_territory_mount_destroy_drops_all_refs,           false, NULL },
    { "territory_mount.devno_disambiguates",              test_territory_mount_devno_disambiguates,              false, NULL },
    { "territory_mount.devno_full_width",                 test_territory_mount_devno_full_width,                 false, NULL },
    { "territory_mount.devno_minter_crosses_2_32",        test_territory_mount_devno_minter_crosses_2_32,        false, NULL },
    { "territory_mount.noexec_covers",                    test_territory_mount_noexec_covers,                    false, NULL },
    { "territory_mount.rejects_cycle",                    test_territory_mount_rejects_cycle,                    false, NULL },
    { "territory_mount.mp_path_lifecycle",                test_territory_mount_mp_path_lifecycle,                false, NULL },
    { "territory_mount.format_ns",                        test_territory_mount_format_ns,                        false, NULL },
    { "territory_mount.lookup_ref_survives_unmount",      test_territory_mount_lookup_ref_survives_unmount,      false, NULL },
    { "territory_mount.union_keeps_covered",              test_territory_mount_union_keeps_covered,              false, NULL },
    { "territory_mount.no_covered_unless_fresh",          test_territory_mount_no_covered_unless_fresh,          false, NULL },
    { "territory_mount.covered_file_point_stays_plain",   test_territory_mount_covered_file_point_stays_plain,   false, NULL },
    { "territory_mount.covered_reposition",               test_territory_mount_covered_reposition,               false, NULL },
    { "territory_mount.covered_leaves_with_last",         test_territory_mount_covered_leaves_with_last,         false, NULL },
    { "territory_mount.covered_needs_two_slots",          test_territory_mount_covered_needs_two_slots,          false, NULL },
    { "territory_mount.covered_self_mount_refused",       test_territory_mount_covered_self_mount_refused,       false, NULL },
    { "territory_mount.own_entry",                        test_territory_mount_own_entry,                        false, NULL },
    { "territory_mount.own_entry_stays",                  test_territory_mount_own_entry_stays,                  false, NULL },
    { "territory_mount.own_entry_format_ns",              test_territory_mount_own_entry_format_ns,              false, NULL },
    { "territory_mount.covered_clone",                    test_territory_mount_covered_clone,                    false, NULL },
    { "territory_mount.covered_noexec_scoped",            test_territory_mount_covered_noexec_scoped,            false, NULL },
    { "territory_mount.covered_format_ns",                test_territory_mount_covered_format_ns,                false, NULL },
    { "territory_mount.nodes_follow_every_edit",          test_territory_mount_nodes_follow_every_edit,          false, NULL },
    { "territory_mount.refuses_enomem",                   test_territory_mount_refuses_enomem,                   false, NULL },
    { "territory_mount.a_union_goes_whole",               test_territory_mount_a_union_goes_whole,               false, NULL },
    { "territory_mount.a_copy_of_a_copy",                 test_territory_mount_a_copy_of_a_copy,                 false, NULL },
    { "territory_mount.a_union_is_all_or_nothing",        test_territory_mount_a_union_is_all_or_nothing,        false, NULL },
    { "territory_mount.a_union_on_its_own_point",         test_territory_mount_a_union_on_its_own_point,         false, NULL },
    { "territory_mount.a_marked_point",                   test_territory_mount_a_marked_point,                   false, NULL },
    { "territory_mount.a_union_that_is_no_more",          test_territory_mount_a_union_that_is_no_more,          false, NULL },
    { "territory_mount.root_ref_survives_pivot",          test_territory_root_ref_survives_pivot,                false, NULL },
    { "territory.chroot_smoke",                           test_territory_chroot_smoke,                           false, NULL },
    { "territory.chroot_idempotent_same_spoor",           test_territory_chroot_idempotent_same_spoor,           false, NULL },
    { "territory.chroot_replace_clunks_old",              test_territory_chroot_replace_clunks_old,              false, NULL },
    { "territory.chroot_clone_bumps_ref",                 test_territory_chroot_clone_bumps_ref,                 false, NULL },
    { "territory.chroot_destroy_drops_ref",               test_territory_chroot_destroy_drops_ref,               false, NULL },
    { "territory.weak_ref_keeps_the_struct_not_the_contents", test_territory_weak_ref_keeps_the_struct_not_the_contents, false, NULL },
    { "territory.chroot_null_returns_error",              test_territory_chroot_null_returns_error,              false, NULL },
    { "territory.pivot_root_smoke",                       test_territory_pivot_root_smoke,                       false, NULL },
    { "territory.pivot_root_rejects_no_initial_root",     test_territory_pivot_root_rejects_no_initial_root,     false, NULL },
    { "territory.pivot_root_idempotent_same_spoor",       test_territory_pivot_root_idempotent_same_spoor,       false, NULL },
    { "territory.pivot_root_null_source_rejected",        test_territory_pivot_root_null_source_rejected,        false, NULL },
    { "territory.pivot_root_keeps_reachable_mount",       test_territory_pivot_root_keeps_reachable_mount,       false, NULL },
    { "territory.shed_pivot_drops_unreachable",           test_territory_shed_pivot_drops_unreachable,           false, NULL },
    { "territory.shed_chroot_drops_unreachable",          test_territory_shed_chroot_drops_unreachable,          false, NULL },
    { "territory.shed_keeps_transitive",                  test_territory_shed_keeps_transitive,                  false, NULL },
    { "territory.shed_per_walker_dev_matched_on_dc",      test_territory_shed_per_walker_dev_matched_on_dc,      false, NULL },
    { "territory.shed_same_root_is_a_noop",               test_territory_shed_same_root_is_a_noop,               false, NULL },
    { "territory.shed_preserves_union_order",             test_territory_shed_preserves_union_order,             false, NULL },
    { "territory.shed_clone_before_pivot_unaffected",     test_territory_shed_clone_before_pivot_unaffected,     false, NULL },
    { "territory.shed_union_root_keeps_point_entries",    test_territory_shed_union_root_keeps_point_entries,    false, NULL },
    { "territory.shed_drops_nested_orphan",               test_territory_shed_drops_nested_orphan,               false, NULL },
    { "territory.shed_full_table_boundary",               test_territory_shed_full_table_boundary,               false, NULL },
    { "territory.shed_releases_mp_path_once",             test_territory_shed_releases_mp_path_once,             false, NULL },
    { "territory.shed_initial_chroot_and_root_as_source", test_territory_shed_initial_chroot_and_root_as_source, false, NULL },
    { "territory.shed_covered_shares_fate", test_territory_shed_covered_shares_fate, false, NULL },
    { "handles.alloc_close_smoke",     test_handles_alloc_close_smoke,     false, NULL },
    { "handles.rights_monotonic",      test_handles_rights_monotonic,      false, NULL },
    { "handles.dup_lifecycle",         test_handles_dup_lifecycle,         false, NULL },
    { "handles.full_table_oom",        test_handles_full_table_oom,        false, NULL },
    { "handles.full_table_answers_emfile", test_handles_full_table_answers_emfile, false, NULL },
    { "handles.kind_classifiers",      test_handles_kind_classifiers,      false, NULL },
    { "handles.srv_kind",              test_handles_srv_kind,              false, NULL },
    { "handles.replace",               test_handles_replace,               false, NULL },
    { "handles.cloexec_lifecycle",     test_handles_cloexec_lifecycle,     false, NULL },
    { "handles.cloexec_exec_sweep",    test_handles_cloexec_exec_sweep,    false, NULL },
    { "handles.cloexec_fork_preserves",
      test_handles_cloexec_fork_preserves, false, NULL },
    { "handles.dup_posix",             test_handles_dup_posix,             false, NULL },
    { "handles.dup_to",                test_handles_dup_to,                false, NULL },
    { "handles.reservation",           test_handles_reservation,           false, NULL },
    { "handles.dup_lowest",            test_handles_dup_lowest,            false, NULL },
    { "handles.move",                  test_handles_move,                  false, NULL },
    { "handles.expect",                test_handles_expect,                false, NULL },
    { "handles.status_word",           test_handles_status_word,           false, NULL },
    { "handles.grow_lowest_first", test_handles_grow_lowest_first, false, NULL },
    { "handles.grow_far_number", test_handles_grow_far_number, false, NULL },
    { "handles.grow_refused_page", test_handles_grow_refused_page, false, NULL },
    { "handles.grow_peer_in_the_window", test_handles_grow_peer_in_the_window, false, NULL },
    { "handles.grow_fork_copy", test_handles_grow_fork_copy, false, NULL },
    { "handles.grow_close_on_exec", test_handles_grow_close_on_exec, false, NULL },
    { "handles.limit_by_program", test_handles_limit_by_program, false, NULL },
    { "handles.grow_charges_the_account", test_handles_grow_charges_the_account, false, NULL },
    { "handles.grow_teardown_releases", test_handles_grow_teardown_releases, false, NULL },
    { "handles.grow_before_the_allowance_lock", test_handles_grow_before_the_allowance_lock, false, NULL },
    { "burrow.create_close_round_trip",   test_vmo_create_close_round_trip,   false, NULL },
    { "burrow.refcount_lifecycle",        test_vmo_refcount_lifecycle,        false, NULL },
    { "burrow.map_unmap_lifecycle",       test_vmo_map_unmap_lifecycle,       false, NULL },
    { "burrow.handles_x_mappings_matrix", test_vmo_handles_x_mappings_matrix, false, NULL },
    { "burrow.via_handle_table",          test_vmo_via_handle_table,          false, NULL },
    { "burrow.handle_table_orphan_cleanup", test_vmo_handle_table_orphan_cleanup, false, NULL },
    { "burrow.size_overflow_rejected",    test_vmo_size_overflow_rejected,    false, NULL },
    // AS-R9: the charge decision inside the drop's lock interval.
    { "burrow.settled_drop_retains_nonfinal_charge",
      test_burrow_settled_drop_retains_nonfinal_charge, false, NULL },
    { "burrow.settled_by_the_last_handle", test_burrow_settled_by_the_last_handle, false, NULL },
    { "burrow.settled_drop_exact_payer",
      test_burrow_settled_drop_exact_payer,             false, NULL },
    { "burrow.settled_mapping_drop_defers_free",
      test_burrow_settled_mapping_drop_defers_free,     false, NULL },
    { "burrow.unmap_failure_leaves_mapping_attached",
      test_burrow_unmap_failure_leaves_mapping_attached, false, NULL },
    { "burrow.unmap_interior_start_refused",
      test_burrow_unmap_interior_start_refused,         false, NULL },

    // I-42 / CL-7k: the JIT capability. jit.dual_alias_pte_wx_clean is the
    // invariant test -- it reads the real L3 descriptors, not the VMA prots.
    { "jit.create_requires_cap",          test_jit_create_requires_cap,       false, NULL },
    { "jit.create_rejects_bad_args",      test_jit_create_rejects_bad_args,   false, NULL },
    { "jit.dual_alias_pte_wx_clean",      test_jit_dual_alias_pte_wx_clean,   false, NULL },
    { "jit.charges_once_per_page",        test_jit_charges_once_per_page,     false, NULL },
    { "jit.max_region_is_a_reservation",  test_jit_max_region_is_a_reservation, false, NULL },
    { "jit.decommit_refuses_code",        test_jit_decommit_refuses_code,     false, NULL },
    { "jit.destroy_tears_down_both",      test_jit_destroy_tears_down_both,   false, NULL },
    { "jit.destroy_rejects_non_writer",   test_jit_destroy_rejects_non_writer, false, NULL },
    { "jit.alias_not_detachable",         test_jit_alias_not_detachable,      false, NULL },
    { "jit.icache_sync_gate",             test_jit_icache_sync_gate,          false, NULL },
    { "jit.write_visible_at_exec_alias",  test_jit_write_through_writer_visible_at_exec, false, NULL },
    { "jit.icache_policy_decode",         test_jit_icache_policy_decode,      false, NULL },
    { "jit.region_is_128_mib",            test_jit_region_is_128_mib,         false, NULL },
    { "jit.space_sync_targets",           test_jit_space_sync_targets,        false, NULL },
    { "jit.commit_invalidates_icache",    test_jit_commit_invalidates_icache, false, NULL },
    { "jit.fetch_admission",              test_jit_fetch_admission,           false, NULL },
    { "jit.icache_aliasing_invalidates_all", test_jit_icache_aliasing_invalidates_all, false, NULL },
    { "jit.sealed_region",                test_jit_sealed_region,             false, NULL },
    { "jit.exec_alias_stays_readable",    test_jit_exec_alias_stays_readable, false, NULL },
    { "jit.sealed_rejects",               test_jit_sealed_rejects,            false, NULL },
    { "jit.placement_not_first_fit",      test_jit_placement_not_first_fit,   false, NULL },
    { "jit.xonly_promoted_off_code",      test_jit_xonly_promoted_off_code,   false, NULL },
    { "jit.sealed_fill_failure_refunds",  test_jit_sealed_fill_failure_refunds, false, NULL },
    { "burrow.dup_oom_rollback",          test_vmo_dup_oom_rollback,          false, NULL },
    { "burrow.file_create_close_round_trip",   test_vmo_file_create_close_round_trip,   false, NULL },
    { "burrow.file_create_failure_retains_spoor", test_vmo_file_create_failure_retains_spoor, false, NULL },
    { "burrow.file_map_unmap_lifecycle",  test_vmo_file_map_unmap_lifecycle,  false, NULL },
    { "burrow.file_resident_pages_freed", test_vmo_file_resident_pages_freed, false, NULL },
    { "image.miss_then_hit_shares",       test_image_miss_then_hit_shares,       false, NULL },
    { "image.private_unless_versioned", test_image_private_unless_versioned, false, NULL },
    { "image.bypass_takes_a_payer", test_image_bypass_takes_a_payer, false, NULL },
    { "image.distinct_qid_distinct_entry", test_image_distinct_qid_distinct_entry, false, NULL },
    { "image.qid_vers_bump_new_entry",    test_image_qid_vers_bump_new_entry,    false, NULL },
    { "image.mapping_keys_on_the_probe_version",
                                       test_image_mapping_keys_on_the_probe_version, false, NULL },
    { "image.devno_full_width_distinct_entry", test_image_devno_full_width_distinct_entry, false, NULL },
    { "image.handover_when_only_the_cache_is_left",
                                       test_image_handover_when_only_the_cache_is_left, false, NULL },
    { "image.reclaim_counts_what_it_closes",
                                       test_image_reclaim_counts_what_it_closes, false, NULL },
    { "image.the_nodes_over_idle_pages_are_spare", test_image_the_nodes_over_idle_pages_are_spare, false, NULL },
    { "image.idle_pages_are_spare", test_image_idle_pages_are_spare, false, NULL },
    { "image.an_idle_one_goes_quietly", test_image_an_idle_one_goes_quietly, false, NULL },
    { "image.reclaim_dev_takes_only_its_idle", test_image_reclaim_dev_takes_only_its_idle, false, NULL },
    { "image.a_lost_name_lets_the_file_go", test_image_a_lost_name_lets_the_file_go, false, NULL },
    { "image.a_lost_name_and_another", test_image_a_lost_name_and_another, false, NULL },
    { "image.a_lost_name_takes_every_window", test_image_a_lost_name_takes_every_window, false, NULL },
    { "image.a_lost_name_meets_the_last_drop", test_image_a_lost_name_meets_the_last_drop, false, NULL },
    { "image.a_lost_names_number_is_anothers", test_image_a_lost_names_number_is_anothers, false, NULL },
    { "image.distinct_offset_distinct_entry", test_image_distinct_offset_distinct_entry, false, NULL },
    { "image.exec_discriminates_key",       test_image_exec_discriminates_key,       false, NULL },
    { "image.eviction_bounds_cache",      test_image_eviction_bounds_cache,      false, NULL },
    { "image.what_makes_room_goes_in_a_step", test_image_what_makes_room_goes_in_a_step, false, NULL },
    { "image.a_left_image_leaves_the_cache", test_image_a_left_image_leaves_the_cache, false, NULL },
    { "image.bad_arg_retains_spoor",      test_image_bad_arg_retains_spoor,      false, NULL },
    { "asid.width_valid",              test_asid_width_valid,              false, NULL },
    { "asid.resolve_reuse",            test_asid_resolve_reuse,            false, NULL },
    { "asid.distinct_active",          test_asid_distinct_active,          false, NULL },
    { "asid.rollover_preserves",       test_asid_rollover_preserves,       false, NULL },
    { "proc.pgtable_alloc_smoke",      test_proc_pgtable_alloc_smoke,      false, NULL },
    { "proc.pgtable_lifecycle_stress", test_proc_pgtable_lifecycle_stress, false, NULL },
    { "proc.ttbr0_swap_smoke",         test_proc_ttbr0_swap_smoke,         false, NULL },
    { "proc.pgtable_destroy_walk_releases_subtables",
                                       test_proc_pgtable_destroy_walk_releases_subtables,
                                                                           false, NULL },
    { "burrow.map_proc_smoke",            test_vmo_map_proc_smoke,            false, NULL },
    { "burrow.map_proc_constraints",      test_vmo_map_proc_constraints,      false, NULL },
    { "burrow.map_proc_overlap_rejected", test_vmo_map_proc_overlap_rejected, false, NULL },
    { "burrow.map_proc_user_va_top_boundary",
                                          test_vmo_map_proc_user_va_top_boundary,
                                                                              false, NULL },
    { "burrow.unmap_proc_smoke",          test_vmo_unmap_proc_smoke,          false, NULL },
    { "burrow.unmap_proc_no_match",       test_vmo_unmap_proc_no_match,       false, NULL },
    { "burrow.share_into_cross_proc",     test_burrow_share_into_cross_proc,  false, NULL },
    { "burrow.share_into_alive_while_either_maps",
                                          test_burrow_share_into_alive_while_either_maps,
                                                                              false, NULL },
    { "burrow.share_into_frees_on_last_drop",
                                          test_burrow_share_into_frees_on_last_drop,
                                                                              false, NULL },
    { "burrow.share_into_constraints",    test_burrow_share_into_constraints, false, NULL },
    { "weft.ring_basic",                  test_weft_ring_basic,               false, NULL },
    { "weft.ring_toctou_snapshot",        test_weft_ring_toctou_snapshot,     false, NULL },
    { "weft.ring_bounds_reject",          test_weft_ring_bounds_reject,       false, NULL },
    { "weft.binding_validate_rw",         test_weft_binding_validate_rw,      false, NULL },
    { "weft.ring_multi_split",            test_weft_ring_multi_split,         false, NULL },
    { "weft.should_ring_threshold",       test_weft_should_ring_threshold,    false, NULL },
    { "weft.ring_layout_constraints",     test_weft_ring_layout_constraints,  false, NULL },
    { "weft.ready_signal_observe",        test_weft_ready_signal_observe,     false, NULL },
    { "weft.ready_park_handshake",        test_weft_ready_park_handshake,     false, NULL },
    { "weft.ready_arm_park_sees_race",    test_weft_ready_arm_park_sees_race, false, NULL },
    { "weft.notif_terminal_release",      test_weft_notif_terminal_release,   false, NULL },
    { "weft.notif_premature_blocked",     test_weft_notif_premature_blocked,  false, NULL },
    { "weft.notif_copied_immediate",      test_weft_notif_copied_immediate,   false, NULL },
    { "weft.share_register_claim",        test_weft_share_register_claim,     false, NULL },
    { "weft.share_full",                  test_weft_share_full,               false, NULL },
    { "weft.share_owner_gc",              test_weft_share_owner_gc,           false, NULL },
    { "weft.share_given_back",            test_weft_share_given_back,         false, NULL },
    { "weft.sharer_unmaps_first",         test_weft_sharer_unmaps_first,      false, NULL },
    { "weft.owner_left_the_space",        test_weft_owner_left_the_space,     false, NULL },
    { "weft.unmapped_before_its_entry",   test_weft_unmapped_before_its_entry, false, NULL },
    { "weft.goes_with_its_file",          test_weft_goes_with_its_file,       false, NULL },
    { "weft.nothing_from_the_reserve",    test_weft_nothing_from_the_reserve, false, NULL },
    { "weft.a_claim_beside_the_last_look_counts", test_weft_a_claim_beside_the_last_look_counts, false, NULL },
    { "weft.enters_the_pool_once",        test_weft_enters_the_pool_once,     false, NULL },
    { "weft.reclaim_stops_for_a_death",   test_weft_reclaim_stops_for_a_death, false, NULL },
    { "weft.hostmem_share",               test_weft_hostmem_share,            false, NULL },
    { "weft.hostmem_refcount",            test_weft_hostmem_refcount,         false, NULL },
    { "weft.hostmem_resolve",             test_weft_hostmem_resolve,          false, NULL },
    { "weft.syscall_share",               test_weft_syscall_share,            false, NULL },
    { "weft.map_binding_lifetime",        test_weft_map_binding_lifetime,     false, NULL },
    { "weft.share_cap_gate",              test_weft_share_cap_gate,           false, NULL },
    { "weft.share_rejects_plain_dma",     test_weft_share_rejects_plain_dma,  false, NULL },
    { "weft.share_gives_what_it_has",     test_weft_share_gives_what_it_has,  false, NULL },
    { "weft.weave_share_and_claim",       test_weft_weave_share_and_claim,    false, NULL },
    { "weft.gpu_bo_share_and_claim",      test_weft_gpu_bo_share_and_claim,   false, NULL },
    { "weft.unshare_disarm",              test_weft_unshare_disarm,           false, NULL },
    { "weft.share_pays_retention",        test_weft_share_pays_retention,     false, NULL },
    { "weft.map_pays_retention",          test_weft_map_pays_retention,       false, NULL },
    { "weft.map_comes_with_its_leaves",   test_weft_map_comes_with_its_leaves, false, NULL },
    { "weft.map_killed_between_the_leaves", test_weft_map_killed_between_the_leaves, false, NULL },
    { "weft.what_it_unmaps_goes_in_pieces", test_weft_what_it_unmaps_goes_in_pieces, false, NULL },
    { "weft.refused_map_leaves_a_siblings", test_weft_refused_map_leaves_a_siblings, false, NULL },
    { "weft.retention_ends_last",         test_weft_retention_ends_last,      false, NULL },
    { "weft.reap_settles_retention",      test_weft_reap_settles_retention,   false, NULL },
    { "weft.shared_map_budget_cap",       test_weft_shared_map_budget_cap,    false, NULL },
    { "weft.weave_clunk_unmap_guard",     test_weft_weave_clunk_unmap_guard,  false, NULL },
    { "weft.weave_let_go_while_it_leaves", test_weft_weave_let_go_while_it_leaves, false, NULL },
    { "weft.sharer_charge_released_at_detach", test_weft_sharer_charge_released_at_detach, false, NULL },
    { "weft.reap_kproc_pid_survives_walk", test_weft_reap_kproc_pid_survives_walk, false, NULL },
    { "weft.reap_unmaps_the_space_it_pinned", test_weft_reap_unmaps_the_space_it_pinned, false, NULL },
    { "weft.reap_skips_an_exit_closing_proc", test_weft_reap_skips_an_exit_closing_proc, false, NULL },
    { "weft.reap_skips_a_pinned_sole_owner", test_weft_reap_skips_a_pinned_sole_owner, false, NULL },
    { "weft.reap_unmaps_a_shared_exit_closing_space", test_weft_reap_unmaps_a_shared_exit_closing_space, false, NULL },
    { "weft.reap_orphan_reclaimed",       test_weft_reap_orphan_reclaimed,    false, NULL },
    { "weft.reap_live_session_untouched", test_weft_reap_live_session_untouched, false, NULL },
    { "weft.reap_close_unregisters",      test_weft_reap_close_unregisters,   false, NULL },
    { "weft.reap_live_sweep_leaves_test_bindings", test_weft_reap_live_sweep_leaves_test_bindings, false, NULL },
    { "weft.reap_a_first_binding_wakes_the_reaper", test_weft_reap_a_first_binding_wakes_the_reaper, false, NULL },
    { "weft.reap_refills_a_gpu_buffer",   test_weft_reap_refills_a_gpu_buffer, false, NULL },
    { "weft.reap_refills_a_hostmem_range", test_weft_reap_refills_a_hostmem_range, false, NULL },
    { "weft.reap_refill_at_cap_faults",   test_weft_reap_refill_at_cap_faults, false, NULL },
    { "weft.reap_refill_retries_when_short", test_weft_reap_refill_retries_when_short, false, NULL },
    { "weft.reap_short_refills_pass_a_weave", test_weft_reap_short_refills_pass_a_weave, false, NULL },
    { "pgtable.install_user_pte_smoke",
                                       test_pgtable_install_user_pte_smoke,
                                                                           false, NULL },
    { "pgtable.install_user_pte_constraints",
                                       test_pgtable_install_user_pte_constraints,
                                                                           false, NULL },
    { "pgtable.install_user_pte_attr_index",
                                       test_pgtable_install_user_pte_attr_index,
                                                                           false, NULL },
    { "pgtable.install_user_pte_idempotent",
                                       test_pgtable_install_user_pte_idempotent,
                                                                           false, NULL },
    { "demand_page.smoke",             test_demand_page_smoke,             false, NULL },
    { "demand_page.no_vma",            test_demand_page_no_vma,            false, NULL },
    { "demand_page.permission_denied", test_demand_page_permission_denied, false, NULL },
    { "demand_page.lifecycle_round_trip",
                                       test_demand_page_lifecycle_round_trip,
                                                                           false, NULL },
    { "demand_page.file_smoke",        test_demand_page_file_smoke,        false, NULL },
    { "demand_page.file_nodes_are_the_system_caches", test_demand_page_file_nodes_are_the_system_caches, false, NULL },
    { "demand_page.file_pagein_not_note_interruptible", test_demand_page_file_pagein_not_note_interruptible, false, NULL },
    { "demand_page.file_pages_charge_the_holder",
                                       test_demand_page_file_pages_charge_the_holder,
                                                                           false, NULL },
    { "demand_page.file_leaf_not_installed_costs_nothing",
                                       test_demand_page_file_leaf_not_installed_costs_nothing,
                                       false, NULL },
    { "demand_page.file_private_single_fill_charges",
                                       test_demand_page_file_private_single_fill_charges,
                                                                           false, NULL },
    { "demand_page.file_private_charges_its_payer",
                                       test_demand_page_file_private_charges_its_payer,
                                                                           false, NULL },
    { "demand_page.file_private_readahead_clamps_to_headroom",
                                       test_demand_page_file_private_readahead_clamps_to_headroom,
                                                                           false, NULL },
    { "demand_page.file_private_read_holds_no_charge",
                                       test_demand_page_file_private_read_holds_no_charge,
                                                                           false, NULL },
    { "demand_page.file_private_exempt_payer_binds_holder",
                                       test_demand_page_file_private_exempt_payer_binds_holder,
                                                                           false, NULL },
    { "demand_page.file_private_holder_pays_leaves",
                                       test_demand_page_file_private_holder_pays_leaves,
                                                                           false, NULL },
    { "demand_page.file_private_payer_death_hands_over",
                                       test_demand_page_file_private_payer_death_hands_over,
                                                                           false, NULL },
    { "demand_page.file_private_readahead_hand_over_adopts",
                                       test_demand_page_file_private_readahead_hand_over_adopts,
                                                                           false, NULL },
    { "demand_page.file_private_single_fill_pays_its_node",
                                       test_demand_page_file_private_single_fill_pays_its_node,
                                                                           false, NULL },
    { "demand_page.file_private_node_hand_over_adopts",
                                       test_demand_page_file_private_node_hand_over_adopts,
                                                                           false, NULL },
    { "demand_page.file_private_single_fill_loser_refunds",
                                       test_demand_page_file_private_single_fill_loser_refunds,
                                                                           false, NULL },
    { "demand_page.file_private_cluster_loser_refunds",
                                       test_demand_page_file_private_cluster_loser_refunds,
                                                                           false, NULL },
    { "demand_page.file_cached_image_takes_no_payer",
                                       test_demand_page_file_cached_image_takes_no_payer,
                                                                           false, NULL },
    { "shared_anon.fork_shares_the_page", test_shared_anon_fork_shares_the_page, false, NULL },
    { "shared_anon.creator_pays_every_mint", test_shared_anon_creator_pays_every_mint, false, NULL },
    { "shared_anon.unmap_keeps_the_page", test_shared_anon_unmap_keeps_the_page, false, NULL },
    { "shared_anon.detach_keeps_the_page", test_shared_anon_detach_keeps_the_page, false, NULL },
    { "shared_anon.creator_death_hands_over", test_shared_anon_creator_death_hands_over, false, NULL },
    { "shared_anon.install_loser_refunds", test_shared_anon_install_loser_refunds, false, NULL },
    { "shared_anon.protect_split_keeps_payer", test_shared_anon_protect_split_keeps_payer, false, NULL },
    { "shared_anon.dontneed_keeps_contents", test_shared_anon_dontneed_keeps_contents, false, NULL },
    { "shared_anon.refused_mint_refunds", test_shared_anon_refused_mint_refunds, false, NULL },
    { "shared_anon.nodes_paid_by_record", test_shared_anon_nodes_paid_by_record, false, NULL },
    { "shared_anon.node_charge_hand_over_adopts", test_shared_anon_node_charge_hand_over_adopts, false, NULL },
    { "shared_anon.node_charge_takes_all_or_none", test_shared_anon_node_charge_takes_all_or_none, false, NULL },
    { "shared_anon.node_leftovers_refunded", test_shared_anon_node_leftovers_refunded, false, NULL },
    { "shared_anon.one_account_pays_for_a_fork", test_shared_anon_one_account_pays_for_a_fork, false, NULL },
    { "shared_anon.hand_over_in_one_step",                    test_shared_anon_hand_over_in_one_step,           false, NULL },
    { "shared_anon.the_budget_is_back_in_the_hold",           test_shared_anon_the_budget_is_back_in_the_hold,  false, NULL },
    { "demand_page.idle_image_reclaimed_under_pressure",
                                       test_demand_page_idle_image_reclaimed_under_pressure,
                                                                           false, NULL },
    { "demand_page.a_strip_counts_the_nodes",
                                       test_demand_page_a_strip_counts_the_nodes, false, NULL },
    { "demand_page.reclaim_asks_for_the_shortfall",
                                       test_demand_page_reclaim_asks_for_the_shortfall,
                                                                           false, NULL },
    { "demand_page.alignment_abort_is_bus_not_handled",
                                       test_demand_page_alignment_abort_is_bus_not_handled,
                                                                           false, NULL },
    { "demand_page.file_rodata_prot",  test_demand_page_file_rodata_prot,  false, NULL },
    { "demand_page.file_exec_class_syncs_every_fill",
                                       test_demand_page_file_exec_class_syncs_every_fill, false, NULL },
    { "demand_page.file_geometry_shift_bails", test_demand_page_file_geometry_shift_bails, false, NULL },
    { "demand_page.file_geometry_shift_bails_single", test_demand_page_file_geometry_shift_bails_single, false, NULL },
    { "demand_page.file_read_error_snare_bus",
                                       test_demand_page_file_read_error_snare_bus, false, NULL },
    { "demand_page.file_read_error_dying_is_death",
                                       test_demand_page_file_read_error_dying_is_death, false, NULL },
    { "demand_page.file_miss_refuses_exiting_thread",
                                       test_demand_page_file_miss_refuses_exiting_thread, false, NULL },
    { "demand_page.file_miss_under_a_lock_refuses",
                                       test_demand_page_file_miss_under_a_lock_refuses, false, NULL },
    { "demand_page.file_read_revoked_latch_is_dying",
                                       test_demand_page_file_read_revoked_latch_is_dying, false, NULL },
    { "demand_page.file_multi_page",   test_demand_page_file_multi_page,   false, NULL },
    { "demand_page.file_short_read_fills_page",
                                       test_demand_page_file_short_read_fills_page, false, NULL },
    { "demand_page.file_cluster_short_read",
                                       test_demand_page_file_cluster_short_read, false, NULL },
    { "demand_page.file_eof_tail_zero", test_demand_page_file_eof_tail_zero, false, NULL },
    { "demand_page.file_past_limit_bus", test_demand_page_file_past_limit_bus, false, NULL },
    { "demand_page.file_partial_page_zero_with_limit", test_demand_page_file_partial_page_zero_with_limit, false, NULL },
    { "demand_page.file_cluster_clamps_at_limit", test_demand_page_file_cluster_clamps_at_limit, false, NULL },
    { "demand_page.lazy_zero_fill",    test_demand_page_lazy_zero_fill,    false, NULL },
    { "demand_page.lazy_decommit_refault",
                                       test_demand_page_lazy_decommit_refault, false, NULL },
    { "demand_page.lazy_charge_on_fault_oom",
                                       test_demand_page_lazy_charge_on_fault_oom, false, NULL },
    { "demand_page.lazy_detach_uncharges_resident",
                                       test_demand_page_lazy_detach_uncharges_resident, false, NULL },
    { "vdso.page_populated",           test_vdso_page_populated,           false, NULL },
    { "vdso.publish_updates",          test_vdso_publish_updates,          false, NULL },
    { "vdso.mono_matches_timer",       test_vdso_mono_matches_timer,       false, NULL },
    { "vdso.maps_ro_read",             test_vdso_maps_ro_read,             false, NULL },
    { "vdso.maps_ro_write_faults",     test_vdso_maps_ro_write_faults,     false, NULL },
    { "exec.vma_refused_says_enomem",  test_exec_vma_refused_says_enomem,  false, NULL },
    { "exec.load_vma_refused_says_enomem", test_exec_load_vma_refused_says_enomem, false, NULL },
    { "exec.setup_smoke",              test_exec_setup_smoke,              false, NULL },
    { "exec.setup_says_nomem_on_a_refused_vma", test_exec_setup_says_nomem_on_a_refused_vma, false, NULL },
    { "exec.interp_argv_shape",        test_exec_interp_argv_shape,        false, NULL },
    { "exec.a_loads_memory_is_counted", test_exec_a_loads_memory_is_counted, false, NULL },
    { "exec.a_segment_taken_whole_is_charged", test_exec_a_segment_taken_whole_is_charged, false, NULL },
    { "exec.from_spoor_rodata_dispatch", test_exec_from_spoor_rodata_dispatch, false, NULL },
    // #149: a non-page-aligned PT_LOAD vaddr. One test per obligation, so no
    // single fix satisfies all four: the eager arm's bytes + zero slack, the
    // sparse arm's (the shape every real binary has), the shared-page refusal,
    // and the Image-cache identity that keeps unaligned segments off the
    // file-backed arm.
    { "exec.unaligned_segment_loads",  test_exec_unaligned_segment_loads,  false, NULL },
    { "exec.unaligned_lazy_segment_loads",
                                       test_exec_unaligned_lazy_segment_loads,
                                                                           false, NULL },
    { "exec.shared_page_segments_refused",
                                       test_exec_shared_page_segments_refused,
                                                                           false, NULL },
    { "exec.unaligned_stays_off_image_cache",
                                       test_exec_unaligned_stays_off_image_cache,
                                                                           false, NULL },
    { "exec.from_spoor_aliased_window_distinct", test_exec_from_spoor_aliased_window_distinct, false, NULL },
    { "exec.setup_segment_data_copied",
                                       test_exec_setup_segment_data_copied,
                                                                           false, NULL },
    { "exec.setup_constraints",        test_exec_setup_constraints,        false, NULL },
    { "execve.load_into_detached",     test_execve_load_into_detached,     false, NULL },
    { "execve.load_into_rejects_dirty", test_execve_load_into_rejects_dirty, false, NULL },
    { "execve.load_refuses_nomem_at_the_pool_edge",
                                       test_execve_load_refuses_nomem_at_the_pool_edge, false, NULL },
    { "execve.load_refuses_nomem_on_the_frame",
                                       test_execve_load_refuses_nomem_on_the_frame, false, NULL },
    { "execve.failed_load_leaves_target_drainable",
                                       test_execve_failed_load_leaves_target_drainable,
                                                                           false, NULL },
    { "execve.load_says_a_file_is_no_image",
                                       test_execve_load_says_a_file_is_no_image,
                                                                           false, NULL },
    { "execve.load_keeps_a_read_failure",
                                       test_execve_load_keeps_a_read_failure,
                                                                           false, NULL },
    { "execve.image_check_answers_for_the_parent",
                                       test_execve_image_check_answers_for_the_parent,
                                                                           false, NULL },
    { "execve.interpreter_says_why",
                                       test_execve_interpreter_says_why,
                                                                           false, NULL },
    { "execve.load_says_nomem_on_a_refused_vma", test_execve_load_says_nomem_on_a_refused_vma, false, NULL },
    { "execve.policy_refusal_says_eacces", test_execve_policy_refusal_says_eacces, false, NULL },
    { "exec.native_rejects_dynamic_linux",
                                       test_exec_native_rejects_dynamic_linux,
                                                                           false, NULL },
    { "exec.load_failure_leaves_phenotype", test_exec_load_failure_leaves_phenotype, false, NULL },
    { "exec.reset_follows_decided_phenotype", test_exec_reset_follows_decided_phenotype, false, NULL },
    { "exec.interp_dispatch_every_phenotype", test_exec_interp_dispatch_every_phenotype, false, NULL },
    { "exec.setup_multi_segment",      test_exec_setup_multi_segment,      false, NULL },
    { "exec.setup_lifecycle_round_trip",
                                       test_exec_setup_lifecycle_round_trip,
                                                                           false, NULL },
    { "exec.user_stack_guard",         test_exec_user_stack_guard,         false, NULL },
    { "exec.setup_auxv",
                                       test_exec_setup_auxv,
                                                                           false, NULL },
    { "exec.setup_auxv_no_phdr_segment",
                                       test_exec_setup_auxv_no_phdr_segment,
                                                                           false, NULL },
    { "exec.at_random_refusal_fails_exec",
                                       test_exec_at_random_refusal_fails_exec,
                                                                           false, NULL },
    { "exec.setup_bss_tail_icache_synced",
                                       test_exec_setup_bss_tail_icache_synced,
                                                                           false, NULL },
    { "exec.from_spoor_bss_only_text_icache_synced",
                                       test_exec_from_spoor_bss_only_text_icache_synced,
                                                                           false, NULL },
    { "exec.setup_env_frame",          test_exec_setup_env_frame,          false, NULL },
    { "exec.stage_env_bounds",         test_exec_stage_env_bounds,         false, NULL },
    { "exec.writable_segment_is_sparse",
                                       test_exec_writable_segment_is_sparse,
                                                                           false, NULL },
    { "exec.stack_is_sparse",          test_exec_stack_is_sparse,          false, NULL },
    { "syscall.dispatch_unknown",      test_syscall_dispatch_unknown,      false, NULL },
    { "syscall.native_holes_unassigned", test_syscall_native_holes_unassigned, false, NULL },
    { "syscall.dispatch_symlink_reads", test_syscall_dispatch_symlink_reads, false, NULL },
    { "syscall.fstat_errnos",          test_syscall_fstat_errnos,          false, NULL },
    { "filelock.refusals", test_filelock_refusals, false, NULL },
    { "filelock.file_owner", test_filelock_file_owner, false, NULL },
    { "filelock.proc_owner", test_filelock_proc_owner, false, NULL },
    { "filelock.close_drops", test_filelock_close_drops, false, NULL },
    { "filelock.wait", test_filelock_wait, false, NULL },
    { "filelock.walk_meets_an_open_that_moves", test_filelock_walk_meets_an_open_that_moves, false, NULL },
    { "filelock.walk_goes_back_for_what_it_missed", test_filelock_walk_goes_back_for_what_it_missed, false, NULL },
    { "filelock.failed_take_spends_no_slot", test_filelock_failed_take_spends_no_slot, false, NULL },
    { "filelock.bound", test_filelock_bound, false, NULL },
    { "filelock.close_mid_call", test_filelock_close_mid_call, false, NULL },
    { "filelock.proc_test_owner", test_filelock_proc_test_owner, false, NULL },
    { "filelock.fork_exec_dup_teardown", test_filelock_fork_exec_dup_teardown, false, NULL },
    { "filelock.stale_entry_retired", test_filelock_stale_entry_retired, false, NULL },
    { "filelock.reused_number", test_filelock_reused_number, false, NULL },
    { "filelock.acquire_syncs", test_filelock_acquire_syncs, false, NULL },
    { "filelock.cancelled_flush_ends_call", test_filelock_cancelled_flush_ends_call, false, NULL },
    { "filelock.last_descriptor_closes", test_filelock_last_descriptor_closes, false, NULL },
    { "filelock.endowment_is_a_descriptor", test_filelock_endowment_is_a_descriptor, false, NULL },
    { "syscall.dispatch_puts_smoke",   test_syscall_dispatch_puts_smoke,   false, NULL },
    { "syscall.dispatch_exits_ok",     test_syscall_dispatch_exits_ok,     false, NULL },
    { "syscall.dispatch_exits_fail",   test_syscall_dispatch_exits_fail,   false, NULL },
    { "syscall.dispatch_exit_group_code", test_syscall_dispatch_exit_group_code, false, NULL },
    { "syscall.dispatch_args_in_x0_to_x5",
                                       test_syscall_dispatch_args_in_x0_to_x5,
                                                                           false, NULL },
    { "syscall.dispatch_set_tid_address",
                                       test_syscall_dispatch_set_tid_address,
                                                                           false, NULL },
    { "syscall.opath_walkonly_no_byte_io",
                                       test_syscall_opath_walkonly_no_byte_io,
                                                                           false, NULL },
    { "syscall.argwidth_probe",        test_syscall_argwidth_probe,        false, NULL },
    { "uaccess.fixup_table_well_formed",
                                       test_uaccess_fixup_table_well_formed,
                                                                           false, NULL },
    { "uaccess.fixup_lookup_known",    test_uaccess_fixup_lookup_known,    false, NULL },
    { "uaccess.fixup_lookup_unknown_returns_zero",
                                       test_uaccess_fixup_lookup_unknown_returns_zero,
                                                                           false, NULL },
    { "uaccess.load_u8_unmapped_user_va_returns_minus1",
                                       test_uaccess_load_u8_unmapped_user_va_returns_minus1,
                                                                           false, NULL },
    { "uaccess.copy_out_unmapped_faults_all_arms",
                                       test_uaccess_copy_out_unmapped_faults_all_arms,
                                                                           false, NULL },
    { "uaccess.copy_in_unmapped_faults_all_arms",
                                       test_uaccess_copy_in_unmapped_faults_all_arms,
                                                                           false, NULL },
    { "uaccess.copy_fixup_entries_present",
                                       test_uaccess_copy_fixup_entries_present,
                                                                           false, NULL },
    { "uaccess.bus_error_fails_the_copy",
                                       test_uaccess_bus_error_fails_the_copy,
                                                                           false, NULL },
    { "uaccess.fixup_ops_are_unprivileged",
                                       test_uaccess_fixup_ops_are_unprivileged,
                                                                           false, NULL },
    { "uaccess.bus_route_takes_only_the_access_abort",
                                       test_uaccess_bus_route_takes_only_the_access_abort,
                                                                           false, NULL },
    { "uaccess.bus_abort_resumes_at_the_fixup",
                                       test_uaccess_bus_abort_resumes_at_the_fixup,
                                                                           false, NULL },
    { "fault.decode_kernel_data_translation_l2",
                                       test_fault_decode_kernel_data_translation_l2,
                                                                           false, NULL },
    { "fault.decode_kernel_data_permission_write",
                                       test_fault_decode_kernel_data_permission_write,
                                                                           false, NULL },
    { "fault.decode_user_data_translation",
                                       test_fault_decode_user_data_translation,
                                                                           false, NULL },
    { "fault.decode_user_instruction_fetch",
                                       test_fault_decode_user_instruction_fetch,
                                                                           false, NULL },
    { "fault.decode_access_flag",      test_fault_decode_access_flag,      false, NULL },
    { "fault.low_addresses_are_not_the_kernels",
                                       test_fault_low_addresses_are_not_the_kernels, false, NULL },
    { "halls.fp_sane_accepts_valid",       test_halls_fp_sane_accepts_valid,       false, NULL },
    { "halls.fp_sane_rejects_misaligned",  test_halls_fp_sane_rejects_misaligned,  false, NULL },
    { "halls.fp_sane_rejects_non_increasing",
                                       test_halls_fp_sane_rejects_non_increasing,  false, NULL },
    { "halls.fp_sane_rejects_out_of_range",
                                       test_halls_fp_sane_rejects_out_of_range,    false, NULL },
    { "halls.link_addr_removes_slide",     test_halls_link_addr_removes_slide,     false, NULL },
    { "halls.link_addr_underflow_guarded", test_halls_link_addr_underflow_guarded, false, NULL },
    { "halls.code_link_addr_rebases_the_image_pa", test_halls_code_link_addr_rebases_the_image_pa, false, NULL },
    { "halls.frame_enter_leave_nesting",   test_halls_frame_enter_leave_nesting,   false, NULL },
    { "halls.frame_is_live_gate",          test_halls_frame_is_live_gate,          false, NULL },
    { "halls.symbolize_table",             test_halls_symbolize_table,             false, NULL },
    { "halls.symbolize_return_table",      test_halls_symbolize_return_table,      false, NULL },
    { "cow.set_sole_never_inherits",   test_cow_set_sole_never_inherits,   false, NULL },
    { "cow.get_put_reports_last_holder",
                                       test_cow_get_put_reports_last_holder, false, NULL },
    { "cow.break_decide_is_sole",      test_cow_break_decide_is_sole,      false, NULL },
    { "burrow.lazy_free_is_conditional_on_share",
                                       test_burrow_lazy_free_is_conditional_on_share, false, NULL },
    // LINEAGE L-4b-2: the clone (the producer of sharing) + the break.
    { "cow.burrow_clone_shares_resident_pages",
                                       test_cow_burrow_clone_shares_resident_pages, false, NULL },
    { "cow.addrspace_clone_shares_and_writeprotects",
                                       test_cow_addrspace_clone_shares_and_writeprotects, false, NULL },
    { "cow.addrspace_clone_refuses_and_leaves_parent_intact",
                                       test_cow_addrspace_clone_refuses_and_leaves_parent_intact, false, NULL },
    { "cow.clone_builds_in_order",     test_cow_clone_builds_in_order,     false, NULL },
    { "cow.clone_shares_readonly_eager_anon",
                                       test_cow_clone_shares_readonly_eager_anon, false, NULL },
    { "cow.break_read_then_write_copies",
                                       test_cow_break_read_then_write_copies, false, NULL },
    { "cow.break_sole_holder_takes_in_place",
                                       test_cow_break_sole_holder_takes_in_place, false, NULL },
    { "cow.break_copy_pins_the_original_until_replaced",
                                       test_cow_break_copy_pins_the_original_until_replaced, false, NULL },
    { "cow.read_queued_behind_break_is_handled",
                                       test_cow_read_queued_behind_break_is_handled, false, NULL },
    { "cow.break_copy_releases_the_share_on_a_failed_replace",
                                       test_cow_break_copy_releases_the_share_on_a_failed_replace, false, NULL },
    { "cow.break_copy_last_share_frees_after_the_replace",
                                       test_cow_break_copy_last_share_frees_after_the_replace, false, NULL },
    { "addrspace.alloc_shape",         test_addrspace_alloc_shape,         false, NULL },
    { "addrspace.refcount",            test_addrspace_refcount,            false, NULL },
    { "addrspace.kproc_has_none",      test_addrspace_kproc_has_none,      false, NULL },
    { "addrspace.charge_helpers_refuse_without_as",
                                       test_addrspace_charge_helpers_refuse_without_as, false, NULL },
    { "addrspace.share_drains_at_last_ref",
                                       test_addrspace_share_drains_at_last_ref, false, NULL },
    { "addrspace.proc_alloc_in_shares",
                                       test_addrspace_proc_alloc_in_shares, false, NULL },
    { "addrspace.overrefund_is_counted",
                                       test_addrspace_overrefund_is_counted, false, NULL },
    { "addrspace.a_block_goes_back_with_the_last_mapping",
      test_addrspace_a_block_goes_back_with_the_last_mapping, false, NULL },
    { "addrspace.a_region_shared_out_is_paid_for_to_the_last",
      test_addrspace_a_region_shared_out_is_paid_for_to_the_last, false, NULL },
    { "proc.rfork_rfmem_refuses_without_addrspace",
                                       test_proc_rfork_rfmem_refuses_without_addrspace, false, NULL },
    { "fork.frame_init",               test_fork_frame_init,               false, NULL },
    { "fork.rfork_arg_rejection",      test_fork_rfork_arg_rejection,      false, NULL },
    { "fork.table_copy",               test_fork_table_copy,               false, NULL },
    { "fork.vfork_release",            test_fork_vfork_release,            false, NULL },
    { "vma.alloc_free_smoke",          test_vma_alloc_free_smoke,          false, NULL },
    { "vma.alloc_constraints",         test_vma_alloc_constraints,         false, NULL },
    { "vma.insert_lookup_smoke",       test_vma_insert_lookup_smoke,       false, NULL },
    { "vma.insert_overlap_rejected",   test_vma_insert_overlap_rejected,   false, NULL },
    { "vma.insert_sorted_invariant",   test_vma_insert_sorted_invariant,   false, NULL },
    { "vma.drain_releases_all",        test_vma_drain_releases_all,        false, NULL },
    { "vma.linked_in_tracks_the_list", test_vma_linked_in_tracks_the_list, false, NULL },
    { "vma.insert_after_checks_neighbours",
                                       test_vma_insert_after_checks_neighbours, false, NULL },
    { "vma.find_gap_smoke",            test_vma_find_gap_smoke,            false, NULL },
    { "vma.find_gap_no_fit",           test_vma_find_gap_no_fit,           false, NULL },
    { "vma.find_gap_constraints",      test_vma_find_gap_constraints,      false, NULL },
    { "vma.find_gap_straddle",         test_vma_find_gap_straddle,         false, NULL },
    { "vma.pieces_share_a_claim",      test_vma_pieces_share_a_claim,      false, NULL },
    { "vma.removals_share_a_list",     test_vma_removals_share_a_list,     false, NULL },
    { "sys_burrow.attach_returns_window_va",  test_sys_burrow_attach_returns_window_va,  false, NULL },
    { "sys_burrow.attach_detach_round_trip",  test_sys_burrow_attach_detach_round_trip,  false, NULL },
    { "sys_burrow.attach_distinct",           test_sys_burrow_attach_distinct,           false, NULL },
    { "sys_burrow.attach_rounds_up",          test_sys_burrow_attach_rounds_up,          false, NULL },
    { "sys_burrow.attach_rejects_bad_length", test_sys_burrow_attach_rejects_bad_length, false, NULL },
    { "sys_burrow.detach_rejects",            test_sys_burrow_detach_rejects,            false, NULL },
    { "sys_burrow.detach_window_confined",    test_sys_burrow_detach_window_confined,    false, NULL },
    { "sys_burrow.detach_dma_map_by_identity", test_sys_burrow_detach_dma_map_by_identity, false, NULL },
    { "sys_burrow.detach_mmio_map_by_identity", test_sys_burrow_detach_mmio_map_by_identity, false, NULL },
    { "sys_burrow.attach_lazy_window_va",     test_sys_burrow_attach_lazy_window_va,     false, NULL },
    { "sys_burrow.attach_lazy_large",         test_sys_burrow_attach_lazy_large,         false, NULL },
    { "sys_burrow.lazy_len_from_args",        test_sys_burrow_lazy_len_from_args,        false, NULL },
    { "sys_burrow.memory_comes_with_its_leaves", test_sys_burrow_memory_comes_with_its_leaves, false, NULL },
    { "sys_burrow.a_sibling_between_the_leaves", test_sys_burrow_a_sibling_between_the_leaves, false, NULL },
    { "sys_burrow.dying_between_the_leaves", test_sys_burrow_dying_between_the_leaves, false, NULL },
    // B-1a: the permission ceiling.
    { "protect.reserve_mints_exactly",        test_protect_reserve_mints_exactly,        false, NULL },
    { "protect.reserve_refusals",             test_protect_reserve_refusals,             false, NULL },
    { "protect.raise_and_write_keeps_contents", test_protect_raise_and_write_keeps_contents, false, NULL },
    { "protect.x_refused_before_lookup",      test_protect_x_refused_before_lookup,      false, NULL },
    { "protect.ceiling_bounds_raise",         test_protect_ceiling_bounds_raise,         false, NULL },
    { "protect.seal_lowers_ceiling",          test_protect_seal_lowers_ceiling,          false, NULL },
    { "protect.split_three_way_then_merge",   test_protect_split_three_way_then_merge,   false, NULL },
    { "protect.grow_ladder_stays_two_vmas",   test_protect_grow_ladder_stays_two_vmas,   false, NULL },
    { "protect.refusals_change_nothing",      test_protect_refusals_change_nothing,      false, NULL },
    { "protect.multi_vma_and_hole",           test_protect_multi_vma_and_hole,           false, NULL },
    { "protect.pte_uninstalled_then_reinstalled_at_prot",
                                              test_protect_pte_uninstalled_then_reinstalled_at_prot, false, NULL },
    { "protect.cow_split_then_break",         test_protect_cow_split_then_break,         false, NULL },
    { "cow.clone_dedupes_split_pieces",       test_cow_clone_dedupes_split_pieces,       false, NULL },
    { "cow.clone_refuses_eager_anon_with_writable_ceiling",
                                              test_cow_clone_refuses_eager_anon_with_writable_ceiling, false, NULL },
    { "sys_burrow.detach_piece_frees_only_its_pages",
                                              test_sys_burrow_detach_piece_frees_only_its_pages, false, NULL },
    // The B-1a holotype audit's regressions.
    { "protect.range_walk_is_linear",         test_protect_range_walk_is_linear,         false, NULL },
    { "protect.uninstall_range_skips_absent_subtrees",
                                              test_protect_uninstall_range_skips_absent_subtrees, false, NULL },
    { "protect.uninstall_range_passes_tables_in_place",
                                              test_protect_uninstall_range_passes_tables_in_place, false, NULL },
    { "protect.noop_protect_needs_no_headroom", test_protect_noop_protect_needs_no_headroom, false, NULL },
    { "sys_mmap.fixed_anon_w_alone_maps_rw",  test_sys_mmap_fixed_anon_w_alone_maps_rw,  false, NULL },
    { "protect.file_pagein_racing_protect_bails_single",
                                              test_protect_file_pagein_racing_protect_bails_single, false, NULL },
    { "protect.file_pagein_racing_protect_bails_cluster",
                                              test_protect_file_pagein_racing_protect_bails_cluster, false, NULL },
    { "burrow.map_fixed_split_left",          test_burrow_map_fixed_split_left,          false, NULL },
    { "burrow.map_fixed_split_right",         test_burrow_map_fixed_split_right,         false, NULL },
    { "burrow.map_fixed_split_three_way",     test_burrow_map_fixed_split_three_way,     false, NULL },
    { "burrow.map_fixed_exact_cover",         test_burrow_map_fixed_exact_cover,         false, NULL },
    { "burrow.map_fixed_carries_offset",      test_burrow_map_fixed_carries_offset,      false, NULL },
    { "burrow.map_fixed_refusals",            test_burrow_map_fixed_refusals,            false, NULL },
    { "burrow.map_fixed_successive",          test_burrow_map_fixed_successive,          false, NULL },
    { "burrow.map_fixed_into_free_space",     test_burrow_map_fixed_into_free_space,     false, NULL },
    { "burrow.munmap_range_tiled",            test_burrow_munmap_range_tiled,            false, NULL },
    { "burrow.munmap_range_partial_trims",    test_burrow_munmap_range_partial_trims,    false, NULL },
    { "burrow.munmap_range_empty_ok",         test_burrow_munmap_range_empty_ok,         false, NULL },
    { "burrow.detach_file_frees_outside_lock", test_burrow_detach_file_frees_outside_lock, false, NULL },
    { "burrow.munmap_range_file_frees_outside_lock", test_burrow_munmap_range_file_frees_outside_lock, false, NULL },
    { "burrow.map_fixed_replace_file_frees_outside_lock", test_burrow_map_fixed_replace_file_frees_outside_lock, false, NULL },
    { "burrow.map_fixed_refuses_code_alias", test_burrow_map_fixed_refuses_code_alias, false, NULL },
    { "detach.range_trims_left_right_middle",  test_detach_range_trims_left_right_middle,  false, NULL },
    { "detach.range_across_burrows_and_holes", test_detach_range_across_burrows_and_holes, false, NULL },
    { "detach.range_refusals_change_nothing",  test_detach_range_refusals_change_nothing,  false, NULL },
    { "detach.eager_pages_go_with_the_last_piece", test_detach_eager_pages_go_with_the_last_piece, false, NULL },
    { "detach.lazy_over_256mib_detaches",      test_detach_lazy_over_256mib_detaches,      false, NULL },
    { "detach.four_gib_reservation_round_trips", test_detach_four_gib_reservation_round_trips, false, NULL },
    { "capacity.window_sized_reservation_releases_in_bounded_steps",
                                               test_capacity_window_sized_reservation_releases_in_bounded_steps, false, NULL },
    { "capacity.replace_window_releases_orphans", test_capacity_replace_window_releases_orphans, false, NULL },
    { "capacity.pagemap_nodes_charged_and_reclaimed", test_capacity_pagemap_nodes_charged_and_reclaimed, false, NULL },
    { "capacity.a_threads_own_steps",           test_capacity_a_threads_own_steps, false, NULL },
    { "capacity.an_ended_threads_pages",        test_capacity_an_ended_threads_pages, false, NULL },
    { "capacity.default_is_free_ram_minus_reserve", test_capacity_default_is_free_ram_minus_reserve, false, NULL },
    { "capacity.pool_refuses_users_keeps_tcb", test_capacity_pool_refuses_users_keeps_tcb, false, NULL },
    { "capacity.death_returns_charges_to_pool", test_capacity_death_returns_charges_to_pool, false, NULL },
    { "capacity.fork_clone_charges_pages_and_nodes", test_capacity_fork_clone_charges_pages_and_nodes, false, NULL },
    { "capacity.page_tables_charged_and_reclaimed", test_capacity_page_tables_charged_and_reclaimed, false, NULL },
    { "capacity.memory_bomb_leaves_the_reserve",   test_capacity_memory_bomb_leaves_the_reserve,   false, NULL },
    { "capacity.fork_costs_the_pool_only_its_nodes", test_capacity_fork_costs_the_pool_only_its_nodes, false, NULL },
    { "capacity.kmalloc_user_is_the_pools", test_capacity_kmalloc_user_is_the_pools, false, NULL },
    { "capacity.call_pages_are_the_procs", test_capacity_call_pages_are_the_procs, false, NULL },
    { "capacity.a_stage_is_the_budgets_then_the_pools", test_capacity_a_stage_is_the_budgets_then_the_pools, false, NULL },
    { "commit.whole_or_nothing", test_commit_whole_or_nothing, false, NULL },
    { "commit.costs_what_the_touches_do", test_commit_costs_what_the_touches_do, false, NULL },
    { "commit.refuses_what_is_not_plain", test_commit_refuses_what_is_not_plain, false, NULL },
    { "commit.copies_what_a_fork_shares", test_commit_copies_what_a_fork_shares, false, NULL },
    { "commit.beside_a_sibling", test_commit_beside_a_sibling, false, NULL },
    { "commit.stops_for_a_thread_that_is_to_die", test_commit_stops_for_a_thread_that_is_to_die, false, NULL },
    { "commit.looks_for_room_a_step_at_a_time", test_commit_looks_for_room_a_step_at_a_time, false, NULL },
    { "commit.who_hears_of_a_refusal", test_commit_who_hears_of_a_refusal, false, NULL },
    { "commit.exempt", test_commit_exempt, false, NULL },
    { "mm0.today_alias_charges_each_mapping", test_mm0_today_alias_charges_each_mapping, false, NULL },
    { "mm0.today_partial_map_retains_the_whole", test_mm0_today_partial_map_retains_the_whole, false, NULL },
    { "mm0.today_orphan_pin_charges_no_proc", test_mm0_today_orphan_pin_charges_no_proc, false, NULL },
    { "mm0.today_dma_bypasses_the_pool", test_mm0_today_dma_bypasses_the_pool, false, NULL },
    { "account.rounded_block_charges_its_whole_order", test_account_rounded_block_charges_its_whole_order, false, NULL },
    { "account.orphan_stays_charged_until_its_last_page", test_account_orphan_stays_charged_until_its_last_page, false, NULL },
    { "account.refused_allocation_leaves_the_ledger", test_account_refused_allocation_leaves_the_ledger, false, NULL },
    { "account.depth_stops_at_sixteen", test_account_depth_stops_at_sixteen, false, NULL },
    { "account.incarnation_never_repeats", test_account_incarnation_never_repeats, false, NULL },
    { "account.refund_past_zero_is_counted", test_account_refund_past_zero_is_counted, false, NULL },
    { "account.fork_keeps_the_account", test_account_fork_keeps_the_account, false, NULL },
    { "account.dma_charges_whole_blocks_outside_the_pool", test_account_dma_charges_whole_blocks_outside_the_pool, false, NULL },
    { "account.thread_charges_meta_to_its_payer", test_account_thread_charges_meta_to_its_payer, false, NULL },
    { "account.ledger_reconciles_with_the_pool", test_account_ledger_reconciles_with_the_pool, false, NULL },
    { "account.blocks_that_exist_are_the_ledger", test_account_blocks_that_exist_are_the_ledger, false, NULL },
    { "account.wrong_order_release_is_counted", test_account_wrong_order_release_is_counted, false, NULL },
    { "account.grown_node_has_the_maps_sponsor", test_account_grown_node_has_the_maps_sponsor, false, NULL },
    { "account.query_reports_bytes_up_the_chain", test_account_query_reports_bytes_up_the_chain, false, NULL },
    { "account.holder_cannot_be_driven", test_account_holder_cannot_be_driven, false, NULL },
    { "account.child_costs_its_parent_meta", test_account_child_costs_its_parent_meta, false, NULL },
    { "account.limits_change_whole_or_not_at_all", test_account_limits_change_whole_or_not_at_all, false, NULL },
    { "account.limit_bounds_the_room", test_account_limit_bounds_the_room, false, NULL },
    { "account.query_stops_at_the_nearest_limit", test_account_query_stops_at_the_nearest_limit, false, NULL },
    { "account.handle_is_the_control", test_account_handle_is_the_control, false, NULL },
    { "account.fork_does_not_copy_the_handle", test_account_fork_does_not_copy_the_handle, false, NULL },
    { "account.syscall_refuses_by_name", test_account_syscall_refuses_by_name, false, NULL },
    { "account.query_v2_reports_the_fid_triple", test_account_query_v2_reports_the_fid_triple, false, NULL },
    { "account.fid_count_is_the_subtree_sum", test_account_fid_count_is_the_subtree_sum, false, NULL },
    { "account.query_v1_writes_no_byte_past_168", test_account_query_v1_writes_no_byte_past_168, false, NULL },
    { "account.query_version_pairs_with_size", test_account_query_version_pairs_with_size, false, NULL },
    { "account.a_ring_pays_for_what_it_keeps", test_account_a_ring_pays_for_what_it_keeps, false, NULL },
    { "account.own_pages_stop_at_the_limit", test_account_own_pages_stop_at_the_limit, false, NULL },
    { "account.own_pages_see_what_is_set_aside", test_account_own_pages_see_what_is_set_aside, false, NULL },
    { "account.own_limit_is_asked_before_the_pool", test_account_own_limit_is_asked_before_the_pool, false, NULL },
    { "account.threads_and_children_stop_at_the_meta_limit", test_account_threads_and_children_stop_at_the_meta_limit, false, NULL },
    { "account.a_fault_stops_at_the_limit", test_account_a_fault_stops_at_the_limit, false, NULL },
    { "account.own_device_memory_is_asked_whole", test_account_own_device_memory_is_asked_whole, false, NULL },
    { "account.own_a_session_and_what_it_caches", test_account_own_a_session_and_what_it_caches, false, NULL },
    { "account.a_kernel_thread_names_the_payer", test_account_a_kernel_thread_names_the_payer, false, NULL },
    { "account.a_late_limit_counts_what_was_on_its_way", test_account_a_late_limit_counts_what_was_on_its_way, false, NULL },
    { "account.one_page_has_one_owner", test_account_one_page_has_one_owner, false, NULL },
    { "account.siblings_share_one_limit", test_account_siblings_share_one_limit, false, NULL },
    { "pressure.thresholds_are_where_the_level_changes", test_pressure_thresholds_are_where_the_level_changes, false, NULL },
    { "pressure.a_level_is_left_later_than_it_is_entered", test_pressure_a_level_is_left_later_than_it_is_entered, false, NULL },
    { "pressure.flapping_over_a_threshold_tells_once", test_pressure_flapping_over_a_threshold_tells_once, false, NULL },
    { "pressure.a_refusal_is_heard_where_it_was_made", test_pressure_a_refusal_is_heard_where_it_was_made, false, NULL },
    { "pressure.no_generation_comes_back", test_pressure_no_generation_comes_back, false, NULL },
    { "pressure.a_threshold_put_up_since_stays_up", test_pressure_a_threshold_put_up_since_stays_up, false, NULL },
    { "pressure.poll_says_what_is_unread", test_pressure_poll_says_what_is_unread, false, NULL },
    { "pressure.a_watcher_rests_between_two_reads", test_pressure_a_watcher_rests_between_two_reads, false, NULL },
    { "pressure.a_query_through_the_handle_is_a_read", test_pressure_a_query_through_the_handle_is_a_read, false, NULL },
    { "pressure.a_program_watches_its_own_account", test_pressure_a_program_watches_its_own_account, false, NULL },
    { "account.query_v3_has_the_room_of_each_class", test_account_query_v3_has_the_room_of_each_class, false, NULL },
    { "account.room_is_not_less_by_what_no_pool_pays", test_account_room_is_not_less_by_what_no_pool_pays, false, NULL },
    { "account.room_is_not_less_by_what_a_cache_holds", test_account_room_is_not_less_by_what_a_cache_holds, false, NULL },
    { "pressure.a_change_ends_a_poll_that_has_no_end", test_pressure_a_change_ends_a_poll_that_has_no_end, false, NULL },
    { "pressure.the_teller_walks_at_most_so_often", test_pressure_the_teller_walks_at_most_so_often, false, NULL },
    { "pressure.what_a_cache_holds_is_not_taken", test_pressure_what_a_cache_holds_is_not_taken, false, NULL },
    { "pressure.a_caches_page_tells_nobody", test_pressure_a_caches_page_tells_nobody, false, NULL },
    { "pressure.pages_that_become_spare_are_told", test_pressure_pages_that_become_spare_are_told, false, NULL },
    { "pressure.a_charge_beside_a_judgement_is_not_missed", test_pressure_a_charge_beside_a_judgement_is_not_missed, false, NULL },
    { "pressure.a_judgement_is_of_one_moment", test_pressure_a_judgement_is_of_one_moment, false, NULL },
    { "retain.an_alias_costs_nothing", test_retain_an_alias_costs_nothing, false, NULL },
    { "retain.a_parent_pays_for_the_union", test_retain_a_parent_pays_for_the_union, false, NULL },
    { "retain.settles_after_the_object_is_gone", test_retain_settles_after_the_object_is_gone, false, NULL },
    { "retain.an_orphan_stays_charged", test_retain_an_orphan_stays_charged, false, NULL },
    { "retain.charges_every_level_of_a_full_chain", test_retain_charges_every_level_of_a_full_chain, false, NULL },
    { "retain.past_a_limit_is_refused_whole", test_retain_past_a_limit_is_refused_whole, false, NULL },
    { "retain.an_unpaired_drop_is_counted", test_retain_an_unpaired_drop_is_counted, false, NULL },
    { "retain.prepare_sets_aside_all_or_nothing", test_retain_prepare_sets_aside_all_or_nothing, false, NULL },
    { "retain.a_claim_walks_the_list_once", test_retain_a_claim_walks_the_list_once, false, NULL },
    { "retain.a_name_can_be_taken_back", test_retain_a_name_can_be_taken_back, false, NULL },
    { "retain.a_claim_from_anothers"  , test_retain_a_claim_from_anothers,   false, NULL },
    { "retain.a_hold_is_one_claim_for_many", test_retain_a_hold_is_one_claim_for_many, false, NULL },
    { "retain.a_list_owes_what_lost_its_last", test_retain_a_list_owes_what_lost_its_last, false, NULL },
    { "retain.a_hold_refused_leaves_nothing", test_retain_a_hold_refused_leaves_nothing, false, NULL },
    { "retain.siblings_pay_once_above", test_retain_siblings_pay_once_above, false, NULL },
    { "voucher.sets_pages_aside", test_voucher_sets_pages_aside, false, NULL },
    { "voucher.pays_for_a_block", test_voucher_pays_for_a_block, false, NULL },
    { "voucher.ends_under_a_draw", test_voucher_ends_under_a_draw, false, NULL },
    { "voucher.bounds", test_voucher_bounds, false, NULL },
    { "voucher.program_has_a_bound", test_voucher_program_has_a_bound, false, NULL },
    { "voucher.comes_out_of_the_pool", test_voucher_comes_out_of_the_pool, false, NULL },
    { "vma.range_is_mapped",              test_vma_range_is_mapped,              false, NULL },
    { "pagemap.grow_keeps_every_page",    test_pagemap_grow_keeps_every_page,    false, NULL },
    { "anon_merge.adjacent_reserves_share_one_mapping", test_anon_merge_adjacent_reserves_share_one_mapping, false, NULL },
    { "anon_merge.growth_crosses_every_shape", test_anon_merge_growth_crosses_every_shape, false, NULL },
    { "anon_merge.hole_refill_joins_the_pieces", test_anon_merge_hole_refill_joins_the_pieces, false, NULL },
    { "anon_merge.successor_extends_into_its_offset_room", test_anon_merge_successor_extends_into_its_offset_room, false, NULL },
    { "anon_merge.never_across_a_boundary", test_anon_merge_never_across_a_boundary, false, NULL },
    { "anon_merge.refused_growth_falls_back", test_anon_merge_refused_growth_falls_back, false, NULL },
    { "anon_merge.fork_clones_the_merged_burrow", test_anon_merge_fork_clones_the_merged_burrow, false, NULL },
    { "anon_merge.unmap_releases_lazy_slots", test_anon_merge_unmap_releases_lazy_slots, false, NULL },
    { "anon_merge.second_bias_is_never_extended", test_anon_merge_second_bias_is_never_extended, false, NULL },
    { "anon_merge.a_claimed_burrow_is_never_extended", test_anon_merge_a_claimed_burrow_is_never_extended, false, NULL },
    { "anon_merge.another_space_is_never_extended", test_anon_merge_another_space_is_never_extended, false, NULL },
    { "demand_page.eager_copy_charge_pairing", test_mmap_eager_copy_charge_pairing,      false, NULL },
    { "torpor.wait_rejects_bad_args",          test_torpor_wait_rejects_bad_args,          false, NULL },
    { "torpor.wait_rejects_unmapped_va",       test_torpor_wait_rejects_unmapped_va,       false, NULL },
    { "torpor.wake_rejects_bad_args",          test_torpor_wake_rejects_bad_args,          false, NULL },
    { "torpor.wake_empty_bucket_returns_zero", test_torpor_wake_empty_bucket_returns_zero, false, NULL },
    { "torpor.wait_value_mismatch_fast_path",  test_torpor_wait_value_mismatch_fast_path,  false, NULL },
    { "torpor.wait_timeout_zero_returns_etimedout", test_torpor_wait_timeout_zero_returns_etimedout, false, NULL },
    { "torpor.wait_wake_handoff",              test_torpor_wait_wake_handoff,              false, NULL },
    { "torpor.wake_two_waiters_count_bound",   test_torpor_wake_two_waiters_count_bound,   false, NULL },
    { "torpor.caught_note_ends_wait",          test_torpor_caught_note_ends_wait,          false, NULL },
    { "torpor.wake_takes_the_oldest",          test_torpor_wake_takes_the_oldest,          false, NULL },
    { "torpor.key_is_the_address_space",       test_torpor_key_is_the_address_space,       false, NULL },
    { "torpor.wake_counts_only_a_sleeper",     test_torpor_wake_counts_only_a_sleeper,     false, NULL },
    { "torpor.record_outlives_the_wake",       test_torpor_record_outlives_the_wake,       false, NULL },
    { "torpor.a_waker_stopped_at_its_call",    test_torpor_a_waker_stopped_at_its_call,    false, NULL },
    { "torpor.mark_takes_the_rendez_lock",     test_torpor_mark_takes_the_rendez_lock, false, NULL },
    { "torpor.word_replaced_under_the_wait",   test_torpor_word_replaced_under_the_wait,   false, NULL },
    { "torpor.key_is_the_shared_memory",                      test_torpor_key_is_the_shared_memory,              false, NULL },
    { "torpor.key_across_a_fork",                             test_torpor_key_across_a_fork,                     false, NULL },
    { "torpor.key_after_a_cut",                               test_torpor_key_after_a_cut,                       false, NULL },
    { "torpor.key_asks_the_shared_alone",                     test_torpor_key_asks_the_shared_alone,             false, NULL },
    { "torpor.sleeper_keeps_no_memory",                       test_torpor_sleeper_keeps_no_memory,               false, NULL },
    { "loom.create_geometry",            test_loom_create_geometry,            false, NULL },
    { "loom.private_buffers",            test_loom_private_buffers,            false, NULL },
    { "loom.private_pool_pins",          test_loom_private_pool_pins,          false, NULL },
    { "loom.private_targets",            test_loom_private_targets,            false, NULL },
    { "loom.private_fixed",              test_loom_private_fixed,              false, NULL },
    { "loom.private_slot_owner",         test_loom_private_slot_owner,         false, NULL },
    { "loom.service_pool_table",         test_loom_service_pool_table,         false, NULL },
    { "loom.metadata_charge_matches_kmalloc_order", test_loom_metadata_charge_matches_kmalloc_order, false, NULL },
    { "loom.private_node_owner",         test_loom_private_node_owner,         false, NULL },
    { "loom.service_requests",           test_loom_service_requests,           false, NULL },
    { "loom.private_requests",           test_loom_private_requests,           false, NULL },
    { "loom.private_protocol",           test_loom_private_protocol,           false, NULL },
    { "loom.private_connect",            test_loom_private_connect,            false, NULL },
    { "loom.private_engine",             test_loom_private_engine,             false, NULL },
    { "loom.private_control",            test_loom_private_control,            false, NULL },
    { "loom.private_executor",           test_loom_private_executor,           false, NULL },
    { "loom.private_last_ref_before_a_visit", test_loom_private_last_ref_before_a_visit, false, NULL },
    { "loom.private_native_operations", test_loom_private_native_operations, false, NULL },
    { "loom.private_native_faults", test_loom_private_native_faults, false, NULL },
    { "loom.private_native_reconnects", test_loom_private_native_reconnects, false, NULL },
    { "loom.private_native_stages", test_loom_private_native_stages, false, NULL },
    { "loom.private_native_stage_close", test_loom_private_native_stage_close, false, NULL },
    { "loom.private_native_isolation", test_loom_private_native_isolation, false, NULL },
    { "loom.private_frontend", test_loom_private_frontend, false, NULL },
    { "loom.private_operation_storage",  test_loom_private_operation_storage,  false, NULL },
    { "loom.private_close",              test_loom_private_close,              false, NULL },
    { "loom.service_nodes",              test_loom_service_nodes,              false, NULL },
    { "loom.service_fid_reap",           test_loom_service_fid_reap,           false, NULL },
    { "loom.service_slots",              test_loom_service_slots,              false, NULL },
    { "loom.private_owner_lifecycle",    test_loom_private_owner_lifecycle,    false, NULL },
    { "loom.create_rejects_bad_args",    test_loom_create_rejects_bad_args,    false, NULL },
    { "loom.refcount_lifecycle",         test_loom_refcount_lifecycle,         false, NULL },
    { "loom.setup_via_proc",             test_loom_setup_via_proc,             false, NULL },
    { "loom.setup_rejects",              test_loom_setup_rejects,              false, NULL },
    { "loom.setup_resource_refusals",    test_loom_setup_resource_refusals,    false, NULL },
    { "loom.register_handles",           test_loom_register_handles,           false, NULL },
    { "loom.register_rejects",           test_loom_register_rejects,           false, NULL },
    { "loom.register_replaces",          test_loom_register_replaces,          false, NULL },
    { "loom.register_buffers",           test_loom_register_buffers,           false, NULL },
    { "loom.register_buffers_rejects",   test_loom_register_buffers_rejects,   false, NULL },
    { "loom.register_buffers_replace",   test_loom_register_buffers_replace,   false, NULL },
    { "loom.ring_charge_balance",        test_loom_ring_charge_balance,        false, NULL },
    { "loom.regbuf_charge_balance",      test_loom_regbuf_charge_balance,      false, NULL },
    { "loom.buffer_pays_retention",      test_loom_buffer_pays_retention,      false, NULL },
    { "loom.private_buffer_pays_retention", test_loom_private_buffer_pays_retention, false, NULL },
    { "loom.regbuf_foreign_charge_not_refunded", test_loom_regbuf_foreign_charge_not_refunded, false, NULL },
    { "loom.a_block_it_writes_is_not_forked", test_loom_a_block_it_writes_is_not_forked, false, NULL },
    { "loom.post_cqe_back_pressure",     test_loom_post_cqe_back_pressure,     false, NULL },
    { "loom.post_cqe_ignores_hostile_header", test_loom_post_cqe_ignores_hostile_header, false, NULL },
    { "loom.dup_rejected",               test_loom_dup_rejected,               false, NULL },
    { "loom.enter_nop",                  test_loom_enter_nop,                  false, NULL },
    { "loom.sq_release_after_copy",      test_loom_sq_release_after_copy,      false, NULL },
    { "loom.sq_release_after_index",     test_loom_sq_release_after_index,     false, NULL },
    { "loom.sq_release_after_copy_chain", test_loom_sq_release_after_copy_chain, false, NULL },
    { "loom.setup_close_race",          test_loom_setup_close_race,           false, NULL },
    { "loom.private_sq_release_after_copy",  test_loom_private_sq_release_after_copy,  false, NULL },
    { "loom.private_sq_release_after_index", test_loom_private_sq_release_after_index, false, NULL },
    { "loom.private_bridge",            test_loom_private_bridge,             false, NULL },
    { "loom.bridge_probe",              test_loom_bridge_probe,               false, NULL },
    { "loom.native_probe_rust",         test_loom_native_probe_rust,          false, NULL },
    { "loom.native_probe_c",            test_loom_native_probe_c,             false, NULL },
    { "loom.native_probe_death",        test_loom_native_probe_death,         false, NULL },
    { "loom.setup_rollback_settles",    test_loom_setup_rollback_settles,     false, NULL },
    { "loom.setup_rollback_identity",   test_loom_setup_rollback_identity,    false, NULL },
    { "loom.private_setup_rollback_identity", test_loom_private_setup_rollback_identity, false, NULL },
    { "loom.enter_submit_rejects",       test_loom_enter_submit_rejects,       false, NULL },
    { "loom.enter_flags_and_bad_index",  test_loom_enter_flags_and_bad_index,  false, NULL },
    { "loom.enter_cq_admission_backpressure", test_loom_enter_cq_admission_backpressure, false, NULL },
    { "loom.held_ops_are_the_rings",     test_loom_held_ops_are_the_rings,     false, NULL },
    { "loom.held_ops_need_room",         test_loom_held_ops_need_room,         false, NULL },
    { "loom.admission_counts_admitting",  test_loom_admission_counts_admitting, false, NULL },
    { "loom.wait_counts_admitting",       test_loom_wait_counts_admitting,      false, NULL },
    { "loom.wait_takes_what_it_owes",     test_loom_wait_takes_what_it_owes,    false, NULL },
    { "loom.sqpoll_flag_outlives_an_idle_enter",
                                       test_loom_sqpoll_flag_outlives_an_idle_enter, false, NULL },
    { "loom.mid_submit_sleep_sees_room",   test_loom_mid_submit_sleep_sees_room, false, NULL },
    { "loom.sqpoll_wait_tells_of_room",    test_loom_sqpoll_wait_tells_of_room, false, NULL },
    { "loom.sqpoll_wait_counts_the_untaken", test_loom_sqpoll_wait_counts_the_untaken, false, NULL },
    { "loom.poll_tells_of_room",           test_loom_poll_tells_of_room,        false, NULL },
    { "loom.wait_is_bounded_by_the_cq",    test_loom_wait_is_bounded_by_the_cq, false, NULL },
    { "loom.enter_tells_a_sleeper_of_reaps", test_loom_enter_tells_a_sleeper_of_reaps, false, NULL },
    { "loom.enter_with_enough_takes_no_more", test_loom_enter_with_enough_takes_no_more, false, NULL },
    { "loom.enter_takes_no_more_than_offered", test_loom_enter_takes_no_more_than_offered, false, NULL },
    { "loom.link_binds_the_next_sqe",      test_loom_link_binds_the_next_sqe, false, NULL },
    { "loom.chain_costs_its_length",       test_loom_chain_costs_its_length, false, NULL },
    { "loom.chain_moves_under_a_look",     test_loom_chain_moves_under_a_look, false, NULL },
    { "loom.a_held_sqe_tells_the_sleepers", test_loom_a_held_sqe_tells_the_sleepers, false, NULL },
    { "loom.drain_waits_for_admitting",   test_loom_drain_waits_for_admitting,  false, NULL },
    { "loom.cq_waiter_wake",             test_loom_cq_waiter_wake,             false, NULL },
    { "loom.poll",                       test_loom_poll,                       false, NULL },
    { "loom.cq_waiter_no_spurious_wake_on_full", test_loom_cq_waiter_no_spurious_wake_on_full, false, NULL },
    { "loom.enter_inline_min_complete",  test_loom_enter_inline_min_complete,  false, NULL },
    { "loom.enter_min_complete_no_inflight", test_loom_enter_min_complete_no_inflight, false, NULL },
    { "loom.sqpoll_setup_and_teardown",  test_loom_sqpoll_setup_and_teardown,  false, NULL },
    { "loom.sqpoll_join_held_through_forced_close",
                                       test_loom_sqpoll_join_held_through_forced_close, false, NULL },
    { "loom.sqpoll_drains_sq",           test_loom_sqpoll_drains_sq,           false, NULL },
    { "loom.sqpoll_parks_on_cq_full",    test_loom_sqpoll_parks_on_cq_full,    false, NULL },
    { "loom.sqpoll_charges_thread_budget", test_loom_sqpoll_charges_thread_budget, false, NULL },
    { "thread.create_user_ctx_layout",         test_thread_create_user_ctx_layout,         false, NULL },
    { "thread.exit_self_marks_exiting",        test_thread_exit_self_marks_exiting,        false, NULL },
    { "thread.exit_self_last_thread_zombies",  test_thread_exit_self_last_thread_zombies,  false, NULL },
    { "proc.multi_thread_reap",                test_proc_multi_thread_reap,                false, NULL },
    { "proc.exits_in_dying_group_keeps_group_status", test_proc_exits_in_dying_group_keeps_group_status, false, NULL },
    { "proc.fault_in_dying_group_keeps_group_status", test_proc_fault_in_dying_group_keeps_group_status, false, NULL },
    { "proc.fault_in_dying_group_reaps_exited_packed", test_proc_fault_in_dying_group_reaps_exited_packed, false, NULL },
    { "proc.note_death_with_live_peer_reaps_signalled", test_proc_note_death_with_live_peer_reaps_signalled, false, NULL },
    { "proc.exited_threads_freed_at_switch",    test_proc_exited_threads_freed_at_switch,    false, NULL },
    { "proc.exited_threads_bounded_by_cpus",    test_proc_exited_threads_bounded_by_cpus,    false, NULL },
    { "proc.reap_keeps_thread_cap_open",        test_proc_reap_keeps_thread_cap_open,        false, NULL },
    { "proc.threads_lock_slot",                 test_proc_threads_lock_slot,                 false, NULL },
    { "proc.spawn_arms_decide_at_the_admit",    test_proc_spawn_arms_decide_at_the_admit,    false, NULL },
    { "proc.sqpoll_charge_after_finished_workers", test_proc_sqpoll_charge_after_finished_workers, false, NULL },
    { "proc.private_executor_charge_after_finished_workers", test_proc_private_executor_charge_after_finished_workers, false, NULL },
    { "proc.cap_counts_live_threads",           test_proc_cap_counts_live_threads,           false, NULL },
    { "proc.exit_tail_runs_to_its_end",         test_proc_exit_tail_runs_to_its_end,         false, NULL },
    { "proc.exec_waits_for_exiting_peer",       test_proc_exec_waits_for_exiting_peer,       false, NULL },
    { "proc.exec_waits_for_exiting_peer_on_another_cpu", test_proc_exec_waits_for_exiting_peer_on_another_cpu, false, NULL },
    { "exit_space.memory_goes_before_the_wait", test_exit_space_memory_goes_before_the_wait, false, NULL },
    { "exit_space.nothing_is_translated", test_exit_space_nothing_is_translated, false, NULL },
    { "exit_space.waits_for_a_peers_tail", test_exit_space_waits_for_a_peers_tail, false, NULL },
    { "exit_space.the_last_word_is_written", test_exit_space_the_last_word_is_written, false, NULL },
    { "exit_space.who_has_left_is_no_sharer", test_exit_space_who_has_left_is_no_sharer, false, NULL },
    { "exit_space.answers_for_the_image_it_left", test_exit_space_answers_for_the_image_it_left, false, NULL },
    { "proc.spawn_refused_in_dying_proc",       test_proc_spawn_refused_in_dying_proc,       false, NULL },
    { "thread.tid_and_pid_spaces_refuse_when_spent", test_thread_tid_and_pid_spaces_refuse_when_spent, false, NULL },
    { "proc.ids_are_one_space",                test_proc_ids_are_one_space,                false, NULL },
    { "thread.id_space_keeps_a_tcb_tail",      test_thread_id_space_keeps_a_tcb_tail,      false, NULL },
    { "proc.exec_from_a_peer_takes_the_pid",   test_proc_exec_from_a_peer_takes_the_pid,   false, NULL },
    { "thread.kernel_memory_charged_to_the_pool", test_thread_kernel_memory_charged_to_the_pool, false, NULL },
    { "thread.whose_pages_come_back",          test_thread_whose_pages_come_back, false, NULL },
    { "thread.pool_refuses_users_keeps_tcb",   test_thread_pool_refuses_users_keeps_tcb,   false, NULL },
    { "proc.exec_claim_dooms_every_other_thread", test_proc_exec_claim_dooms_every_other_thread, false, NULL },
    { "proc.exec_claim_kills_sleeping_and_running_peers", test_proc_exec_claim_kills_sleeping_and_running_peers, false, NULL },
    { "proc.exec_claim_abandoned_on_group_death", test_proc_exec_claim_abandoned_on_group_death, false, NULL },
    { "proc.exec_claim_woken_by_an_abandoned_create", test_proc_exec_claim_woken_by_an_abandoned_create, false, NULL },
    { "proc.exec_claim_does_not_hold_for_a_stop", test_proc_exec_claim_does_not_hold_for_a_stop, false, NULL },
    { "proc.exec_claim_survives_a_doomed_exit", test_proc_exec_claim_survives_a_doomed_exit, false, NULL },
    { "proc.exec_claim_holds_through_a_terminate_latch", test_proc_exec_claim_holds_through_a_terminate_latch, false, NULL },
    { "proc.exec_claim_refused_drops_the_new_image", test_proc_exec_claim_refused_drops_the_new_image, false, NULL },
    { "proc.exec_claim_kills_a_thread_readied_after_it", test_proc_exec_claim_kills_a_thread_readied_after_it, false, NULL },
    { "proc.exec_claim_wakes_a_vfork_parent", test_proc_exec_claim_wakes_a_vfork_parent, false, NULL },
    { "thread.kstack_cache_reuses_without_a_remap", test_thread_kstack_cache_reuses_without_a_remap, false, NULL },
    { "thread.kstack_cache_keeps_the_guard",     test_thread_kstack_cache_keeps_the_guard,     false, NULL },
    { "thread.kstack_recycled_stack_is_fully_poisoned", test_thread_kstack_recycled_stack_is_fully_poisoned, false, NULL },
    { "thread.kstack_cache_is_bounded",          test_thread_kstack_cache_is_bounded,          false, NULL },
    { "thread.kstack_tlbi_operand_masks_the_ttl_hint", test_thread_kstack_tlbi_operand_masks_the_ttl_hint, false, NULL },
    { "thread.kstack_lives_in_its_range",        test_thread_kstack_lives_in_its_range,        false, NULL },
    { "thread.kstack_costs_its_four_pages",      test_thread_kstack_costs_its_four_pages,      false, NULL },
    { "thread.kstack_release_invalidates_a_warm_entry", test_thread_kstack_release_invalidates_a_warm_entry, false, NULL },
    { "thread.kstack_tables_grow_and_stay",      test_thread_kstack_tables_grow_and_stay,      false, NULL },
    { "thread.kstack_refused_step_leaks_nothing", test_thread_kstack_refused_step_leaks_nothing, false, NULL },
    { "thread.kstack_dump_stops_at_the_top",     test_thread_kstack_dump_stops_at_the_top,     false, NULL },
    { "thread.kstack_create_free_cost",          test_thread_kstack_create_free_cost,          false, NULL },
    { "proc.wait_pid_concurrent_waiters_both_reap", test_proc_wait_pid_concurrent_waiters_both_reap, false, NULL },
    { "notes.queue_alloc_free_smoke",          test_notes_queue_alloc_free_smoke,          false, NULL },
    { "notes.post_dequeue_smoke",              test_notes_post_dequeue_smoke,              false, NULL },
    { "notes.post_ordering",                   test_notes_post_ordering,                   false, NULL },
    { "notes.linux_sigign_discard",            test_notes_linux_sigign_discard,            false, NULL },
    { "notes.unknown_name_rejected",           test_notes_unknown_name_rejected,           false, NULL },
    { "notes.snare_forge_rejected",            test_notes_snare_forge_rejected,            false, NULL },
    { "notes.queue_full_returns_eagain",       test_notes_queue_full_returns_eagain,       false, NULL },
    { "notes.coalesce_synthetic",              test_notes_coalesce_synthetic,              false, NULL },
    { "notes.mask_defers",                     test_notes_mask_defers,                     false, NULL },
    { "notes.kill_dequeue_smoke",              test_notes_kill_dequeue_smoke,              false, NULL },
    { "notes.kill_bypasses_mask",              test_notes_kill_bypasses_mask,              false, NULL },
    { "notes.reenqueue_head_smoke",            test_notes_reenqueue_head_smoke,            false, NULL },
    { "notes.fd_read_skips_kill",              test_notes_fd_read_skips_kill,              false, NULL },
    { "notes.fd_peek_skips_kill",              test_notes_fd_peek_skips_kill,              false, NULL },
    { "notes.post_child_exit_helper",          test_notes_post_child_exit_helper,          false, NULL },
    { "notes.post_pipe_helper",                test_notes_post_pipe_helper,                false, NULL },
    { "notes.proc_lifecycle",                  test_notes_proc_lifecycle,                  false, NULL },
    { "notes.peek_does_not_pop",               test_notes_peek_does_not_pop,               false, NULL },
    { "notes.interrupt_terminate_gate",        test_notes_interrupt_terminate_gate,        false, NULL },
    { "notes.default_action_table",            test_notes_default_action_table,            false, NULL },
    { "notes.death_signal_table",              test_notes_death_signal_table,              false, NULL },
    { "notes.ndflt_dispatch",                  test_notes_ndflt_dispatch,                  false, NULL },
    { "notes.kill_terminates_single_thread",   test_notes_kill_terminates_single_thread,   false, NULL },
    { "notes.self_kill_through_full_ring",     test_notes_self_kill_through_full_ring,     false, NULL },
    { "notes.ndflt_stop_discarded_after_cont", test_notes_ndflt_stop_discarded_after_cont, false, NULL },
    { "notes.susp_gate_reads_phenotype_sigtab", test_notes_susp_gate_reads_phenotype_sigtab, false, NULL },
    { "notes.masked_susp_stops_at_delivery", test_notes_masked_susp_stops_at_delivery, false, NULL },
    { "notes.susp_crosses_a_masked_wait", test_notes_susp_crosses_a_masked_wait, false, NULL },
    { "notes.a_queued_stop_has_its_own_name", test_notes_a_queued_stop_has_its_own_name, false, NULL },
    { "notes.a_cont_takes_back_its_own_stop", test_notes_a_cont_takes_back_its_own_stop, false, NULL },
    { "notes.two_stops_at_once_are_one", test_notes_two_stops_at_once_are_one, false, NULL },
    { "notes.a_disposition_lets_a_stop_out", test_notes_a_disposition_lets_a_stop_out, false, NULL },
    { "notes.ndflt_dies_of_what_the_mask_lets_in", test_notes_ndflt_dies_of_what_the_mask_lets_in, false, NULL },
    { "notes.stop_dequeue_picks_its_own_note", test_notes_stop_dequeue_picks_its_own_note, false, NULL },
    { "notes.class_scans_read_phenotype_sigtab", test_notes_class_scans_read_phenotype_sigtab, false, NULL },
    { "notes.discard_name_purges_pending",     test_notes_discard_name_purges_pending,     false, NULL },
    { "notes.phenotype_sigreturn_restores_mask", test_notes_phenotype_sigreturn_restores_mask, false, NULL },
    { "notes.self_managing_flag",              test_notes_self_managing_flag,              false, NULL },
    { "notes.intr_latch_lifecycle",            test_notes_intr_latch_lifecycle,            false, NULL },
    { "notes.fault_dying_latch_live_note_exits", test_notes_fault_dying_latch_live_note_exits, false, NULL },
    { "notes.latch_read_commits_the_death", test_notes_latch_read_commits_the_death, false, NULL },
    { "notes.latch_clear_first_lets_it_live", test_notes_latch_clear_first_lets_it_live, false, NULL },
    { "notes.commit_takes_the_readers_latch", test_notes_commit_takes_the_readers_latch, false, NULL },
    { "notes.latch_names_its_note", test_notes_latch_names_its_note, false, NULL },
    { "notes.poll_zero_is_a_death", test_notes_poll_zero_is_a_death, false, NULL },
    { "notes.tail_hands_no_committed_note", test_notes_tail_hands_no_committed_note, false, NULL },
    { "notes.tail_death_commits_its_note", test_notes_tail_death_commits_its_note, false, NULL },
    { "notes.handler_tail_death_commits_its_note", test_notes_handler_tail_death_commits_its_note, false, NULL },
    { "notes.committed_death_refuses", test_notes_committed_death_refuses, false, NULL },
    { "notes.stop_park_meets_a_commit", test_notes_stop_park_meets_a_commit, false, NULL },
    { "notes.fault_arm_meets_a_commit", test_notes_fault_arm_meets_a_commit, false, NULL },
    { "notes.tail_dies_of_the_committed_note", test_notes_tail_dies_of_the_committed_note, false, NULL },
    { "notes.die_pending_predicate",           test_notes_die_pending_predicate,           false, NULL },
    { "notes.death_reaches_predicate",         test_notes_death_reaches_predicate,         false, NULL },
    { "notes.forced_close_lifts_the_hold",     test_notes_forced_close_lifts_the_hold,     false, NULL },
    { "notes.pipe_die_pending",                test_notes_pipe_die_pending,                false, NULL },
    { "notes.term_die_pending",                test_notes_term_die_pending,                false, NULL },
    { "notes.kill_family_gate",                test_notes_kill_family_gate,                false, NULL },
    { "notes.direct_names_own_their_family",   test_notes_direct_names_own_their_family,   false, NULL },
    { "notes.direct_reaches_only_its_thread",  test_notes_direct_reaches_only_its_thread,  false, NULL },
    { "notes.direct_post_gates",               test_notes_direct_post_gates,               false, NULL },
    { "notes.direct_ignored_and_discarded",    test_notes_direct_ignored_and_discarded,    false, NULL },
    { "notes.direct_candidate_discarded_delivers_nothing", test_notes_direct_candidate_discarded_delivers_nothing, false, NULL },
    { "notes.direct_die_predicate",            test_notes_direct_die_predicate,            false, NULL },
    { "notes.a_running_thread_is_kicked", test_notes_a_running_thread_is_kicked, false, NULL },
    { "notes.direct_deliverable_takes_no_claim", test_notes_direct_deliverable_takes_no_claim, false, NULL },
    { "notes.direct_fallback_records_its_sender", test_notes_direct_fallback_records_its_sender, false, NULL },
    { "notes.direct_move_survives_a_full_ring", test_notes_direct_move_survives_a_full_ring, false, NULL },
    { "notes.direct_unconsume_after_the_mark_goes_to_the_queue", test_notes_direct_unconsume_after_the_mark_goes_to_the_queue, false, NULL },
    { "notes.direct_words_moved_wake_the_queue", test_notes_direct_words_moved_wake_the_queue, false, NULL },
    { "notes.a_put_back_tells_the_queue", test_notes_a_put_back_tells_the_queue, false, NULL },
    { "notes.usr_notes_die_apart", test_notes_usr_notes_die_apart, false, NULL },
    { "notes.family_past_the_first_byte", test_notes_family_past_the_first_byte, false, NULL },
    { "notes.every_direct_family_fits_past_a_full_ring", test_notes_every_direct_family_fits_past_a_full_ring, false, NULL },
    { "notes.threadint_goes_to_a_thread_alone", test_notes_threadint_goes_to_a_thread_alone, false, NULL },
    { "notes.direct_self_managing_uses_the_queue", test_notes_direct_self_managing_uses_the_queue, false, NULL },
    { "notes.postnote_errnos",                 test_notes_postnote_errnos,                 false, NULL },
    { "notes.self_death_snare",                test_notes_self_death_snare,                false, NULL },
    { "notes.caught_note_latch_lifecycle",     test_notes_caught_note_latch_lifecycle,     false, NULL },
    { "notes.caught_note_deliverable_predicate", test_notes_caught_note_deliverable_predicate, false, NULL },
    { "notes.caught_note_claim_once",            test_notes_caught_note_claim_once,            false, NULL },
    { "notes.handler_escape_predicate", test_notes_handler_escape_predicate, false, NULL },
    { "notes.caught_note_stop_dequeue_drains", test_notes_caught_note_stop_dequeue_drains, false, NULL },
    { "notes.fstat_reports_chr",               test_notes_fstat_reports_chr,               false, NULL },
    { "notes.table_refusals", test_notes_table_refusals, false, NULL },
    { "notes.table_rows_govern", test_notes_table_rows_govern, false, NULL },
    { "notes.table_token_needs_a_taker", test_notes_table_token_needs_a_taker, false, NULL },
    { "notes.table_reread", test_notes_table_reread, false, NULL },
    { "notes.table_exec", test_notes_table_exec, false, NULL },
    { "notes.restart_settle", test_notes_restart_settle, false, NULL },
    { "notewait.take_names_its_rows", test_notewait_take_names_its_rows, false, NULL },
    { "notewait.take_word", test_notewait_take_word, false, NULL },
    { "notewait.take_drains_and_untake_rearms", test_notewait_take_drains_and_untake_rearms, false, NULL },
    { "notewait.take_own_word_first", test_notewait_take_own_word_first, false, NULL },
    { "notewait.take_leaves_a_kill", test_notewait_take_leaves_a_kill, false, NULL },
    { "notewait.suspend_frame_fails_mask_back", test_notewait_suspend_frame_fails_mask_back, false, NULL },
    { "notewait.suspend_note_gone_reissues", test_notewait_suspend_note_gone_reissues, false, NULL },
    { "notewait.suspend_held_note_ends_it", test_notewait_suspend_held_note_ends_it, false, NULL },
    { "notewait.suspend_tail_note_goes_to_the_tail", test_notewait_suspend_tail_note_goes_to_the_tail, false, NULL },
    { "notewait.suspend_refused", test_notewait_suspend_refused, false, NULL },
    { "notewait.suspend_bad_sp_keeps_eintr", test_notewait_suspend_bad_sp_keeps_eintr, false, NULL },
    { "notewait.suspend_in_a_handler", test_notewait_suspend_in_a_handler, false, NULL },
    { "notewait.suspend_handler_installed_late", test_notewait_suspend_handler_installed_late, false, NULL },
    { "notewait.take_sleeps_until_posted", test_notewait_take_sleeps_until_posted, false, NULL },
    { "notewait.untake_wakes_another_taker", test_notewait_untake_wakes_another_taker, false, NULL },
    { "notewait.a_coalesced_note_ends_a_wait", test_notewait_a_coalesced_note_ends_a_wait, false, NULL },
    { "notewait.take_wakes_for_its_word", test_notewait_take_wakes_for_its_word, false, NULL },
    { "notewait.take_times_out", test_notewait_take_times_out, false, NULL },
    { "notewait.take_unwinds_for_another_note", test_notewait_take_unwinds_for_another_note, false, NULL },
    { "notewait.take_before_unwinding", test_notewait_take_before_unwinding, false, NULL },
    { "notewait.handler_mask_enter_and_restore", test_notewait_handler_mask_enter_and_restore, false, NULL },
    { "notewait.dispose_row_carries_mask", test_notewait_dispose_row_carries_mask, false, NULL },
    { "notewait.poll_ready_keeps_the_note",  test_notewait_poll_ready_keeps_the_note, false, NULL },
    { "notewait.poll_deadline_restores",  test_notewait_poll_deadline_restores, false, NULL },
    { "notewait.poll_note_ends_the_wait",  test_notewait_poll_note_ends_the_wait, false, NULL },
    { "notewait.poll_death_wake_keeps_the_mask",  test_notewait_poll_death_wake_keeps_the_mask, false, NULL },
    { "notewait.mask_end_reads_the_answer",  test_notewait_mask_end_reads_the_answer, false, NULL },
    { "notewait.poll_no_table_has_no_tail_note",  test_notewait_poll_no_table_has_no_tail_note, false, NULL },
    { "notewait.poll_takes_a_stop_it_would_sleep_over", test_notewait_poll_takes_a_stop_it_would_sleep_over, false, NULL },
    { "notewait.tail_stops_before_a_handler", test_notewait_tail_stops_before_a_handler, false, NULL },
    { "notewait.a_fatal_note_goes_before_a_stop", test_notewait_a_fatal_note_goes_before_a_stop, false, NULL },
    { "notewait.poll_tail_note_goes_to_the_tail",  test_notewait_poll_tail_note_goes_to_the_tail, false, NULL },
    { "notewait.poll_a_stop_that_crossed_the_mask", test_notewait_poll_a_stop_that_crossed_the_mask, false, NULL },
    { "notewait.a_stop_let_out_reaches_a_sleeper", test_notewait_a_stop_let_out_reaches_a_sleeper, false, NULL },
    { "notewait.a_promised_call_is_not_reissued", test_notewait_a_promised_call_is_not_reissued, false, NULL },
    { "notewait.a_stop_let_out_by_its_own_handler", test_notewait_a_stop_let_out_by_its_own_handler, false, NULL },
    { "notewait.the_own_mask_is_looked_with_too", test_notewait_the_own_mask_is_looked_with_too, false, NULL },
    { "notewait.each_look_has_its_own_budget", test_notewait_each_look_has_its_own_budget, false, NULL },
    { "notewait.poll_leaves_a_stop_for_a_death", test_notewait_poll_leaves_a_stop_for_a_death, false, NULL },
    { "notewait.who_bares_a_stop_looks_for_it", test_notewait_who_bares_a_stop_looks_for_it, false, NULL },
    { "notewait.a_reader_and_a_late_take_look", test_notewait_a_reader_and_a_late_take_look, false, NULL },
    { "notewait.the_handlers_mask_decides", test_notewait_the_handlers_mask_decides, false, NULL },
    { "notewait.a_peers_look_in_a_delivery", test_notewait_a_peers_look_in_a_delivery, false, NULL },
    { "notewait.the_death_that_a_tail_would_find", test_notewait_the_death_that_a_tail_would_find, false, NULL },
    { "notewait.poll_in_a_handler",  test_notewait_poll_in_a_handler, false, NULL },
    { "notewait.pending_reads_what_is_held",  test_notewait_pending_reads_what_is_held, false, NULL },
    { "notewait.pending_sigset_names_the_row",  test_notewait_pending_sigset_names_the_row, false, NULL },
    { "notewait.syscall_refusals", test_notewait_syscall_refusals, false, NULL },
    { "vivarium.mmap_dev_zero_is_anonymous", test_vivarium_mmap_dev_zero_is_anonymous, false, NULL },
    { "vivarium.mmap_shared_anon", test_vivarium_mmap_shared_anon, false, NULL },
    { "vivarium.mmap_shared_dev_zero", test_vivarium_mmap_shared_dev_zero, false, NULL },
    { "vivarium.mmap_descriptor_errnos",     test_vivarium_mmap_descriptor_errnos,     false, NULL },
    { "vivarium.mmap_order_is_linux",        test_vivarium_mmap_order_is_linux,        false, NULL },
    { "vivarium.timespec_to_ns", test_vivarium_timespec_to_ns, false, NULL },
    { "notes.unwind_sets_the_mark", test_notes_unwind_sets_the_mark, false, NULL },
    { "notes.noted_breaks_one_call", test_notes_noted_breaks_one_call, false, NULL },
    { "notes.break_waits_out_a_handler", test_notes_break_waits_out_a_handler, false, NULL },
    { "notes.noted_answers", test_notes_noted_answers, false, NULL },
    { "notes.break_ends_a_real_wait", test_notes_break_ends_a_real_wait, false, NULL },
    { "notes.break_crosses_a_fork", test_notes_break_crosses_a_fork, false, NULL },
    { "notes.handler_comes_during_the_wait", test_notes_handler_comes_during_the_wait, false, NULL },
    { "notes.native_class", test_notes_native_class, false, NULL },
    { "directmap.kva_round_trip",      test_directmap_kva_round_trip,      false, NULL },
    { "directmap.alloc_through_directmap",
                                       test_directmap_alloc_through_directmap,
                                                                           false, NULL },
    { "directmap.vmalloc_mmio_smoke",  test_directmap_vmalloc_mmio_smoke,  false, NULL },
    { "fwscreen.map_for_a_picture",    test_fwscreen_map_for_a_picture,    false, NULL },
    { "fwscreen.what_is_printed",      test_fwscreen_what_is_printed,      false, NULL },
    { "fwscreen.nobody_has_the_display", test_fwscreen_nobody_has_the_display, false, NULL },
    { "directmap.two_cpus_map_at_once", test_directmap_two_cpus_map_at_once, false, NULL },
    { "directmap.registers_inside_a_page", test_directmap_registers_inside_a_page, false, NULL },
    { "directmap.is_the_map",     test_directmap_is_the_map,     false, NULL },
    { "directmap.image_is_alike_in_both",
                                       test_directmap_image_is_alike_in_both,
                                                                          false, NULL },
    { "directmap.scratch_page_changes_hands",
                                       test_directmap_scratch_page_changes_hands,
                                                                          false, NULL },
    { "elf.parse_minimal_ok",          test_elf_parse_minimal_ok,          false, NULL },
    { "elf.parse_multi_segment_ok",    test_elf_parse_multi_segment_ok,    false, NULL },
    { "elf.header_rejection",          test_elf_header_rejection,          false, NULL },
    { "elf.rwx_rejected",              test_elf_rwx_rejected,              false, NULL },
    { "elf.bounds_rejection",          test_elf_bounds_rejection,          false, NULL },
    { "elf.policy_rejection",          test_elf_policy_rejection,          false, NULL },
    { "elf.brand_hint",                test_elf_brand_hint,                false, NULL },
    { "elf.read_interp",               test_elf_read_interp,               false, NULL },
    { "elf.pie_load_bias",             test_elf_pie_load_bias,             false, NULL },
    { "dev.boot_registration_smoke",   test_dev_boot_registration_smoke,   false, NULL },
    { "dev.every_dev_has_a_number",    test_dev_every_dev_has_a_number,    false, NULL },
    { "dev.walk_without_memory",       test_dev_walk_without_memory,       false, NULL },
    { "dev.lookup_unknown",            test_dev_lookup_unknown,            false, NULL },
    { "dev.devnone_ops_smoke",         test_dev_devnone_ops_smoke,         false, NULL },
    { "dev.vtable_slot_coverage",      test_dev_vtable_slot_coverage,      false, NULL },
    { "dev.mapping_is_opt_in",         test_dev_mapping_is_opt_in,         false, NULL },
    { "spoor.alloc_unref_round_trip",  test_spoor_alloc_unref_round_trip,  false, NULL },
    { "spoor.ref_lifecycle",           test_spoor_ref_lifecycle,           false, NULL },
    { "spoor.keep_outlives_references", test_spoor_keep_outlives_references, false, NULL },
    { "spoor.keep_gone_during_handover", test_spoor_keep_gone_during_handover, false, NULL },
    { "spoor.clone_lifecycle",         test_spoor_clone_lifecycle,         false, NULL },
    { "spoor.clone_copies_state",      test_spoor_clone_copies_state,      false, NULL },
    { "spoor.clunk_dispatches_close",  test_spoor_clunk_dispatches_close,  false, NULL },
    { "spoor.close_error_is_eio",      test_spoor_close_error_reaches_close_syscall, false, NULL },
    { "spoor.alloc_10k_no_leak",       test_spoor_alloc_10k_no_leak,       false, NULL },
    { "trivial_devs.bestiary_smoke",   test_trivial_devs_bestiary_smoke,   false, NULL },
    { "null.attach_open_close",        test_null_attach_open_close,        false, NULL },
    { "null.read_returns_eof",         test_null_read_returns_eof,         false, NULL },
    { "null.write_consumes",           test_null_write_consumes,           false, NULL },
    { "zero.read_fills_zeroes",        test_zero_read_fills_zeroes,        false, NULL },
    { "zero.write_consumes",           test_zero_write_consumes,           false, NULL },
    { "full.attach_open_close",        test_full_attach_open_close,        false, NULL },
    { "full.read_fills_zeroes",        test_full_read_fills_zeroes,        false, NULL },
    { "full.write_says_no_space",      test_full_write_says_no_space,      false, NULL },
    { "random.read_serves_bytes",      test_random_read_serves_bytes,      false, NULL },
    { "random.read_produces_nonzero",  test_random_read_produces_nonzero_bytes, false, NULL },
    { "random.read_varies",            test_random_read_varies_across_calls, false, NULL },
    { "cons.write_advances",           test_cons_write_advances,           false, NULL },
    { "trivial_devs.devnull_10k_no_leak",
                                       test_trivial_devs_devnull_10k_no_leak,
                                                                           false, NULL },
    { "devproc.bestiary_smoke",        test_devproc_bestiary_smoke,        false, NULL },
    { "devproc.attach_returns_dir",    test_devproc_attach_returns_dir,    false, NULL },
    { "devproc.walk_root_to_kproc_dir",
                                       test_devproc_walk_root_to_kproc_dir, false, NULL },
    { "devproc.walk_unknown_pid_misses",
                                       test_devproc_walk_unknown_pid_misses, false, NULL },
    { "devproc.walk_to_status_file",   test_devproc_walk_to_status_file,   false, NULL },
    { "devproc.walk_dotdot_to_root",   test_devproc_walk_dotdot_to_root,   false, NULL },
    { "devproc.open_rewinds",          test_devproc_open_rewinds,          false, NULL },
    { "devproc.read_status_format",    test_devproc_read_status_format,    false, NULL },
    { "devproc.imperium_read_gated",   test_devproc_imperium_read_gated,   false, NULL },
    { "devproc.account_read_gated",    test_devproc_account_read_gated,    false, NULL },
    { "devproc.read_imperium_format",  test_devproc_read_imperium_format,  false, NULL },
    { "proc.cpu_ns_accounting",        test_proc_cpu_ns_accounting,        false, NULL },
    { "proc.cpu_ns_running_thread",    test_proc_cpu_ns_running_thread,    false, NULL },
    { "proc.cpu_ns_survives_thread_free", test_proc_cpu_ns_survives_thread_free, false, NULL },
    { "scheduler.prowl_counters",      test_sched_prowl_counters,          false, NULL },
    { "devproc.read_cmdline_kproc",    test_devproc_read_cmdline_kproc,    false, NULL },
    { "devproc.read_ns_format",        test_devproc_read_ns_format,        false, NULL },
    { "devproc.ns_reads_past_the_buffer", test_devproc_ns_reads_past_the_buffer, false, NULL },
    { "devproc.ns_admission_after_render", test_devproc_ns_admission_after_render, false, NULL },
    { "devproc.read_exe",              test_devproc_read_exe,              false, NULL },
    { "devproc.read_cwd",              test_devproc_read_cwd,              false, NULL },
    { "devproc.maps",                 test_devproc_maps,                  false, NULL },
    { "devproc.maps_shared_anon",     test_devproc_maps_shared_anon,      false, NULL },
    { "devproc.maps_render_after_the_walk",
                                      test_devproc_maps_render_after_the_walk, false, NULL },
    { "devproc.maps_code_visible",    test_devproc_maps_code_visible,     false, NULL },
    { "devproc.maps_code_redacted",   test_devproc_maps_code_redacted,    false, NULL },
    { "devproc.maps_code_truncated",  test_devproc_maps_code_truncated,   false, NULL },
    { "devproc.maps_code_trimmed",    test_devproc_maps_code_trimmed,     false, NULL },
    { "devproc.maps_code_budget_stop", test_devproc_maps_code_budget_stop, false, NULL },
    { "devproc.debug_cover_weighs_departed", test_devproc_debug_cover_weighs_departed, false, NULL },
    { "devproc.seal_outlives_its_holder", test_devproc_seal_outlives_its_holder, false, NULL },
    { "devproc.taint_outlives_its_holder", test_devproc_taint_outlives_its_holder, false, NULL },
    { "devproc.zombie_records_departure", test_devproc_zombie_records_departure, false, NULL },
    { "devproc.exec_records_departure", test_devproc_exec_records_departure, false, NULL },
    { "devproc.environ",              test_devproc_environ,               false, NULL },
    { "devproc.read_ctl_returns_zero", test_devproc_read_ctl_returns_zero, false, NULL },
    { "devproc.write_ctl_rejects",     test_devproc_write_ctl_rejects,     false, NULL },
    { "devproc.read_dir_returns_neg1", test_devproc_read_dir_returns_neg1, false, NULL },
    { "devproc.read_partial_offset",   test_devproc_read_partial_offset,   false, NULL },
    { "devproc.kill_authorized_predicate", test_devproc_kill_authorized_predicate, false, NULL },
    { "devproc.none_owns_nothing",     test_devproc_none_owns_nothing,     false, NULL },
    { "devproc.none_walled",           test_devproc_none_walled,           false, NULL },
    { "devproc.sched_gate_predicate",  test_devproc_sched_gate_predicate,  false, NULL },
    { "devproc.sched_read_gated",      test_devproc_sched_read_gated,      false, NULL },
    { "devproc.read_sched_format",     test_devproc_read_sched_format,     false, NULL },
    // #133: a stale park must not read as stopped.
    { "devproc.park_state_settled", test_devproc_park_state_settled, false, NULL },
    { "devproc.stat_native_ctl_owner",     test_devproc_stat_native_ctl_owner,     false, NULL },
    { "devproc.write_ctl_kill_dispatch",   test_devproc_write_ctl_kill_dispatch,   false, NULL },
    { "devproc.ctl_suspend_resume_dispatch", test_devproc_ctl_suspend_resume_dispatch, false, NULL },
    { "devproc.debug_authorized_predicate",   test_devproc_debug_authorized_predicate,   false, NULL },
    { "devproc.debug_cap_cover_predicate",     test_devproc_debug_cap_cover_predicate,     false, NULL },
    { "devproc.debug_cap_cover_attach",        test_devproc_debug_cap_cover_attach,        false, NULL },
    { "devproc.debug_stays_under_the_account", test_devproc_debug_stays_under_the_account, false, NULL },
    { "devproc.debug_account_attach",          test_devproc_debug_account_attach,          false, NULL },
    { "devproc.dump_seal_predicate",           test_devproc_dump_seal_predicate,           false, NULL },
    { "devproc.dump_seal_disclosure",          test_devproc_dump_seal_disclosure,          false, NULL },
    { "devproc.image_cover_join",              test_devproc_image_cover_join,              false, NULL },
    { "devproc.image_seal_join",               test_devproc_image_seal_join,               false, NULL },
    { "proc.seal_stamps_the_image",            test_proc_seal_stamps_the_image,            false, NULL },
    { "proc.debug_taint_refuses_elevation",    test_proc_debug_taint_refuses_elevation,    false, NULL },
    { "proc.debug_taint_crosses_fork",         test_proc_debug_taint_crosses_fork,         false, NULL },
    { "devproc.share_join_cover",              test_devproc_share_join_cover,              false, NULL },
    { "devproc.share_join_elevation",          test_devproc_share_join_elevation,          false, NULL },
    { "devproc.share_join_seals",              test_devproc_share_join_seals,              false, NULL },
    { "devproc.share_join_taint",              test_devproc_share_join_taint,              false, NULL },
    { "devproc.share_join_fork_and_exec",      test_devproc_share_join_fork_and_exec,      false, NULL },
    { "devproc.share_family_rival_fork",       test_devproc_share_family_rival_fork,       false, NULL },
    { "devproc.share_family_counts_every_piece", test_devproc_share_family_counts_every_piece, false, NULL },
    { "devproc.share_family_lifetime",         test_devproc_share_family_lifetime,         false, NULL },
    { "devproc.share_family_second_fork_adopts", test_devproc_share_family_second_fork_adopts, false, NULL },
    { "devproc.share_family_fork_in_flight",   test_devproc_share_family_fork_in_flight,   false, NULL },
    { "devproc.dump_seal_scope",               test_devproc_dump_seal_scope,               false, NULL },
    { "devproc.debug_attach_detach_lifecycle", test_devproc_debug_attach_detach_lifecycle, false, NULL },
    { "devproc.debug_exitkill_terminates_on_close", test_devproc_debug_exitkill_terminates_on_close, false, NULL },
    { "devproc.debug_birth_hold_ctl",          test_devproc_debug_birth_hold_ctl,          false, NULL },
    { "devproc.debug_stop_start_resume",       test_devproc_debug_stop_start_resume,       false, NULL },
    { "devproc.debug_mem",                     test_devproc_debug_mem,                     false, NULL },
    { "devproc.mem_waits_outside_the_hold",    test_devproc_mem_waits_outside_the_hold,    false, NULL },
    { "devproc.mem_of_a_target_that_left",     test_devproc_mem_of_a_target_that_left,     false, NULL },
    { "devproc.debug_regs",                    test_devproc_debug_regs,                    false, NULL },
    { "devproc.thread_files_name_their_thread", test_devproc_thread_files_name_their_thread, false, NULL },
    { "devproc.thread_step_names_its_thread",  test_devproc_thread_step_names_its_thread,  false, NULL },
    { "devproc.thread_dir_gated",              test_devproc_thread_dir_gated,              false, NULL },
    { "devproc.readdir_lists_every_dir",       test_devproc_readdir_lists_every_dir,       false, NULL },
    { "devproc.debug_kregs_kstack_wait",       test_devproc_debug_kregs_kstack_wait,       false, NULL },
    { "devproc.debug_kstack_settled",          test_devproc_debug_kstack_settled,          false, NULL },
    { "devproc.debug_kstack_names_returns_at_call", test_devproc_debug_kstack_names_returns_at_call, false, NULL },
    { "devproc.debug_step_cancel_on_stop",     test_devproc_debug_step_cancel_on_stop,     false, NULL },
    { "devproc.debug_release_cancels_step",    test_devproc_debug_release_cancels_step,    false, NULL },
    { "devproc.zombie_status_signal",          test_devproc_zombie_status_signal,          false, NULL },
    { "hwdebug.dfr0_enumerate",                test_hwdebug_dfr0_enumerate,                false, NULL },
    { "hwdebug.arm_disarm_roundtrip",          test_hwdebug_arm_disarm_roundtrip,          false, NULL },
    { "hwdebug.bp_table",                      test_hwdebug_bp_table,                      false, NULL },
    { "hwdebug.singlestep_benign",             test_hwdebug_singlestep_benign,             false, NULL },
    { "hwdebug.wp_table",                      test_hwdebug_wp_table,                      false, NULL },
    { "hwdebug.wp_encode",                     test_hwdebug_wp_encode,                     false, NULL },
    { "cons.blocking_read_wakeup",     test_cons_blocking_read_wakeup,     false, NULL },
    { "cons.eof_wakes_a_reader", test_cons_eof_wakes_a_reader, false, NULL },
    { "cons.a_mode_write_wakes_a_reader", test_cons_a_mode_write_wakes_a_reader, false, NULL },
    { "cons.tx_role_serializes_writers", test_cons_tx_role_serializes_writers, false, NULL },
    { "cons.kernel_writer_bracket",    test_cons_kernel_writer_bracket,    false, NULL },
    { "cons.tx_room_wait_and_deadline", test_cons_tx_room_wait_and_deadline, false, NULL },
    { "cons.tx_flush_wakes_the_writer", test_cons_tx_flush_wakes_the_writer, false, NULL },
    { "cons.caught_note_ends_read",        test_cons_caught_note_ends_read,        false, NULL },
    { "cons.caught_note_ends_frozen_read", test_cons_caught_note_ends_frozen_read, false, NULL },
    { "cons.caught_note_ends_slot_wait",   test_cons_caught_note_ends_slot_wait,   false, NULL },
    { "cons.what_is_said_goes_out", test_cons_what_is_said_goes_out, false, NULL },
    { "cons.line_gives_a_writer_its_room", test_cons_line_gives_a_writer_its_room, false, NULL },
    { "cons.manager_is_woken", test_cons_manager_is_woken, false, NULL },
    { "cons.drain_reader_is_woken", test_cons_drain_reader_is_woken, false, NULL },
    { "cons.slot_goes_to_the_next_reader", test_cons_slot_goes_to_the_next_reader, false, NULL },
    { "cons.caught_note_ends_write_waits", test_cons_caught_note_ends_write_waits, false, NULL },
    { "cons.caught_note_ends_room_wait",   test_cons_caught_note_ends_room_wait,   false, NULL },
    { "cons.short_write_mirrors_what_went_out", test_cons_short_write_mirrors_what_went_out, false, NULL },
    { "cons.caught_note_frozen_retry_waits", test_cons_caught_note_frozen_retry_waits, false, NULL },
    { "cons.congested_write_whole_in_drain", test_cons_congested_write_whole_in_drain, false, NULL },
    { "cons.tx_unit_diag_line_atomic", test_cons_tx_unit_diag_line_atomic, false, NULL },
    { "cons.diag_line_small_buffer",   test_cons_diag_line_small_buffer,   false, NULL },
    { "cons.tx_unit_echo_atomic",      test_cons_tx_unit_echo_atomic,      false, NULL },
    { "cons.tx_unit_smp_no_tear",      test_cons_tx_unit_smp_no_tear,      false, NULL },
    { "cons.ring_claim_core_returns_holding",  test_cons_ring_claim_core_returns_holding,  false, NULL },
    { "cons.ring_claim_core_bounded_when_held", test_cons_ring_claim_core_bounded_when_held, false, NULL },
    { "cons.ring_unclaimed_on_clean_boot",     test_cons_ring_unclaimed_on_clean_boot,     false, NULL },
    { "cons.ring_fill_drain",          test_cons_ring_fill_drain,          false, NULL },
    { "cons.ring_full_refuses",        test_cons_ring_full_refuses,        false, NULL },
    { "cons.full_line_fits_ring",      test_cons_full_line_fits_ring,      false, NULL },
    { "cons.read_ends_at_its_line",    test_cons_read_ends_at_its_line,    false, NULL },
    { "cons.feed_intr_behind_refused_line", test_cons_feed_intr_behind_refused_line, false, NULL },
    { "cons.control_byte_echoes_as_caret", test_cons_control_byte_echoes_as_caret, false, NULL },
    { "cons.full_ring_never_blocks_sak", test_cons_full_ring_never_blocks_sak, false, NULL },
    { "cons.feed_write_short_on_full", test_cons_feed_write_short_on_full, false, NULL },
    { "cons.refused_byte_is_not_echoed", test_cons_refused_byte_is_not_echoed, false, NULL },
    { "cons.serial_silent_gate",       test_cons_serial_silent_gate,       false, NULL },
    { "cons.serial_silent_sak_restores", test_cons_serial_silent_sak_restores, false, NULL },
    { "cons.log_off_the_screen",       test_cons_log_off_the_screen,       false, NULL },
    { "cons.log_of_the_keeper",        test_cons_log_of_the_keeper,        false, NULL },
    { "cons.line_for_the_serial_side", test_cons_line_for_the_serial_side, false, NULL },
    { "cons.line_waits_for_its_room", test_cons_line_waits_for_its_room, false, NULL },
    { "cons.line_on_a_wire_that_stands", test_cons_line_on_a_wire_that_stands, false, NULL },
    { "cons.ring_and_record", test_cons_ring_and_record, false, NULL },
    { "cons.ring_empties_by_the_clock", test_cons_ring_empties_by_the_clock, false, NULL },
    { "cons.a_byte_left_wakes_the_clock", test_cons_a_byte_left_wakes_the_clock, false, NULL },
    { "cons.rx_side_sak_and_intr_behind_full_ring", test_cons_rx_side_sak_and_intr_behind_full_ring, false, NULL },
    { "cons.rx_side_cooked_intr_in_order", test_cons_rx_side_cooked_intr_in_order, false, NULL },
    { "cons.rx_side_cooked_typing_past_half", test_cons_rx_side_cooked_typing_past_half, false, NULL },
    { "cons.rx_side_literal_intr_stays_data", test_cons_rx_side_literal_intr_stays_data, false, NULL },
    { "cons.rx_side_full_drops_and_counts", test_cons_rx_side_full_drops_and_counts, false, NULL },
    { "cons.rx_drop_counters",         test_cons_rx_drop_counters,         false, NULL },
    { "cons.ctrlc_consumed",           test_cons_ctrlc_consumed,           false, NULL },
    { "cons.break_sets_sak",           test_cons_break_sets_sak,           false, NULL },
    { "cons.read_busy_guard",          test_cons_read_busy_guard,          false, NULL },
    { "cons.read_bad_args",            test_cons_read_bad_args,            false, NULL },
    { "cons.console_owner_intr",       test_cons_console_owner_intr,       false, NULL },
    { "proc.revoke_console_attached",  test_proc_revoke_console_attached,  false, NULL },
    { "cons.sak_revoke_regrant",       test_cons_sak_revoke_regrant,       false, NULL },
    { "cons.sak_failsafe_revoke_only", test_cons_sak_failsafe_revoke_only, false, NULL },
    { "cons.sak_idempotent_flood",     test_cons_sak_idempotent_flood,     false, NULL },
    { "cons.sak_via_console_mgr",      test_cons_sak_via_console_mgr,      false, NULL },
    { "cons.sak_does_not_terminate_trusted",
                                       test_cons_sak_does_not_terminate_trusted, false, NULL },
    { "cons.sak_attaches_from_relinquished_state",
                                       test_cons_sak_attaches_from_relinquished_state, false, NULL },
    // IM-1: the trusted EPISODE (IMPERIUM-DESIGN.md 11.3; I-27 on serial).
    { "cons.episode_requires_arm",     test_cons_episode_requires_arm,     false, NULL },
    { "cons.episode_begins_on_sak",    test_cons_episode_begins_on_sak,    false, NULL },
    { "cons.rx_side_discarded_at_begin", test_cons_rx_side_discarded_at_begin, false, NULL },
    { "cons.episode_discards_pending_input",
                                       test_cons_episode_discards_pending_input, false, NULL },
    { "cons.episode_freezes_nonattached_reader",
                                       test_cons_episode_freezes_nonattached_reader, false, NULL },
    { "cons.episode_freezes_nonattached_writer",
                                       test_cons_episode_freezes_nonattached_writer, false, NULL },
    { "cons.episode_keeps_log_lines",  test_cons_episode_keeps_log_lines,  false, NULL },
    { "cons.episode_log_line_waits_for_room",
                                       test_cons_episode_log_line_waits_for_room, false, NULL },
    { "cons.episode_cuts_no_log_line", test_cons_episode_cuts_no_log_line, false, NULL },
    { "cons.episode_keeps_a_cut_flush",
                                       test_cons_episode_keeps_a_cut_flush, false, NULL },
    { "cons.episode_kept_lines_at_a_dead_line",
                                       test_cons_episode_kept_lines_at_a_dead_line, false, NULL },
    { "cons.episode_keeper_line_waits",
                                       test_cons_episode_keeper_line_waits, false, NULL },
    { "cons.episode_freezes_feed_consctl_poll",
                                       test_cons_episode_freezes_feed_consctl_poll, false, NULL },
    { "cons.episode_frozen_poller_follows_end",
                                       test_cons_episode_frozen_poller_follows_end, false, NULL },
    { "cons.episode_prior_poller_not_woken_by_keys",
                                       test_cons_episode_prior_poller_not_woken_by_keys, false, NULL },
    { "cons.episode_end_restores",     test_cons_episode_end_restores,     false, NULL },
    { "cons.episode_repeat_sak_idempotent",
                                       test_cons_episode_repeat_sak_idempotent, false, NULL },
    { "cons.graphical_seat_gate", test_cons_graphical_seat_gate, false, NULL },
    { "cons.graphical_seat_grant_and_failure", test_cons_graphical_seat_grant_and_failure, false, NULL },
    { "cons.graphical_seat_deadline_and_death", test_cons_graphical_seat_deadline_and_death, false, NULL },
    { "cons.graphical_seat_renew", test_cons_graphical_seat_renew, false, NULL },
    { "cons.graphical_seat_episode_medium", test_cons_graphical_seat_episode_medium, false, NULL },
    { "cons.graphical_seat_service_death", test_cons_graphical_seat_service_death, false, NULL },
    { "cons.graphical_seat_service_death_grant", test_cons_graphical_seat_service_death_grant, false, NULL },
    { "cons.graphical_seat_poll", test_cons_graphical_seat_poll, false, NULL },
    { "cons.episode_gate",             test_cons_episode_gate,             false, NULL },
    { "cons.episode_relinquish_ends",  test_cons_episode_relinquish_ends,  false, NULL },
    { "cons.episode_trusted_death_ends",
                                       test_cons_episode_trusted_death_ends, false, NULL },
    { "cons.episode_saved_owner_death",
                                       test_cons_episode_saved_owner_death, false, NULL },
    { "cons.episode_mode_write_straddling_begin",
                                       test_cons_episode_mode_write_straddling_begin, false, NULL },
    { "cons.episode_forgets_what_the_feed_kept",
                                       test_cons_episode_forgets_what_the_feed_kept, false, NULL },
    { "cons.episode_feed_straddling_begin",
                                       test_cons_episode_feed_straddling_begin, false, NULL },
    { "cons.episode_repeat_sak_keeps_saved_owner",
                                       test_cons_episode_repeat_sak_keeps_saved_owner, false, NULL },
    { "cons.episode_fixture_fails_clean",
                                       test_cons_episode_fixture_fails_clean, false, NULL },
    { "proc.console_relinquish",       test_proc_console_relinquish,       false, NULL },
    { "proc.console_relinquish_other", test_proc_console_relinquish_other_owner, false, NULL },
    { "cons.console_open",             test_cons_console_open,             false, NULL },
    { "uart.rx_path_enabled",          test_uart_rx_path_enabled,          false, NULL },
    { "uart.putc_tx_bounded",          test_uart_putc_tx_bounded,          false, NULL },
    { "uart.waits_counted",            test_uart_waits_counted,            false, NULL },
    { "cons.poll_readiness",           test_cons_poll_readiness,           false, NULL },
    { "cons.poll_deferred_wake",       test_cons_poll_deferred_wake,       false, NULL },
    { "cons.mgr_hold_defers_consumption", test_cons_mgr_hold_defers_consumption, false, NULL },
    { "cons.termios_default",          test_cons_termios_default,          false, NULL },
    { "cons.cook_canonical_line",      test_cons_cook_canonical_line,      false, NULL },
    { "cons.erase_takes_a_letter",     test_cons_erase_takes_a_letter,     false, NULL },
    { "cons.cook_echo_off_no_output",  test_cons_cook_echo_off_no_output,  false, NULL },
    { "cons.cook_isig_toggle",         test_cons_cook_isig_toggle,         false, NULL },
    { "cons.cook_icrnl",               test_cons_cook_icrnl,               false, NULL },
    { "cons.cook_onlcr_output",        test_cons_cook_onlcr_output,        false, NULL },
    { "cons.consctl_parse",            test_cons_consctl_parse,            false, NULL },
    { "cons.consctl_render",           test_cons_consctl_render,           false, NULL },
    { "cons.winsize_roundtrip",        test_cons_winsize_roundtrip,        false, NULL },
    { "cons.beacon_roundtrip",         test_cons_beacon_roundtrip,         false, NULL },
    { "cons.winsize_winch_iff_changed", test_cons_winsize_winch_iff_changed, false, NULL },
    { "cons.stat_native_qid_contract", test_cons_stat_native_qid_contract, false, NULL },
    { "cons.stat_devno_full_width",    test_cons_stat_devno_full_width,    false, NULL },
    { "cons.cook_line_overflow",       test_cons_cook_line_overflow,       false, NULL },
    { "cons.cook_mode_flip_delivers", test_cons_cook_mode_flip_delivers, false, NULL },
    { "cons.cook_isig_discards_pending_line", test_cons_cook_isig_discards_pending_line, false, NULL },
    { "cons.eof_ends_a_read", test_cons_eof_ends_a_read, false, NULL },
    { "cons.eof_goes_with_line_mode", test_cons_eof_goes_with_line_mode, false, NULL },
    { "cons.eof_refused_whole", test_cons_eof_refused_whole, false, NULL },
    { "cons.eof_behind_a_full_ring", test_cons_eof_behind_a_full_ring, false, NULL },
    { "cons.eof_goes_with_its_episode", test_cons_eof_goes_with_its_episode, false, NULL },
    { "cons.eof_refused_of_the_feed", test_cons_eof_refused_of_the_feed, false, NULL },
    { "cons.eof_ends_its_own_job_only", test_cons_eof_ends_its_own_job_only, false, NULL },
    { "cons.episode_abandoned_keeps_its_keys", test_cons_episode_abandoned_keeps_its_keys, false, NULL },
    { "cons.cook_canonical_poll_edge", test_cons_cook_canonical_poll_edge, false, NULL },
    { "cons.drain_tap_mirrors_output", test_cons_drain_tap_mirrors_output, false, NULL },
    { "cons.sys_puts_uses_shared_console_path", test_cons_sys_puts_uses_shared_console_path, false, NULL },
    { "cons.sys_puts_is_the_log",      test_cons_sys_puts_is_the_log,      false, NULL },
    { "vivarium.t1_renumbers",           test_vivarium_t1_renumbers,           false, NULL },
    { "vivarium.t1_narrows_linux_widths", test_vivarium_t1_narrows_linux_widths, false, NULL },
    { "vivarium.t1_keeps_guest_registers", test_vivarium_t1_keeps_guest_registers, false, NULL },
    { "vivarium.t2_shells_narrow_linux_widths", test_vivarium_t2_shells_narrow_linux_widths, false, NULL },
    { "vivarium.rejects_are_deliberate", test_vivarium_rejects_are_deliberate, false, NULL },
    { "vivarium.unknown_forwards",       test_vivarium_unknown_forwards,       false, NULL },
    { "vivarium.git_chunk_rows",         test_vivarium_git_chunk_rows,         false, NULL },
    { "vivarium.faccessat_gate",         test_vivarium_faccessat_gate,         false, NULL },
    { "vivarium.utimensat",              test_vivarium_utimensat,              false, NULL },
    { "vivarium.fails_closed",           test_vivarium_fails_closed,           false, NULL },
    { "vivarium.no_wide_alias",          test_vivarium_no_wide_alias,          false, NULL },
    { "vivarium.openat_domain",          test_vivarium_openat_domain,          false, NULL },
    { "vivarium.openat_at_fdcwd",        test_vivarium_openat_at_fdcwd,        false, NULL },
    { "vivarium.openat_build",           test_vivarium_openat_build,           false, NULL },
    { "vivarium.stat_to_linux",          test_vivarium_stat_to_linux,          false, NULL },
    { "vivarium.fstatat_domain",         test_vivarium_fstatat_domain,         false, NULL },
    { "vivarium.mmap_domain",            test_vivarium_mmap_domain,            false, NULL },
    { "vivarium.mmap_file_domain",       test_vivarium_mmap_file_domain,       false, NULL },
    { "vivarium.mmap_fixed_domain",      test_vivarium_mmap_fixed_domain,      false, NULL },
    { "vivarium.mprotect_domain",        test_vivarium_mprotect_domain,        false, NULL },
    { "vivarium.madvise_domain",         test_vivarium_madvise_domain,         false, NULL },
    { "vivarium.nanosleep_domain",       test_vivarium_nanosleep_domain,       false, NULL },
    { "vivarium.mmap_arms_disjoint",     test_vivarium_mmap_arms_disjoint,     false, NULL },
    { "vivarium.mmap_shared_domain",     test_vivarium_mmap_shared_domain,     false, NULL },
    { "vivarium.clone_domain",           test_vivarium_clone_domain,           false, NULL },
    { "vivarium.futex_decide",           test_vivarium_futex_decide,           false, NULL },
    { "vivarium.futex_wait_time",        test_vivarium_futex_wait_time,        false, NULL },
    { "vivarium.futex_wait_cut",         test_vivarium_futex_wait_cut,         false, NULL },
    { "vivarium.wait4_domain",           test_vivarium_wait4_domain,           false, NULL },
    // #150 -- the startup batch. One test per OBLIGATION rather than one per
    // syscall: the table classification (which rows are T1 vs T2 vs ENOSYS and
    // WHY), writev's argument domain, uname's fabricated content plus its I-13
    // zero-fill, and the identity sentinel mapping.
    { "vivarium.startup_batch_rows",     test_vivarium_startup_batch_rows,     false, NULL },
    { "vivarium.writev_domain",          test_vivarium_writev_domain,          false, NULL },
    { "vivarium.fcntl_domain",           test_vivarium_fcntl_domain,           false, NULL },
    { "vivarium.fcntl_dupfd_errnos",     test_vivarium_fcntl_dupfd_errnos,     false, NULL },
    { "vivarium.fcntl_nonblock_roundtrip", test_vivarium_fcntl_nonblock_roundtrip, false, NULL },
    { "vivarium.ioctl_decide",           test_vivarium_ioctl_decide,           false, NULL },
    { "vivarium.dup_arm",                test_vivarium_dup_arm,                false, NULL },
    { "vivarium.unwinds_publish_nothing",    test_vivarium_unwinds_publish_nothing,    false, NULL },
    { "vivarium.pipe2_full_table_and_failed_pipe_answer_apart", test_vivarium_pipe2_full_table_and_failed_pipe_answer_apart, false, NULL },
    { "vivarium.close_keeps_a_reserved_row", test_vivarium_close_keeps_a_reserved_row, false, NULL },
    { "vivarium.exec_drops_cloexec_sockets", test_vivarium_exec_drops_cloexec_sockets, false, NULL },
    { "vivarium.exec_sweep_prevents_fd_reuse_misroute", test_vivarium_exec_sweep_prevents_fd_reuse_misroute, false, NULL },
    { "vivarium.sigtab_fork_exec_rule",  test_vivarium_sigtab_fork_exec_rule,  false, NULL },
    { "vivarium.dup3_domain",          test_vivarium_dup3_domain,          false, NULL },
    { "vivarium.pipe2_domain",           test_vivarium_pipe2_domain,           false, NULL },
    { "vivarium.uname_fill",             test_vivarium_uname_fill,             false, NULL },
    { "vivarium.identity_map",           test_vivarium_identity_map,           false, NULL },
    { "vivarium.signal_map",             test_vivarium_signal_map,             false, NULL },
    { "vivarium.sigaction_domain",       test_vivarium_sigaction_domain,       false, NULL },
    { "vivarium.sigset_to_notemask",     test_vivarium_sigset_to_notemask,     false, NULL },
    { "vivarium.handler_mask",           test_vivarium_handler_mask,           false, NULL },
    { "vivarium.signal_exclusivity",     test_vivarium_signal_exclusivity,     false, NULL },
    { "vivarium.signote_deliverable",    test_vivarium_signote_deliverable,    false, NULL },
    { "vivarium.kill_decide",            test_vivarium_kill_decide,            false, NULL },
    { "vivarium.sigtab",                 test_vivarium_sigtab,                 false, NULL },
    { "vivarium.notemask_to_sigset",     test_vivarium_notemask_to_sigset,     false, NULL },
    { "vivarium.signote_reverse",       test_vivarium_signote_reverse,       false, NULL },
    { "vivarium.sigframe",              test_vivarium_sigframe,              false, NULL },
    { "vivarium.socket_domain",        test_vivarium_socket_domain,        false, NULL },
    { "vivarium.getsockopt_domain",    test_vivarium_getsockopt_domain,    false, NULL },
    { "vivarium.getsockopt_shell_guards_uaccess", test_vivarium_getsockopt_shell_guards_uaccess, false, NULL },
    { "vivarium.sendrecv_domain",      test_vivarium_sendrecv_domain,      false, NULL },
    { "vivarium.openat_create_domain", test_vivarium_openat_create_domain, false, NULL },
    { "vivarium.mkdirat_domain",       test_vivarium_mkdirat_domain,       false, NULL },
    { "vivarium.unlinkat_domain",      test_vivarium_unlinkat_domain,      false, NULL },
    { "vivarium.renameat_domain",      test_vivarium_renameat_domain,      false, NULL },
    { "vivarium.dirent64_encode",      test_vivarium_dirent64_encode,      false, NULL },
    { "vivarium.getdents64_guards_uaccess", test_vivarium_getdents64_guards_uaccess, false, NULL },
    { "vivarium.readv_writev_guard_iovec_array", test_vivarium_readv_writev_guard_iovec_array, false, NULL },
    { "vivarium.a_vector_is_one_transfer", test_vivarium_a_vector_is_one_transfer, false, NULL },
    { "vivarium.intr_class",            test_vivarium_intr_class,            false, NULL },
    { "vivarium.fd_is_slow_cached",     test_vivarium_fd_is_slow_cached,     false, NULL },
    { "vivarium.call_restartable", test_vivarium_call_restartable, false, NULL },
    { "vivarium.ioctl_termios_map", test_vivarium_ioctl_termios_map, false, NULL },
    { "vivarium.ioctl_grammar_roundtrip", test_vivarium_ioctl_grammar_roundtrip, false, NULL },
    { "vivarium.ioctl_dispatch_ebadf", test_vivarium_ioctl_dispatch_ebadf, false, NULL },
    { "vivarium.session_errno_remap", test_vivarium_session_errno_remap, false, NULL },
    { "vivarium.ioctl_cons_identity_and_gate", test_vivarium_ioctl_cons_identity_and_gate, false, NULL },
    { "vivarium.phenotype_decide", test_vivarium_phenotype_decide, false, NULL },
    { "vivarium.sockaddr",             test_vivarium_sockaddr,             false, NULL },
    { "vivarium.net_cmd",              test_vivarium_net_cmd,              false, NULL },
    { "vivarium.conn_n",               test_vivarium_conn_n,               false, NULL },
    { "vivarium.socktab",              test_vivarium_socktab,              false, NULL },
    { "vivarium.socktab_close_hook",   test_vivarium_socktab_close_hook,   false, NULL },
    { "vivarium.socktab_bind_fields",  test_vivarium_socktab_bind_fields,  false, NULL },
    { "vivarium.socktab_keyed_write_identity", test_vivarium_socktab_keyed_write_identity, false, NULL },
    { "vivarium.socktab_connecting",           test_vivarium_socktab_connecting,           false, NULL },
    { "vivsock.accept_wait_is_over",         test_vivsock_accept_wait_is_over,         false, NULL },
    { "vivsock.connect_tcp_holds_the_dial",  test_vivsock_connect_tcp_holds_the_dial,  false, NULL },
    { "vivsock.connect_udp_never_waits",     test_vivsock_connect_udp_never_waits,     false, NULL },
    { "vivsock.connect_keeps_a_reused_number", test_vivsock_connect_keeps_a_reused_number, false, NULL },
    { "vivsock.socket_unwind_publishes_nothing", test_vivsock_socket_unwind_publishes_nothing, false, NULL },
    { "vivsock.connect_eintr_then_retry",    test_vivsock_connect_eintr_then_retry,    false, NULL },
    { "vivsock.connect_connecting_resumes",  test_vivsock_connect_connecting_resumes,  false, NULL },
    { "vivsock.connect_failure_verdicts",    test_vivsock_connect_failure_verdicts,    false, NULL },
    { "vivsock.send_recv_finish_connect",    test_vivsock_send_recv_finish_connect,    false, NULL },
    { "vivsock.read_write_finish_connect",   test_vivsock_read_write_finish_connect,   false, NULL },
    { "vivsock.sendto_recvfrom_narrow_fd",   test_vivsock_sendto_recvfrom_narrow_fd,   false, NULL },
    { "vivsock.so_error_reports_the_dial",   test_vivsock_so_error_reports_the_dial,   false, NULL },
    { "vivsock.positioned_io_finishes_connect", test_vivsock_positioned_io_finishes_connect, false, NULL },
    { "vivsock.so_error_needs_no_descriptor", test_vivsock_so_error_needs_no_descriptor, false, NULL },
    { "vivsock.ctl_verbs_need_their_ctl",    test_vivsock_ctl_verbs_need_their_ctl,    false, NULL },
    { "vivsock.ctl_verbs_meet_a_racing_peer", test_vivsock_ctl_verbs_meet_a_racing_peer, false, NULL },
    { "vivsock.ctl_identity_travels_with_the_fd", test_vivsock_ctl_identity_travels_with_the_fd, false, NULL },
    { "vivsock.connect_finished_by_a_peer",  test_vivsock_connect_finished_by_a_peer,  false, NULL },
    { "vivsock.connect_commits_a_realiased_row", test_vivsock_connect_commits_a_realiased_row, false, NULL },
    { "vivsock.recvmsg_scatters_one_datagram", test_vivsock_recvmsg_scatters_one_datagram, false, NULL },
    { "vivarium.socktab_reset",        test_vivarium_socktab_reset,        false, NULL },
    { "vivarium.socktab_clone_into",   test_vivarium_socktab_clone_into,   false, NULL },
    { "vivarium.socktab_alias",        test_vivarium_socktab_alias,        false, NULL },
    { "vivarium.socktab_ready_cache",  test_vivarium_socktab_ready_cache,  false, NULL },
    { "vivarium.poll_translated_long_and_short", test_vivarium_poll_translated_long_and_short, false, NULL },
    { "vivarium.socktab_ready_release_paths", test_vivarium_socktab_ready_release_paths, false, NULL },
    { "vivarium.dup3_alias",           test_vivarium_dup3_alias,           false, NULL },
    { "vivarium.socktab_arm_refusals", test_vivarium_socktab_arm_refusals, false, NULL },
    { "vivarium.listen_decide",        test_vivarium_listen_decide,        false, NULL },
    { "vivarium.timespec_to_ms",       test_vivarium_timespec_to_ms,       false, NULL },
    { "vivarium.ppoll_decide",         test_vivarium_ppoll_decide,         false, NULL },
    { "vivarium.pselect6_decide",      test_vivarium_pselect6_decide,      false, NULL },
    { "vivarium.fdset_bytes",          test_vivarium_fdset_bytes,          false, NULL },
    { "vivarium.fdset_to_pollfds",     test_vivarium_fdset_to_pollfds,     false, NULL },
    { "vivarium.pollfds_to_fdset",     test_vivarium_pollfds_to_fdset,     false, NULL },
    { "vivarium.fd_freeing_rows",      test_vivarium_fd_freeing_rows_stay_unserved, false, NULL },
    { "vivarium.announce_cmd",         test_vivarium_announce_cmd,         false, NULL },
    { "vivarium.parse_ipport",         test_vivarium_parse_ipport,         false, NULL },
    { "vivarium.sockaddr_build",       test_vivarium_sockaddr_build,       false, NULL },
    { "vivarium.sockaddr_parse_any",   test_vivarium_sockaddr_parse_any,   false, NULL },
    { "cons.drain_feed_runs_discipline", test_cons_drain_feed_runs_discipline, false, NULL },
    { "cons.drain_overflow_drops_oldest", test_cons_drain_overflow_drops_oldest, false, NULL },
    { "cons.drain_close_and_reopen_epoch", test_cons_drain_close_and_reopen_epoch, false, NULL },
    { "cons.drain_poll_deferred_wake", test_cons_drain_poll_deferred_wake, false, NULL },
    { "devctl.bestiary_smoke",         test_devctl_bestiary_smoke,         false, NULL },
    { "devctl.attach_returns_dir",     test_devctl_attach_returns_dir,     false, NULL },
    { "devctl.walk_to_each_leaf",      test_devctl_walk_to_each_leaf,      false, NULL },
    { "devctl.walk_unknown_misses",    test_devctl_walk_unknown_misses,    false, NULL },
    { "devctl.read_procs_format",      test_devctl_read_procs_format,      false, NULL },
    { "devctl.procs_tables_column",    test_devctl_procs_tables_column,    false, NULL },
    { "devctl.counters_gated",         test_devctl_counters_gated,         false, NULL },
    { "devctl.procs_rows_whole",       test_devctl_procs_rows_whole,       false, NULL },
    { "devctl.procs_snapshot",          test_devctl_procs_snapshot,          false, NULL },
    { "devctl.backs_no_mapping",        test_devctl_backs_no_mapping,        false, NULL },
    { "power.words",                     test_power_words,                    false, NULL },
    { "power.slow_wire",                 test_power_slow_wire,                false, NULL },
    { "power.right",                     test_power_right,                    false, NULL },
    { "power.hangup_ends_sessions",      test_power_hangup_ends_sessions,     false, NULL },
    { "power.login_died",                test_power_login_died,               false, NULL },
    { "power.no_session_after",          test_power_no_session_after,         false, NULL },
    { "power.no_spawn_after",            test_power_no_spawn_after,           false, NULL },
    { "power.no_session_starts",         test_power_no_session_starts,        false, NULL },
    { "power.home_is_marked",            test_power_home_is_marked,           false, NULL },
    { "power.first_end_stands",          test_power_first_end_stands,         false, NULL },
    { "power.keeper",                    test_power_keeper,                   false, NULL },
    { "power.poll",                      test_power_poll,                     false, NULL },
    { "power.starting",                  test_power_starting,                 false, NULL },
    { "power.file",                      test_power_file,                     false, NULL },
    { "devctl.cpu_sources_live",       test_devctl_cpu_sources_live,       false, NULL },
    { "devctl.read_memory_format",     test_devctl_read_memory_format,     false, NULL },
    { "devctl.read_devices_format",    test_devctl_read_devices_format,    false, NULL },
    { "devctl.read_kernel_base_format",
                                       test_devctl_read_kernel_base_format, false, NULL },
    { "devctl.kernel_base_gated",      test_devctl_kernel_base_gated,      false, NULL },
    { "devctl.kstack_gated",           test_devctl_kstack_gated,           false, NULL },
    { "devctl.kstack_ends_whole",      test_devctl_kstack_ends_whole,      false, NULL },
    { "devctl.kstack_says_truncated",  test_devctl_kstack_says_truncated,  false, NULL },
    { "devctl.read_sched_format",      test_devctl_read_sched_format,      false, NULL },
    { "devctl.read_cons_format",       test_devctl_read_cons_format,       false, NULL },
    { "devctl.read_cpu_format",        test_devctl_read_cpu_format,        false, NULL },
    { "devctl.write_rejected",         test_devctl_write_rejected,         false, NULL },
    { "devctl.read_dir_returns_neg1",  test_devctl_read_dir_returns_neg1,  false, NULL },
    { "devctl.stat_native_shapes",     test_devctl_stat_native_shapes,     false, NULL },
    { "devctl.status_of_the_dead_has_its_peak", test_devctl_status_of_the_dead_has_its_peak, false, NULL },
    { "devctl.read_9p_sessions_format",
                                       test_devctl_read_9p_sessions_format, false, NULL },
    { "devdev.bestiary_smoke",         test_devdev_bestiary_smoke,         false, NULL },
    { "devdev.attach_returns_dir",     test_devdev_attach_returns_dir,     false, NULL },
    { "devdev.walk_to_each_leaf",      test_devdev_walk_to_each_leaf,      false, NULL },
    { "devdev.made_up_bytes_are_stored", test_devdev_made_up_bytes_are_stored, false, NULL },
    { "devdev.walk_unknown_misses",    test_devdev_walk_unknown_misses,    false, NULL },
    { "devdev.walk_pts_dir",           test_devdev_walk_pts_dir,           false, NULL },
    { "devdev.trivial_leaves",         test_devdev_trivial_leaves,         false, NULL },
    { "devdev.stat_native_leaves",     test_devdev_stat_native_leaves,     false, NULL },
    { "devdev.cons_gate",              test_devdev_cons_gate,              false, NULL },
    { "devdev.renderer_gate",          test_devdev_renderer_gate,          false, NULL },
    { "devdev.seat_gate", test_devdev_seat_gate, false, NULL },
    { "devdev.drain_opath_clone_no_disarm", test_devdev_drain_opath_clone_no_disarm, false, NULL },
    { "devdev.drain_walk_off_opened_dev_no_disarm", test_devdev_drain_walk_off_opened_dev_no_disarm, false, NULL },
    { "devdev.unborn_child_runs_close", test_devdev_unborn_child_runs_close, false, NULL },
    { "devdev.consctl_renderer_mint",  test_devdev_consctl_renderer_mint,  false, NULL },
    { "devdev.winsize_leaf",           test_devdev_winsize_leaf,           false, NULL },
    { "devdev.fd_devclass",            test_devdev_fd_devclass,            false, NULL },
    { "devdev.beacon_leaf",            test_devdev_beacon_leaf,            false, NULL },
    { "devhw.bestiary_smoke",          test_devhw_bestiary_smoke,          false, NULL },
    { "devhw.attach_returns_root",     test_devhw_attach_returns_root,     false, NULL },
    { "devhw.walk_node_and_prop",      test_devhw_walk_node_and_prop,      false, NULL },
    { "devhw.walk_deep_and_dotdot",    test_devhw_walk_deep_and_dotdot,    false, NULL },
    { "devhw.walk_miss",               test_devhw_walk_miss,               false, NULL },
    { "devhw.walk_reuse_nc",           test_devhw_walk_reuse_nc,           false, NULL },
    { "devhw.prop_read",               test_devhw_prop_read,               false, NULL },
    { "devhw.stat_native",             test_devhw_stat_native,             false, NULL },
    { "devhw.readdir_cookie_contract", test_devhw_readdir_cookie_contract, false, NULL },
    { "devhw.readdir_type_byte",       test_devhw_readdir_type_byte,       false, NULL },
    { "devhw.iter_api",                test_devhw_iter_api,                false, NULL },
    { "devhw.synth_pci_child",         test_devhw_synth_pci_child,         false, NULL },
    { "devhw.chosen_shows_no_seed",    test_devhw_chosen_shows_no_seed,    false, NULL },
    { "devpci.bestiary_smoke",         test_devpci_bestiary_smoke,         false, NULL },
    { "devpci.attach_root",            test_devpci_attach_root,            false, NULL },
    { "devpci.walk_read_ctl",          test_devpci_walk_read_ctl,          false, NULL },
    { "devpci.readonly",               test_devpci_readonly,               false, NULL },
    { "devpci.readdir",                test_devpci_readdir,                false, NULL },
    { "devpci.walk_reuse_nc",          test_devpci_walk_reuse_nc,          false, NULL },

    { "env.set_get",                   test_env_set_get,                   false, NULL },
    { "env.create_idempotent",         test_env_create_idempotent,         false, NULL },
    { "env.overwrite_truncate",        test_env_overwrite_truncate,        false, NULL },
    { "env.unset_monotonic",           test_env_unset_monotonic,           false, NULL },
    { "env.iter_order",                test_env_iter_order,                false, NULL },
    { "env.bounds",                    test_env_bounds,                    false, NULL },
    { "env.table_grows", test_env_table_grows, false, NULL },
    { "env.grow_after_a_peer", test_env_grow_after_a_peer, false, NULL },
    { "env.install_any_size", test_env_install_any_size, false, NULL },
    { "env.render_environ",            test_env_render_environ,            false, NULL },
    { "env.render_environ_eq_in_name", test_env_render_environ_eq_in_name, false, NULL },
    { "env.clone_deep_independent",    test_env_clone_deep_independent,    false, NULL },
    { "env.free_null_tolerant",        test_env_free_null_tolerant,        false, NULL },
    { "devenv.bestiary",               test_devenv_bestiary,               false, NULL },
    { "devenv.walk_reuse_nc",          test_devenv_walk_reuse_nc,          false, NULL },
    { "devenv.walk_read",              test_devenv_walk_read,              false, NULL },
    { "devenv.readdir_type_byte",      test_devenv_readdir_type_byte,      false, NULL },
    { "devenv.stat_native_shapes",     test_devenv_stat_native_shapes,     false, NULL },
    { "devenv.mounted_root_is_the_callers", test_devenv_mounted_root_is_the_callers, false, NULL },
    { "devenv.open_binds_opener",      test_devenv_open_binds_opener,      false, NULL },
    { "devenv.create_binds_creator",   test_devenv_create_binds_creator,   false, NULL },
    { "devenv.unopened_id_needs_its_env", test_devenv_unopened_id_needs_its_env, false, NULL },
    { "devenv.unlink_answers_its_errno", test_devenv_unlink_answers_its_errno, false, NULL },
    { "devenv.entry_backs_no_mapping", test_devenv_entry_backs_no_mapping, false, NULL },

    { "allowance.null_is_broad",            test_allowance_null_is_broad,            false, NULL },
    { "allowance.mmio_containment",         test_allowance_mmio_containment,         false, NULL },
    { "allowance.irq_membership",           test_allowance_irq_membership,           false, NULL },
    { "allowance.dma_cap",                  test_allowance_dma_cap,                  false, NULL },
    { "allowance.revoked_permits_nothing",  test_allowance_revoked_permits_nothing,  false, NULL },
    { "allowance.confer_rejects_overcap",   test_allowance_confer_rejects_overcap,   false, NULL },
    { "allowance.handle_alloc_broad",       test_allowance_handle_alloc_broad,       false, NULL },
    { "allowance.handle_alloc_revoked_aborts", test_allowance_handle_alloc_revoked_aborts, false, NULL },
    { "allowance.handle_alloc_full_is_not_revoked", test_allowance_handle_alloc_full_is_not_revoked, false, NULL },
    { "allowance.clone_inherit",            test_allowance_clone_inherit,            false, NULL },
    { "allowance.free_null_tolerant",       test_allowance_free_null_tolerant,       false, NULL },
    { "allowance.pci_membership",           test_allowance_pci_membership,           false, NULL },
    { "allowance.pci_claim_handler_gate",   test_allowance_pci_claim_handler_gate,   false, NULL },
    { "allowance.pci_irq_create_refuses_by_name", test_allowance_pci_irq_create_refuses_by_name, false, NULL },
    { "allowance.pci_irq_create_revoke_at_commit_is_eacces",
                                       test_allowance_pci_irq_create_revoke_at_commit_is_eacces, false, NULL },
    { "allowance.mmio_create_refusals_are_eacces",
                                       test_allowance_mmio_create_refusals_are_eacces, false, NULL },
    { "allowance.mmio_create_empty_range_is_einval",
                                       test_allowance_mmio_create_empty_range_is_einval, false, NULL },
    { "allowance.irq_create_refusals_are_eacces",
                                       test_allowance_irq_create_refusals_are_eacces, false, NULL },
    { "allowance.dma_create_refusals_are_eacces",
                                       test_allowance_dma_create_refusals_are_eacces, false, NULL },
    { "allowance.dma_handle_pays_retention", test_allowance_dma_handle_pays_retention, false, NULL },
    { "allowance.dma_create_weave_refusals_are_eacces",
                                       test_allowance_dma_create_weave_refusals_are_eacces, false, NULL },
    { "allowance.dma_create_gpu_bo_refusals_are_eacces",
                                       test_allowance_dma_create_gpu_bo_refusals_are_eacces, false, NULL },
    { "allowance.pci_claim_refusals_are_eacces",
                                       test_allowance_pci_claim_refusals_are_eacces, false, NULL },
    { "allowance.confer_within_parent",     test_allowance_confer_within_parent,     false, NULL },
    { "allowance.revoke_on_group_terminate", test_allowance_revoke_on_group_terminate, false, NULL },
    { "allowance.narrowed_proc_cannot_spawn", test_allowance_narrowed_proc_cannot_spawn, false, NULL },

    { "cpio.is_valid_recognizes_magic",
                                       test_cpio_is_valid_recognizes_magic, false, NULL },
    { "cpio.iter_empty_archive",       test_cpio_iter_empty_archive,       false, NULL },
    { "cpio.iter_single_entry",        test_cpio_iter_single_entry,        false, NULL },
    { "cpio.iter_two_entries",         test_cpio_iter_two_entries,         false, NULL },
    { "cpio.iter_rejects_truncated",   test_cpio_iter_rejects_truncated,   false, NULL },
    { "cpio.iter_rejects_bad_magic",   test_cpio_iter_rejects_bad_magic,   false, NULL },
    { "cpio.count_matches",            test_cpio_count_matches,            false, NULL },
    { "devramfs.bestiary_smoke",       test_devramfs_bestiary_smoke,       false, NULL },
    { "devramfs.initialized_with_files",
                                       test_devramfs_initialized_with_files, false, NULL },
    { "devramfs.attach_returns_dir",   test_devramfs_attach_returns_dir,   false, NULL },
    { "devramfs.walk_to_welcome",      test_devramfs_walk_to_welcome,      false, NULL },
    { "devramfs.walk_unknown_misses",  test_devramfs_walk_unknown_misses,  false, NULL },
    { "devramfs.read_welcome",         test_devramfs_read_welcome,         false, NULL },
    { "devramfs.read_version",         test_devramfs_read_version,         false, NULL },
    { "devramfs.read_partial_offset",  test_devramfs_read_partial_offset,  false, NULL },
    { "devramfs.read_dir_returns_neg1",
                                       test_devramfs_read_dir_returns_neg1, false, NULL },
    { "devramfs.stat_native_system_owned",
                                       test_devramfs_stat_native_system_owned, false, NULL },
    { "spoor.stat_native_stamps_devno",
                                       test_spoor_stat_native_stamps_devno, false, NULL },
    { "devramfs.write_rejected",       test_devramfs_write_rejected,       false, NULL },
    { "devramfs.readdir_enumerates_root",
                                       test_devramfs_readdir_enumerates_root, false, NULL },
    { "devramfs.readdir_type_byte",    test_devramfs_readdir_type_byte,    false, NULL },
    { "devramfs.readdir_file_returns_neg1",
                                       test_devramfs_readdir_file_returns_neg1, false, NULL },
    { "devramfs.readdir_buffer_too_small_errs",
                                       test_devramfs_readdir_buffer_too_small_errs, false, NULL },
    { "devramfs.readdir_synth_dir_empty",
                                       test_devramfs_readdir_synth_dir_empty, false, NULL },
    { "devramfs.walk_attrs",           test_devramfs_walk_attrs,           false, NULL },
    { "devramfs.readdir_paginates_no_dup_no_skip",
                                       test_devramfs_readdir_paginates_no_dup_no_skip, false, NULL },
    { "devramfs.tree_walk_and_dotdot", test_devramfs_tree_walk_and_dotdot, false, NULL },
    { "devramfs.tree_readdir_per_directory",
                                       test_devramfs_tree_readdir_per_directory, false, NULL },
    { "devramfs.tree_stat_read_lookup",
                                       test_devramfs_tree_stat_read_lookup, false, NULL },
    { "devramfs.tree_load_refusals",   test_devramfs_tree_load_refusals,   false, NULL },
    { "devramfs.tree_truncates_at_cap",
                                       test_devramfs_tree_truncates_at_cap, false, NULL },
    { "devramfs.load_complete",        test_devramfs_load_complete,        false, NULL },
    { "devramfs.live_lib_when_prover_ships",
                                       test_devramfs_live_lib_when_prover_ships, false, NULL },
    { "devramfs.live_bin_holds_the_programs",
                                       test_devramfs_live_bin_holds_the_programs, false, NULL },
    { "devsrv.registered",             test_devsrv_registered,             false, NULL },
    { "devsrv.open_root_dir",          test_devsrv_open_root_dir,          false, NULL },
    { "devsrv.stat_native_root",       test_devsrv_stat_native_root,       false, NULL },
    { "devsrv.post_gate",              test_devsrv_post_gate,              false, NULL },
    { "devsrv.cap_post_bounds", test_devsrv_cap_post_bounds, false, NULL },
    { "devsrv.accept_lifetime", test_devsrv_accept_lifetime, false, NULL },
    { "devsrv.listener_is_a_socket", test_devsrv_listener_is_a_socket, false, NULL },
    { "devsrv.listener_nowait", test_devsrv_listener_nowait, false, NULL },
    { "devsrv.post_basic",             test_devsrv_post_basic,             false, NULL },
    { "devsrv.tombstone",              test_devsrv_tombstone,              false, NULL },
    { "devsrv.registry_full",          test_devsrv_registry_full,          false, NULL },
    { "devsrv.registry_full_tombstone_rebinds", test_devsrv_registry_full_tombstone_rebinds, false, NULL },
    { "devsrv.post_rollback",          test_devsrv_post_rollback,          false, NULL },
    { "devsrv.post_grows_the_table",   test_devsrv_post_grows_the_table,   false, NULL },
    { "devsrv.registry_lifecycle",     test_devsrv_registry_lifecycle,     false, NULL },
    { "devsrv.svc_ref_holds_registry", test_devsrv_svc_ref_holds_registry, false, NULL },
    { "devsrv.post_listener",          test_devsrv_post_listener,          false, NULL },
    { "devsrv.service_keys_distinct",  test_devsrv_service_keys_distinct,  false, NULL },
    { "devcap.registered",             test_devcap_registered,             false, NULL },
    { "devcap.walk_grant_use",         test_devcap_walk_grant_use,         false, NULL },
    { "devcap.walk_unknown",           test_devcap_walk_unknown,           false, NULL },
    { "devcap.open_writeonly",         test_devcap_open_writeonly,         false, NULL },
    { "devcap.grant_gate_no_cap",      test_devcap_grant_gate_no_cap,      false, NULL },
    { "devcap.grant_gate_bad_args",    test_devcap_grant_gate_bad_args,    false, NULL },
    { "devcap.grant_replace",          test_devcap_grant_replace,          false, NULL },
    { "devcap.grants_do_not_compete",  test_devcap_grants_do_not_compete,  false, NULL },
    { "devcap.grant_needs_a_living_target", test_devcap_grant_needs_a_living_target, false, NULL },
    { "devcap.grant_expires",          test_devcap_grant_expires,          false, NULL },
    { "devcap.grant_stays_with_its_proc", test_devcap_grant_stays_with_its_proc, false, NULL },
    { "devcap.use_gate_no_console",    test_devcap_use_gate_no_console,    false, NULL },
    { "devcap.use_no_pending",         test_devcap_use_no_pending,         false, NULL },
    { "devcap.use_basic",              test_devcap_use_basic,              false, NULL },
    { "devcap.taint_refuses_hostowner_redeem", test_devcap_taint_refuses_hostowner_redeem, false, NULL },
    { "devcap.use_one_shot",           test_devcap_use_one_shot,           false, NULL },
    { "devcap.use_mismatched_cap",     test_devcap_use_mismatched_cap,     false, NULL },
    { "devcap.exit_clears_grant",      test_devcap_exit_clears_grant,      false, NULL },
    { "devcap.clearance_grant_gate_no_cap",   test_devcap_clearance_grant_gate_no_cap,   false, NULL },
    { "devcap.clearance_grant_bad_args",      test_devcap_clearance_grant_bad_args,      false, NULL },
    { "devcap.clearance_redeem_basic",        test_devcap_clearance_redeem_basic,        false, NULL },
    { "devcap.clearance_audio_graph",         test_devcap_clearance_audio_graph,         false, NULL },
    { "devcap.imperium_grant_gate_and_bounds", test_devcap_imperium_grant_gate_and_bounds, false, NULL },
    { "devcap.imperium_redeem_propagating",   test_devcap_imperium_redeem_propagating,   false, NULL },
    { "devcap.imperium_nest_refused",         test_devcap_imperium_nest_refused,         false, NULL },
    { "devcap.further_redeem_keeps_scope",    test_devcap_further_redeem_keeps_scope,    false, NULL },
    { "devcap.clearance_self_restriction",    test_devcap_clearance_self_restriction,    false, NULL },
    { "devcap.clearance_redeem_beyond_grant", test_devcap_clearance_redeem_beyond_grant, false, NULL },
    { "devcap.clearance_one_shot",            test_devcap_clearance_one_shot,            false, NULL },
    { "devcap.clearance_cross_stripes",       test_devcap_clearance_cross_stripes,       false, NULL },
    { "devcap.clearance_valid_until",         test_devcap_clearance_valid_until,         false, NULL },
    { "devcap.clearance_kind_isolation",      test_devcap_clearance_kind_isolation,      false, NULL },
    { "srvconn.create_destroy",        test_srvconn_create_destroy,        false, NULL },
    { "srvconn.roundtrip",             test_srvconn_roundtrip,             false, NULL },
    { "srvconn.nonblocking_backpressure", test_srvconn_nonblocking_backpressure, false, NULL },
    { "srvconn.ring_capacity",         test_srvconn_ring_capacity,         false, NULL },
    { "srvconn.recv_blocks_then_wakes",
                                       test_srvconn_recv_blocks_then_wakes,
                                                                           false, NULL },
    { "srvconn.server_send_blocks_then_drain_wakes",
                                       test_srvconn_server_send_blocks_then_drain_wakes,
                                                                           false, NULL },
    { "srvconn.bulk_ring_class",       test_srvconn_bulk_ring_class,       false, NULL },
    { "srvconn.ctl_counters",          test_srvconn_ctl_counters,          false, NULL },
    { "srvconn.role_park_second_writer",
                                       test_srvconn_role_park_second_writer,
                                                                           false, NULL },
    { "srvconn.role_park_second_reader",
                                       test_srvconn_role_park_second_reader,
                                                                           false, NULL },
    { "srvconn.role_timeout_keeps_the_holders_role",
                                       test_srvconn_role_timeout_keeps_the_holders_role,
                                                                           false, NULL },
    { "srvconn.client_send_blocking_backpressure",
                                       test_srvconn_client_send_blocking_backpressure,
                                                                           false, NULL },
    { "srvconn.a_blocking_read_wakes_a_blocked_client",
                                       test_srvconn_a_blocking_read_wakes_a_blocked_client,
                                                                           false, NULL },
    { "srvconn.client_send_blocking_poll_edge",
                                       test_srvconn_client_send_blocking_poll_edge,
                                                                           false, NULL },
    { "srvconn.recv_deadline_timeout",
                                       test_srvconn_recv_deadline_timeout, false, NULL },
    { "srvconn.each_move_tells_the_pollers", test_srvconn_each_move_tells_the_pollers, false, NULL },
    { "srvconn.what_ends_a_clients_write", test_srvconn_what_ends_a_clients_write, false, NULL },
    { "srvconn.a_try_wakes_a_blocked_reader", test_srvconn_a_try_wakes_a_blocked_reader, false, NULL },
    { "srvconn.teardown_eofs",         test_srvconn_teardown_eofs,         false, NULL },
    { "srvconn.teardown_wakes_blocked",
                                       test_srvconn_teardown_wakes_blocked,
                                                                           false, NULL },
    { "devsrv.walk_service",           test_devsrv_walk_service,           false, NULL },
    { "devsrv.open_connect_byte",      test_devsrv_open_connect_byte,      false, NULL },
    { "devsrv.conn_ends",              test_devsrv_conn_ends,              false, NULL },
    { "devsrv.srv_connect_gate_decides", test_devsrv_srv_connect_gate_decides, false, NULL },
    { "devsrv.srv_connect_gate",       test_devsrv_srv_connect_gate,       false, NULL },
    { "devsrv.open_says_no_memory",    test_devsrv_open_says_no_memory,    false, NULL },
    { "devsrv.kernel_attached_io_refused",
                                       test_devsrv_kernel_attached_io_refused, false, NULL },
    { "devsrv.kernel_attached_server_close_eofs",
                                       test_devsrv_kernel_attached_server_close_eofs, false, NULL },
    { "devsrv.kernel_attach_ends_a_parked_write",
                                       test_devsrv_kernel_attach_ends_a_parked_write, false, NULL },
    { "devsrv.kernel_attach_ends_a_parked_read",
                                       test_devsrv_kernel_attach_ends_a_parked_read, false, NULL },
    { "devsrv.kernel_attach_refuses_ops_past_the_entry_check",
                                       test_devsrv_kernel_attach_refuses_ops_past_the_entry_check, false, NULL },
    { "devsrv.kernel_attach_never_queues_el0_behind_the_kernel_reader",
                                       test_devsrv_kernel_attach_never_queues_el0_behind_the_kernel_reader, false, NULL },
    { "devsrv.kernel_attach_wakes_the_client_pollers",
                                       test_devsrv_kernel_attach_wakes_the_client_pollers, false, NULL },
    { "devsrv.kernel_attach_ends_el0_role_waits",
                                       test_devsrv_kernel_attach_ends_el0_role_waits, false, NULL },
    { "devsrv.kernel_attach_answers_a_poll_registering_after_it",
                                       test_devsrv_kernel_attach_answers_a_poll_registering_after_it, false, NULL },
    { "devsrv.accept_immediate",       test_devsrv_accept_immediate,       false, NULL },
    { "devsrv.accept_blocks_then_wakes",
                                       test_devsrv_accept_blocks_then_wakes,
                                                                           false, NULL },
    { "devsrv.conn_io",                test_devsrv_conn_io,                false, NULL },
    { "devsrv.conn_release",           test_devsrv_conn_release,           false, NULL },
    { "devsrv.poster_exit_drains_backlog",
                                       test_devsrv_poster_exit_drains_backlog,
                                                                           false, NULL },
    { "devsrv.srv_peer_identity",      test_devsrv_srv_peer_identity,      false, NULL },
    { "devsrv.srv_peer_dead_peer",     test_devsrv_srv_peer_dead_peer,     false, NULL },
    { "devsrv.srv_peer_renderer_flag", test_devsrv_srv_peer_renderer_flag, false, NULL },
    { "devsrv.srv_peer_gate",          test_devsrv_srv_peer_gate,          false, NULL },
    { "devsrv.srv_peer_child",         test_devsrv_srv_peer_child,         false, NULL },
    { "devsrv.srv_peer_child_gate",    test_devsrv_srv_peer_child_gate,    false, NULL },
    { "devsrv.srv_peer_record_whole",  test_devsrv_srv_peer_record_whole,  false, NULL },
    { "devsrv.srv_peer_bad_args",      test_devsrv_srv_peer_bad_args,      false, NULL },
    { "devsrv.seat_import_gates",      test_devsrv_seat_import_gates,      false, NULL },
    { "devsrv.vouchers_cross_a_connection", test_devsrv_vouchers_cross_a_connection, false, NULL },
    { "devsrv.vouchers_end_with_their_maker", test_devsrv_vouchers_end_with_their_maker, false, NULL },
    { "devsrv.a_buffer_is_paid_for_until_its_last_holder_goes", test_devsrv_a_buffer_is_paid_for_until_its_last_holder_goes, false, NULL },
    { "devsrv.a_thousand_rounds_leave_nothing", test_devsrv_a_thousand_rounds_leave_nothing, false, NULL },
    { "srv_again.a_path_finds_the_new_server",
                                       test_srv_again_a_path_finds_the_new_server,
                                                                           false, NULL },
    { "srv_again.a_second_death_makes_a_third_session",
                                       test_srv_again_a_second_death_makes_a_third_session,
                                                                           false, NULL },
    { "srv_again.only_a_dead_root_asks",
                                       test_srv_again_only_a_dead_root_asks,
                                                                           false, NULL },
    { "srv_again.another_kind_of_post_is_refused",
                                       test_srv_again_another_kind_of_post_is_refused,
                                                                           false, NULL },
    { "srv_again.a_mount_upon_a_mount_is_followed",
                                       test_srv_again_a_mount_upon_a_mount_is_followed,
                                                                           false, NULL },
    { "srv_again.a_ring_through_the_newer_tree_is_refused",
                                       test_srv_again_a_ring_through_the_newer_tree_is_refused,
                                                                           false, NULL },
    { "srv_again.a_root_swap_keeps_the_newer_tree",
                                       test_srv_again_a_root_swap_keeps_the_newer_tree,
                                                                           false, NULL },
    { "srv_again.two_paths_make_one_session",
                                       test_srv_again_two_paths_make_one_session,
                                                                           false, NULL },
    { "srv_again.a_lost_opening_passes_the_turn",
                                       test_srv_again_a_lost_opening_passes_the_turn,
                                                                           false, NULL },
    { "srv_again.a_time_limit_is_sat_through_once",
                                       test_srv_again_a_time_limit_is_sat_through_once,
                                                                           false, NULL },
    { "srv_again.a_full_queue_keeps_a_place",
                                       test_srv_again_a_full_queue_keeps_a_place,
                                                                           false, NULL },
    { "srv_again.the_first_opener_pays",
                                       test_srv_again_the_first_opener_pays,
                                                                           false, NULL },
    { "srv_again.no_room_is_no_connection", test_srv_again_no_room_is_no_connection, false, NULL },
    { "srv_again.a_failed_opening_costs_nothing",
                                       test_srv_again_a_failed_opening_costs_nothing,
                                       false, NULL },
    { "srv_again.only_the_same_server_takes_the_place",
                                       test_srv_again_only_the_same_server_takes_the_place,
                                                                           false, NULL },
    { "srv_again.a_stopped_opener_passes_the_turn",
                                       test_srv_again_a_stopped_opener_passes_the_turn,
                                                                           false, NULL },
    { "srv_again.a_server_does_not_wait_for_itself",
                                       test_srv_again_a_server_does_not_wait_for_itself,
                                                                           false, NULL },
    { "srv_again.a_covered_directory_stays_covered",
                                       test_srv_again_a_covered_directory_stays_covered,
                                                                           false, NULL },
    { "srv_again.the_entry_takes_the_new_source",
                                       test_srv_again_the_entry_takes_the_new_source,
                                                                           false, NULL },
    { "srv_client.no_per_proc_cap",
                                       test_srv_client_no_per_proc_cap,
                                                                           false, NULL },
    { "srv_client.byte_mode_propagates_to_conn",
                                       test_srv_client_byte_mode_propagates_to_conn,
                                                                           false, NULL },
    { "srv_client.byte_mode_conn_dispatch",
                                       test_srv_client_byte_mode_conn_dispatch,
                                                                           false, NULL },
    { "srv_client.byte_mode_mode_change_rebind_refused",
                                       test_srv_client_byte_mode_mode_change_rebind_refused,
                                                                           false, NULL },
    { "srv_client.byte_mode_server_recv_blocking_eof",
                                       test_srv_client_byte_mode_server_recv_blocking_eof,
                                                                           false, NULL },
    { "srv_client.cape_post",          test_srv_client_cape_post,          false, NULL },
    { "srv_client.cape_admission",     test_srv_client_cape_admission,     false, NULL },
    { "srv_client.cape_post_syscall",  test_srv_client_cape_post_syscall,  false, NULL },
    { "srv_client.remote_admission",   test_srv_client_remote_admission,   false, NULL },
    { "srv_client.remote_post",        test_srv_client_remote_post,        false, NULL },
    { "srv_client.remote_recycle",     test_srv_client_remote_recycle,     false, NULL },
    { "srv_client.remote_post_syscall", test_srv_client_remote_post_syscall, false, NULL },
    { "virtio.mmio_probe",             test_virtio_mmio_probe,             false, NULL },
    { "virtio.magic_value",            test_virtio_magic_value,            false, NULL },
    { "virtio.version_modern",         test_virtio_version_modern,         false, NULL },
    { "virtio.rng_present",            test_virtio_rng_present,            false, NULL },
    { "virtio.negotiate_features_smoke",
                                       test_virtio_negotiate_features_smoke, false, NULL },
    { "virtio.virtqueue_alloc_destroy",
                                       test_virtio_virtqueue_alloc_destroy, false, NULL },
    { "virtio.find_by_device_id",      test_virtio_find_by_device_id,      false, NULL },
    { "virtio.reset_in_range_no_match", test_virtio_reset_in_range_no_match, false, NULL },
    { "virtio.vq_size_for",            test_virtio_vq_size_for,            false, NULL },
    { "virtio.proc_death_quiesces_device",
                                       test_virtio_proc_death_quiesces_device, false, NULL },
    { "virtio.proc_death_quiesces_vma_only_device",
                                       test_virtio_proc_death_quiesces_vma_only_device, false, NULL },
    { "virtio.exec_quiesces_devices",
                                       test_virtio_exec_quiesces_devices, false, NULL },
    { "virtio.last_unref_quiesces_mapped_device",
                                       test_virtio_last_unref_quiesces_mapped_device, false, NULL },
    { "irqfwd.create_destroy",         test_irqfwd_create_destroy,         false, NULL },
    { "irqfwd.refcount_lifecycle",     test_irqfwd_refcount_lifecycle,     false, NULL },
    { "irqfwd.wait_wakes_on_sgi",      test_irqfwd_wait_wakes_on_sgi,      false, NULL },
    { "irqfwd.collapses_concurrent_fires",
                                       test_irqfwd_collapses_concurrent_fires, false, NULL },
    { "irqfwd.second_waiter_refused",  test_irqfwd_second_waiter_refused,  false, NULL },
    { "irqfwd.detached_dispatch", test_irqfwd_detached_dispatch, false, NULL },
    { "irqfwd.a_fire_wakes_the_sleeper", test_irqfwd_a_fire_wakes_the_sleeper, false, NULL },
    { "irqfwd.level_mask_ack",         test_irqfwd_level_mask_ack,         false, NULL },
    { "irqfwd.level_line_opens_over_nothing",
                                       test_irqfwd_level_line_opens_over_nothing, false, NULL },
    { "irqfwd.wait_timeout",           test_irqfwd_wait_timeout,           false, NULL },
    { "irqfwd.line_as_the_tree_says",  test_irqfwd_line_as_the_tree_says,  false, NULL },
    { "irqfwd.refuses_what_the_tree_leaves_open",
                                       test_irqfwd_refuses_what_the_tree_leaves_open, false, NULL },
    { "irqfwd.device_that_goes_on_asking",
                                       test_irqfwd_device_that_goes_on_asking, false, NULL },
    { "virtio_pci.init_called",        test_virtio_pci_init_called,        false, NULL },
    { "virtio_pci.count_within_bound", test_virtio_pci_count_within_bound, false, NULL },
    { "virtio_pci.devices_have_vendor",
                                       test_virtio_pci_devices_have_vendor, false, NULL },
    { "virtio_pci.devices_have_cfg",   test_virtio_pci_devices_have_cfg,   false, NULL },
    { "virtio_pci.find_rng",           test_virtio_pci_find_rng,           false, NULL },
    { "virtio_pci.find_unknown_returns_null",
                                       test_virtio_pci_find_unknown_returns_null, false, NULL },
    { "virtio_pci.cfg_read_bounds",    test_virtio_pci_cfg_read_bounds,    false, NULL },
    { "virtio_pci.cfg_write_bounds",   test_virtio_pci_cfg_write_bounds,   false, NULL },
    { "pci.bar_decode_size",           test_pci_bar_decode_size,           false, NULL },
    { "pci.bar_claim_errno",           test_pci_bar_claim_errno,           false, NULL },
    { "pci.walk_caps_hostile",         test_pci_walk_caps_hostile,         false, NULL },
    { "pci.mapping_holds_function",   test_pci_mapping_holds_function,   false, NULL },
    { "pci.msix_failures", test_pci_msix_failures, false, NULL },
    { "pci.msix_rng", test_pci_msix_rng, false, NULL },
    { "pci.restart_placement", test_pci_restart_placement, false, NULL },
    { "pci.msi_allocator", test_pci_msi_allocator, false, NULL },
    { "pci.intx_recovery", test_pci_intx_recovery, false, NULL },
    { "pci.intx_close_dispatch", test_pci_intx_close_dispatch, false, NULL },
    { "pci.irq_poll", test_pci_irq_poll, false, NULL },
    { "pci.irq_wakes_the_sleeper", test_pci_irq_wakes_the_sleeper, false, NULL },
    { "pci.shared_irq_tickets",        test_pci_irq_shared_tickets,        false, NULL },
    { "pci.msix_windows",             test_pci_msix_windows,             false, NULL },
    { "pci.walk_caps_shm",             test_pci_walk_caps_shm,             false, NULL },
    { "pci.claim_rng",                 test_pci_claim_rng,                 false, NULL },
    { "pci.claims_left_are_given_back", test_pci_claims_left_are_given_back, false, NULL },
    { "pci.claim_unknown",             test_pci_claim_unknown,             false, NULL },
    { "pci.claim_exclusive",           test_pci_claim_exclusive,           false, NULL },
    { "pci.unref_releases_bars",       test_pci_unref_releases_bars,       false, NULL },
    { "pci.live_count_balances",       test_pci_live_count_balances,       false, NULL },
    { "pci.syscall_reject",            test_pci_syscall_reject,            false, NULL },
    { "pci.syscall_claim_info",        test_pci_syscall_claim_info,        false, NULL },
    { "pci.claim_nth",                 test_pci_claim_nth,                 false, NULL },
    { "pci.control_blocks_inside_a_page", test_pci_control_blocks_inside_a_page, false, NULL },
    { "userspace.first_iteration",     test_userspace_first_iteration,     false, NULL },
    { "userspace.second_iteration",    test_userspace_second_iteration,    false, NULL },
    { "userspace.ramfs_hello",         test_userspace_ramfs_hello,         false, NULL },
    { "userspace.ramfs_hello_rs",      test_userspace_ramfs_hello_rs,      false, NULL },
    { "userspace.mmio_probe_rfork_with_caps",
                                       test_mmio_probe_rfork_with_caps,    false, NULL },
    { "userspace.irq_probe_rfork_with_caps",
                                       test_irq_probe_rfork_with_caps,     false, NULL },
    { "userspace.virtio_blk_probe_rfork_with_caps",
                                       test_virtio_blk_probe_rfork_with_caps,
                                                                           false, NULL },
    { "userspace.virtio_blk_rw_rfork_with_caps",
                                       test_virtio_blk_rw_rfork_with_caps, false, NULL },
    { "userspace.virtio_net_probe_rfork_with_caps",
                                       test_virtio_net_probe_rfork_with_caps,
                                                                           false, NULL },
    { "userspace.virtio_net_arp_rfork_with_caps",
                                       test_virtio_net_arp_rfork_with_caps,
                                                                           false, NULL },
    { "userspace.virtio_net_loop_rfork_with_caps",
                                       test_virtio_net_loop_rfork_with_caps,
                                                                           false, NULL },
    { "userspace.virtio_input_probe_rfork_with_caps",
                                       test_virtio_input_probe_rfork_with_caps,
                                                                           false, NULL },
    { "userspace.virtio_gpu_probe_rfork_with_caps",
                                       test_virtio_gpu_probe_rfork_with_caps,
                                                                           false, NULL },
    { "userspace.driver_crash_recovery",
                                       test_driver_crash_recovery,         false, NULL },
    { "9p_wire.primitives_round_trip", test_9p_wire_primitives_round_trip, false, NULL },
    { "9p_wire.primitives_overflow",   test_9p_wire_primitives_overflow,   false, NULL },
    { "9p_wire.str_round_trip",        test_9p_wire_str_round_trip,        false, NULL },
    { "9p_wire.pack_str_overflow",     test_9p_wire_pack_str_overflow,     false, NULL },
    { "9p_wire.qid_round_trip",        test_9p_wire_qid_round_trip,        false, NULL },
    { "9p_wire.header_peek",           test_9p_wire_header_peek,           false, NULL },
    { "9p_wire.tversion_round_trip",   test_9p_wire_tversion_round_trip,   false, NULL },
    { "9p_wire.tattach_round_trip",    test_9p_wire_tattach_round_trip,    false, NULL },
    { "9p_wire.twalk_round_trip",      test_9p_wire_twalk_round_trip,      false, NULL },
    { "9p_wire.twalk_zero_names_clone",test_9p_wire_twalk_zero_names_clone,false, NULL },
    { "9p_wire.tclunk_round_trip",     test_9p_wire_tclunk_round_trip,     false, NULL },
    { "9p_wire.tflush_round_trip",     test_9p_wire_tflush_round_trip,     false, NULL },
    { "9p_wire.tweft_round_trip",      test_9p_wire_tweft_round_trip,      false, NULL },
    { "9p_wire.tweftio_round_trip",    test_9p_wire_tweftio_round_trip,    false, NULL },
    { "9p_wire.twalkgetattr_round_trip", test_9p_wire_twalkgetattr_round_trip, false, NULL },
    { "9p_wire.rlerror_parse",         test_9p_wire_rlerror_parse,         false, NULL },
    { "9p_wire.rmsg_size_mismatch_rejected",
                                       test_9p_wire_rmsg_size_mismatch_rejected,
                                                                           false, NULL },
    { "9p_wire.rmsg_wrong_type_rejected",
                                       test_9p_wire_rmsg_wrong_type_rejected,
                                                                           false, NULL },
    { "9p_wire.rwalk_count_cap_enforced",
                                       test_9p_wire_rwalk_count_cap_enforced,
                                                                           false, NULL },
    { "9p_wire.tlopen_round_trip",     test_9p_wire_tlopen_round_trip,     false, NULL },
    { "9p_wire.tlcreate_round_trip",   test_9p_wire_tlcreate_round_trip,   false, NULL },
    { "9p_wire.tread_round_trip",      test_9p_wire_tread_round_trip,      false, NULL },
    { "9p_wire.twrite_round_trip",     test_9p_wire_twrite_round_trip,     false, NULL },
    { "9p_wire.rread_data_cap_enforced",
                                       test_9p_wire_rread_data_cap_enforced,
                                                                           false, NULL },
    { "9p_wire.rread_size_mismatch_rejected",
                                       test_9p_wire_rread_size_mismatch_rejected,
                                                                           false, NULL },
    { "9p_wire.rlopen_vs_rlcreate_type_strict",
                                       test_9p_wire_rlopen_vs_rlcreate_type_strict,
                                                                           false, NULL },
    { "9p_wire.tgetattr_round_trip",   test_9p_wire_tgetattr_round_trip,   false, NULL },
    { "9p_wire.tsetattr_round_trip",   test_9p_wire_tsetattr_round_trip,   false, NULL },
    { "9p_wire.treaddir_round_trip",   test_9p_wire_treaddir_round_trip,   false, NULL },
    { "9p_wire.dirent_unpack",         test_9p_wire_dirent_unpack,         false, NULL },
    { "9p_wire.tstatfs_round_trip",    test_9p_wire_tstatfs_round_trip,    false, NULL },
    { "9p_wire.tfsync_round_trip",     test_9p_wire_tfsync_round_trip,     false, NULL },
    { "9p_wire.tlock_round_trip",      test_9p_wire_tlock_round_trip,      false, NULL },
    { "9p_wire.tgetlock_round_trip",   test_9p_wire_tgetlock_round_trip,   false, NULL },
    { "9p_wire.rreaddir_data_cap_enforced",
                                       test_9p_wire_rreaddir_data_cap_enforced,
                                                                           false, NULL },
    { "9p_wire.tsymlink_round_trip",   test_9p_wire_tsymlink_round_trip,   false, NULL },
    { "9p_wire.tmknod_round_trip",     test_9p_wire_tmknod_round_trip,     false, NULL },
    { "9p_wire.trename_round_trip",    test_9p_wire_trename_round_trip,    false, NULL },
    { "9p_wire.treadlink_round_trip",  test_9p_wire_treadlink_round_trip,  false, NULL },
    { "9p_wire.tlink_round_trip",      test_9p_wire_tlink_round_trip,      false, NULL },
    { "9p_wire.tmkdir_round_trip",     test_9p_wire_tmkdir_round_trip,     false, NULL },
    { "9p_wire.trenameat_round_trip",  test_9p_wire_trenameat_round_trip,  false, NULL },
    { "9p_wire.tunlinkat_round_trip",  test_9p_wire_tunlinkat_round_trip,  false, NULL },
    { "9p_session.init_destroy",       test_9p_session_init_destroy,       false, NULL },
    { "9p_session.mutates_mark", test_9p_session_mutates_mark, false, NULL },
    { "9p_session.mutates_kinds", test_9p_session_mutates_kinds, false, NULL },
    { "9p_session.walk_reply_overcount", test_9p_session_walk_reply_overcount, false, NULL },
    { "9p_session.version_handshake",  test_9p_session_version_handshake,  false, NULL },
    { "9p_session.attach_handshake",   test_9p_session_attach_handshake,   false, NULL },
    { "9p_session.walk_round_trip",    test_9p_session_walk_round_trip,    false, NULL },
    { "9p_session.walk_fid_full_no_latch", test_9p_session_walk_fid_full_no_latch, false, NULL },
    { "9p_fid_table.reuse_after_release", test_9p_fid_table_reuse_after_release, false, NULL },
    { "9p_fid_table.flushed_walk_holds_slot", test_9p_fid_table_flushed_walk_holds_slot, false, NULL },
    { "9p_fid_table.growth", test_9p_fid_table_growth, false, NULL },
    { "9p_fid_table.nomem_waits_while_owed", test_9p_fid_table_nomem_waits_while_owed, false, NULL },
    { "9p_fid_table.reserve_boundary", test_9p_fid_table_reserve_boundary, false, NULL },
    { "9p_fid_table.handover", test_9p_fid_table_handover, false, NULL },
    { "9p_fid_table.hold_slot", test_9p_fid_table_hold_slot, false, NULL },
    { "9p_session.flush_headroom_grows_table",
                                       test_9p_session_flush_headroom_grows_table, false, NULL },
    { "9p_session.tables_are_paid_for",
                                       test_9p_session_tables_are_paid_for, false, NULL },
    { "9p_session.shares_follow_the_table",
                                       test_9p_session_shares_follow_the_table, false, NULL },
    { "9p_session.own_chunks_need_no_memory",
                                       test_9p_session_own_chunks_need_no_memory, false, NULL },
    { "9p_session.a_limited_payer_is_asked_apart",
                                       test_9p_session_a_limited_payer_is_asked_apart, false, NULL },
    { "9p_session.a_limited_payer_has_its_own_chunks_first", test_9p_session_a_limited_payer_has_its_own_chunks_first, false, NULL },
    { "9p_session.tables_in_a_full_pool",
                                       test_9p_session_tables_in_a_full_pool, false, NULL },
    { "9p_session.reserved_tags_cap_the_table",
                                       test_9p_session_reserved_tags_cap_the_table, false, NULL },
    { "9p_session.reserved_tags_never_admit_notag",
                                       test_9p_session_reserved_tags_never_admit_notag, false, NULL },
    { "9p_session.sync_owner_index",   test_9p_session_sync_owner_index,   false, NULL },
    { "9p_session.clunk_retract_after_peer_fill",
                                       test_9p_session_clunk_retract_after_peer_fill, false, NULL },
    { "9p_session.flushed_walk_late_reply_binds",
                                       test_9p_session_flushed_walk_late_reply_binds, false, NULL },
    { "9p_session.flushed_reply_honoured_for_waiting_owner",
                                       test_9p_session_flushed_reply_honoured_for_waiting_owner, false, NULL },
    { "9p_session.flush_owner_waits_keeps_fid_live",
                                       test_9p_session_flush_owner_waits_keeps_fid_live, false, NULL },
    { "9p_session.flush_names_no_fid",
                                       test_9p_session_flush_names_no_fid, false, NULL },
    { "9p_session.clunk_round_trip",   test_9p_session_clunk_round_trip,   false, NULL },
    { "9p_session.clunk_send_time_unbinds",
                                       test_9p_session_clunk_send_time_unbinds,
                                                                           false, NULL },
    { "9p_session.dispatch_rlerror",   test_9p_session_dispatch_rlerror,   false, NULL },
    { "9p_session.walk_to_root_refused",
                                       test_9p_session_walk_to_root_refused,
                                                                           false, NULL },
    { "9p_session.walk_to_bound_fid_refused",
                                       test_9p_session_walk_to_bound_fid_refused,
                                                                           false, NULL },
    { "9p_session.walk_from_unbound_fid_refused",
                                       test_9p_session_walk_from_unbound_fid_refused,
                                                                           false, NULL },
    { "9p_session.clunk_root_refused", test_9p_session_clunk_root_refused, false, NULL },
    { "9p_session.clunk_with_inflight_on_fid_refused",
                                       test_9p_session_clunk_with_inflight_on_fid_refused,
                                                                           false, NULL },
    { "9p_session.fid_after_clunk_refused",
                                       test_9p_session_fid_after_clunk_refused,
                                                                           false, NULL },
    { "9p_session.dispatch_wrong_tag_rejected",
                                       test_9p_session_dispatch_wrong_tag_rejected,
                                                                           false, NULL },
    { "9p_session.dispatch_wrong_type_rejected",
                                       test_9p_session_dispatch_wrong_type_rejected,
                                                                           false, NULL },
    { "9p_session.close_with_inflight_refused",
                                       test_9p_session_close_with_inflight_refused,
                                                                           false, NULL },
    { "9p_session.state_gate_send_walk_before_open",
                                       test_9p_session_state_gate_send_walk_before_open,
                                                                           false, NULL },
    { "9p_session.lopen_round_trip",   test_9p_session_lopen_round_trip,   false, NULL },
    { "9p_session.lcreate_round_trip", test_9p_session_lcreate_round_trip, false, NULL },
    { "9p_session.read_round_trip",    test_9p_session_read_round_trip,    false, NULL },
    { "9p_session.write_round_trip",   test_9p_session_write_round_trip,   false, NULL },
    { "9p_session.lopen_with_inflight_on_fid_refused",
                                       test_9p_session_lopen_with_inflight_on_fid_refused,
                                                                           false, NULL },
    { "9p_session.read_permits_concurrent",
                                       test_9p_session_read_permits_concurrent,
                                                                           false, NULL },
    { "9p_session.io_from_unbound_fid_refused",
                                       test_9p_session_io_from_unbound_fid_refused,
                                                                           false, NULL },
    { "9p_session.io_before_open_refused",
                                       test_9p_session_io_before_open_refused,
                                                                           false, NULL },
    { "9p_session.getattr_round_trip", test_9p_session_getattr_round_trip, false, NULL },
    { "9p_session.setattr_round_trip", test_9p_session_setattr_round_trip, false, NULL },
    { "9p_session.readdir_round_trip", test_9p_session_readdir_round_trip, false, NULL },
    { "9p_session.statfs_round_trip",  test_9p_session_statfs_round_trip,  false, NULL },
    { "9p_session.weft_round_trip",    test_9p_session_weft_round_trip,    false, NULL },
    { "9p_session.weftio_round_trip",  test_9p_session_weftio_round_trip,  false, NULL },
    { "9p_session.fsync_round_trip",   test_9p_session_fsync_round_trip,   false, NULL },
    { "9p_session.setattr_with_inflight_on_fid_refused",
                                       test_9p_session_setattr_with_inflight_on_fid_refused,
                                                                           false, NULL },
    { "9p_session.getattr_permits_concurrent",
                                       test_9p_session_getattr_permits_concurrent,
                                                                           false, NULL },
    { "9p_session.meta_from_unbound_fid_refused",
                                       test_9p_session_meta_from_unbound_fid_refused,
                                                                           false, NULL },
    { "9p_session.symlink_round_trip", test_9p_session_symlink_round_trip, false, NULL },
    { "9p_session.mknod_round_trip",   test_9p_session_mknod_round_trip,   false, NULL },
    { "9p_session.rename_round_trip",  test_9p_session_rename_round_trip,  false, NULL },
    { "9p_session.readlink_round_trip",test_9p_session_readlink_round_trip,false, NULL },
    { "9p_session.link_round_trip",    test_9p_session_link_round_trip,    false, NULL },
    { "9p_session.mkdir_round_trip",   test_9p_session_mkdir_round_trip,   false, NULL },
    { "9p_session.renameat_round_trip",test_9p_session_renameat_round_trip,false, NULL },
    { "9p_session.unlinkat_round_trip",test_9p_session_unlinkat_round_trip,false, NULL },
    { "9p_session.rename_with_inflight_on_fid_refused",
                                       test_9p_session_rename_with_inflight_on_fid_refused,
                                                                           false, NULL },
    { "9p_session.unlinkat_permits_concurrent",
                                       test_9p_session_unlinkat_permits_concurrent,
                                                                           false, NULL },
    { "9p_session.mutation_from_unbound_fid_refused",
                                       test_9p_session_mutation_from_unbound_fid_refused,
                                                                           false, NULL },
    { "9p_session.flush_reclaims_both",
                                       test_9p_session_flush_reclaims_both, false, NULL },
    { "9p_session.late_reply_does_not_free_awaiting_flush",
                                       test_9p_session_late_reply_does_not_free_awaiting_flush,
                                                                           false, NULL },
    { "9p_session.retract_unsent_reclaims_tag",
                                       test_9p_session_retract_unsent_reclaims_tag, false, NULL },
    { "9p_session.flush_rollback_restores_victim",
                                       test_9p_session_flush_rollback_restores_victim, false, NULL },
    { "9p_transport.init_destroy",     test_9p_transport_init_destroy,     false, NULL },
    { "9p_transport.round_trip",       test_9p_transport_round_trip,       false, NULL },
    { "9p_transport.send_frame_size_mismatch_rejected",
                                       test_9p_transport_send_frame_size_mismatch_rejected,
                                                                           false, NULL },
    { "9p_transport.recv_frame_too_large_rejected",
                                       test_9p_transport_recv_frame_too_large_rejected,
                                                                           false, NULL },
    { "9p_transport.partial_read_aggregation",
                                       test_9p_transport_partial_read_aggregation,
                                                                           false, NULL },
    { "9p_transport.backend_error_transitions_to_error",
                                       test_9p_transport_backend_error_transitions_to_error,
                                                                           false, NULL },
    { "9p_transport.close_idempotent", test_9p_transport_close_idempotent, false, NULL },
    { "9p_transport.exchange_drives_session_handshake",
                                       test_9p_transport_exchange_drives_session_handshake,
                                                                           false, NULL },
    { "9p_transport.exchange_drives_session_walk",
                                       test_9p_transport_exchange_drives_session_walk,
                                                                           false, NULL },
    { "9p_transport.loopback_recv_ready",
                                       test_9p_transport_loopback_recv_ready,
                                                                           false, NULL },
    { "9p_client.init_destroy",        test_9p_client_init_destroy,        false, NULL },
    { "9p_client.handshake",           test_9p_client_handshake,           false, NULL },
    { "9p_client.walk_and_clunk",      test_9p_client_walk_and_clunk,      false, NULL },
    { "9p_client.walkgetattr",         test_9p_client_walkgetattr,         false, NULL },
    { "9p_client.walk_overcount_fails_closed", test_9p_client_walk_overcount_fails_closed, false, NULL },
    { "9p_client.walkgetattr_overcount_fails_closed", test_9p_client_walkgetattr_overcount_fails_closed, false, NULL },
    { "9p_client.abandoned_walk_overcount_fails_closed", test_9p_client_abandoned_walk_overcount_fails_closed, false, NULL },
    { "9p_client.lopen_read",          test_9p_client_lopen_read,          false, NULL },
    { "9p_client.write",               test_9p_client_write,               false, NULL },
    { "9p_client.write_overcount_refused", test_9p_client_write_overcount_refused, false, NULL },
    { "9p_client.bulk_write_clamps_short",
                                       test_9p_client_bulk_write_clamps_short,
                                                                           false, NULL },
    { "9p_client.getattr",             test_9p_client_getattr,             false, NULL },
    { "9p_client.readdir",             test_9p_client_readdir,             false, NULL },
    { "9p_client.statfs",              test_9p_client_statfs,              false, NULL },
    { "9p_client.weft",                test_9p_client_weft,                false, NULL },
    { "larder.install_serve",          test_larder_install_serve,          false, NULL },
    { "larder.attr_gen",               test_larder_attr_gen,               false, NULL },
    { "larder.serve_miss",             test_larder_serve_miss,             false, NULL },
    { "larder.invalidate",             test_larder_invalidate,             false, NULL },
    { "larder.gen_guard",              test_larder_gen_guard_skips_raced_install, false, NULL },
    { "larder.root_qid_zero",          test_larder_root_qid_zero,          false, NULL },
    { "larder.overwrite_wins",         test_larder_overwrite_wins,         false, NULL },
    { "larder.eviction_bounded",       test_larder_eviction_bounded,       false, NULL },
    { "larder.dentry_serve",           test_larder_dentry_serve,           false, NULL },
    { "larder.dentry_serve_miss",      test_larder_dentry_serve_miss,      false, NULL },
    { "larder.dentry_negative",        test_larder_dentry_negative,        false, NULL },
    { "larder.dentry_multi_hop",       test_larder_dentry_multi_hop,       false, NULL },
    { "larder.dentry_partial_chain_bails", test_larder_dentry_partial_chain_bails, false, NULL },
    { "larder.dentry_attr_miss_bails", test_larder_dentry_attr_miss_bails, false, NULL },
    { "larder.dentry_invalidate_name", test_larder_dentry_invalidate_name, false, NULL },
    { "larder.dentry_gen_guard",       test_larder_dentry_gen_guard,       false, NULL },
    { "larder.dentry_name_too_long",   test_larder_dentry_name_too_long,   false, NULL },
    { "larder.dentry_bounded",         test_larder_dentry_bounded,         false, NULL },
    { "larder.page_serve",             test_larder_page_serve,             false, NULL },
    { "larder.page_serve_miss",        test_larder_page_serve_miss,        false, NULL },
    { "larder.page_offset",            test_larder_page_offset,            false, NULL },
    { "larder.page_cvers_mismatch",    test_larder_page_cvers_mismatch,    false, NULL },
    { "larder.page_partial",           test_larder_page_partial,           false, NULL },
    { "larder.page_invalidate",        test_larder_page_invalidate,        false, NULL },
    { "larder.page_invalidate_multifile", test_larder_page_invalidate_multifile, false, NULL },
    { "larder.page_gen_guard",         test_larder_page_gen_guard,         false, NULL },
    { "larder.pages_snapshot_gen_witness", test_larder_pages_snapshot_gen_witness, false, NULL },
    { "larder.page_overwrite",         test_larder_page_overwrite,         false, NULL },
    { "larder.page_bounded",           test_larder_page_bounded,           false, NULL },
    { "larder.page_destroy_frees",     test_larder_page_destroy_frees,     false, NULL },
    { "larder.attr_downgrade_perm_only", test_larder_attr_downgrade_perm_only, false, NULL },
    { "larder.downgrade_guards_raced_populate",
                                       test_larder_downgrade_guards_raced_populate,
                                                                           false, NULL },
    { "larder.gen_scope_qid",          test_larder_gen_scope_qid,          false, NULL },
    { "larder.skipped_fill_drops_the_entry",
                                       test_larder_skipped_fill_drops_the_entry, false, NULL },
    { "larder.forget_all",             test_larder_forget_all,             false, NULL },
    { "larder.forget_one_slot_per_key", test_larder_forget_one_slot_per_key, false, NULL },
    { "larder.forget_full_page_table", test_larder_forget_full_page_table, false, NULL },
    { "larder.a_users_is_user_memory", test_larder_a_users_is_user_memory, false, NULL },
    { "larder.gives_way",              test_larder_gives_way,              false, NULL },
    { "larder.refused_fills_cost_nothing", test_larder_refused_fills_cost_nothing, false, NULL },
    { "larder.most_gives_first",       test_larder_most_gives_first,       false, NULL },
    { "larder.own_pages_go_too",       test_larder_own_pages_go_too,       false, NULL },
    { "larder.a_page_on_its_way_in_is_had", test_larder_a_page_on_its_way_in_is_had, false, NULL },
    { "larder.a_fill_leaves_a_search_alone", test_larder_a_fill_leaves_a_search_alone, false, NULL },
    { "larder.what_cannot_be_had_takes_nothing", test_larder_what_cannot_be_had_takes_nothing, false, NULL },
    { "larder.a_table_that_does_not_fit_is_not_begun", test_larder_a_table_that_does_not_fit_is_not_begun, false, NULL },
    { "larder.a_session_is_known_before_its_first_page", test_larder_a_session_is_known_before_its_first_page, false, NULL },
    { "larder.one_step_is_bounded",    test_larder_one_step_is_bounded,    false, NULL },
    { "larder.few_each",               test_larder_few_each,               false, NULL },
    { "larder.full_pool_goes_on",      test_larder_full_pool_goes_on,      false, NULL },
    { "larder.page_table_stays_whole", test_larder_page_table_stays_whole, false, NULL },
    { "larder.a_chain_is_bounded", test_larder_a_chain_is_bounded, false, NULL },
    { "larder.a_write_finds_its_pages", test_larder_a_write_finds_its_pages, false, NULL },
    { "larder.an_eviction_is_bounded", test_larder_an_eviction_is_bounded, false, NULL },
    { "9p_client.weftio",              test_9p_client_weftio,              false, NULL },
    { "9p_client.mkdir",               test_9p_client_mkdir,               false, NULL },
    { "9p_client.unlinkat",            test_9p_client_unlinkat,            false, NULL },
    { "9p_client.readlink",            test_9p_client_readlink,            false, NULL },
    { "9p_client.waiting_call_holds_no_memory",
                                       test_9p_client_waiting_call_holds_no_memory,
                                                                            false, NULL },
    { "9p_client.reply_stays_in_what_was_asked",
                                       test_9p_client_reply_stays_in_what_was_asked,
                                                                            false, NULL },
    { "9p_client.reader_delivers_anothers_bytes",
                                       test_9p_client_reader_delivers_anothers_bytes,
                                                                            false, NULL },
    { "9p_client.late_reply_finds_no_memory",
                                       test_9p_client_late_reply_finds_no_memory,
                                                                            false, NULL },
    { "9p_client.rlerror_propagates_to_negative_errno",
                                       test_9p_client_rlerror_propagates_to_negative_errno,
                                                                           false, NULL },
    { "9p_client.rlerror_hostile_ecode_bounded",
                                       test_9p_client_rlerror_hostile_ecode_bounded,
                                                                           false, NULL },
    { "9p_client.rlerror_ebadf_reads_eio",
                                       test_9p_client_rlerror_ebadf_reads_eio,
                                                                           false, NULL },
    { "9p_client.op_before_handshake_returns_ebusy",
                                       test_9p_client_op_before_handshake_returns_ebusy,
                                                                           false, NULL },
    { "9p_client.lock_released_between_ops",
                                       test_9p_client_lock_released_between_ops,
                                                                           false, NULL },
    { "9p_client.async_op_posts_cqe",  test_9p_client_async_op_posts_cqe,  false, NULL },
    { "9p_client.async_session_death_posts_error_cqe",
                                       test_9p_client_async_session_death_posts_error_cqe,
                                                                           false, NULL },
    { "9p_client.async_peer_gone_posts_nodev_cqe",
                                       test_9p_client_async_peer_gone_posts_nodev_cqe,
                                                                           false, NULL },
    { "9p_client.async_mark_devgone_posts_nodev_cqe",
                                       test_9p_client_async_mark_devgone_posts_nodev_cqe,
                                                                           false, NULL },
    { "9p_client.death_hangs_up_once",
                                       test_9p_client_death_hangs_up_once,
                                                                           false, NULL },
    { "9p_client.async_handoff_skips_async",
                                       test_9p_client_async_handoff_skips_async,
                                                                           false, NULL },
    { "9p_client.handoff_skips_stop_parked",
                                       test_9p_client_handoff_skips_stop_parked,
                                                                           false, NULL },
    { "9p_client.reader_hook_contract", test_9p_client_reader_hook_contract, false, NULL },
    { "9p_client.pump_ready_idle",     test_9p_client_pump_ready_idle,     false, NULL },
    { "9p_client.pump_ready_data_progresses",
                                       test_9p_client_pump_ready_data_progresses,
                                                                           false, NULL },
    { "9p_client.pump_ready_chunked_frame_completes",
                                       test_9p_client_pump_ready_chunked_frame_completes,
                                                                           false, NULL },
    { "9p_client.pump_ready_busy_when_reader_active",
                                       test_9p_client_pump_ready_busy_when_reader_active,
                                                                           false, NULL },
    { "9p_client.pump_ready_eof_is_dead", test_9p_client_pump_ready_eof_is_dead, false, NULL },
    { "9p_client.loom_fsync_e2e",      test_9p_client_loom_fsync_e2e,      false, NULL },
    { "9p_client.loom_rights_deny",    test_9p_client_loom_rights_deny,    false, NULL },
    { "9p_client.loom_fsync_read_only", test_9p_client_loom_fsync_read_only, false, NULL },
    { "9p_client.loom_readdir_names",  test_9p_client_loom_readdir_names,  false, NULL },
    { "9p_client.loom_readdir_refusal_cancels_chain",
                                       test_9p_client_loom_readdir_refusal_cancels_chain,
                                                                           false, NULL },
    { "9p_client.loom_quiesce_abandons_inflight",
                                       test_9p_client_loom_quiesce_abandons_inflight,
                                                                           false, NULL },
    { "9p_client.loom_multishot_stream",
                                       test_9p_client_loom_multishot_stream, false, NULL },
    { "9p_client.loom_multishot_backpressure",
                                       test_9p_client_loom_multishot_backpressure, false, NULL },
    { "9p_client.loom_link_cancel_cascade",
                                       test_9p_client_loom_link_cancel_cascade, false, NULL },
    { "9p_client.loom_link_success_ordering",
                                       test_9p_client_loom_link_success_ordering, false, NULL },
    { "9p_client.loom_drain_barrier",  test_9p_client_loom_drain_barrier,  false, NULL },
    { "9p_client.loom_independent_past_held",
                                       test_9p_client_loom_independent_past_held, false, NULL },
    { "9p_client.loom_drain_waits_for_rearm_pending",
                                       test_9p_client_loom_drain_waits_for_rearm_pending, false, NULL },
    { "9p_client.loom_streams_keep_their_ops",
                                       test_9p_client_loom_streams_keep_their_ops, false, NULL },
    { "9p_client.loom_held_op_reaps_for_its_own",
                                       test_9p_client_loom_held_op_reaps_for_its_own, false, NULL },
    { "9p_client.loom_op_pin_settles",
                                       test_9p_client_loom_op_pin_settles, false, NULL },
    { "9p_client.loom_link_outlives_its_entry",
                                       test_9p_client_loom_link_outlives_its_entry, false, NULL },
    { "9p_client.loom_read_e2e",       test_9p_client_loom_read_e2e,       false, NULL },
    { "9p_client.loom_write_e2e",      test_9p_client_loom_write_e2e,      false, NULL },
    { "9p_client.loom_marked_offset",  test_9p_client_loom_marked_offset,  false, NULL },
    { "9p_client.weft_sync_says_the_servers_errno", test_9p_client_weft_sync_says_the_servers_errno, false, NULL },
    { "9p_client.loom_weft_read_e2e",  test_9p_client_loom_weft_read_e2e,  false, NULL },
    { "9p_client.loom_weft_write_e2e", test_9p_client_loom_weft_write_e2e, false, NULL },
    { "9p_client.loom_weft_hybrid_fallback",
                                       test_9p_client_loom_weft_hybrid_fallback, false, NULL },
    { "9p_client.loom_weft_oob_rejected",
                                       test_9p_client_loom_weft_oob_rejected, false, NULL },
    { "9p_client.loom_rw_rejects",     test_9p_client_loom_rw_rejects,     false, NULL },
    { "9p_client.loom_readdir_e2e",    test_9p_client_loom_readdir_e2e,    false, NULL },
    { "9p_client.loom_readlink_e2e",   test_9p_client_loom_readlink_e2e,   false, NULL },
    { "9p_client.loom_getattr_e2e",    test_9p_client_loom_getattr_e2e,    false, NULL },
    { "9p_client.loom_statfs_e2e",     test_9p_client_loom_statfs_e2e,     false, NULL },
    { "9p_client.loom_metaread_rejects",
                                       test_9p_client_loom_metaread_rejects, false, NULL },
    { "9p_client.loom_mkdir_e2e",      test_9p_client_loom_mkdir_e2e,      false, NULL },
    { "9p_client.loom_setattr_e2e",    test_9p_client_loom_setattr_e2e,    false, NULL },
    { "9p_client.loom_renameat_e2e",   test_9p_client_loom_renameat_e2e,   false, NULL },
    { "9p_client.loom_mutation_rejects",
                                       test_9p_client_loom_mutation_rejects, false, NULL },
    { "9p_client.loom_dirmut_dac",       test_9p_client_loom_dirmut_dac,       false, NULL },
    { "9p_client.loom_dirmut_dead_server_reason",
                                       test_9p_client_loom_dirmut_dead_server_reason, false, NULL },
    { "9p_client.loom_two_sessions_exdev", test_9p_client_loom_two_sessions_exdev, false, NULL },
    { "9p_client.loom_dirmut_sqpoll",    test_9p_client_loom_dirmut_sqpoll,    false, NULL },
    { "9p_client.loom_create_gid",       test_9p_client_loom_create_gid,       false, NULL },
    { "9p_client.loom_cape",             test_9p_client_loom_cape,             false, NULL },
    { "9p_client.loom_dirmut_names",     test_9p_client_loom_dirmut_names,     false, NULL },
    { "9p_client.loom_create_session_ends", test_9p_client_loom_create_session_ends, false, NULL },
    { "9p_client.loom_create_mode",      test_9p_client_loom_create_mode,      false, NULL },
    { "9p_client.async_clunk_burst_no_fid_leak",
                                       test_9p_client_async_clunk_burst_no_fid_leak, false, NULL },
    { "9p_client.full_pool_sync_op_gets_a_tag",
                                       test_9p_client_full_pool_sync_op_gets_a_tag, false, NULL },
    { "9p_client.full_fid_walk_reads_owed_clunks",
                                       test_9p_client_full_fid_walk_reads_owed_clunks, false, NULL },
    { "9p_client.full_fid_boundary_skips_tcb_replies",
                                       test_9p_client_full_fid_boundary_skips_tcb_replies, false, NULL },
    { "9p_client.fid_share_walk_past_share_is_emfile",
                                       test_9p_client_fid_share_walk_past_share_is_emfile, false, NULL },
    { "9p_client.fid_share_ends_with_the_session",
                                       test_9p_client_fid_share_ends_with_the_session, false, NULL },
    { "9p_client.full_fid_reclaim_rescues_walk",
                                       test_9p_client_full_fid_reclaim_rescues_walk, false, NULL },
    { "9p_client.dev9p_reclaim_clunks_parked",
                                       test_9p_client_dev9p_reclaim_clunks_parked, false, NULL },
    { "9p_client.dirfid_marks_follow_the_table",
                                       test_9p_client_dirfid_marks_follow_the_table, false, NULL },
    { "9p_client.dirfid_pushed_out_or_refused_is_queued",
                                       test_9p_client_dirfid_pushed_out_or_refused_is_queued, false, NULL },
    { "9p_client.dirfid_take_recharges",
                                       test_9p_client_dirfid_take_recharges, false, NULL },
    { "9p_client.walk_hold",           test_9p_client_walk_hold, false, NULL },
    { "9p_client.walk_unhold_wakes_a_waiter",
                                       test_9p_client_walk_unhold_wakes_a_waiter, false, NULL },
    { "9p_client.reclaim_under_way_is_waited_for",
                                       test_9p_client_reclaim_under_way_is_waited_for, false, NULL },
    { "9p_client.unsent_clunk_is_not_waited_for",
                                       test_9p_client_unsent_clunk_is_not_waited_for, false, NULL },
    { "9p_client.full_fid_reclaim_one_pass_at_boundary",
                                       test_9p_client_full_fid_reclaim_one_pass_at_boundary, false, NULL },
    { "9p_client.full_fid_reclaim_no_repeat",
                                       test_9p_client_full_fid_reclaim_no_repeat, false, NULL },
    { "fid_payer.made_once_per_proc",  test_fid_payer_made_once_per_proc, false, NULL },
    { "fid_payer.share_refuses_at_the_share",
                                       test_fid_payer_share_refuses_at_the_share, false, NULL },
    { "9p_client.full_fid_table_is_enfile",
                                       test_9p_client_full_fid_table_is_enfile, false, NULL },
    { "9p_client.full_fid_async_walk_refusals",
                                       test_9p_client_full_fid_async_walk_refusals, false, NULL },
    { "9p_client.async_walk_charges_its_payer",
                                       test_9p_client_async_walk_charges_its_payer, false, NULL },
    { "9p_client.full_fid_walkgetattr_reads_owed_clunk",
                                       test_9p_client_full_fid_walkgetattr_reads_owed_clunk, false, NULL },
    { "9p_client.release_sweeps_the_walker",
                                       test_9p_client_release_sweeps_the_walker, false, NULL },
    { "9p_client.release_ends_a_kill_deaf_walker",
                                       test_9p_client_release_ends_a_kill_deaf_walker, false, NULL },
    { "9p_client.full_fid_staged_slot_parks",
                                       test_9p_client_full_fid_staged_slot_parks, false, NULL },
    { "9p_client.full_fid_push_wakes_staged_walk",
                                       test_9p_client_full_fid_push_wakes_staged_walk, false, NULL },
    { "9p_client.full_fid_slot_wait_stop_parks",
                                       test_9p_client_full_fid_slot_wait_stop_parks, false, NULL },
    { "9p_client.full_fid_slot_wait_session_death",
                                       test_9p_client_full_fid_slot_wait_session_death, false, NULL },
    { "9p_client.full_fid_slot_wait_caller_death",
                                       test_9p_client_full_fid_slot_wait_caller_death, false, NULL },
    { "9p_client.tag_table_grows",     test_9p_client_tag_table_grows, false, NULL },
    { "9p_client.abandon_flush_fits_full_share",
                                       test_9p_client_abandon_flush_fits_full_share, false, NULL },
    { "9p_client.tag_wait_asks_for_memory",
                                       test_9p_client_tag_wait_asks_for_memory, false, NULL },
    { "9p_client.tag_wait_for_memory_ends_at_a_death",
                                       test_9p_client_tag_wait_for_memory_ends_at_a_death, false, NULL },
    { "9p_client.tag_wait_for_memory_stops",
                                       test_9p_client_tag_wait_for_memory_stops, false, NULL },
    { "9p_client.snapshot_has_its_threads_memory",
                                       test_9p_client_snapshot_has_its_threads_memory, false, NULL },
    { "9p_client.slot_waiters_pass_once",
                                       test_9p_client_slot_waiters_pass_once, false, NULL },
    { "9p_client.refused_submit_reads_first",
                                       test_9p_client_refused_submit_reads_first, false, NULL },
    { "9p_client.table_waits_under_a_limit",
                                       test_9p_client_table_waits_under_a_limit, false, NULL },
    { "9p_client.a_late_piece_under_a_limit",
                                       test_9p_client_a_late_piece_under_a_limit, false, NULL },
    { "9p_client.a_named_reader_that_leaves_names_another",
                                       test_9p_client_a_named_reader_that_leaves_names_another, false, NULL },
    { "9p_client.a_reader_that_leaves_tells_who_waits",
                                       test_9p_client_a_reader_that_leaves_tells_who_waits, false, NULL },
    { "9p_client.a_pump_that_leaves_tells_who_waits",
                                       test_9p_client_a_pump_that_leaves_tells_who_waits, false, NULL },
    { "9p_client.async_growth_under_a_limit",
                                       test_9p_client_async_growth_under_a_limit, false, NULL },
    { "9p_client.fid_wait_asks_for_memory",
                                       test_9p_client_fid_wait_asks_for_memory, false, NULL },
    { "9p_client.parked_ops_in_a_full_pool",
                                       test_9p_client_parked_ops_in_a_full_pool, false, NULL },
    { "9p_client.async_growth_under_a_lock",
                                       test_9p_client_async_growth_under_a_lock, false, NULL },
    { "9p_client.async_share_leaves_sync_tags",
                                       test_9p_client_async_share_leaves_sync_tags, false, NULL },
    { "9p_client.clunk_dying_keeps_fid_bound",
                                       test_9p_client_clunk_dying_keeps_fid_bound, false, NULL },
    { "9p_client.clunk_killed_while_parked",
                                       test_9p_client_clunk_killed_while_parked, false, NULL },
    { "9p_client.clunk_killed_in_tag_drain",
                                       test_9p_client_clunk_killed_in_tag_drain, false, NULL },
    { "9p_client.nowait_clunk_full_share_defers",
                                       test_9p_client_nowait_clunk_full_share_defers, false, NULL },
    { "9p_client.nowait_clunk_full_ring_defers",
                                       test_9p_client_nowait_clunk_full_ring_defers, false, NULL },
    { "9p_client.clunk_dying_waiter_sends_no_flush",
                                       test_9p_client_clunk_dying_waiter_sends_no_flush, false, NULL },
    { "9p_client.flushed_walk_late_reply_to_sink",
                                       test_9p_client_flushed_walk_late_reply_to_sink, false, NULL },
    { "9p_client.late_weft_share_to_sink",
                                       test_9p_client_late_weft_share_to_sink, false, NULL },
    { "9p_client.dying_mutator_forgets_larder",
                                       test_9p_client_dying_mutator_forgets_larder, false, NULL },
    { "9p_client.abandoned_walk_late_reply_kept",
                                       test_9p_client_abandoned_walk_late_reply_kept, false, NULL },
    { "9p_client.abandoned_async_clunk_not_flushed",
                                       test_9p_client_abandoned_async_clunk_not_flushed, false, NULL },
    { "9p_client.clunk_rlerror_drains_as_clunk",
                                       test_9p_client_clunk_rlerror_drains_as_clunk, false, NULL },
    { "9p_client.clunk_malformed_reply_fails_closed",
                                       test_9p_client_clunk_malformed_reply_fails_closed, false, NULL },
    { "9p_client.abandoned_walk_malformed_late_reply_fails_closed",
                                       test_9p_client_abandoned_walk_malformed_late_reply_fails_closed,
                                                                           false, NULL },
    { "9p_client.flush_malformed_reply_fails_closed",
                                       test_9p_client_flush_malformed_reply_fails_closed, false, NULL },
    { "9p_client.note_flush_live_mutator_keeps_larder",
                                       test_9p_client_note_flush_live_mutator_keeps_larder, false, NULL },
    { "9p_client.note_flush_death_forgets_larder",
                                       test_9p_client_note_flush_death_forgets_larder, false, NULL },
    { "9p_client.note_flush_direct_note_marks",
                                       test_9p_client_note_flush_direct_note_marks, false, NULL },
    { "9p_client.note_flush_server_eintr_stands",
                                       test_9p_client_note_flush_server_eintr_stands, false, NULL },
    { "9p_client.note_flush_honours_late_read",
                                       test_9p_client_note_flush_honours_late_read, false, NULL },
    { "9p_client.note_flush_rflush_first_cancels",
                                       test_9p_client_note_flush_rflush_first_cancels, false, NULL },
    { "9p_client.note_flush_death_abandons",
                                       test_9p_client_note_flush_death_abandons, false, NULL },
    { "9p_client.note_flush_reader_honours_walk",
                                       test_9p_client_note_flush_reader_honours_walk, false, NULL },
    { "9p_client.note_flush_full_pool_own_reply",
                                       test_9p_client_note_flush_full_pool_own_reply, false, NULL },
    { "9p_client.note_flush_pump_wakes_parked_flush",
                                       test_9p_client_note_flush_pump_wakes_parked_flush, false, NULL },
    { "9p_client.note_flush_reader_rflush_first",
                                       test_9p_client_note_flush_reader_rflush_first, false, NULL },
    { "9p_client.note_flush_reply_beats_unsent_flush",
                                       test_9p_client_note_flush_reply_beats_unsent_flush, false, NULL },
    { "9p_client.note_flush_handoff_skips_staging",
                                       test_9p_client_note_flush_handoff_skips_staging, false, NULL },
    { "9p_client.handoff_skips_send_parked",
                                       test_9p_client_handoff_skips_send_parked, false, NULL },
    { "9p_client.waiting_sender_holds_nothing",
                                       test_9p_client_waiting_sender_holds_nothing, false, NULL },
    { "9p_client.stopped_waiting_sender_is_passed",
                                       test_9p_client_stopped_waiting_sender_is_passed, false, NULL },
    { "9p_client.slot_wait_asks_for_room_again",
                                       test_9p_client_slot_wait_asks_for_room_again, false, NULL },
    { "9p_client.stranger_in_the_ring_ends_the_session",
                                       test_9p_client_stranger_in_the_ring_ends_the_session, false, NULL },
    { "9p_client.every_op_asks_for_its_room",
                                       test_9p_client_every_op_asks_for_its_room, false, NULL },
    { "9p_client.flush_goes_once_there_is_room",
                                       test_9p_client_flush_goes_once_there_is_room, false, NULL },
    { "9p_client.slot_given_back_wakes_a_reading_walk",
                                       test_9p_client_slot_given_back_wakes_a_reading_walk, false, NULL },
    { "9p_client.note_flush_staging_takes_pumped_tag",
                                       test_9p_client_note_flush_staging_takes_pumped_tag, false, NULL },
    { "9p_client.async_clunk_drain_takes_pumped_tag",
                                       test_9p_client_async_clunk_drain_takes_pumped_tag, false, NULL },
    { "9p_client.stopped_waiter_elects_on_resume",
                                       test_9p_client_stopped_waiter_elects_on_resume, false, NULL },
    { "9p_client.resumed_waiter_is_designated",
                                       test_9p_client_resumed_waiter_is_designated, false, NULL },
    { "9p_client.stopped_owner_reply_frees_tag",
                                       test_9p_client_stopped_owner_reply_frees_tag, false, NULL },
    { "9p_client.note_flush_stopped_staging_reply_frees_tag",
                                       test_9p_client_note_flush_stopped_staging_reply_frees_tag, false, NULL },
    { "9p_client.handoff_skips_restopped_owner",
                                       test_9p_client_handoff_skips_restopped_owner, false, NULL },
    { "9p_client.loom_enter_wakes_when_role_frees",
                                       test_9p_client_loom_enter_wakes_when_role_frees, false, NULL },
    { "9p_client.loom_enter_reads_every_client",
                                       test_9p_client_loom_enter_reads_every_client, false, NULL },
    { "9p_client.loom_enter_partial_set_rescans",
                                       test_9p_client_loom_enter_partial_set_rescans, false, NULL },
    { "9p_client.loom_sqpoll_parks_on_a_held_role",
                                       test_9p_client_loom_sqpoll_parks_on_a_held_role, false, NULL },
    { "9p_client.loom_each_step_tells_the_sleepers", test_9p_client_loom_each_step_tells_the_sleepers, false, NULL },
    { "9p_client.death_tells_the_role_waiters", test_9p_client_death_tells_the_role_waiters, false, NULL },
    { "9p_client.loom_enter_sees_a_sibling_submit",
                                       test_9p_client_loom_enter_sees_a_sibling_submit, false, NULL },
    { "9p_client.pump_ready_never_waits_inside_a_frame",
                                       test_9p_client_pump_ready_never_waits_inside_a_frame, false, NULL },
    { "9p_client.frame_for_nobody_is_told_four_times",
                                       test_9p_client_frame_for_nobody_is_told_four_times, false, NULL },
    { "9p_client.kept_share_is_told_once", test_9p_client_kept_share_is_told_once, false, NULL },
    { "9p_client.guessed_reply_to_a_waiting_clunk_answers_nobody",
                                       test_9p_client_guessed_reply_to_a_waiting_clunk_answers_nobody, false, NULL },
    { "9p_client.note_guessed_reply_to_a_waiting_flush_answers_nobody",
                                       test_9p_client_note_guessed_reply_to_a_waiting_flush_answers_nobody, false, NULL },
    { "9p_client.loom_quiesce_drains_the_late_reply",
                                       test_9p_client_loom_quiesce_drains_the_late_reply, false, NULL },
    { "9p_client.transport_walk_runs_after_the_client_lock",
      test_9p_client_transport_walk_runs_after_the_client_lock, false, NULL },
    { "9p_client.loom_multi_inflight_e2e",
                                       test_9p_client_loom_multi_inflight_e2e, false, NULL },
    { "9p_client.loom_multi_inflight_read_e2e",
                                       test_9p_client_loom_multi_inflight_read_e2e, false, NULL },
    { "9p_client.send_backpressure_self_pump",
                                       test_9p_client_send_backpressure_self_pump, false, NULL },
    { "9p_client.send_backpressure_multi_waiter",
                                       test_9p_client_send_backpressure_multi_waiter, false, NULL },
    { "9p_client.room_wait_comes_before_the_build",
                                       test_9p_client_room_wait_comes_before_the_build, false, NULL },
    { "9p_client.abandon_async_eagain_keeps_session_alive",
                                       test_9p_client_abandon_async_eagain_keeps_session_alive,
                                                                           false, NULL },
    { "9p_client.async_send_eagain_keeps_session_alive",
                                       test_9p_client_async_send_eagain_keeps_session_alive,
                                                                           false, NULL },
    { "9p_client.async_full_tag_pool_is_eagain",
                                       test_9p_client_async_full_tag_pool_is_eagain,
                                                                           false, NULL },
    { "dev9p.registered",              test_dev9p_registered,              false, NULL },
    { "dev9p.qid_type_from_wire",      test_dev9p_qid_type_from_wire,      false, NULL },
    { "dev9p.content_versioned_follows_latch", test_dev9p_content_versioned_follows_latch, false, NULL },
    { "dev9p.stored_is_a_plain_versioned_file", test_dev9p_stored_is_a_plain_versioned_file, false, NULL },
    { "dev9p.a_conversation_backs_no_mapping", test_dev9p_a_conversation_backs_no_mapping, false, NULL },
    { "dev9p.a_removed_files_image_goes", test_dev9p_a_removed_files_image_goes, false, NULL },
    { "dev9p.a_removed_programs_last_mapping", test_dev9p_a_removed_programs_last_mapping, false, NULL },
    { "dev9p.a_killed_removal_lets_the_image_go", test_dev9p_a_killed_removal_lets_the_image_go, false, NULL },
    { "dev9p.attach_client_root_spoor",test_dev9p_attach_client_root_spoor,false, NULL },
    { "dev9p.walk_one_component",      test_dev9p_walk_one_component,      false, NULL },
    { "dev9p.walk_clone",              test_dev9p_walk_clone,              false, NULL },
    { "dev9p.open_lopens_fid",         test_dev9p_open_lopens_fid,         false, NULL },
    { "dev9p.open_errno", test_dev9p_open_errno, false, NULL },
    { "dev9p.stalk_open_errno", test_dev9p_stalk_open_errno, false, NULL },
    { "dev9p.read_routes_through_client",
                                       test_dev9p_read_routes_through_client,
                                                                           false, NULL },
    { "dev9p.write_routes_through_client",
                                       test_dev9p_write_routes_through_client,
                                                                           false, NULL },
    { "dev9p.write_read_propagate_errno",
                                       test_dev9p_write_read_propagate_errno,
                                                                           false, NULL },
    { "dev9p.close_clunks_owned_fid",  test_dev9p_close_clunks_owned_fid,  false, NULL },
    { "dev9p.close_does_not_clunk_root_fid",
                                       test_dev9p_close_does_not_clunk_root_fid,
                                                                           false, NULL },
    { "dev9p.create_file",             test_dev9p_create_file,             false, NULL },
    { "dev9p.create_errno_propagates_eexist",
                                       test_dev9p_create_errno_propagates_eexist,
                                                                           false, NULL },
    { "dev9p.create_invalidates_reused_child",
                                       test_dev9p_create_invalidates_reused_child,
                                                                           false, NULL },
    { "dev9p.create_invalidates_reused_child_pages",
                                       test_dev9p_create_invalidates_reused_child_pages,
                                                                           false, NULL },
    { "dev9p.open_create_noent_then_create",
                                       test_dev9p_open_create_noent_then_create,
                                                                           false, NULL },
    { "dev9p.open_create_exists_race_retries_open",
                                       test_dev9p_open_create_exists_race_retries_open,
                                                                           false, NULL },
    { "dev9p.open_create_excl_eexist_exact",
                                       test_dev9p_open_create_excl_eexist_exact,
                                                                           false, NULL },
    { "dev9p.create_downgrades_parent_attr",
                                       test_dev9p_create_downgrades_parent_attr,
                                                                           false, NULL },
    { "dev9p.dirfid_consume_and_recycle",
                                       test_dev9p_dirfid_consume_and_recycle,
                                                                           false, NULL },
    { "dev9p.dirfid_perm_only_leaf_consume",
                                       test_dev9p_dirfid_perm_only_leaf_consume,
                                                                           false, NULL },
    { "dev9p.dirfid_create_reuse_drop",
                                       test_dev9p_dirfid_create_reuse_drop,
                                                                           false, NULL },
    { "dev9p.dirfid_rmdir_drop_and_no_stale_repark",
                                       test_dev9p_dirfid_rmdir_drop_and_no_stale_repark,
                                                                           false, NULL },
    { "dev9p.dirfid_forget_outdates_parked",
                                       test_dev9p_dirfid_forget_outdates_parked, false, NULL },
    { "dev9p.dirfid_suspect_not_reparked",
                                       test_dev9p_dirfid_suspect_not_reparked,
                                                                           false, NULL },
    { "dev9p.dirfid_reissue_at_the_share",
                                       test_dev9p_dirfid_reissue_at_the_share, false, NULL },
    { "dev9p.lookup_through_a_mount_at_the_share",
                                       test_dev9p_lookup_through_a_mount_at_the_share, false, NULL },
    { "dev9p.lookup_through_a_mount_of_a_dead_session",
                                       test_dev9p_lookup_through_a_mount_of_a_dead_session, false, NULL },
    { "dev9p.create_invalidates_negative_dentry",
                                       test_dev9p_create_invalidates_negative_dentry,
                                                                           false, NULL },
    { "dev9p.create_dir",              test_dev9p_create_dir,              false, NULL },
    { "dev9p.create_dir_at_the_share_makes_nothing",
                                       test_dev9p_create_dir_at_the_share_makes_nothing, false, NULL },
    { "dev9p.create_dir_refused_gives_the_slot_back",
                                       test_dev9p_create_dir_refused_gives_the_slot_back, false, NULL },
    { "dev9p.fsync",                   test_dev9p_fsync,                   false, NULL },
    { "dev9p.readdir",                 test_dev9p_readdir,                 false, NULL },
    { "dev9p.readdir_cookie_high_bit", test_dev9p_readdir_cookie_high_bit, false, NULL },
    { "dev9p.readdir_refuses_bad_names", test_dev9p_readdir_refuses_bad_names, false, NULL },
    { "dev9p.poll_regular_file_always_ready", test_dev9p_poll_regular_file_always_ready, false, NULL },
    { "dev9p.poll_snapshot_answers_at_zero_timeout", test_dev9p_poll_snapshot_answers_at_zero_timeout, false, NULL },
    { "dev9p.poll_local_and_remote_both_reported", test_dev9p_poll_local_and_remote_both_reported, false, NULL },
    { "dev9p.poll_snapshot_shortage_is_resent", test_dev9p_poll_snapshot_shortage_is_resent, false, NULL },
    { "dev9p.poll_in_a_full_pool",
                                       test_dev9p_poll_in_a_full_pool, false, NULL },
    { "dev9p.poll_unanswered_snapshot_fails_safe", test_dev9p_poll_unanswered_snapshot_fails_safe, false, NULL },
    { "dev9p.poll_death_in_the_settle", test_dev9p_poll_death_in_the_settle, false, NULL },
    { "dev9p.poll_arm_wakes_the_parked_poller", test_dev9p_poll_arm_wakes_the_parked_poller, false, NULL },
    { "dev9p.poll_retry_timer_is_a_wake", test_dev9p_poll_retry_timer_is_a_wake, false, NULL },
    { "dev9p.poll_widen_keeps_the_old_arm_until_replaced", test_dev9p_poll_widen_keeps_the_old_arm_until_replaced, false, NULL },
    { "dev9p.poll_cancel_at_close",    test_dev9p_poll_cancel_at_close,    false, NULL },
    { "dev9p.poll_gc_flushes_with_the_unlink", test_dev9p_poll_gc_flushes_with_the_unlink, false, NULL },
    { "dev9p.poll_reads_every_client", test_dev9p_poll_reads_every_client, false, NULL },
    { "dev9p.poll_an_answer_ends_the_settle", test_dev9p_poll_an_answer_ends_the_settle, false, NULL },
    { "dev9p.poll_kthread_hears_of_others", test_dev9p_poll_kthread_hears_of_others, false, NULL },
    { "dev9p.rename",                  test_dev9p_rename,                  false, NULL },
    { "dev9p.rename_two_sessions",     test_dev9p_rename_two_sessions,     false, NULL },
    { "dev9p.rename_in_dirs_two_devs", test_dev9p_rename_in_dirs_two_devs, false, NULL },
    { "dev9p.unlink",                  test_dev9p_unlink,                  false, NULL },
    { "dev9p.unlink_rename_errno",     test_dev9p_unlink_rename_errno_propagates, false, NULL },
    { "dev9p.stat_native_maps_getattr",
                                       test_dev9p_stat_native_maps_getattr, false, NULL },
    { "dev9p.wstat_native_drives_setattr",
                                       test_dev9p_wstat_native_drives_setattr, false, NULL },
    { "dev9p.prw_wire_offset_and_cursor",
                                       test_dev9p_prw_wire_offset_and_cursor, false, NULL },
    { "dev9p.prw_conversation_marks",
                                       test_dev9p_prw_conversation_marks, false, NULL },
    { "dev9p.write_goes_on",           test_dev9p_write_goes_on,              false, NULL },
    { "dev9p.wstat_readonly_fd",       test_dev9p_wstat_readonly_fd,          false, NULL },
    { "dev9p.wstat_size",              test_dev9p_wstat_size,                 false, NULL },
    { "dev9p.wstat_times_wire",        test_dev9p_wstat_times_wire,           false, NULL },
    { "dev9p.wstat_times_einval",      test_dev9p_wstat_times_einval,         false, NULL },
    { "dev9p.wstat_times_permission",  test_dev9p_wstat_times_permission,     false, NULL },
    { "dev9p.wstat_spoor_private",     test_dev9p_wstat_spoor_private,        false, NULL },
    { "dev9p.wstat_errnos",            test_dev9p_wstat_errnos,               false, NULL },
    { "dev9p.cape",                    test_dev9p_cape,                       false, NULL },
    { "dev9p.path_create_refuses_dmsrvcape", test_dev9p_path_create_refuses_dmsrvcape, false, NULL },
    { "dev9p.walk_create_refuses_dmsrv_bits", test_dev9p_walk_create_refuses_dmsrv_bits, false, NULL },
    { "dev9p.create_admits_session_ends", test_dev9p_create_admits_session_ends, false, NULL },
    { "dev9p.create_admits_authority_on_system", test_dev9p_create_admits_authority_on_system, false, NULL },
    { "dev9p.create_into_a_file_is_enotdir", test_dev9p_create_into_a_file_is_enotdir, false, NULL },
    { "dev9p.create_refuses_invalid_principal", test_dev9p_create_refuses_invalid_principal, false, NULL },
    { "dev9p.create_refusal_keeps_eexist", test_dev9p_create_refusal_keeps_eexist, false, NULL },
    { "dev9p.create_refusal_without_rwx", test_dev9p_create_refusal_without_rwx_enforcement, false, NULL },
    { "dev9p.open_create_refuses_non_end", test_dev9p_open_create_refuses_non_end, false, NULL },
    { "dev9p.create_mode_on_the_wire", test_dev9p_create_mode_on_the_wire, false, NULL },
    { "dev9p.create_group_from_parent", test_dev9p_create_group_from_parent, false, NULL },
    { "dev9p.client_init_clears_ends", test_dev9p_client_init_clears_ends, false, NULL },
    { "dev9p.remote_format_ns",        test_dev9p_remote_format_ns,        false, NULL },
    { "dev9p.origin_format_ns",        test_dev9p_origin_format_ns,        false, NULL },
    { "dev9p.lock_wire_and_status",    test_dev9p_lock_wire_and_status,    false, NULL },
    { "dev9p.lock_cancelled_flush_says_eintr",
                                       test_dev9p_lock_cancelled_flush_says_eintr, false, NULL },
    { "dev9p.lock_one_name_on_a_fid",  test_dev9p_lock_one_name_on_a_fid,  false, NULL },
    { "dev9p.lock_caped_names_nothing", test_dev9p_lock_caped_names_nothing, false, NULL },
    { "dev9p.lock_grant_drops_larder", test_dev9p_lock_grant_drops_larder, false, NULL },
    { "dev9p.lock_unlock_flushes_first", test_dev9p_lock_unlock_flushes_first, false, NULL },
    { "dev9p.lock_test_answers",       test_dev9p_lock_test_answers,       false, NULL },
    { "dev9p.lock_owner_clone",        test_dev9p_lock_owner_clone,        false, NULL },
    { "dev9p.lock_owner_never_parks",  test_dev9p_lock_owner_never_parks,  false, NULL },
    { "dev9p.lock_close_releases",     test_dev9p_lock_close_releases,     false, NULL },
    { "dev9p.lock_close_order",        test_dev9p_lock_close_order,        false, NULL },
    { "dev9p.write_failure_drops_larder", test_dev9p_write_failure_drops_larder, false, NULL },
    { "dev9p.wga_failure_at_an_unknown_name", test_dev9p_wga_failure_at_an_unknown_name, false, NULL },
    { "dev9p.wb_last_close_with_holder", test_dev9p_wb_last_close_with_holder, false, NULL },
    { "dev9p.wb_dying_waiter_leaves_flush_wait", test_dev9p_wb_dying_waiter_leaves_flush_wait, false, NULL },
    { "dev9p.wb_flush_wait_sleeps",    test_dev9p_wb_flush_wait_sleeps,    false, NULL },
    { "dev9p.wb_flush_wait_ends_for_a_caught_note",
                                       test_dev9p_wb_flush_wait_ends_for_a_caught_note, false, NULL },
    { "dev9p.wb_flush_wait_owes_the_run_it_met",
                                       test_dev9p_wb_flush_wait_owes_the_run_it_met, false, NULL },
    { "dev9p.wb_no_memory_keeps_the_order",
                                       test_dev9p_wb_no_memory_keeps_the_order, false, NULL },
    { "dev9p.cached_open_loose_lock",  test_dev9p_cached_open_loose_lock,  false, NULL },
    { "dev9p.image_keeps_charge_while_open",
                                       test_dev9p_image_keeps_charge_while_open, false, NULL },
    { "dev9p.image_hands_over_every_fid",
                                       test_dev9p_image_hands_over_every_fid, false, NULL },
    { "dev9p.open_through_a_mount_keeps_its_source",
                                       test_dev9p_open_through_a_mount_keeps_its_source, false, NULL },
    { "dev9p.reclaim_gives_back_a_kept_opens_directory",
                                       test_dev9p_reclaim_gives_back_a_kept_opens_directory, false, NULL },
    { "dev9p.cached_open_loose_stale", test_dev9p_cached_open_loose_stale, false, NULL },
    { "dev9p.cached_open_loose_wstat", test_dev9p_cached_open_loose_wstat, false, NULL },
    { "dev9p.cached_open_loose_fsync", test_dev9p_cached_open_loose_fsync, false, NULL },
    { "dev9p.fsync_rights",            test_dev9p_fsync_rights,            false, NULL },
    { "dev9p.lock_ident_generation",   test_dev9p_lock_ident_generation,   false, NULL },
    { "dev9p.m31_walk_names_the_file",
                                       test_dev9p_m31_walk_names_the_file, false, NULL },
    { "dev9p.cached_open_lock",        test_dev9p_cached_open_lock,        false, NULL },
    { "dev9p.cached_open_loom",        test_dev9p_cached_open_loom,        false, NULL },
    { "dev9p.cached_open_install_race", test_dev9p_cached_open_install_race, false, NULL },
    { "dev9p.walk_attrs",              test_dev9p_walk_attrs,                 false, NULL },
    { "dev9p.wga_unsupported_by_errno", test_dev9p_wga_unsupported_latches_by_errno, false, NULL },
    { "dev9p.walk_reports_the_reason", test_dev9p_walk_reports_the_reason, false, NULL },
    { "dev9p.walk_create_clone_keeps_the_reason", test_dev9p_walk_create_clone_keeps_the_reason, false, NULL },
    { "dev9p.page_cache_serve_and_gate", test_dev9p_page_cache_serve_and_gate, false, NULL },
    { "dev9p.read_align_heals_partial", test_dev9p_read_align_heals_partial,    false, NULL },
    { "dev9p.read_align_short_not_eof", test_dev9p_read_align_short_not_eof,    false, NULL },
    { "dev9p.read_past_a_message_fills_pages", test_dev9p_read_past_a_message_fills_pages, false, NULL },
    { "dev9p.open_trunc_invalidates",   test_dev9p_open_trunc_invalidates,      false, NULL },
    { "dev9p.read_eof_attr_served",     test_dev9p_read_eof_attr_served,        false, NULL },
    { "dev9p.cached_open",             test_dev9p_cached_open,                 false, NULL },
    { "dev9p.cached_open_fallbacks",   test_dev9p_cached_open_fallbacks,       false, NULL },
    { "dev9p.cached_open_loose",       test_dev9p_cached_open_loose,           false, NULL },
    { "dev9p.wb_coalesce_one_twrite",  test_dev9p_wb_coalesce_one_twrite,      false, NULL },
    { "dev9p.wb_overlay_read",         test_dev9p_wb_overlay_read,             false, NULL },
    { "dev9p.wb_flush_at_close",       test_dev9p_wb_flush_at_close,           false, NULL },
    { "dev9p.wb_fsync_flush_and_error", test_dev9p_wb_fsync_flush_and_error,   false, NULL },
    { "dev9p.wb_server_ebadf_reads_eio", test_dev9p_wb_server_ebadf_reads_eio, false, NULL },
    { "dev9p.wb_close_returns_flush_error", test_dev9p_wb_close_returns_flush_error, false, NULL },
    { "dev9p.wb_dying_flush_keeps_run", test_dev9p_wb_dying_flush_keeps_run, false, NULL },
    { "dev9p.wb_dying_wstat_keeps_staging", test_dev9p_wb_dying_wstat_keeps_staging, false, NULL },
    { "dev9p.wb_wstat_keeps_the_latch", test_dev9p_wb_wstat_keeps_the_latch, false, NULL },
    { "dev9p.wb_dying_loom_register_keeps_staging",
                                       test_dev9p_wb_dying_loom_register_keeps_staging, false, NULL },
    { "dev9p.wb_loom_register_keeps_the_latch",
                                       test_dev9p_wb_loom_register_keeps_the_latch, false, NULL },
    { "dev9p.wb_interrupted_flush_keeps_run",
                                       test_dev9p_wb_interrupted_flush_keeps_run, false, NULL },
    { "dev9p.wb_server_eintr_latches",
                                       test_dev9p_wb_server_eintr_latches, false, NULL },
    { "dev9p.m23_peer_open_lands_the_run",
                                       test_dev9p_m23_peer_open_lands_the_run, false, NULL },
    { "dev9p.m23_peer_read_fstat_fsync_land_the_run",
                                       test_dev9p_m23_peer_read_fstat_fsync_land_the_run, false, NULL },
    { "dev9p.m23_stat_by_name_lands_and_asks_again",
                                       test_dev9p_m23_stat_by_name_lands_and_asks_again, false, NULL },
    { "dev9p.m23_stat_by_name_while_the_run_lands",
                                       test_dev9p_m23_stat_by_name_while_the_run_lands, false, NULL },
    { "dev9p.m23_peer_write_lands_the_run_first",
                                       test_dev9p_m23_peer_write_lands_the_run_first, false, NULL },
    { "dev9p.m23_peer_write_stops_an_idle_holder",
                                       test_dev9p_m23_peer_write_stops_an_idle_holder, false, NULL },
    { "dev9p.m23_truncating_open_changes_the_file",
                                       test_dev9p_m23_truncating_open_changes_the_file, false, NULL },
    { "dev9p.m23_wstat_changes_the_file",
                                       test_dev9p_m23_wstat_changes_the_file, false, NULL },
    { "dev9p.m23_loom_registration_changes_the_file",
                                       test_dev9p_m23_loom_registration_changes_the_file, false, NULL },
    { "dev9p.m23_one_holder_per_file",
                                       test_dev9p_m23_one_holder_per_file, false, NULL },
    { "dev9p.m23_leg_flush_failure_latches_on_the_holder",
                                       test_dev9p_m23_leg_flush_failure_latches_on_the_holder, false, NULL },
    { "dev9p.m23_interrupted_leg_keeps_the_run",
                                       test_dev9p_m23_interrupted_leg_keeps_the_run, false, NULL },
    { "dev9p.m23_cached_open_of_a_held_file_falls_back",
                                       test_dev9p_m23_cached_open_of_a_held_file_falls_back, false, NULL },
    { "dev9p.m23_cached_open_interrupted_fails",
                                       test_dev9p_m23_cached_open_interrupted_fails, false, NULL },
    { "dev9p.m23_server_eintr_is_a_refusal",
                                       test_dev9p_m23_server_eintr_is_a_refusal, false, NULL },
    { "dev9p.m23_leg_wait_sleeps",     test_dev9p_m23_leg_wait_sleeps, false, NULL },
    { "dev9p.m24_change_pins_the_file",
                                       test_dev9p_m24_change_pins_the_file, false, NULL },
    { "dev9p.m24_pin_refuses_a_holder",
                                       test_dev9p_m24_pin_refuses_a_holder, false, NULL },
    { "dev9p.m24_guard_skips_the_own_install",
                                       test_dev9p_m24_guard_skips_the_own_install, false, NULL },
    { "dev9p.m25_peer_fsync_reports_a_refused_run",
                                       test_dev9p_m25_peer_fsync_reports_a_refused_run, false, NULL },
    { "dev9p.m25_refusal_inside_the_leg_window",
                                       test_dev9p_m25_refusal_inside_the_leg_window, false, NULL },
    { "dev9p.m25_refusal_outlives_its_record",
                                       test_dev9p_m25_refusal_outlives_its_record, false, NULL },
    { "dev9p.m26_holder_changes_pin",  test_dev9p_m26_holder_changes_pin, false, NULL },
    { "dev9p.m27_lost_run_reaches_the_next_fsync",
                                       test_dev9p_m27_lost_run_reaches_the_next_fsync, false, NULL },
    { "dev9p.m27_unhanded_run_is_recorded",
                                       test_dev9p_m27_unhanded_run_is_recorded, false, NULL },
    { "dev9p.m30_closing_refusal_reaches_a_peer",
                                       test_dev9p_m30_closing_refusal_reaches_a_peer, false, NULL },
    { "dev9p.m30a_a_loss_is_told_once",
                                       test_dev9p_m30a_a_loss_is_told_once, false, NULL },
    { "dev9p.m30a_holders_fsync_marks_the_loss_told",
                                       test_dev9p_m30a_holders_fsync_marks_the_loss_told, false, NULL },
    { "dev9p.m31_a_dead_files_loss_is_not_the_new_files",
                                       test_dev9p_m31_a_dead_files_loss_is_not_the_new_files, false, NULL },
    { "dev9p.m31_a_new_file_at_a_dead_files_number",
                                       test_dev9p_m31_a_new_file_at_a_dead_files_number, false, NULL },
    { "dev9p.m31_legs_skip_a_dead_holder",
                                       test_dev9p_m31_legs_skip_a_dead_holder, false, NULL },
    { "dev9p.m31_create_that_cannot_learn_writes_through",
                                       test_dev9p_m31_create_that_cannot_learn_writes_through, false, NULL },
    { "dev9p.m27_create_samples_the_record",
                                       test_dev9p_m27_create_samples_the_record, false, NULL },
    { "dev9p.m27_navigation_handle_samples_at_its_walk",
                                       test_dev9p_m27_navigation_handle_samples_at_its_walk, false, NULL },
    { "dev9p.m27_told_fsync_writes_back_first",
                                       test_dev9p_m27_told_fsync_writes_back_first, false, NULL },
    { "dev9p.m32_ring_fsync_is_told",
                                       test_dev9p_m32_ring_fsync_is_told, false, NULL },
    { "dev9p.m33_plain_walk_names_the_file",
                                       test_dev9p_m33_plain_walk_names_the_file, false, NULL },
    { "dev9p.m33_plain_walked_holder_is_named",
                                       test_dev9p_m33_plain_walked_holder_is_named, false, NULL },
    { "dev9p.m33_plain_walked_open_skips_a_dead_holder",
                                       test_dev9p_m33_plain_walked_open_skips_a_dead_holder, false, NULL },
    { "dev9p.m33_clone_keeps_the_name",
                                       test_dev9p_m33_clone_keeps_the_name, false, NULL },
    { "dev9p.m33_unnamed_open_writes_through",
                                       test_dev9p_m33_unnamed_open_writes_through, false, NULL },
    { "dev9p.m33_the_name_does_not_move",
                                       test_dev9p_m33_the_name_does_not_move, false, NULL },
    { "dev9p.m34_dead_open_no_other_files_own_page",
                                       test_dev9p_m34_dead_open_no_other_files_own_page, false, NULL },
    { "dev9p.m34_dead_open_no_other_files_attr",
                                       test_dev9p_m34_dead_open_no_other_files_attr, false, NULL },
    { "dev9p.m34_unnamed_file_misses_m34a_unnamed_dir_by_number",
                                       test_dev9p_m34_unnamed_file_misses_m34a_unnamed_dir_by_number, false, NULL },
    { "dev9p.m35_unnamed_leg_takes_no_named_refusal",
                                       test_dev9p_m35_unnamed_leg_takes_no_named_refusal, false, NULL },
    { "dev9p.m35a_unnamed_change_stops_the_holder",
                                       test_dev9p_m35a_unnamed_change_stops_the_holder, false, NULL },
    { "dev9p.s15_unnamed_leg_visits_every_holder",
                                       test_dev9p_s15_unnamed_leg_visits_every_holder, false, NULL },
    { "dev9p.s15_leg_visits_past_its_batch",
                                       test_dev9p_s15_leg_visits_past_its_batch, false, NULL },
    { "dev9p.s15_leg_resumes_after_a_closer",
                                       test_dev9p_s15_leg_resumes_after_a_closer, false, NULL },
    { "dev9p.m35_unnamed_report_marks_no_record_told",
                                       test_dev9p_m35_unnamed_report_marks_no_record_told, false, NULL },
    { "dev9p.f3_plain_walk_death_fails_the_walk",
                                       test_dev9p_f3_plain_walk_death_fails_the_walk, false, NULL },
    { "dev9p.f3_plain_walk_note_fails_the_walk",
                                       test_dev9p_f3_plain_walk_note_fails_the_walk, false, NULL },
    { "dev9p.m36_plain_walk_fills_the_larder",
                                       test_dev9p_m36_plain_walk_fills_the_larder, false, NULL },
    { "dev9p.m33_plain_walk_to_a_dir_asks_nothing",
                                       test_dev9p_m33_plain_walk_to_a_dir_asks_nothing, false, NULL },
    { "dev9p.m31_a_generation_leg_lands_a_numbered_holder",
                                       test_dev9p_m31_a_generation_leg_lands_a_numbered_holder, false, NULL },
    { "dev9p.m32_ring_fsync_names_the_file",
                                       test_dev9p_m32_ring_fsync_names_the_file, false, NULL },
    { "dev9p.m28_sys_close_passes_space_errnos",
                                       test_dev9p_m28_sys_close_passes_space_errnos, false, NULL },
    { "dev9p.m28_edquot_through_the_leg_and_the_latch",
                                       test_dev9p_m28_edquot_through_the_leg_and_the_latch, false, NULL },
    { "dev9p.m26_holder_loom_registration_pins",
                                       test_dev9p_m26_holder_loom_registration_pins, false, NULL },
    { "dev9p.m31_cached_mint_samples_by_generation",
                                       test_dev9p_m31_cached_mint_samples_by_generation, false, NULL },
    { "dev9p.m29_holder_maps_privately",
                                       test_dev9p_m29_holder_maps_privately, false, NULL },
    { "dev9p.mapping_keys_on_the_probe_version",
                                       test_dev9p_mapping_keys_on_the_probe_version, false, NULL },
    { "dev9p.m23_stalk_eintr_names_no_component",
                                       test_dev9p_m23_stalk_eintr_names_no_component, false, NULL },
    { "dev9p.m23_stalk_cached_open_interrupted_fails",
                                       test_dev9p_m23_stalk_cached_open_interrupted_fails, false, NULL },
    { "dev9p.m24_failed_change_drops_what_it_staled",
                                       test_dev9p_m24_failed_change_drops_what_it_staled, false, NULL },
    { "dev9p.m24_strict_client_runs_no_leg",
                                       test_dev9p_m24_strict_client_runs_no_leg, false, NULL },
    { "dev9p.wb_nonappend_writethrough", test_dev9p_wb_nonappend_writethrough, false, NULL },
    { "dev9p.wb_fstat_staged_size",    test_dev9p_wb_fstat_staged_size,        false, NULL },
    { "dev9p.wb_fstat_tells_the_time_behind_the_run",
                                       test_dev9p_wb_fstat_tells_the_time_behind_the_run, false, NULL },
    { "dev9p.wb_fstat_leaves_a_refusal_to_the_writer",
                                       test_dev9p_wb_fstat_leaves_a_refusal_to_the_writer, false, NULL },
    { "dev9p.wb_fstat_while_the_run_lands",
                                       test_dev9p_wb_fstat_while_the_run_lands, false, NULL },
    { "dev9p.wb_budget_keeps_the_order",
                                       test_dev9p_wb_budget_keeps_the_order, false, NULL },
    { "dev9p.wb_cap_flush",            test_dev9p_wb_cap_flush,                false, NULL },
    { "dev9p.wb_budget_fallback",      test_dev9p_wb_budget_fallback,          false, NULL },
    { "dev9p.wb_populate_readback",    test_dev9p_wb_populate_readback,        false, NULL },
    { "dev9p.wb_populate_append_chain", test_dev9p_wb_populate_append_chain,   false, NULL },
    { "dev9p.wb_populate_failed_flush", test_dev9p_wb_populate_failed_flush,   false, NULL },
    { "dev9p.wb_writethrough_range",   test_dev9p_wb_writethrough_range_invalidate, false, NULL },
    { "dev9p.perm_enforced_deny_allow",
                                       test_dev9p_perm_enforced_deny_allow, false, NULL },
    { "p9_attached.create_destroy",    test_p9_attached_create_destroy,    false, NULL },
    { "p9_attached.handshake_failure_returns_null",
                                       test_p9_attached_handshake_failure_returns_null,
                                                                           false, NULL },
    { "p9_attached.handshake_rlerror_ecode_overflow_clamped",
                                       test_p9_attached_handshake_rlerror_ecode_overflow_clamped,
                                                                           false, NULL },
    { "p9_attached.handshake_rlerror_ebadf_reads_eio",
                                       test_p9_attached_handshake_rlerror_ebadf_reads_eio,
                                                                           false, NULL },
    { "p9_attached.root_spoor_walk_read",
                                       test_p9_attached_root_spoor_walk_read,
                                                                           false, NULL },
    { "p9_attached.query_helpers",     test_p9_attached_query_helpers,     false, NULL },
    { "p9_attached.walked_outlives_root_no_uaf",
                                       test_p9_attached_walked_outlives_root_no_uaf,
                                                                           false, NULL },
    { "p9_attached.ctl_registry",      test_p9_attached_ctl_registry,      false, NULL },
    { "p9_attached.a_left_session_is_unlisted", test_p9_attached_a_left_session_is_unlisted, false, NULL },
    { "p9_attached.ctl_label_alphabet", test_p9_attached_ctl_label_alphabet, false, NULL },
    { "p9_closer.dying_close_delivers_tclunk",
                                       test_p9_closer_dying_close_delivers_tclunk, false, NULL },
    { "p9_closer.exit_close_hands_off_tclunk",
                                       test_p9_closer_exit_close_hands_off_tclunk, false, NULL },
    { "p9_closer.dying_close_hands_off_staged_run",
                                       test_p9_closer_dying_close_hands_off_staged_run, false, NULL },
    { "p9_closer.waits_for_memory_as_a_user",
                                       test_p9_closer_waits_for_memory_as_a_user, false, NULL },
    { "p9_closer.job_loses_a_run_loudly",
                                       test_p9_closer_job_loses_a_run_loudly, false, NULL },
    { "p9_closer.dying_last_close_of_a_root",
                                       test_p9_closer_dying_last_close_of_a_root, false, NULL },
    { "p9_closer.job_waits_out_a_peer_flush",
                                       test_p9_closer_job_waits_out_a_peer_flush, false, NULL },
    { "p9_closer.job_drops_a_flush_that_retired_first",
                                       test_p9_closer_job_drops_a_flush_that_retired_first, false, NULL },
    { "p9_closer.dying_close_reports_a_retired_flush", test_p9_closer_dying_close_reports_a_retired_flush, false, NULL },
    { "p9_closer.unheard_close_reports_its_loss", test_p9_closer_unheard_close_reports_its_loss, false, NULL },
    { "p9_closer.job_keeps_what_landed_inside_the_open", test_p9_closer_job_keeps_what_landed_inside_the_open, false, NULL },
    { "p9_closer.job_reports_a_first_jobs_loss",
                                       test_p9_closer_job_reports_a_first_jobs_loss, false, NULL },
    { "p9_closer.dying_last_close_with_holder",
                                       test_p9_closer_dying_last_close_with_holder, false, NULL },
    { "p9_closer.dying_last_close_with_cache_keep",
                                       test_p9_closer_dying_last_close_with_cache_keep, false, NULL },
    { "p9_closer.an_old_run_lands",    test_p9_closer_an_old_run_lands,    false, NULL },
    { "p9_closer.an_old_run_is_queued_once",
                                       test_p9_closer_an_old_run_is_queued_once, false, NULL },
    { "p9_closer.old_runs_land_in_their_turn",
                                       test_p9_closer_old_runs_land_in_their_turn, false, NULL },
    { "p9_closer.old_runs_past_one_look_land",
                                       test_p9_closer_old_runs_past_one_look_land, false, NULL },
    { "p9_closer.an_old_run_without_a_job_is_tried_again",
                                       test_p9_closer_an_old_run_without_a_job_is_tried_again, false, NULL },
    { "p9_closer.the_ager_lands_a_run_by_itself",
                                       test_p9_closer_the_ager_lands_a_run_by_itself, false, NULL },
    { "p9_closer.a_run_behind_the_look_arms_the_ager",
                                       test_p9_closer_a_run_behind_the_look_arms_the_ager, false, NULL },
    { "p9_closer.an_old_runs_job_clunks_before_it_is_done",
                                       test_p9_closer_an_old_runs_job_clunks_before_it_is_done, false, NULL },
    { "p9_closer.the_sweep_keeps_no_open",
                                       test_p9_closer_the_sweep_keeps_no_open, false, NULL },
    { "p9_closer.an_old_run_in_the_air_is_not_queued",
                                       test_p9_closer_an_old_run_in_the_air_is_not_queued, false, NULL },
    { "p9_closer.a_flush_job_owes_one_run",
                                       test_p9_closer_a_flush_job_owes_one_run, false, NULL },
    { "p9_closer.a_stop_waits_for_the_flush",
                                       test_p9_closer_a_stop_waits_for_the_flush, false, NULL },
    { "p9_closer.dying_lock_release_flushes_shared_run",
                                       test_p9_closer_dying_lock_release_flushes_shared_run, false, NULL },
    { "p9_closer.forced_exit_close_hands_off_flush",
                                       test_p9_closer_forced_exit_close_hands_off_flush, false, NULL },
    { "p9_closer.kthread_close_hands_off_staged_run",
                                       test_p9_closer_kthread_close_hands_off_staged_run, false, NULL },
    { "p9_closer.close_job_retries_a_refused_write",
                                       test_p9_closer_close_job_retries_a_refused_write, false, NULL },
    { "p9_closer.peer_waits_out_a_handed_off_run",
                                       test_p9_closer_peer_waits_out_a_handed_off_run, false, NULL },
    { "p9_closer.lock_flush_job_leaves_the_registry",
                                       test_p9_closer_lock_flush_job_leaves_the_registry, false, NULL },
    { "p9_closer.close_job_loss_reaches_a_peer_fsync",
                                       test_p9_closer_close_job_loss_reaches_a_peer_fsync, false, NULL },
    { "p9_closer.hand_off_job_oom_reaches_a_peer_fsync",
                                       test_p9_closer_hand_off_job_oom_reaches_a_peer_fsync, false, NULL },
    { "p9_closer.hand_off_node_oom_reaches_a_peer_fsync",
                                       test_p9_closer_hand_off_node_oom_reaches_a_peer_fsync, false, NULL },
    { "p9_closer.lock_flush_job_loss_reaches_a_peer_fsync",
                                       test_p9_closer_lock_flush_job_loss_reaches_a_peer_fsync, false, NULL },
    { "p9_closer.first_kill_forces_exits_close",
                                       test_p9_closer_first_kill_forces_exits_close, false, NULL },
    { "p9_closer.kill_in_final_close_keeps_exit",
                                       test_p9_closer_kill_in_final_close_keeps_exit, false, NULL },
    { "p9_closer.kill_at_final_close_start_forces_it",
                                       test_p9_closer_kill_at_final_close_start_forces_it, false, NULL },
    { "p9_closer.loom_register_flushes_staged_run",
                                       test_p9_closer_loom_register_flushes_staged_run, false, NULL },
    { "p9_closer.stalled_session_holds_one_closer",
                                       test_p9_closer_stalled_session_holds_one_closer, false, NULL },
    { "p9_closer.flushed_walk_fid_clunked",
                                       test_p9_closer_flushed_walk_fid_clunked, false, NULL },
    { "p9_closer.failed_spawn_retried_by_hand_off",
                                       test_p9_closer_failed_spawn_retried_by_hand_off, false, NULL },
    { "p9_closer.hand_off_inside_failed_spawn_retried",
                                       test_p9_closer_hand_off_inside_failed_spawn_retried, false, NULL },
    { "p9_closer.hand_off_inside_spawn_no_duplicate",
                                       test_p9_closer_hand_off_inside_spawn_no_duplicate, false, NULL },
    { "p9_closer.clunk_killed_while_self_pumping",
                                       test_p9_closer_clunk_killed_while_self_pumping, false, NULL },
    { "p9_closer.orphan_oom_on_dead_session_quiet",
                                       test_p9_closer_orphan_oom_on_dead_session_quiet, false, NULL },
    { "p9_closer.late_share_goes_back",
                                       test_p9_closer_late_share_goes_back, false, NULL },
    { "p9_closer.unlock_waits_for_room",
                                       test_p9_closer_unlock_waits_for_room, false, NULL },
    { "p9_closer.close_unlock_waits_for_room",
                                       test_p9_closer_close_unlock_waits_for_room, false, NULL },
    { "p9_closer.exit_close_unlock_killed_stays_owed",
                                       test_p9_closer_exit_close_unlock_killed_stays_owed, false, NULL },
    { "p9_closer.exit_close_refused_unlock_is_answered",
                                       test_p9_closer_exit_close_refused_unlock_is_answered, false, NULL },
    { "p9_closer.closer_unlock_waits_for_room",
                                       test_p9_closer_closer_unlock_waits_for_room, false, NULL },
    { "p9_closer.closer_refused_unlock_is_answered",
                                       test_p9_closer_closer_refused_unlock_is_answered, false, NULL },
    { "p9_closer.lock_ident_waits_for_room",
                                       test_p9_closer_lock_ident_waits_for_room, false, NULL },
    { "p9_closer.unlock_ends_when_its_session_dies",
                                       test_p9_closer_unlock_ends_when_its_session_dies, false, NULL },
    { "p9_closer.refused_op_waits_for_the_closes_before_it",
                                       test_p9_closer_refused_op_waits_for_the_closes_before_it, false, NULL },
    { "p9_closer.refused_op_is_refused_in_the_end",
                                       test_p9_closer_refused_op_is_refused_in_the_end, false, NULL },
    { "p9_closer.refused_leg_keeps_the_run",
                                       test_p9_closer_refused_leg_keeps_the_run, false, NULL },
    { "p9_closer.a_wait_given_up_looks_again",
                                       test_p9_closer_a_wait_given_up_looks_again, false, NULL },
    { "p9_closer.lock_passes_no_held_run",
                                       test_p9_closer_lock_passes_no_held_run, false, NULL },
    { "p9_closer.a_last_close_is_the_last_try",
                                       test_p9_closer_a_last_close_is_the_last_try, false, NULL },
    { "p9_closer.an_unlock_waits_for_a_closed_run",
                                       test_p9_closer_an_unlock_waits_for_a_closed_run, false, NULL },
    { "p9_closer.a_last_close_without_a_lock_hands_its_run_on",
                                       test_p9_closer_a_last_close_without_a_lock_hands_its_run_on, false, NULL },
    { "p9_closer.an_unlock_lands_a_run_no_table_names",
                                       test_p9_closer_an_unlock_lands_a_run_no_table_names, false, NULL },
    { "p9_closer.a_dying_close_leaves_the_files_runs_first",
                                       test_p9_closer_a_dying_close_leaves_the_files_runs_first, false, NULL },
    { "p9_closer.a_dying_close_leaves_every_run_first",
                                       test_p9_closer_a_dying_close_leaves_every_run_first, false, NULL },
    { "p9_closer.a_close_leaves_its_unlock_behind_the_run",
                                       test_p9_closer_a_close_leaves_its_unlock_behind_the_run, false, NULL },
    { "p9_closer.a_dying_close_waits_for_a_run_on_its_way",
                                       test_p9_closer_a_dying_close_waits_for_a_run_on_its_way, false, NULL },
    { "p9_closer.a_dying_close_loses_what_it_cannot_queue",
                                       test_p9_closer_a_dying_close_loses_what_it_cannot_queue, false, NULL },
    { "p9_closer.a_killed_close_tells_no_loss",
                                       test_p9_closer_a_killed_close_tells_no_loss, false, NULL },
    { "p9_closer.a_loss_past_the_last_close_is_told",
                                       test_p9_closer_a_loss_past_the_last_close_is_told, false, NULL },
    { "p9_closer.refused_op_gets_itself_a_closer",
                                       test_p9_closer_refused_op_gets_itself_a_closer, false, NULL },
    { "p9_closer.refused_op_outlasts_another_sessions_refusals",
                                       test_p9_closer_refused_op_outlasts_another_sessions_refusals, false, NULL },
    { "p9_closer.refused_op_wait_ends_for_a_caught_note",
                                       test_p9_closer_refused_op_wait_ends_for_a_caught_note, false, NULL },
    { "p9_closer.refused_flush_gives_up_its_place",
                                       test_p9_closer_refused_flush_gives_up_its_place, false, NULL },
    { "p9_closer.refused_job_waits_for_no_close",
                                       test_p9_closer_refused_job_waits_for_no_close, false, NULL },
    { "p9_closer.refused_ring_op_may_be_sent_again",
                                       test_p9_closer_refused_ring_op_may_be_sent_again, false, NULL },
    { "p9_closer.unheld_session_ends_at_a_close",
                                       test_p9_closer_unheld_session_ends_at_a_close, false, NULL },
    { "p9_closer.unheld_session_ends_at_a_hand_over",
                                       test_p9_closer_unheld_session_ends_at_a_hand_over, false, NULL },
    { "p9_closer.unheld_session_ends_at_an_unmap",
                                       test_p9_closer_unheld_session_ends_at_an_unmap, false, NULL },
    { "p9_closer.unheld_session_ends_at_a_long_unmap",
                                       test_p9_closer_unheld_session_ends_at_a_long_unmap, false, NULL },
    { "p9_closer.unheld_session_ends_at_a_handle",
                                       test_p9_closer_unheld_session_ends_at_a_handle, false, NULL },
    { "p9_closer.unheld_session_ends_behind_the_pump",
                                       test_p9_closer_unheld_session_ends_behind_the_pump, false, NULL },
    { "p9_closer.unheld_session_ends_behind_a_closer",
                                       test_p9_closer_unheld_session_ends_behind_a_closer, false, NULL },
    { "p9_closer.unheld_counts_an_open_once",
                                       test_p9_closer_unheld_counts_an_open_once, false, NULL },
    { "sys_walk_open.max_length_name_nul_terminated",
                                       test_sys_walk_open_max_length_name_nul_terminated,
                                                                           false, NULL },
    { "spoor_transport.init_destroy",                       test_spoor_transport_init_destroy,                       false, NULL },
    { "spoor_transport.init_null_rejected",                 test_spoor_transport_init_null_rejected,                 false, NULL },
    { "spoor_transport.send_routes_to_tx_dev_write",        test_spoor_transport_send_routes_to_tx_dev_write,        false, NULL },
    { "spoor_transport.recv_routes_to_rx_dev_read",         test_spoor_transport_recv_routes_to_rx_dev_read,         false, NULL },
    { "spoor_transport.recv_empty_returns_zero",            test_spoor_transport_recv_empty_returns_zero,            false, NULL },
    { "spoor_transport.close_clunks_when_owned",            test_spoor_transport_close_clunks_when_owned,            false, NULL },
    { "spoor_transport.close_preserves_when_unowned",       test_spoor_transport_close_preserves_when_unowned,       false, NULL },
    { "spoor_transport.transport_core_round_trip",          test_spoor_transport_transport_core_round_trip,          false, NULL },
    { "spoor_transport.end_to_end_handshake",               test_spoor_transport_end_to_end_handshake,               false, NULL },
    { "spoor_transport.recv_now_refuses_a_non_pipe",        test_spoor_transport_recv_now_refuses_a_non_pipe,        false, NULL },
    { "9p_srvconn_transport.init_destroy",                  test_9p_srvconn_transport_init_destroy,                  false, NULL },
    { "9p_srvconn_transport.init_null_rejected",            test_9p_srvconn_transport_init_null_rejected,            false, NULL },
    { "9p_srvconn_transport.send_routes_to_c2s_ring",       test_9p_srvconn_transport_send_routes_to_c2s_ring,       false, NULL },
    { "9p_srvconn_transport.recv_routes_from_s2c_ring",     test_9p_srvconn_transport_recv_routes_from_s2c_ring,     false, NULL },
    { "9p_srvconn_transport.large_frame_roundtrip",         test_9p_srvconn_transport_large_frame_roundtrip,         false, NULL },
    { "9p_srvconn_transport.weft_maps_the_servers_share",   test_9p_srvconn_transport_weft_maps_the_servers_share,   false, NULL },
    { "9p_srvconn_transport.weft_map_of_a_confined",        test_9p_srvconn_transport_weft_map_of_a_confined,        false, NULL },
    { "9p_srvconn_transport.weft_goes_with_the_close",      test_9p_srvconn_transport_weft_goes_with_the_close,      false, NULL },
    { "9p_srvconn_transport.cape_attach",                   test_9p_srvconn_transport_cape_attach,                   false, NULL },
    { "9p_srvconn_transport.session_is_paid_for", test_9p_srvconn_transport_session_is_paid_for, false, NULL },
    { "9p_srvconn_transport.whose_cache",                   test_9p_srvconn_transport_whose_cache,                   false, NULL },
    { "9p_srvconn_transport.cape_attach_srv",               test_9p_srvconn_transport_cape_attach_srv,               false, NULL },
    { "9p_srvconn_transport.srv_attach_names_root",         test_9p_srvconn_transport_srv_attach_names_root,         false, NULL },
    { "9p_srvconn_transport.remote_attach",                 test_9p_srvconn_transport_remote_attach,                 false, NULL },
    { "9p_srvconn_transport.remote_attach_srv",             test_9p_srvconn_transport_remote_attach_srv,             false, NULL },
    { "9p_srvconn_transport.attach_stamps_conn_ends",       test_9p_srvconn_transport_attach_stamps_conn_ends,       false, NULL },
    { "9p_srvconn_transport.unread_answers_free_the_server", test_9p_srvconn_transport_unread_answers_free_the_server, false, NULL },
    { "9p_srvconn_transport.orphaned_answers_free_the_server", test_9p_srvconn_transport_orphaned_answers_free_the_server, false, NULL },
    { "9p_srvconn_transport.emptied_session_is_let_go", test_9p_srvconn_transport_emptied_session_is_let_go, false, NULL },
    { "9p_srvconn_transport.one_mark_buys_a_ring", test_9p_srvconn_transport_one_mark_buys_a_ring, false, NULL },
    { "9p_srvconn_transport.starved_server_waits_out_a_held_role", test_9p_srvconn_transport_starved_server_waits_out_a_held_role, false, NULL },
    { "9p_srvconn_transport.starved_session_may_go", test_9p_srvconn_transport_starved_session_may_go, false, NULL },
    { "9p_srvconn_transport.mark_that_falls_at_the_hook", test_9p_srvconn_transport_mark_that_falls_at_the_hook, false, NULL },
    { "9p_srvconn_transport.torn_session_is_let_go", test_9p_srvconn_transport_torn_session_is_let_go, false, NULL },
    { "9p_srvconn_transport.server_that_asked_early_is_read", test_9p_srvconn_transport_server_that_asked_early_is_read, false, NULL },
    { "9p_srvconn_transport.byte_conn_is_never_starved", test_9p_srvconn_transport_byte_conn_is_never_starved, false, NULL },
    { "9p_srvconn_transport.close_drops_srvconn_ref",       test_9p_srvconn_transport_close_drops_srvconn_ref,       false, NULL },
    { "9p_srvconn_transport.kernel_attached_skips_teardown_on_handle_close", test_9p_srvconn_transport_kernel_attached_skips_teardown_on_handle_close, false, NULL },
    { "9p_srvconn_transport.send_preserves_caller_deadline", test_9p_srvconn_transport_send_preserves_caller_deadline, false, NULL },
    { "9p_srvconn_transport.recv_ready_tracks_s2c",         test_9p_srvconn_transport_recv_ready_tracks_s2c,         false, NULL },
    { "9p_srvconn_transport.gone_when_the_server_goes",     test_9p_srvconn_transport_gone_when_the_server_goes,     false, NULL },
    { "9p_srvconn_transport.devgone_posts_nodev_cqe",       test_9p_srvconn_transport_devgone_posts_nodev_cqe,       false, NULL },
    { "9p_srvconn_transport.transport_err_posts_eio_cqe",   test_9p_srvconn_transport_transport_err_posts_eio_cqe,   false, NULL },
    { "9p_srvconn_transport.sender_meets_the_gone_server_async", test_9p_srvconn_transport_sender_meets_the_gone_server_async, false, NULL },
    { "9p_srvconn_transport.sender_meets_the_gone_server_sync", test_9p_srvconn_transport_sender_meets_the_gone_server_sync, false, NULL },
    { "9p_srvconn_transport.late_submit_answers_the_reason", test_9p_srvconn_transport_late_submit_answers_the_reason, false, NULL },
    { "9p_srvconn_transport.death_tears_down_the_conn",     test_9p_srvconn_transport_death_tears_down_the_conn,     false, NULL },
    { "9p_srvconn_transport.reader_unwinds_mid_frame_death", test_9p_srvconn_transport_reader_unwinds_mid_frame_death, false, NULL },
    { "9p_srvconn_transport.reader_unwinds_mid_frame_stop",  test_9p_srvconn_transport_reader_unwinds_mid_frame_stop,  false, NULL },
    { "9p_srvconn_transport.backpressured_send_wakes_on_room",  test_9p_srvconn_transport_backpressured_send_wakes_on_room,  false, NULL },
    { "9p_srvconn_transport.backpressured_send_wakes_on_room_blocking_drain",  test_9p_srvconn_transport_backpressured_send_wakes_on_room_blocking_drain,  false, NULL },
    { "9p_srvconn_transport.backpressured_send_wakes_on_room_nonblock_drain",  test_9p_srvconn_transport_backpressured_send_wakes_on_room_nonblock_drain,  false, NULL },
    { "9p_srvconn_transport.backpressured_send_wakes_on_room_self_pump",  test_9p_srvconn_transport_backpressured_send_wakes_on_room_self_pump,  false, NULL },
    { "9p_srvconn_transport.backpressured_open_session_takes_no_deadline",  test_9p_srvconn_transport_backpressured_open_session_takes_no_deadline,  false, NULL },
    { "9p_srvconn_transport.backpressured_guessed_reply_answers_nobody",  test_9p_srvconn_transport_backpressured_guessed_reply_answers_nobody,  false, NULL },
    { "9p_srvconn_transport.backpressured_send_wakes_on_room_observe_park",  test_9p_srvconn_transport_backpressured_send_wakes_on_room_observe_park,  false, NULL },
    { "9p_srvconn_transport.backpressured_send_wakes_on_room_observe_pump",  test_9p_srvconn_transport_backpressured_send_wakes_on_room_observe_pump,  false, NULL },
    { "spoor_transport.backpressured_send_wakes_on_room",  test_spoor_transport_backpressured_send_wakes_on_room,  false, NULL },
    { "spoor_transport.backpressured_send_wakes_on_room_self_pump",  test_spoor_transport_backpressured_send_wakes_on_room_self_pump,  false, NULL },
    { "spoor_transport.backpressured_send_wakes_on_room_observe_park",  test_spoor_transport_backpressured_send_wakes_on_room_observe_park,  false, NULL },
    { "spoor_transport.backpressured_send_wakes_on_room_observe_pump",  test_spoor_transport_backpressured_send_wakes_on_room_observe_pump,  false, NULL },
    { "spoor_transport.backpressured_send_fails_once_the_server_stops_reading",  test_spoor_transport_backpressured_send_fails_once_the_server_stops_reading,  false, NULL },
    { "9p_srvconn_transport.progress_leaves_a_reader_that_lacks_room",  test_9p_srvconn_transport_progress_leaves_a_reader_that_lacks_room,  false, NULL },
    { "9p_srvconn_transport.room_wakes_a_reader_inside_a_frame",  test_9p_srvconn_transport_room_wakes_a_reader_inside_a_frame,  false, NULL },
    { "spoor_transport.room_wakes_a_reader_inside_a_frame",  test_spoor_transport_room_wakes_a_reader_inside_a_frame,  false, NULL },
    { "spoor_transport.longest_write_waits_for_an_empty_pipe",  test_spoor_transport_longest_write_waits_for_an_empty_pipe,  false, NULL },
    { "spoor_transport.backpressured_self_pump_ends_at_a_death",  test_spoor_transport_backpressured_self_pump_ends_at_a_death,  false, NULL },
    { "9p_srvconn_transport.second_attach_refused",  test_9p_srvconn_transport_second_attach_refused,  false, NULL },
    { "9p_srvconn_transport.handshake_room_wait_ends_at_the_deadline",  test_9p_srvconn_transport_handshake_room_wait_ends_at_the_deadline,  false, NULL },
    { "9p_srvconn_transport.handshake_early_rattach_is_no_attach",  test_9p_srvconn_transport_handshake_early_rattach_is_no_attach,  false, NULL },
    { "9p_srvconn_transport.pts_slave_spoor_classifies_t", test_9p_srvconn_transport_pts_slave_spoor_classifies_t, false, NULL },
    { "pipe.smoke",                                         test_pipe_smoke,                                         false, NULL },
    { "pipe.read_on_empty_returns_zero",                    test_pipe_read_on_empty_returns_zero,                    false, NULL },
    { "pipe.write_to_full_returns_zero",                    test_pipe_write_to_full_returns_zero,                    false, NULL },
    { "pipe.write_short_when_partially_full",               test_pipe_write_short_when_partially_full,               false, NULL },
    { "pipe.a_long_write_is_whole",                         test_pipe_a_long_write_is_whole,                         false, NULL },
    { "pipe.nonblock_returns_eagain",                       test_pipe_nonblock_returns_eagain,                       false, NULL },
    { "pipe.wraparound",                                    test_pipe_wraparound,                                    false, NULL },
    { "pipe.read_on_write_end_rejected",                    test_pipe_read_on_write_end_rejected,                    false, NULL },
    { "pipe.write_on_read_end_rejected",                    test_pipe_write_on_read_end_rejected,                    false, NULL },
    { "pipe.close_one_end_keeps_other_alive",               test_pipe_close_one_end_keeps_other_alive,               false, NULL },
    { "pipe.close_both_ends_frees_ring",                    test_pipe_close_both_ends_frees_ring,                    false, NULL },
    { "pipe.compose_with_spoor_transport",                  test_pipe_compose_with_spoor_transport,                  false, NULL },
    { "pipe.tx_with_no_reader_is_a_gone_peer", test_pipe_tx_with_no_reader_is_a_gone_peer, false, NULL },
    { "pipe.client_death_hangs_up_the_tx_pipe",             test_pipe_client_death_hangs_up_the_tx_pipe,             false, NULL },
    { "pipe.transport_reads_now_without_sleeping",          test_pipe_transport_reads_now_without_sleeping,          false, NULL },
    { "pipe.pump_treats_a_closed_transport_as_dead",        test_pipe_pump_treats_a_closed_transport_as_dead,        false, NULL },
    { "pipe.cnbframe_atomic_nonblocking",                   test_pipe_cnbframe_atomic_nonblocking,                   false, NULL },
    { "pipe.a_frame_tells_the_reader", test_pipe_a_frame_tells_the_reader, false, NULL },
    { "pipe.hangup_write_ends_the_stream",                  test_pipe_hangup_write_ends_the_stream,                  false, NULL },
    { "pipe.cnbframe_refusal_posts_no_note",                test_pipe_cnbframe_refusal_posts_no_note,                false, NULL },
    { "pipe.attach_9p_admits_pipes_only",                   test_pipe_attach_9p_admits_pipes_only,                   false, NULL },
    { "pipe.fstat_reports_fifo",                            test_pipe_fstat_reports_fifo,                            false, NULL },
    { "pipe.backs_no_mapping",                              test_pipe_backs_no_mapping,                              false, NULL },
    { "pipe_blocking.write_wakes_sleeping_reader",          test_pipe_blocking_write_wakes_sleeping_reader,          false, NULL },
    { "pipe_blocking.read_wakes_sleeping_writer",           test_pipe_blocking_read_wakes_sleeping_writer,           false, NULL },
    { "pipe_blocking.close_write_end_wakes_reader_with_eof", test_pipe_blocking_close_write_end_wakes_reader_with_eof, false, NULL },
    { "pipe_blocking.close_read_end_wakes_writer_with_epipe", test_pipe_blocking_close_read_end_wakes_writer_with_epipe, false, NULL },
    { "pipe_blocking.hangup_wakes_reader_with_eof",        test_pipe_blocking_hangup_wakes_reader_with_eof,        false, NULL },
    { "pipe_blocking.hangup_wakes_writer_with_epipe",      test_pipe_blocking_hangup_wakes_writer_with_epipe,      false, NULL },
    { "pipe_blocking.multi_readers_share_one_empty_pipe",  test_pipe_blocking_multi_readers_share_one_empty_pipe,  false, NULL },
    { "pipe_blocking.multi_writers_share_one_full_pipe",   test_pipe_blocking_multi_writers_share_one_full_pipe,   false, NULL },
    { "pipe_blocking.caught_note_ends_read",              test_pipe_blocking_caught_note_ends_read,              false, NULL },
    { "pipe_blocking.caught_note_ends_write",             test_pipe_blocking_caught_note_ends_write,             false, NULL },
    { "pipe_blocking.caught_note_scoped_to_reader_recv",  test_pipe_blocking_caught_note_scoped_to_reader_recv,  false, NULL },
    { "hypha.keeps_message_boundaries",                      test_hypha_keeps_message_boundaries,                false, NULL },
    { "hypha.short_read_leaves_the_rest",                    test_hypha_short_read_leaves_the_rest,              false, NULL },
    { "hypha.empty_message_is_not_sent",                     test_hypha_empty_message_is_not_sent,               false, NULL },
    { "hypha.ring_wraps_anywhere",                           test_hypha_ring_wraps_anywhere,                     false, NULL },
    { "hypha.queue_sizes",                                   test_hypha_queue_sizes,                             false, NULL },
    { "hypha.full_queue_refuses_whole_messages",             test_hypha_full_queue_refuses_whole_messages,       false, NULL },
    { "hypha.poll_states",                                   test_hypha_poll_states,                             false, NULL },
    { "hypha.close_delivers_what_was_sent",                  test_hypha_close_delivers_what_was_sent,            false, NULL },
    { "hypha.create_unwinds",                                test_hypha_create_unwinds,                          false, NULL },
    { "hypha.queues_come_out_of_the_pool",                   test_hypha_queues_come_out_of_the_pool,             false, NULL },
    { "hypha.last_descriptor_ends_it",                       test_hypha_last_descriptor_ends_it,                 false, NULL },
    { "hypha.held_pages",                                    test_hypha_held_pages,                              false, NULL },
    { "hypha.whole_messages_is_opt_in",                      test_hypha_whole_messages_is_opt_in,                false, NULL },
    { "hypha_blocking.message_wakes_reader",                 test_hypha_blocking_message_wakes_reader,           false, NULL },
    { "hypha_blocking.short_read_wakes_writer",              test_hypha_blocking_short_read_wakes_writer,        false, NULL },
    { "hypha_blocking.wakes_the_writer_that_fits",           test_hypha_blocking_wakes_the_writer_that_fits,     false, NULL },
    { "hypha_blocking.close_wakes_everyone",                 test_hypha_blocking_close_wakes_everyone,           false, NULL },
    { "hypha_blocking.kill_ends_the_wait",                   test_hypha_blocking_kill_ends_the_wait,             false, NULL },
    { "hypha_blocking.stream",                               test_hypha_blocking_stream,                         false, NULL },
    { "hypha_blocking.close_ends_calls_inside",              test_hypha_blocking_close_ends_calls_inside,        false, NULL },
    { "hypha_blocking.caught_note_ends_the_wait",            test_hypha_blocking_caught_note_ends_the_wait,      false, NULL },
    { "sys_hypha.installs_two_ends",                         test_sys_hypha_installs_two_ends,                   false, NULL },
    { "sys_hypha.refusals_publish_nothing",                  test_sys_hypha_refusals_publish_nothing,            false, NULL },
    { "sys_hypha.held_memory_is_limited",                    test_sys_hypha_held_memory_is_limited,              false, NULL },
    { "sys_hypha.a_full_pool",                               test_sys_hypha_a_full_pool,                         false, NULL },
    { "sys_hypha.held_once_for_each_file",                   test_sys_hypha_held_once_for_each_file,             false, NULL },
    { "sys_hypha.held_by_every_install",                     test_sys_hypha_held_by_every_install,               false, NULL },
    { "sys_hypha.held_moved", test_sys_hypha_held_moved, false, NULL },
    { "sys_hypha.held_until_released",                       test_sys_hypha_held_until_released,                 false, NULL },
    { "sys_hypha.held_ends_with_the_last_handle",            test_sys_hypha_held_ends_with_the_last_handle,      false, NULL },
    { "sys_hypha.held_by_a_child",                           test_sys_hypha_held_by_a_child,                     false, NULL },
    { "sys_hypha.no_file_is_on_its_way",                     test_sys_hypha_no_file_is_on_its_way,               false, NULL },
    { "sys_hypha.calls_are_never_shortened",                 test_sys_hypha_calls_are_never_shortened,           false, NULL },
    { "sys_hypha.vectored_call_is_one_transfer",             test_sys_hypha_vectored_call_is_one_transfer,       false, NULL },
    { "sys_hypha.native_vector_is_one_transfer",             test_sys_hypha_native_vector_is_one_transfer,       false, NULL },
    { "sys_hypha.a_read_holds_one_message",                  test_sys_hypha_a_read_holds_one_message,            false, NULL },
    { "sys_hypha.each_holder_waits_or_not",                  test_sys_hypha_each_holder_waits_or_not,            false, NULL },
    { "sys_hypha.no_call_waits_when_told",                   test_sys_hypha_no_call_waits_when_told,             false, NULL },
    { "sys_hypha.long_vectored_call_ends",                   test_sys_hypha_long_vectored_call_ends,             false, NULL },
    { "waterhole.bytes_at_offsets",                           test_waterhole_bytes_at_offsets,                   false, NULL },
    { "waterhole.a_long_read_is_whole", test_waterhole_a_long_read_is_whole, false, NULL },
    { "waterhole.a_vector_is_one_transfer", test_waterhole_a_vector_is_one_transfer, false, NULL },
    { "waterhole.size_is_set_once",                           test_waterhole_size_is_set_once,                   false, NULL },
    { "waterhole.refusals_publish_nothing",                   test_waterhole_refusals_publish_nothing,           false, NULL },
    { "waterhole.goes_with_the_last_handle",                  test_waterhole_goes_with_the_last_handle,          false, NULL },
    { "waterhole.map_installs_every_page",                    test_waterhole_map_installs_every_page,            false, NULL },
    { "waterhole.no_stale_page",                              test_waterhole_no_stale_page,                      false, NULL },
    { "waterhole.map_waits_by_the_run",                       test_waterhole_map_waits_by_the_run,               false, NULL },
    { "waterhole.map_rights",                                 test_waterhole_map_rights,                         false, NULL },
    { "waterhole.map_words",                                  test_waterhole_map_words,                          false, NULL },
    { "waterhole.part_counts_the_whole",                      test_waterhole_part_counts_the_whole,              false, NULL },
    { "waterhole.map_outlives_the_handle",                    test_waterhole_map_outlives_the_handle,            false, NULL },
    { "waterhole.map_pays_retention",                         test_waterhole_map_pays_retention,                 false, NULL },
    { "waterhole.map_unwinds",                                test_waterhole_map_unwinds,                        false, NULL },
    { "waterhole.map_limit",                                  test_waterhole_map_limit,                          false, NULL },
    { "waterhole.map_within_the_budget",                      test_waterhole_map_within_the_budget,              false, NULL },
    { "waterhole.fork_refused_while_mapped",                  test_waterhole_fork_refused_while_mapped,          false, NULL },
    { "waterhole.two_spaces_one_memory",                      test_waterhole_two_spaces_one_memory,              false, NULL },
    { "waterhole.making_one_gives_way",                       test_waterhole_making_one_gives_way,               false, NULL },
    { "long_loops.attach",                                    test_long_loops_attach,                            false, NULL },
    { "long_loops.attach_with_no_room",                       test_long_loops_attach_with_no_room,               false, NULL },
    { "long_loops.populate",                                  test_long_loops_populate,                          false, NULL },
    { "long_loops.copy_of_a_file",                            test_long_loops_copy_of_a_file,                    false, NULL },
    { "long_loops.exec",                                      test_long_loops_exec,                              false, NULL },
    { "long_loops.claims",                                    test_long_loops_claims,                            false, NULL },
    { "long_loops.cache_sync",                                test_long_loops_cache_sync,                        false, NULL },
    { "long_loops.jit_destroy",                               test_long_loops_jit_destroy,                      false, NULL },
    { "long_loops.jit_free",                                  test_long_loops_jit_free,                         false, NULL },
    { "long_loops.jit_destroyed_beside",                      test_long_loops_jit_destroyed_beside,             false, NULL },
    { "long_loops.decommit",                                  test_long_loops_decommit,                         false, NULL },
    { "long_loops.commit", test_long_loops_commit, false, NULL },
    { "long_loops.decommit_pieces",                           test_long_loops_decommit_pieces,                  false, NULL },
    { "long_loops.decommit_of_what_changed",                  test_long_loops_decommit_of_what_changed,         false, NULL },
    { "long_loops.detach",                                    test_long_loops_detach,                           false, NULL },
    { "long_loops.detach_pieces",                             test_long_loops_detach_pieces,                    false, NULL },
    { "long_loops.protect",                                   test_long_loops_protect,                          false, NULL },
    { "long_loops.protect_in_one_step",                       test_long_loops_protect_in_one_step,              false, NULL },
    { "long_loops.fork_pieces",                               test_long_loops_fork_pieces,                      false, NULL },
    { "long_loops.fork_of_far_pages",                         test_long_loops_fork_of_far_pages,                false, NULL },
    { "long_loops.unmap_looks_again",                         test_long_loops_unmap_looks_again,                false, NULL },
    { "long_loops.unmap_looks_four_times",                    test_long_loops_unmap_looks_four_times,           false, NULL },
    { "long_loops.fork_of_many_mappings",                     test_long_loops_fork_of_many_mappings,            false, NULL },
    { "long_loops.hold_reads_lines",                          test_long_loops_hold_reads_lines,                 false, NULL },
    { "long_loops.images_let_go",                             test_long_loops_images_let_go,                    false, NULL },
    { "long_loops.images_let_go_one_by_one",                  test_long_loops_images_let_go_one_by_one,         false, NULL },
    { "long_loops.exit_close",                                test_long_loops_exit_close,                       false, NULL },
    { "long_loops.map_over",                                  test_long_loops_map_over,                         false, NULL },
    { "long_loops.last_drop",                                 test_long_loops_last_drop,                        false, NULL },
    { "long_loops.drop_by_a_fault",                           test_long_loops_drop_by_a_fault,                 false, NULL },
    { "long_loops.drain_of_mappings",                         test_long_loops_drain_of_mappings,                false, NULL },
    { "long_loops.tables",                                    test_long_loops_tables,                           false, NULL },
    { "long_loops.namespace_end",                             test_long_loops_namespace_end,                    false, NULL },
    { "long_loops.records_lapse",                             test_long_loops_records_lapse,                    false, NULL },
    { "long_loops.no_struct",                                 test_long_loops_no_struct,                        false, NULL },
    { "long_loops.refused_at_the_end",                        test_long_loops_refused_at_the_end,               false, NULL },
    { "long_loops.map_over_in_one_step",                      test_long_loops_map_over_in_one_step,             false, NULL },
    { "long_loops.many_mappings",                             test_long_loops_many_mappings,                    false, NULL },
    { "long_loops.refused_by_a_sibling",                      test_long_loops_refused_by_a_sibling,             false, NULL },
    { "long_loops.beside_what_leaves",                        test_long_loops_beside_what_leaves,               false, NULL },
    { "long_loops.mapped_where_it_leaves",                    test_long_loops_mapped_where_it_leaves,           false, NULL },
    { "long_loops.dying_fork",                                test_long_loops_dying_fork,                       false, NULL },
    { "long_loops.dying_unmap",                               test_long_loops_dying_unmap,                      false, NULL },
    { "long_loops.leaves_go_last",                            test_long_loops_leaves_go_last,                   false, NULL },
    { "long_loops.fork",                                      test_long_loops_fork,                             false, NULL },
    { "long_loops.one_leaves_at_a_time",                      test_long_loops_one_leaves_at_a_time,             false, NULL },
    { "long_loops.help_frees_what_it_takes",                  test_long_loops_help_frees_what_it_takes,         false, NULL },
    { "long_loops.the_unmap_waits_for_its_helper",            test_long_loops_the_unmap_waits_for_its_helper,   false, NULL },
    { "long_loops.a_dying_unmap_does_not_wait",               test_long_loops_a_dying_unmap_does_not_wait,      false, NULL },
    { "long_loops.waterholes_leave",                          test_long_loops_waterholes_leave,                 false, NULL },
    { "long_loops.the_older_ends_first",                      test_long_loops_the_older_ends_first,             false, NULL },
    { "long_loops.kinds_that_leave",                          test_long_loops_kinds_that_leave,                 false, NULL },
    { "long_loops.lent_comes_back",                           test_long_loops_lent_comes_back,                  false, NULL },
    { "long_loops.lent_and_refused",                          test_long_loops_lent_and_refused,                 false, NULL },
    { "long_loops.lent_beside_own",                           test_long_loops_lent_beside_own,                  false, NULL },
    { "long_loops.many_lent_mappings",                        test_long_loops_many_lent_mappings,               false, NULL },
    { "long_loops.a_run_leaves",                              test_long_loops_a_run_leaves,                     false, NULL },
    { "long_loops.map_a_waterhole",                           test_long_loops_map_a_waterhole,                  false, NULL },
    { "long_loops.protect_refused_late",                      test_long_loops_protect_refused_late,             false, NULL },
    { "long_loops.dying_file_map",                            test_long_loops_dying_file_map,                   false, NULL },
    { "long_loops.a_block_is_wiped", test_long_loops_a_block_is_wiped, false, NULL },
    { "long_loops.a_cache_is_wiped", test_long_loops_a_cache_is_wiped, false, NULL },
    { "long_loops.an_image_is_wiped", test_long_loops_an_image_is_wiped, false, NULL },
    { "long_loops.a_refused_attach_is_wiped_unlocked", test_long_loops_a_refused_attach_is_wiped_unlocked, false, NULL },
    { "long_loops.small_burrows",                             test_long_loops_small_burrows,                    false, NULL },
    { "long_loops.map_file_over",                             test_long_loops_map_file_over,                    false, NULL },
    { "long_loops.file_copy_has_its_leaves",                  test_long_loops_file_copy_has_its_leaves,         false, NULL },
    { "long_loops.windows_leaves_go_in_pieces",               test_long_loops_windows_leaves_go_in_pieces,      false, NULL },
    { "fork_copy.who_waits",                                  test_fork_copy_who_waits,                         false, NULL },
    { "fork_copy.a_commit_that_has_paid",                     test_fork_copy_a_commit_that_has_paid,            false, NULL },
    { "fork_copy.a_commit_in_the_middle",                     test_fork_copy_a_commit_in_the_middle,            false, NULL },
    { "fork_copy.who_does_not_wait",                          test_fork_copy_who_does_not_wait,                 false, NULL },
    { "fork_copy.stores_in_order",                            test_fork_copy_stores_in_order,                   false, NULL },
    { "fork_copy.failed_at_each_piece",                       test_fork_copy_failed_at_each_piece,              false, NULL },
    { "fork_copy.refused_before_any_work",                    test_fork_copy_refused_before_any_work,           false, NULL },
    { "fork_copy.exit_waits",                                 test_fork_copy_exit_waits,                        false, NULL },
    { "fork_copy.exit_waits_when_killed",                     test_fork_copy_exit_waits_when_killed,            false, NULL },
    { "fork_copy.waits_for_who_holds",                        test_fork_copy_waits_for_who_holds,               false, NULL },
    { "fork_copy.two_at_once",                                test_fork_copy_two_at_once,                       false, NULL },
    { "fork_copy.waits_once",                                 test_fork_copy_waits_once,                        false, NULL },
    { "fork_copy.a_stopped_waiter",                           test_fork_copy_a_stopped_waiter,                  false, NULL },
    { "fork_copy.a_resumed_waiter",                           test_fork_copy_a_resumed_waiter,                  false, NULL },
    { "fork_copy.a_stop_behind_the_wait",                     test_fork_copy_a_stop_behind_the_wait,            false, NULL },
    { "fork_copy.notes_beside_forks",                         test_fork_copy_notes_beside_forks,                false, NULL },
    { "fork_copy.a_store_among_forks",                        test_fork_copy_a_store_among_forks,               false, NULL },
    { "fork_copy.a_rest_after_a_fault",                       test_fork_copy_a_rest_after_a_fault,              false, NULL },
    { "fork_copy.forks_take_turns",                           test_fork_copy_forks_take_turns,                  false, NULL },
    { "fork_copy.a_stopped_fork",                             test_fork_copy_a_stopped_fork,                    false, NULL },
    { "fork_copy.looks_again_at_what_leaves",                 test_fork_copy_looks_again_at_what_leaves,        false, NULL },
    { "fork_copy.dying_waiter",                               test_fork_copy_dying_waiter,                      false, NULL },
    { "fork_copy.dying_at_the_end",                           test_fork_copy_dying_at_the_end,                  false, NULL },
    { "mycelium.a_file_crosses",                              test_mycelium_a_file_crosses,                      false, NULL },
    { "mycelium.groups",                                      test_mycelium_groups,                              false, NULL },
    { "mycelium.opt_in",                                      test_mycelium_opt_in,                              false, NULL },
    { "mycelium.offer_refusals",                              test_mycelium_offer_refusals,                      false, NULL },
    { "mycelium.offer_limits",                                test_mycelium_offer_limits,                        false, NULL },
    { "mycelium.claim_refusals",                              test_mycelium_claim_refusals,                      false, NULL },
    { "mycelium.claim_grows_the_table",                       test_mycelium_claim_grows_the_table,               false, NULL },
    { "mycelium.drop",                                        test_mycelium_drop,                                false, NULL },
    { "mycelium.who_pays",                                    test_mycelium_who_pays,                            false, NULL },
    { "mycelium.offer_then_install",                          test_mycelium_offer_then_install,                  false, NULL },
    { "mycelium.ends_with_the_makers_handle",                 test_mycelium_ends_with_the_makers_handle,         false, NULL },
    { "mycelium.a_moved_end_keeps_its_offers",                 test_mycelium_a_moved_end_keeps_its_offers,         false, NULL },
    { "mycelium.ends_with_the_receiving_end",                 test_mycelium_ends_with_the_receiving_end,         false, NULL },
    { "mycelium.loops_end",                                   test_mycelium_loops_end,                           false, NULL },
    { "mycelium.release_gives_way",                          test_mycelium_release_gives_way,                    false, NULL },
    { "mycelium.an_end_on_itself",                           test_mycelium_an_end_on_itself,                     false, NULL },
    { "mycelium.a_refused_claim_changes_nothing",            test_mycelium_a_refused_claim_changes_nothing,      false, NULL },
    { "mycelium.the_offer_may_go_between_the_looks",         test_mycelium_the_offer_may_go_between_the_looks,   false, NULL },
    { "mycelium.a_maker_gone_still_settles",                 test_mycelium_a_maker_gone_still_settles,           false, NULL },
    { "mycelium.a_claimed_end_is_its_holders",               test_mycelium_a_claimed_end_is_its_holders,         false, NULL },
    { "mycelium.long_chain",                                  test_mycelium_long_chain,                          false, NULL },
    { "mycelium.exit_ends_offers_before_it_is_seen",          test_mycelium_exit_ends_offers_before_it_is_seen,  false, NULL },
    { "mycelium.one_winner",                                  test_mycelium_one_winner,                          false, NULL },
    { "mycelium.system_calls",                                test_mycelium_system_calls,                        false, NULL },
    { "poll.ready_immediately_pollin",          test_poll_ready_immediately_pollin,          false, NULL },
    { "poll.irq_handle", test_poll_irq_handle, false, NULL },
    { "poll.irq_one_call", test_poll_irq_one_call, false, NULL },
    { "poll.irq_wakes_from_handler", test_poll_irq_wakes_from_handler, false, NULL },
    { "poll.ready_immediately_pollout",         test_poll_ready_immediately_pollout,         false, NULL },
    { "poll.timeout_zero_not_ready",            test_poll_timeout_zero_not_ready,            false, NULL },
    { "poll.timeout_positive_fires",            test_poll_timeout_positive_fires,            false, NULL },
    { "poll.long_timeout",                      test_poll_long_timeout,                      false, NULL },
    { "poll.long_calls",                        test_poll_long_calls,                        false, NULL },
    { "poll.block_then_wake_pollin",            test_poll_block_then_wake_pollin,            false, NULL },
    { "poll.pollhup_on_close_write_end",        test_poll_pollhup_on_close_write_end,        false, NULL },
    { "poll.cons_deferred_block_then_wake",     test_poll_cons_deferred_block_then_wake,     false, NULL },
    { "poll.multi_fd_one_ready",                test_poll_multi_fd_one_ready,                false, NULL },
    { "poll.bad_fd_revents_pollnval",           test_poll_bad_fd_revents_pollnval,           false, NULL },
    { "poll.bad_args_rejected",                 test_poll_bad_args_rejected,                 false, NULL },
    { "poll.always_ready_null_dev_poll",        test_poll_always_ready_null_dev_poll,        false, NULL },
    { "poll.pollerr_on_write_after_read_close", test_poll_pollerr_on_write_after_read_close, false, NULL },
    { "poll.unregister_after_fast_path",        test_poll_unregister_after_fast_path,        false, NULL },
    { "poll.devsrv_listener_immediate_pollin",  test_poll_devsrv_listener_immediate_pollin,  false, NULL },
    { "poll.devsrv_listener_empty_not_ready",   test_poll_devsrv_listener_empty_not_ready,   false, NULL },
    { "poll.devsrv_listener_block_then_wake",   test_poll_devsrv_listener_block_then_wake,   false, NULL },
    { "poll.devsrv_listener_pollhup_on_tombstone", test_poll_devsrv_listener_pollhup_on_tombstone, false, NULL },
    { "poll.devsrv_listener_unasked_parks",     test_poll_devsrv_listener_unasked_parks,     false, NULL },
    { "poll.devsrv_conn_pollin_on_send",        test_poll_devsrv_conn_pollin_on_send,        false, NULL },
    { "poll.devsrv_conn_pollout_immediate",     test_poll_devsrv_conn_pollout_immediate,     false, NULL },
    { "poll.devsrv_conn_pollhup_on_teardown",   test_poll_devsrv_conn_pollhup_on_teardown,   false, NULL },
    { "poll.devsrv_conn_block_then_wake_pollin", test_poll_devsrv_conn_block_then_wake_pollin, false, NULL },
    { "poll.devsrv_client_row", test_poll_devsrv_client_row, false, NULL },
    { "poll.devsrv_client_wakes_on_reply_only", test_poll_devsrv_client_wakes_on_reply_only, false, NULL },
    { "poll.devsrv_server_pollout_wakes_on_client_drain", test_poll_devsrv_server_pollout_wakes_on_client_drain, false, NULL },
    { "poll.devsrv_client_pollout_wakes_on_server_blocking_drain", test_poll_devsrv_client_pollout_wakes_on_server_blocking_drain, false, NULL },
    { "poll.devsrv_client_kernel_attached_pollnval", test_poll_devsrv_client_kernel_attached_pollnval, false, NULL },
    { "poll.devsrv_client_wakes_on_teardown", test_poll_devsrv_client_wakes_on_teardown, false, NULL },
    { "poll.timeout_survives_a_busy_list", test_poll_timeout_survives_a_busy_list, false, NULL },
    { "poll.the_first_due_time_ends_the_park", test_poll_the_first_due_time_ends_the_park, false, NULL },
    { "poll.a_due_time_beside_the_deadline", test_poll_a_due_time_beside_the_deadline, false, NULL },
    { "poll.death_ends_a_noise_driven_poll", test_poll_death_ends_a_noise_driven_poll, false, NULL },
    { "poll.stop_parks_a_noise_driven_poll", test_poll_stop_parks_a_noise_driven_poll, false, NULL },
    { "poll.caught_note_ends_park",          test_poll_caught_note_ends_park,          false, NULL },
    { "poll.caught_note_after_readiness_before_deadline", test_poll_caught_note_after_readiness_before_deadline, false, NULL },
    { "poll.caught_note_ends_a_noise_driven_poll", test_poll_caught_note_ends_a_noise_driven_poll, false, NULL },
    { "poll.caught_note_ends_pause",         test_poll_caught_note_ends_pause,         false, NULL },
    { "thread.kstack_watermark_follows_the_frontier", test_thread_kstack_watermark_follows_the_frontier, false, NULL },
    { "thread.kstack_fault_off_the_range_is_no_overflow", test_thread_kstack_fault_off_the_range_is_no_overflow, false, NULL },
    { "poll.noise_keeps_it_looping", test_poll_noise_keeps_it_looping, false, NULL },
    { "poll.a_continue_ends_no_plain_poll", test_poll_a_continue_ends_no_plain_poll, false, NULL },
    { "poll.noise_keeps_the_deadline", test_poll_noise_keeps_the_deadline, false, NULL },
    { "poll.null_obj_spoor_pollnval",           test_poll_null_obj_spoor_pollnval,           false, NULL },
    { "poll.mixed_spoor_and_srv",               test_poll_mixed_spoor_and_srv,               false, NULL },
    { "poll.max_nfds",                          test_poll_max_nfds,                          false, NULL },
    { "poll.long_call_sleeps_and_wakes",        test_poll_long_call_sleeps_and_wakes,        false, NULL },
    { "poll.long_call_is_paid_for",             test_poll_long_call_is_paid_for,             false, NULL },
    { "poll.arrays_are_counted_on_the_proc", test_poll_arrays_are_counted_on_the_proc, false, NULL },
    { "poll.pre_resolved_spoor",                test_poll_pre_resolved_spoor,                false, NULL },
    { "tty_read.waits_for_readiness", test_tty_read_waits_for_readiness, false, NULL },
    { "tty_read.from_behind_stops_the_job", test_tty_read_from_behind_stops_the_job, false, NULL },
    { "tty_read.stopped_wait_takes_nothing", test_tty_read_stopped_wait_takes_nothing, false, NULL },
    { "tty_read.resume_reaches_a_sleeper", test_tty_read_resume_reaches_a_sleeper, false, NULL },
    { "tty_read.from_behind_asks_again", test_tty_read_from_behind_asks_again, false, NULL },
    { "tty_read.fg_beats_the_stop", test_tty_read_fg_beats_the_stop, false, NULL },
    { "tty_read.stop_beats_the_request", test_tty_read_stop_beats_the_request, false, NULL },
    { "tty_read.resume_marks_first", test_tty_read_resume_marks_first, false, NULL },
    { "tty_read.a_handler_goes_first", test_tty_read_a_handler_goes_first, false, NULL },
    { "tty_read.refused_when_nothing_stops", test_tty_read_refused_when_nothing_stops, false, NULL },
    { "tty_read.caught", test_tty_read_caught, false, NULL },
    { "tty_read.asks_its_own_session", test_tty_read_asks_its_own_session, false, NULL },
    { "tty_read.nonblocking_open_file", test_tty_read_nonblocking_open_file, false, NULL },
    { "tty_read.loom", test_tty_read_loom, false, NULL },
    { "tty_read.short_of_memory", test_tty_read_short_of_memory, false, NULL },
    { "poll.wake_reaches_every_hook_in_batches", test_poll_wake_reaches_every_hook_in_batches, false, NULL },
    { "poll.wake_batches_owe_only_older_hooks", test_poll_wake_batches_owe_only_older_hooks, false, NULL },
    { "poll.wake_steps_over_another_walks_bookmark", test_poll_wake_steps_over_another_walks_bookmark, false, NULL },
    { "poll.wake_bookmark_alone_reads_empty", test_poll_wake_bookmark_alone_reads_empty, false, NULL },
    { "poll.one_hook_per_list_per_call", test_poll_one_hook_per_list_per_call, false, NULL },
    { "poll.dedupe_keeps_the_earlier_hook", test_poll_dedupe_keeps_the_earlier_hook, false, NULL },
    { "poll.owed_walk_runs_at_the_table_release", test_poll_owed_walk_runs_at_the_table_release, false, NULL },
    { "poll.owed_records_chain_once_and_cancel", test_poll_owed_records_chain_once_and_cancel, false, NULL },
    { "poll.owed_walk_owes_only_hooks_behind_the_bookmark", test_poll_owed_walk_owes_only_hooks_behind_the_bookmark, false, NULL },
    { "poll.notes_post_under_the_table_lock_owes_its_walk", test_poll_notes_post_under_the_table_lock_owes_its_walk, false, NULL },
    { "poll.reap_cancels_the_walks_owed_to_a_proc", test_poll_reap_cancels_the_walks_owed_to_a_proc, false, NULL },
    { "poll.cons_episode_walks_owed_under_the_table_lock", test_poll_cons_episode_walks_owed_under_the_table_lock, false, NULL },
    { "poll.deferred_walk_runs_at_the_outermost_release", test_poll_deferred_walk_runs_at_the_outermost_release, false, NULL },
    { "poll.dev9p_poll_lock_defers_its_walks", test_poll_dev9p_poll_lock_defers_its_walks, false, NULL },
    { "poll.deferred_ref_owner_holds_a_ref_across_the_walk", test_poll_deferred_ref_owner_holds_a_ref_across_the_walk, false, NULL },
    { "poll.deferred_walks_a_dying_owner_at_once", test_poll_deferred_walks_a_dying_owner_at_once, false, NULL },
    { "poll.deferred_await_waits_out_an_owed_walk", test_poll_deferred_await_waits_out_an_owed_walk, false, NULL },
    { "poll.srvconn_send_under_a_client_lock_owes_its_walk", test_poll_srvconn_send_under_a_client_lock_owes_its_walk, false, NULL },
    { "poll.srvconn_close_under_a_client_lock_outlives_its_walks", test_poll_srvconn_close_under_a_client_lock_outlives_its_walks, false, NULL },
    { "poll.pipe_hangup_under_a_client_lock_owes_its_walk", test_poll_pipe_hangup_under_a_client_lock_owes_its_walk, false, NULL },
    { "poll.pipe_room_walk_under_a_client_lock_is_owed", test_poll_pipe_room_walk_under_a_client_lock_is_owed, false, NULL },
    { "poll.await_yields_to_a_drainer_on_its_cpu", test_poll_await_yields_to_a_drainer_on_its_cpu, false, NULL },
    { "poll.select_waits_past_a_hangup",        test_poll_select_waits_past_a_hangup,        false, NULL },
    { "poll.sleep_for_waits",                   test_poll_sleep_for_waits,                   false, NULL },
    { "sys_pipe.allocates_two_distinct_spoor_handles", test_sys_pipe_allocates_two_distinct_spoor_handles, false, NULL },
    { "sys_pipe.proc_free_releases_handles",           test_sys_pipe_proc_free_releases_handles,           false, NULL },
    { "sys_pipe.handle_close_releases_one_end",        test_sys_pipe_handle_close_releases_one_end,        false, NULL },
    { "sys_pipe.fstat_reports_fifo",                   test_sys_pipe_fstat_reports_fifo,                   false, NULL },
    { "sys_rw.write_then_read_round_trip",             test_sys_rw_write_then_read_round_trip,             false, NULL },
    { "sys_rw.rights_check",                           test_sys_rw_rights_check,                           false, NULL },
    { "sys_rw.zero_length_validates_fd",               test_sys_rw_zero_length_validates_fd,               false, NULL },
    { "sys_rw.read_after_close_returns_eof",           test_sys_rw_read_after_close_returns_eof,           false, NULL },
    { "sys_rw.write_after_read_close_returns_epipe",   test_sys_rw_write_after_read_close_returns_epipe,   false, NULL },
    { "sys_prw.pipe_not_seekable",                      test_sys_prw_pipe_not_seekable,                      false, NULL },
    { "sys_prw.pread_devramfs_offset_and_cursor",       test_sys_pread_devramfs_offset_and_cursor,           false, NULL },
    { "sys_prw.rights_and_walkonly",                    test_sys_prw_rights_and_walkonly,                    false, NULL },
    { "sys_prw.bad_buffer_is_efault",                   test_sys_prw_bad_buffer_is_efault,                   false, NULL },
    { "sys_prw.no_room_for_the_stage",                  test_sys_prw_no_room_for_the_stage,                  false, NULL },
    { "sys_prw.a_short_answer_goes_on",                 test_sys_prw_a_short_answer_goes_on,                 false, NULL },
    { "sys_prw.a_long_call_gives_way",                  test_sys_prw_a_long_call_gives_way,                  false, NULL },
    { "sys_prw.a_long_call_parks_for_a_stop",           test_sys_prw_a_long_call_parks_for_a_stop,           false, NULL },
    { "sys_prw.a_long_write_is_staged_once",            test_sys_prw_a_long_write_is_staged_once,            false, NULL },
    { "sys_pipe.dup_spoor_handle_acquires_ref",        test_sys_pipe_dup_spoor_handle_acquires_ref,        false, NULL },
    { "sys_pipe.full_table_publishes_nothing",         test_sys_pipe_full_table_publishes_nothing,         false, NULL },
    { "sys_pipe.ring_comes_out_of_the_pool",          test_sys_pipe_ring_comes_out_of_the_pool,          false, NULL },
    { "sys_pipe.a_program_reads_the_errno",           test_sys_pipe_a_program_reads_the_errno,           false, NULL },
    { "userspace.pipe_probe_round_trip",               test_pipe_probe_round_trip,                         false, NULL },
    { "sys_attach_9p.rejection_paths",                 test_sys_attach_9p_rejection_paths,                 false, NULL },
    { "sys_attach_9p.names_root_by_its_pipe",          test_sys_attach_9p_names_root_by_its_pipe,          false, NULL },
    { "sys_attach_9p.stamps_attacher_end",             test_sys_attach_9p_stamps_attacher_end,             false, NULL },
    { "sys_attach_9p.whose_cache",                     test_sys_attach_9p_whose_cache,                     false, NULL },
    { "sys_attach_9p.session_is_paid_for",             test_sys_attach_9p_session_is_paid_for,             false, NULL },
    { "sys_attach_9p.claims_no_share",                 test_sys_attach_9p_claims_no_share,                 false, NULL },
    { "sys_attach_9p.declarations",                    test_sys_attach_9p_declarations,                    false, NULL },
    { "sys_mount.happy_path_grafts_pipe_spoor",        test_sys_mount_happy_path_grafts_pipe_spoor,        false, NULL },
    { "sys_mount.a_marked_point",                test_sys_mount_a_marked_point,              false, NULL },
    { "sys_mount.idempotent_on_duplicate",             test_sys_mount_idempotent_on_duplicate,             false, NULL },
    { "sys_mount.rejects_bad_fd",                      test_sys_mount_rejects_bad_fd,                      false, NULL },
    { "sys_mount.rejects_missing_right_read",          test_sys_mount_rejects_missing_right_read,          false, NULL },
    { "sys_mount.rejects_invalid_flags",               test_sys_mount_rejects_invalid_flags,               false, NULL },
    { "sys_mount.rejects_null_territory",              test_sys_mount_rejects_null_territory,              false, NULL },
    { "sys_unmount.removes_entry_and_drops_ref",       test_sys_unmount_removes_entry_and_drops_ref,       false, NULL },
    { "sys_unmount.rejects_nonexistent_target",        test_sys_unmount_rejects_nonexistent_target,        false, NULL },
    { "sys_mount.caller_close_keeps_mount_alive",      test_sys_mount_caller_close_keeps_mount_alive,      false, NULL },
    { "sys_mount.refuses_a_type_mismatch",             test_sys_mount_refuses_a_type_mismatch,             false, NULL },
    { "sys_mount.refuses_all_but_mrepl_at_a_file",     test_sys_mount_refuses_all_but_mrepl_at_a_file,     false, NULL },
    { "sys_mount.type_check_reads_only_qtdir",         test_sys_mount_type_check_reads_only_qtdir,         false, NULL },
    { "sys_mount.accepts_an_ordered_mount_at_a_directory", test_sys_mount_accepts_an_ordered_mount_at_a_directory, false, NULL },
    { "sys_mount.full_table_answers_enospc",           test_sys_mount_full_table_answers_enospc,           false, NULL },
    { "sys_mount.enomem_answers_enomem",               test_sys_mount_enomem_answers_enomem,               false, NULL },
    { "sys_mount.cycle_answers_eloop",                 test_sys_mount_cycle_answers_eloop,                 false, NULL },
    { "userspace.attach_probe_round_trip",             test_attach_probe_round_trip,                       false, NULL },
    { "sys_mlockall.cap_gate",                         test_sys_mlockall_cap_gate,                         false, NULL },
    { "sys_set_dumpable.one_way_to_zero",              test_sys_set_dumpable_one_way_to_zero,              false, NULL },
    { "sys_set_traceable.one_way_to_zero",             test_sys_set_traceable_one_way_to_zero,             false, NULL },
    { "sys_corvus_caps.kproc_has_new_caps",            test_sys_corvus_caps_kproc_has_new_caps,            false, NULL },
    { "kern_random.strong_source_seeded",              test_kern_random_strong_source_seeded,              false, NULL },
    { "kern_random.bytes_produces_nonzero",            test_kern_random_bytes_produces_nonzero,            false, NULL },
    { "chacha20.block_vector",                         test_chacha20_block_vector,                         false, NULL },
    { "chacha20.keystream_continuity",                 test_chacha20_keystream_continuity,                 false, NULL },
    { "kern_random.two_reads_differ",                  test_kern_random_two_reads_differ,                  false, NULL },
    { "kern_random.large_read_nonzero",                test_kern_random_large_read_nonzero,                false, NULL },
    { "kern_random.virtio_reseed",                     test_kern_random_virtio_reseed,                     false, NULL },
    { "kern_random.rng200_reseed",                     test_kern_random_rng200_reseed,                     false, NULL },
    { "kern_random.failed_reseed_is_said",             test_kern_random_failed_reseed_is_said,             false, NULL },
    { "kern_random.virtio_deadline_ticks",             test_kern_random_virtio_deadline_ticks,             false, NULL },
    { "sys_spawn.happy_path",                          test_sys_spawn_happy_path,                          false, NULL },
    { "sys_spawn.rejects_null_name",                   test_sys_spawn_rejects_null_name,                   false, NULL },
    { "sys_spawn.rejects_zero_len",                    test_sys_spawn_rejects_zero_len,                    false, NULL },
    { "sys_spawn.rejects_oversize_name",               test_sys_spawn_rejects_oversize_name,               false, NULL },
    { "sys_spawn.rejects_missing_binary",              test_sys_spawn_rejects_missing_binary,              false, NULL },
    { "sys_spawn.rejects_embedded_nul",                test_sys_spawn_rejects_embedded_nul,                false, NULL },
    { "sys_wait_pid.no_children_returns_neg1",         test_sys_wait_pid_no_children_returns_neg1,         false, NULL },
    { "sys_spawn_with_fds.rejects_oversize_fd_count",  test_sys_spawn_with_fds_rejects_oversize_fd_count,  false, NULL },
    { "sys_spawn_with_fds.rejects_bad_fd",             test_sys_spawn_with_fds_rejects_bad_fd,             false, NULL },
    { "sys_spawn_with_fds.rejects_non_spoor_fd",       test_sys_spawn_with_fds_rejects_non_spoor_fd,       false, NULL },
    { "sys_spawn_with_fds.rejects_missing_binary",     test_sys_spawn_with_fds_rejects_missing_binary,     false, NULL },
    { "sys_spawn_with_fds.zero_count_succeeds",        test_sys_spawn_with_fds_zero_count_succeeds,        false, NULL },
    { "sys_spawn_with_fds.child_rights_subset_of_parent", test_sys_spawn_with_fds_child_rights_subset_of_parent, false, NULL },
    { "sys_spawn.killed_child_delivers_pipe_eof_before_reap", test_sys_spawn_killed_child_delivers_pipe_eof_before_reap, false, NULL },
    { "sys_spawn.joined_multithread_child_delivers_pipe_eof_before_reap", test_sys_spawn_joined_multithread_child_delivers_pipe_eof_before_reap, false, NULL },
    { "sys_spawn_with_caps.happy_path_zero_mask",      test_sys_spawn_with_caps_happy_path_zero_mask,      false, NULL },
    { "sys_spawn_with_caps.happy_path_subset_of_parent", test_sys_spawn_with_caps_happy_path_subset_of_parent, false, NULL },
    { "sys_spawn_with_caps.clamps_to_parent",          test_sys_spawn_with_caps_clamps_to_parent,          false, NULL },
    { "sys_spawn_with_caps.rejects_missing_binary",    test_sys_spawn_with_caps_rejects_missing_binary,    false, NULL },
    { "sys_spawn_with_caps.rejects_oversize_name",     test_sys_spawn_with_caps_rejects_oversize_name,     false, NULL },
    { "sys_spawn_full.happy_path_fds_and_caps",        test_sys_spawn_full_happy_path_fds_and_caps,        false, NULL },
    { "sys_spawn_full.zero_count_zero_mask_succeeds",  test_sys_spawn_full_zero_count_zero_mask_succeeds,  false, NULL },
    { "sys_spawn_full.rejects_oversize_fd_count",      test_sys_spawn_full_rejects_oversize_fd_count,      false, NULL },
    { "sys_spawn_full.rejects_bad_fd",                 test_sys_spawn_full_rejects_bad_fd,                 false, NULL },
    { "sys_spawn_full.rejects_missing_binary",         test_sys_spawn_full_rejects_missing_binary,         false, NULL },
    { "sys_spawn_with_perms.zero_perm_is_spawn_full",  test_sys_spawn_with_perms_zero_perm_is_spawn_full,  false, NULL },
    { "sys_spawn_with_perms.console_attached_grants_may_post", test_sys_spawn_with_perms_console_attached_grants_may_post, false, NULL },
    { "sys_spawn_with_perms.rejects_non_console_attached_parent", test_sys_spawn_with_perms_rejects_non_console_attached_parent, false, NULL },
    { "sys_spawn_with_perms.rejects_unknown_perm_bits", test_sys_spawn_with_perms_rejects_unknown_perm_bits, false, NULL },
    { "sys_spawn_with_perms.holder_delegates_may_post", test_sys_spawn_with_perms_holder_delegates_may_post, false, NULL },
    { "sys_spawn_with_perms.console_trusted_not_delegable", test_sys_spawn_with_perms_console_trusted_not_delegable, false, NULL },
    { "sys_spawn_with_perms.console_owner_grant_gate",  test_sys_spawn_with_perms_console_owner_grant_gate,  false, NULL },
    { "sys_spawn_with_perms.console_owner_set_wiring",  test_sys_spawn_with_perms_console_owner_set_wiring,  false, NULL },
    { "sys_spawn_with_perms.seat_roles", test_sys_spawn_with_perms_seat_roles, false, NULL },
    { "sys_spawn_with_perms.renderer_gate",             test_sys_spawn_with_perms_renderer_gate,             false, NULL },
    { "sys_spawn_with_perms.seal_blocks_debug_and_dump", test_sys_spawn_with_perms_seal_blocks_debug_and_dump, false, NULL },
    { "sys_spawn_full_argv.no_argv_acts_as_spawn_with_perms", test_sys_spawn_full_argv_no_argv_acts_as_spawn_with_perms, false, NULL },
    { "sys_spawn_full_argv.golden_argc4",              test_sys_spawn_full_argv_golden_argc4,              false, NULL },
    { "sys_spawn_full_argv.rejects_argc_over_max",     test_sys_spawn_full_argv_rejects_argc_over_max,     false, NULL },
    { "sys_spawn_full_argv.rejects_data_len_over_max", test_sys_spawn_full_argv_rejects_data_len_over_max, false, NULL },
    { "sys_spawn_full_argv.rejects_missing_trailing_nul", test_sys_spawn_full_argv_rejects_missing_trailing_nul, false, NULL },
    { "sys_spawn_full_argv.rejects_nul_count_mismatch", test_sys_spawn_full_argv_rejects_nul_count_mismatch, false, NULL },
    { "sys_spawn_full_argv.rejects_argc_with_zero_data_len", test_sys_spawn_full_argv_rejects_argc_with_zero_data_len, false, NULL },
    { "sys_spawn_full_argv.rejects_zero_argc_with_nonzero_data", test_sys_spawn_full_argv_rejects_zero_argc_with_nonzero_data, false, NULL },
    // R1 F11 fix: console-attached gate test (uses proc_alloc to make
    // a fresh non-attached Proc, independent of kproc's flag state).
    { "sys_spawn_full_argv.rejects_non_console_attached_perm_flags", test_sys_spawn_full_argv_rejects_non_console_attached_perm_flags, false, NULL },
    { "sys_spawn_full_argv.validate_req_golden",       test_sys_spawn_full_argv_validate_req_golden,       false, NULL },
    { "sys_spawn_full_argv.validate_req_rejects_unknown_ext_bits", test_sys_spawn_full_argv_validate_req_rejects_unknown_ext_bits, false, NULL },
    { "sys_spawn_full_argv.validate_req_rejects_unknown_perm_bits", test_sys_spawn_full_argv_validate_req_rejects_unknown_perm_bits, false, NULL },
    { "sys_spawn_full_argv.validate_req_pheno_flags", test_sys_spawn_full_argv_validate_req_pheno_flags, false, NULL },
    { "sys_spawn_full_argv.validate_req_rejects_oversize_fields", test_sys_spawn_full_argv_validate_req_rejects_oversize_fields, false, NULL },
    { "birth_hold.validate_req",               test_birth_hold_validate_req,               false, NULL },
    { "birth_hold.publication_mark",           test_birth_hold_publication_mark,           false, NULL },
    { "birth_hold.released_predicate",         test_birth_hold_released_predicate,         false, NULL },
    { "birth_hold.susp_follows_the_spawner",   test_birth_hold_susp_follows_the_spawner,   false, NULL },
    { "birth_hold.lone_resume_ends_the_wait", test_birth_hold_lone_resume_ends_the_wait, false, NULL },
    { "birth_hold.parked_wakes_birth_wait",    test_birth_hold_parked_wakes_birth_wait,    false, NULL },
    { "birth_hold.orphan_rule",                test_birth_hold_orphan_rule,                false, NULL },
    { "birth_hold.birth_wait_survives_latch",  test_birth_hold_birth_wait_survives_latch,  false, NULL },
    { "birth_hold.held_spawn_parks",           test_birth_hold_held_spawn_parks,           false, NULL },
    { "birth_hold.held_spawn_death_wins",      test_birth_hold_held_spawn_death_wins,      false, NULL },
    { "first_entry.spawn_into_stop_parks",     test_first_entry_spawn_into_stop_parks,     false, NULL },
    { "first_entry.exec_into_stop_parks",      test_first_entry_exec_into_stop_parks,      false, NULL },
    { "first_entry.newborn_inherits_the_mask", test_first_entry_newborn_inherits_the_mask, false, NULL },
    { "spawn_cwd.child_born_in_cwd",           test_spawn_cwd_child_born_in_cwd,           false, NULL },
    { "spawn_cwd.image_joins_child_cwd",       test_spawn_cwd_image_joins_child_cwd,       false, NULL },
    { "spawn_cwd.refusals",                    test_spawn_cwd_refusals,                    false, NULL },
    { "spawn_cwd.thread_budget_resolves",      test_spawn_cwd_thread_budget_resolves,      false, NULL },
    { "spawn_env.block_parse",                 test_spawn_env_block_parse,                 false, NULL },
    { "spawn_env.install_refills",             test_spawn_env_install_refills,             false, NULL },
    { "spawn_env.child_gets_block",            test_spawn_env_child_gets_block,            false, NULL },
    { "spawn_env.refusals",                    test_spawn_env_refusals,                    false, NULL },
    { "spawn_env.copies_are_counted_on_the_proc", test_spawn_env_copies_are_counted_on_the_proc, false, NULL },
    { "spawn_env.one_image_at_a_time", test_spawn_env_one_image_at_a_time, false, NULL },
    { "spawn_env.account_tail",                test_spawn_env_account_tail,                false, NULL },
    { "spawn_root.a_directory",                test_spawn_root_a_directory,                false, NULL },
    { "spawn_root.none",                       test_spawn_root_none,                       false, NULL },
    { "spawn_root.no_path_resolves",           test_spawn_root_no_path_resolves,           false, NULL },
    { "spawn_root.no_code",                    test_spawn_root_no_code,                    false, NULL },
    { "spawn_root.ends_with_its_parent",       test_spawn_root_ends_with_its_parent,       false, NULL },
    { "spawn_root.goes_when_ended",            test_spawn_root_goes_when_ended,            false, NULL },
    { "spawn_root.no_server_of_its_own",       test_spawn_root_no_server_of_its_own,       false, NULL },
    { "spawn_root.no_session_by_name",           test_spawn_root_no_session_by_name,         false, NULL },
    { "spawn_root.confined_from_birth",        test_spawn_root_confined_from_birth,        false, NULL },
    { "spawn_root.the_tail",                   test_spawn_root_the_tail,                   false, NULL },
    { "spawn_root.an_open_directory",          test_spawn_root_an_open_directory,          false, NULL },
    { "spawn_root.a_new_root",                 test_spawn_root_a_new_root,                 false, NULL },
    { "spawn_root.the_directory_itself",       test_spawn_root_the_directory_itself,       false, NULL },
    { "spawn_root.a_union",                    test_spawn_root_a_union,                    false, NULL },
    { "spawn_root.confined_with_a_root",       test_spawn_root_confined_with_a_root,       false, NULL },
    { "spawn_root.a_joined_root",              test_spawn_root_a_joined_root,              false, NULL },
    { "spawn_root.a_service_file_stays",       test_spawn_root_a_service_file_stays,       false, NULL },
    { "spawn_job.a_group",                     test_spawn_job_a_group,                     false, NULL },
    { "spawn_job.a_terminal",                  test_spawn_job_a_terminal,                  false, NULL },
    { "spawn_job.where_its_parent_is",         test_spawn_job_where_its_parent_is,         false, NULL },
    { "spawn_job.a_redeem_meets_the_fork",     test_spawn_job_a_redeem_meets_the_fork,     false, NULL },
    { "spawn_job.the_tail",                    test_spawn_job_the_tail,                    false, NULL },
    { "spawn_job.a_session",                    test_spawn_job_a_session,                    false, NULL },
    { "spawn_job.a_refused_session",            test_spawn_job_a_refused_session,            false, NULL },
    { "spawn_job.a_login_ends_all",             test_spawn_job_a_login_ends_all,             false, NULL },
    { "userspace.stratumd_stub_round_trip",            test_stratumd_stub_round_trip,                      false, NULL },
    { "userspace.stratumd_stub_fs_round_trip",         test_stratumd_stub_fs_round_trip,                   false, NULL },
    { "userspace.stratumd_stub_walk_round_trip",       test_stratumd_stub_walk_round_trip,                 false, NULL },
    { "userspace.stub_driver_round_trip",              test_stub_driver_round_trip,                        false, NULL },
    { "userspace.irq_latency_bench_failure", test_irq_latency_bench_failure, false, NULL },
    { "userspace.irq_latency_bench",   test_irq_latency_bench,             false, NULL },
    { "caps.kproc_has_all",            test_caps_kproc_has_all,            false, NULL },
    { "caps.kproc_has_hw_create",      test_caps_kproc_has_hw_create,      false, NULL },
    { "caps.rfork_child_has_none",     test_caps_rfork_child_has_none,     false, NULL },
    { "caps.rfork_with_caps_grants_subset",
                                       test_caps_rfork_with_caps_grants_subset,
                                                                           false, NULL },
    { "caps.rfork_with_caps_clamps_to_parent",
                                       test_caps_rfork_with_caps_clamps_to_parent,
                                                                           false, NULL },
    { "caps.rfork_with_caps_zero_mask",
                                       test_caps_rfork_with_caps_zero_mask,
                                                                           false, NULL },
    { "caps.rfork_strips_elevation_only",
                                       test_caps_rfork_strips_elevation_only,
                                                                           false, NULL },
    { "caps.rfork_inherits_legate_scope",
                                       test_caps_rfork_inherits_legate_scope,
                                                                           false, NULL },
    { "caps.rfork_flows_under_propagating_scope",
                                       test_caps_rfork_flows_under_propagating_scope,
                                                                           false, NULL },
    { "caps.rfork_no_flow_without_propagating",
                                       test_caps_rfork_no_flow_without_propagating,
                                                                           false, NULL },
    { "caps.rfork_flow_bounded_by_mask",
                                       test_caps_rfork_flow_bounded_by_mask,
                                                                           false, NULL },
    { "mmio_handle.create_basic",      test_mmio_handle_create_basic,      false, NULL },
    { "mmio_handle.kernel_holds_every_frame",
                                       test_mmio_handle_kernel_holds_every_frame,
                                                                           false, NULL },
    { "mmio_handle.create_misaligned_rejected",
                                       test_mmio_handle_create_misaligned_rejected,
                                                                           false, NULL },
    { "mmio_handle.create_zero_size_rejected",
                                       test_mmio_handle_create_zero_size_rejected,
                                                                           false, NULL },
    { "mmio_handle.create_overflow_rejected",
                                       test_mmio_handle_create_overflow_rejected,
                                                                           false, NULL },
    { "mmio_handle.create_overlap_rejected",
                                       test_mmio_handle_create_overlap_rejected,
                                                                           false, NULL },
    { "mmio_handle.create_adjacent_ok",
                                       test_mmio_handle_create_adjacent_ok,
                                                                           false, NULL },
    { "mmio_handle.create_over_ram_rejected",
                                       test_mmio_handle_create_over_ram_rejected,
                                                                           false, NULL },
    { "mmio_handle.create_unref_releases_slot",
                                       test_mmio_handle_create_unref_releases_slot,
                                                                           false, NULL },
    { "mmio_handle.live_count_round_trip",
                                       test_mmio_handle_double_unref_extincts,
                                                                           false, NULL },
    { "mmio_handle.kernel_reserved_rejected",
                                       test_mmio_handle_create_kernel_reserved_rejected,
                                                                           false, NULL },
    { "mmio_handle.virtio_mmio_claimable",
                                       test_mmio_handle_virtio_mmio_claimable,
                                                                           false, NULL },
    { "mmio_handle.out_of_ips_rejected",
                                       test_mmio_handle_create_out_of_ips_rejected,
                                                                           false, NULL },
    { "handle_hw.mmio_dup_rejected",   test_handle_hw_mmio_dup_rejected,   false, NULL },
    { "handle_hw.irq_dup_rejected",    test_handle_hw_irq_dup_rejected,    false, NULL },
    { "handle_hw.mmio_close_releases_claim",
                                       test_handle_hw_mmio_close_releases_claim,
                                                                           false, NULL },
    { "handle_hw.irq_close_releases_intid",
                                       test_handle_hw_irq_close_releases_intid,
                                                                           false, NULL },
    { "handle_hw.irq_kernel_reserved_rejected",
                                       test_handle_hw_irq_kernel_reserved_rejected,
                                                                           false, NULL },
    { "handle_hw.irq_out_of_range_rejected",
                                       test_handle_hw_irq_out_of_range_rejected,
                                                                           false, NULL },
    { "handle_hw.mmio_create_answers_each_cause",
                                       test_handle_hw_mmio_create_answers_each_cause,
                                                                           false, NULL },
    { "handle_hw.irq_create_answers_each_cause",
                                       test_handle_hw_irq_create_answers_each_cause,
                                                                           false, NULL },
    { "handle_hw.dma_create_answers_each_cause",
                                       test_handle_hw_dma_create_answers_each_cause,
                                                                           false, NULL },
    { "handle_hw.dma_create_weave_answers_each_cause",
                                       test_handle_hw_dma_create_weave_answers_each_cause,
                                                                           false, NULL },
    { "handle_hw.dma_create_gpu_bo_answers_each_cause",
                                       test_handle_hw_dma_create_gpu_bo_answers_each_cause,
                                                                           false, NULL },
    { "handle_hw.pci_claim_answers_each_cause",
                                       test_handle_hw_pci_claim_answers_each_cause,
                                                                           false, NULL },
    { "burrow_mmio.create_basic",      test_burrow_mmio_create_basic,      false, NULL },
    { "burrow_mmio.create_null_rejected",
                                       test_burrow_mmio_create_null_rejected, false, NULL },
    { "burrow_mmio.create_holds_kobj_ref",
                                       test_burrow_mmio_create_holds_kobj_ref, false, NULL },
    { "burrow_mmio.unref_releases_kobj_ref",
                                       test_burrow_mmio_unref_releases_kobj_ref, false, NULL },
    { "burrow_mmio.acquire_mapping_works",
                                       test_burrow_mmio_acquire_mapping_works, false, NULL },
    { "burrow_mmio.lifecycle_round_trip",
                                       test_burrow_mmio_lifecycle_round_trip, false, NULL },
    { "mmio_map.install_vma",          test_mmio_map_install_vma,          false, NULL },
    { "mmio_map.comes_with_its_leaves", test_mmio_map_comes_with_its_leaves, false, NULL },
    { "mmio_map.overlap_rejected",     test_mmio_map_overlap_rejected,     false, NULL },
    { "mmio_map.proc_free_releases_kobj",
                                       test_mmio_map_proc_free_releases_kobj, false, NULL },
    { "dma_handle.create_basic",       test_dma_handle_create_basic,       false, NULL },
    { "dma_handle.zero_size_rejected", test_dma_handle_create_zero_size_rejected,
                                                                           false, NULL },
    { "dma_handle.oversize_rejected",  test_dma_handle_create_oversize_rejected,
                                                                           false, NULL },
    { "dma_handle.round_up_to_page",   test_dma_handle_create_round_up_to_page,
                                                                           false, NULL },
    { "dma_handle.distinct_pa",        test_dma_handle_distinct_pa,        false, NULL },
    { "dma_handle.unref_releases_chunk",
                                       test_dma_handle_unref_releases_chunk,
                                                                           false, NULL },
    { "dma_handle.zero_init",          test_dma_handle_zero_init,          false, NULL },
    { "devmem.small_from_below_frames_from_above", test_devmem_small_from_below_frames_from_above, false, NULL },
    { "devmem.a_buffer_is_given_once", test_devmem_a_buffer_is_given_once, false, NULL },
    { "devmem.is_not_cached_in_a_program", test_devmem_is_not_cached_in_a_program, false, NULL },
    { "devmem.who_learns_where_a_surface_lies", test_devmem_who_learns_where_a_surface_lies, false, NULL },
    { "devmem.lost_under_the_name_of_who_was_told", test_devmem_lost_under_the_name_of_who_was_told, false, NULL },
    { "devmem.a_frame_wants_an_allowance_as_large", test_devmem_a_frame_wants_an_allowance_as_large, false, NULL },
    { "devmem.a_device_may_outlive_its_driver", test_devmem_a_device_may_outlive_its_driver, false, NULL },
    { "devmem.its_pages_go_to_nobody_again", test_devmem_its_pages_go_to_nobody_again, false, NULL },
    { "devmem.a_map_that_fails_tells_nobody", test_devmem_a_map_that_fails_tells_nobody, false, NULL },
    { "devmem.only_so_much_is_told", test_devmem_only_so_much_is_told, false, NULL },
    { "devmem.no_room_is_no_buffer", test_devmem_no_room_is_no_buffer, false, NULL },
    { "devmem.says_who_and_how_much", test_devmem_says_who_and_how_much, false, NULL },
    { "devmem.registers_that_go_stop_their_device", test_devmem_registers_that_go_stop_their_device, false, NULL },
    { "burrow_dma.create_basic",       test_burrow_dma_create_basic,       false, NULL },
    { "burrow_dma.create_null_rejected",
                                       test_burrow_dma_create_null_rejected, false, NULL },
    { "burrow_dma.holds_kobj_ref",     test_burrow_dma_holds_kobj_ref,     false, NULL },
    { "burrow_dma.lifecycle_round_trip",
                                       test_burrow_dma_lifecycle_round_trip,
                                                                           false, NULL },
    { "dma_map.install_vma",           test_dma_map_install_vma,           false, NULL },
    { "dma_map.proc_free_releases_kobj",
                                       test_dma_map_proc_free_releases_kobj,
                                                                           false, NULL },
    { "dma_map.buffer_pays_retention", test_dma_buffer_pays_retention,     false, NULL },
    { "dma_map.each_remover_settles",  test_dma_each_remover_settles,      false, NULL },
    { "dma_map.retention_ends_last",   test_dma_retention_ends_last,       false, NULL },
    { "dma_map.plan_is_what_an_object_takes", test_dma_plan_is_what_an_object_takes, false, NULL },
    { "dma_map.a_limit_refuses_a_buffer", test_dma_a_limit_refuses_a_buffer, false, NULL },
    { "skein.blocks_tile_the_buffer",  test_skein_blocks_tile_the_buffer,  false, NULL },
    { "skein.offset_resolution",       test_skein_offset_resolution,       false, NULL },
    { "skein.small_weave_stays_one_block",
                                       test_skein_small_weave_stays_one_block,
                                                                           false, NULL },
    { "skein.scope_plain_never_scatters",
                                       test_skein_scope_plain_never_scatters,
                                                                           false, NULL },
    { "skein.gpu_bo_scatters",         test_skein_gpu_bo_scatters,         false, NULL },
    { "skein.gpu_buffer_asks_the_pool", test_skein_gpu_buffer_asks_the_pool, false, NULL },
    { "skein.full_envelope_weave",     test_skein_full_envelope_weave,     false, NULL },
    { "skein.zero_init_across_blocks", test_skein_zero_init_across_blocks, false, NULL },
    { "skein.one_block_resolves_throughout",
                                       test_skein_one_block_resolves_throughout,
                                                                           false, NULL },
    { "skein.stride_is_the_objects_not_the_constant",
                                       test_skein_stride_is_the_objects_not_the_constant,
                                                                           false, NULL },
    { "dma_segments.refuses_not_truncates",
                                       test_dma_segments_refuses_rather_than_truncates,
                                                                           false, NULL },
    { "perm.check_owner_group_other",  test_perm_check_owner_group_other,  false, NULL },
    { "perm.check_owner_first",        test_perm_check_owner_first_authoritative, false, NULL },
    { "perm.check_hostowner_override", test_perm_check_hostowner_override, false, NULL },
    { "perm.in_group",                 test_perm_in_group,                 false, NULL },
    { "perm.want_for_omode",           test_perm_want_for_omode,           false, NULL },
    { "perm.create_mode",              test_perm_create_mode,              false, NULL },
    { "perm.rights_for_omode",         test_perm_rights_for_omode,         false, NULL },
    { "perm.oexec_no_read_leak",       test_perm_oexec_no_read_leak,       false, NULL },
    { "perm.wstat_policy",             test_perm_wstat_policy,             false, NULL },
    { "perm.devramfs_enforced_real_metadata",
                                       test_perm_devramfs_enforced_real_metadata, false, NULL },
    { "perm.dev_flags",                test_perm_dev_flags,                false, NULL },
    { "perm.check_dac_override_cap",   test_perm_check_dac_override_cap,   false, NULL },
    { "perm.wstat_chown_cap",          test_perm_wstat_chown_cap,          false, NULL },
    { "perm.check_want_zero_denied",   test_perm_check_want_zero_denied,   false, NULL },
    { "perm.wstat_rejects_unknown_valid_bit",
                                       test_perm_wstat_rejects_unknown_valid_bit, false, NULL },
    { "perm.wstat_times",              test_perm_wstat_times,              false, NULL },
    { "path.make_root",                test_path_make_root,                false, NULL },
    { "path.addelem_forms",            test_path_addelem_forms,            false, NULL },
    { "path.parent_forms",             test_path_parent_forms,             false, NULL },
    { "path.addelem_overflow_null",    test_path_addelem_overflow_null,    false, NULL },
    { "path.ref_balance",              test_path_ref_balance,              false, NULL },
    { "path.spoor_clone_shares",       test_path_spoor_clone_shares,       false, NULL },
    { "path.spoor_extend",             test_path_spoor_extend,             false, NULL },
    { "path.spoor_transplant",         test_path_spoor_transplant,         false, NULL },
    { "stalk.resolve_multi",           test_stalk_resolve_multi,           false, NULL },
    { "stalk.resolve_deep",            test_stalk_resolve_deep,            false, NULL },
    { "stalk.leading_and_double_slash", test_stalk_leading_and_double_slash, false, NULL },
    { "stalk.dot_noop",                test_stalk_dot_noop,                false, NULL },
    { "stalk.dotdot_pop",              test_stalk_dotdot_pop,              false, NULL },
    { "stalk.dotdot_containment",      test_stalk_dotdot_containment,      false, NULL },
    { "stalk.xsearch_deny",            test_stalk_xsearch_deny,            false, NULL },
    { "stalk.missing_component",       test_stalk_missing_component,       false, NULL },
    { "stalk.err_codes",               test_stalk_err_codes,               false, NULL },
    { "stalk.walk_attrs_unknown_failure", test_stalk_walk_attrs_unknown_failure, false, NULL },
    { "stalk.walk_attrs_unknown_mount_split", test_stalk_walk_attrs_unknown_mount_split, false, NULL },
    { "stalk.notdir",                  test_stalk_notdir,                  false, NULL },
    { "stalk.dot_notdir",              test_stalk_dot_notdir,              false, NULL },
    { "stalk.dot_notdir_mount",        test_stalk_dot_notdir_mount,        false, NULL },
    { "stalk.dot_xsearch",              test_stalk_dot_xsearch,              false, NULL },
    { "stalk.trailing_slash",          test_stalk_trailing_slash,          false, NULL },
    { "stalk.trailing_slash_mount",    test_stalk_trailing_slash_mount,    false, NULL },
    { "stalk.opath_no_open",           test_stalk_opath_no_open,           false, NULL },
    { "stalk.open_root",               test_stalk_open_root,               false, NULL },
    { "stalk.open_replace",            test_stalk_open_replace,            false, NULL },
    { "stalk.depth_cap",               test_stalk_depth_cap,               false, NULL },
    { "stalk.lifetime_no_leak",        test_stalk_lifetime_no_leak,        false, NULL },
    { "stalk.long_component_bound",    test_stalk_long_component_bound,    false, NULL },
    { "stalk.cross_mount",             test_stalk_cross_mount,             false, NULL },
    { "stalk.cross_mount_final_quarry", test_stalk_cross_mount_final_quarry, false, NULL },
    { "stalk.cross_mount_xsearch_deny", test_stalk_cross_mount_xsearch_deny, false, NULL },
    { "stalk.mount_amode_no_cross",    test_stalk_mount_amode_no_cross,    false, NULL },
    { "stalk.cross_mount_chain",       test_stalk_cross_mount_chain,       false, NULL },
    { "stalk.cross_mount_no_leak",     test_stalk_cross_mount_no_leak,     false, NULL },
    { "stalk.cross_mount_reason",      test_stalk_cross_mount_reason,      false, NULL },
    { "stalk.no_memory_is_said",       test_stalk_no_memory_is_said,       false, NULL },
    { "stalk.cross_takes_no_fid",      test_stalk_cross_takes_no_fid,     false, NULL },
    { "stalk.crossed_answer_fid",      test_stalk_crossed_answer_has_its_own_fid, false, NULL },
    { "stalk.opened_source_not_lent",  test_stalk_opened_source_is_not_lent, false, NULL },
    { "stalk.lent_spoor",              test_stalk_lent_spoor,             false, NULL },
    { "stalk.cross_parity",            test_stalk_cross_parity,           false, NULL },
    { "stalk.depth_cap_through_a_mount", test_stalk_depth_cap_through_a_mount, false, NULL },
    { "stalk.union_walk",              test_stalk_union_walk,              false, NULL },
    { "stalk.union_order",             test_stalk_union_order,             false, NULL },
    { "stalk.union_xskip",             test_stalk_union_xskip,             false, NULL },
    { "stalk.union_readdir",           test_stalk_union_readdir,           false, NULL },
    { "stalk.union_readdir_paginate",  test_stalk_union_readdir_paginate,  false, NULL },
    { "stalk.union_readdir_nontagged", test_stalk_union_readdir_nontagged, false, NULL },
    { "stalk.union_create",            test_stalk_union_create,            false, NULL },
    { "stalk.union_create_first_wins", test_stalk_union_create_first_wins, false, NULL },
    { "stalk.union_create_no_target",  test_stalk_union_create_no_target,  false, NULL },
    { "stalk.union_one_member_creates_alike", test_stalk_union_one_member_creates_alike, false, NULL },
    { "stalk.union_past_the_inline_snapshot", test_stalk_union_past_the_inline_snapshot, false, NULL },
    { "stalk.union_member_holding",    test_stalk_union_member_holding,    false, NULL },
    { "stalk.union_note_ends_the_search", test_stalk_union_note_ends_the_search, false, NULL },
    { "stalk.union_remove_uncrossed",  test_stalk_union_remove_uncrossed,  false, NULL },
    { "stalk.union_fd_base",           test_stalk_union_fd_base,           false, NULL },
    { "stalk.union_opath_base",        test_stalk_union_opath_base,        false, NULL },
    { "stalk.union_zero_component",    test_stalk_union_zero_component,    false, NULL },
    { "stalk.union_dissolved_degrades", test_stalk_union_dissolved_degrades, false, NULL },
    { "stalk.dotdot_crossed_base_floor", test_stalk_dotdot_crossed_base_floor, false, NULL },
    { "stalk.union_live_dotdot_walks_unopened", test_stalk_union_live_dotdot_walks_unopened, false, NULL },
    { "stalk.union_dissolved_point_unreachable", test_stalk_union_dissolved_point_unreachable, false, NULL },
    { "stalk.remove_parent_reports_union_point", test_stalk_remove_parent_reports_union_point, false, NULL },
    { "stalk.mount_names_crossed_base", test_stalk_mount_names_crossed_base, false, NULL },
    { "stalk.mount_names_the_handles_union", test_stalk_mount_names_the_handles_union, false, NULL },
    { "stalk.union_dissolved_helper", test_stalk_union_dissolved_helper, false, NULL },
    { "stalk.union_covered_walk",        test_stalk_union_covered_walk,     false, NULL },
    { "stalk.union_covered_after",       test_stalk_union_covered_after,    false, NULL },
    { "stalk.union_covered_readdir",     test_stalk_union_covered_readdir,  false, NULL },
    { "stalk.union_covered_create",      test_stalk_union_covered_create,   false, NULL },
    { "stalk.union_own_create",          test_stalk_union_own_create,       false, NULL },
    { "stalk.union_covered_unmount",     test_stalk_union_covered_unmount,  false, NULL },
    { "stalk.union_covered_dissolved",   test_stalk_union_covered_dissolved, false, NULL },
    { "stalk.union_covered_holder",      test_stalk_union_covered_holder,   false, NULL },
    { "stalk.union_elsewhere",             test_stalk_union_elsewhere,        false, NULL },
    { "stalk.union_elsewhere_itself",      test_stalk_union_elsewhere_itself, false, NULL },
    { "stalk.union_elsewhere_and_back",    test_stalk_union_elsewhere_and_back, false, NULL },
    { "stalk.union_elsewhere_create",      test_stalk_union_elsewhere_create, false, NULL },
    { "stalk.union_marks",                       test_stalk_union_marks,                     false, NULL },
    { "stalk.union_on_the_base",                 test_stalk_union_on_the_base,               false, NULL },
    { "stalk.union_on_an_opened_base",           test_stalk_union_on_an_opened_base,         false, NULL },
    { "stalk.union_seen_one_way",                test_stalk_union_seen_one_way,              false, NULL },
    { "stalk.union_taken_apart",                 test_stalk_union_taken_apart,               false, NULL },
    { "stalk.union_listed_for_nothing",          test_stalk_union_listed_for_nothing,        false, NULL },
    { "stalk.pheno_after_dotdot",                test_stalk_pheno_after_dotdot,              false, NULL },
    { "stalk.pheno_symlink_reanchor",  test_stalk_pheno_symlink_reanchor,  false, NULL },
    { "stalk.path_accumulate",         test_stalk_path_accumulate,         false, NULL },
    { "stalk.path_dotdot",             test_stalk_path_dotdot,             false, NULL },
    { "stalk.path_cross_transplant",   test_stalk_path_cross_transplant,   false, NULL },
    { "stalk.path_adopt_transplant",   test_stalk_path_adopt_transplant,   false, NULL },
    { "stalk.pounce_engaged",          test_stalk_pounce_engaged,          false, NULL },
    { "stalk.pounce_acces_masks_noent", test_stalk_pounce_acces_masks_noent, false, NULL },
    { "stalk.pounce_parity_nowa",      test_stalk_pounce_parity_nowa,      false, NULL },
    { "stalk.pounce_full_walk_past_mount", test_stalk_pounce_full_walk_past_mount, false, NULL },
    { "stalk.stat_query",              test_stalk_stat_query,              false, NULL },
    { "stalk.stat_mount_leaf",         test_stalk_stat_mount_leaf,         false, NULL },
    { "sys_stat.for_proc",             test_sys_stat_for_proc,             false, NULL },
    { "sys_stat.lstat_readlink_for_proc", test_sys_lstat_readlink_for_proc, false, NULL },
    { "stalk.pounce_unsupported_fallback", test_stalk_pounce_unsupported_fallback, false, NULL },
    { "stalk.cached_open_arm",           test_stalk_cached_open_arm,             false, NULL },
    { "stalk.cached_open_denials",       test_stalk_cached_open_denials,         false, NULL },
    { "stalk.cached_open_mount_fallback", test_stalk_cached_open_mount_fallback, false, NULL },
    { "stalk.symlink_follow",          test_stalk_symlink_follow,          false, NULL },
    { "stalk.symlink_bounds",          test_stalk_symlink_bounds,          false, NULL },
    { "stalk.symlink_nofollow",        test_stalk_symlink_nofollow,        false, NULL },
    { "stalk.symlink_stat_vs_lstat",   test_stalk_symlink_stat_vs_lstat,   false, NULL },
    { "stalk.symlink_pounce_split",    test_stalk_symlink_pounce_split,    false, NULL },
    { "stalk.symlink_lifetime",        test_stalk_symlink_lifetime,        false, NULL },
    { "stalk.landed_name",             test_stalk_landed_name,             false, NULL },
    { "stalk.landed_roots",            test_stalk_landed_roots,            false, NULL },
    { "stalk.landed_identity",         test_stalk_landed_identity,         false, NULL },
    { "stalk.dir_landed_name",         test_stalk_dir_landed_name,         false, NULL },
    { "stalk.served_contain",          test_stalk_served_contain,          false, NULL },
    { "stalk.served_contain_nowa",     test_stalk_served_contain_nowa,     false, NULL },
    { "stalk.served_union",            test_stalk_served_union,            false, NULL },
    { "stalk.served_dirfd_and_refusal", test_stalk_served_dirfd_and_refusal, false, NULL },
    { "stalk.served_pheno",            test_stalk_served_pheno,            false, NULL },
    { "stalk.served_lifetime",         test_stalk_served_lifetime,         false, NULL },
    { "stalk.served_handle_base",      test_stalk_served_handle_base,      false, NULL },
    { "stalk.served_covered_member",             test_stalk_served_covered_member,           false, NULL },
    { "stalk.served_handle_popped",    test_stalk_served_handle_popped,    false, NULL },
    { "stalk.served_same_session",     test_stalk_served_same_session,     false, NULL },
    { "stalk.open_create_cwd_parity",  test_stalk_open_create_cwd_parity,  false, NULL },
    { "stalk.open_finish_policy",        test_stalk_open_finish_policy,        false, NULL },
    { "stalk.open_full_table_is_emfile", test_stalk_open_full_table_is_emfile, false, NULL },
    { "stalk.open_create_open_if_present", test_stalk_open_create_open_if_present, false, NULL },
    { "stalk.open_create_mkdir_and_nest", test_stalk_open_create_mkdir_and_nest, false, NULL },
    { "stalk.open_is_the_only_interruptible_step",
                                       test_stalk_open_is_the_only_interruptible_step, false, NULL },
    { "stalk.walk_failure_keeps_its_errno", test_stalk_walk_failure_keeps_its_errno, false, NULL },
    { "stalk.create_refuses_on_a_failed_walk", test_stalk_create_refuses_on_a_failed_walk, false, NULL },
    { "stalk.union_walk_failure",      test_stalk_union_walk_failure,      false, NULL },
    { "stalk.union_shortage_is_no_hole", test_stalk_union_shortage_is_no_hole, false, NULL },
    { "stalk.a_walks_memory_is_counted", test_stalk_a_walks_memory_is_counted, false, NULL },
    { "stalk.an_open_union_is_counted", test_stalk_an_open_union_is_counted, false, NULL },
    { "stalk.a_listing_outlasts_the_close",   test_stalk_a_listing_outlasts_the_close, false, NULL },
    { "stalk.a_private_open_keeps_no_list",   test_stalk_a_private_open_keeps_no_list, false, NULL },
    { "stalk.a_fork_with_an_open_srv_union", test_stalk_a_fork_with_an_open_srv_union, false, NULL },
    { "vivsock.a_directory_is_no_connection", test_vivsock_a_directory_is_no_connection, false, NULL },
    { "vivsock.a_refused_install_leaves_nothing", test_vivsock_a_refused_install_leaves_nothing, false, NULL },
    { "stalk.no_memory_is_no_miss",    test_stalk_no_memory_is_no_miss,    false, NULL },
    { "stalk.guest_poll_at_the_share", test_stalk_guest_poll_at_the_share, false, NULL },
    { "stalk.union_dissolved_at_the_share", test_stalk_union_dissolved_at_the_share, false, NULL },
    { "dev9p.no_memory_is_told",       test_dev9p_no_memory_is_told,       false, NULL },
    { "stalk.walk_failure_on_the_rewalk", test_stalk_walk_failure_on_the_rewalk, false, NULL },
    { "stalk.spawn_reports_the_walk_reason", test_stalk_spawn_reports_the_walk_reason, false, NULL },
    { "stalk.fused_failure_keeps_the_x_gate", test_stalk_fused_failure_keeps_the_x_gate, false, NULL },
    { "stalk.a_failed_run_is_not_asked_again", test_stalk_a_failed_run_is_not_asked_again, false, NULL },
    { "dev9p.walk_enosys_reads_eio", test_dev9p_walk_enosys_reads_eio, false, NULL },
    { "stalk.open_create_leaf_rows",   test_stalk_open_create_leaf_rows,   false, NULL },
    { "stalk.open_create_containment_and_denials", test_stalk_open_create_containment_and_denials, false, NULL },
    { "stalk.open_create_exists_before_access", test_stalk_open_create_exists_before_access, false, NULL },
    { "stalk.path_unlink", test_stalk_path_unlink, false, NULL },
    { "stalk.path_rename", test_stalk_path_rename, false, NULL },
    { "stalk.path_names_in_unions_and_mounts", test_stalk_path_names_in_unions_and_mounts, false, NULL },
    { "stalk.path_calls_need_no_handle", test_stalk_path_calls_need_no_handle, false, NULL },
    { "stalk.path_calls_at_a_memory_limit", test_stalk_path_calls_at_a_memory_limit, false, NULL },
    { "stalk.path_too_long", test_stalk_path_too_long, false, NULL },
    { "phys.whoever_says_it_is_clean_is", test_phys_whoever_says_it_is_clean_is, false, NULL },
    { "account.the_ledger_is_the_pool_at_the_end", test_account_the_ledger_is_the_pool_at_the_end, false, NULL },
    { NULL, NULL, false, NULL },          // sentinel
};

// ---------------------------------------------------------------------------
// Runner.
// ---------------------------------------------------------------------------

static struct test_case *current_test;
static unsigned passed_count, failed_count, total_count, soft_warn_count, skipped_count;

// #134: child-Proc wait expiries observed across the whole run. Deliberately
// NOT attributed to a test (see the runner loop); it fails the suite instead.
static unsigned proc_wait_timeout_total;
static bool boot_thread_moved;

void test_fail(const char *msg) {
    if (current_test) {
        // The first is the cause: a helper that fails returns to a test that goes on.
        if (!current_test->failed) current_test->fail_msg = msg;
        current_test->failed = true;
    }
    // Dump the all-CPU runnable set on ANY test failure, so a scheduler-
    // quiescence assertion (sched_runnable_count()==0) self-documents which
    // thread is on which CPU. Runs only on the (rare) failure path -- no
    // passing-path cost, no timing detune. (This instrument cracked #857.)
    sched_dump_runnable(msg);
}

void test_soft_warn(const char *msg) {
    soft_warn_count++;
    uart_puts("[SOFT-WARN] ");
    uart_puts(msg ? msg : "(no message)");
    uart_puts("\n");
}

// fail_msg is a borrowed pointer the runner prints as soon as the test
// returns, and the first failure's is the one (test_fail): a later one is
// composed beside it. A skip line is
// composed whole and emitted by one uart_puts, so this CPU's own output cannot
// split it; uart_puts takes no console lock, so a peer CPU printing at that
// instant still can, and tools/test.sh's tally reconcile turns a torn line into
// a red, never a pass. It has a buffer of its own.
static char g_composed_fail_msg[2][160];
static char g_skip_line[160];
static bool g_test_skipped;     // the running test's configuration lacks what it needs

struct composer { char *buf; u32 cap, len; };

static struct composer failure(void) {
    struct composer c = { g_composed_fail_msg[current_test && current_test->failed], sizeof(g_composed_fail_msg[0]), 0 };
    return c;
}

static void compose(struct composer *c, const char *s) {
    while (s && *s && c->len + 1 < c->cap) c->buf[c->len++] = *s++;
    c->buf[c->len] = '\0';
}

// " x<n>" for a test that needs the n-th instance of a kind, n > 1; nothing for
// the first. Terminates either way: a fresh composer's buffer holds whatever
// the stack held.
static void compose_instances(struct composer *c, u32 nth) {
    c->buf[c->len] = '\0';
    if (nth == 0) return;
    char digits[11];
    u32 n = nth + 1, d = 0;
    while (n && d < sizeof(digits)) { digits[d++] = (char)('0' + n % 10); n /= 10; }
    compose(c, " x");
    while (d) { char one[2] = { digits[--d], '\0' }; compose(c, one); }
}

static bool harness_streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

// test_requires composes the instance suffix into a fresh stack buffer, so the
// suffix must be a terminated string even when it is empty.
static void test_harness_skip_line_composes_clean(void) {
    static const char *const want[] = { "", " x2", " x3" };
    char buf[16];
    for (u32 nth = 0; nth < 3; nth++) {
        for (u32 i = 0; i < sizeof(buf); i++) buf[i] = (char)0xa5;
        struct composer c = { buf, sizeof(buf), 0 };
        compose_instances(&c, nth);
        TEST_ASSERT(harness_streq(buf, want[nth]),
                    "compose_instances leaves a fresh buffer the instance suffix, terminated");
    }
}

static void skip_with(const char *a, const char *b, const char *c3, const char *d) {
    struct composer c = { g_skip_line, sizeof(g_skip_line), 0 };
    compose(&c, "    [skip] ");
    compose(&c, a); compose(&c, b); compose(&c, c3); compose(&c, d);
    compose(&c, "\n");
    g_test_skipped = true;
    uart_puts(g_skip_line);
}

int test_image_lookup(const char *path, const char *key, const void **blob, size_t *size) {
    if (devramfs_lookup(path, blob, size) == 0) return 0;
    const void *key_blob = NULL;
    size_t key_size = 0;
    if (devramfs_lookup(key, &key_blob, &key_size) == 0) {
        struct composer c = failure();
        compose(&c, "an image that carries /"); compose(&c, key);
        compose(&c, " carries /"); compose(&c, path);
        test_fail(c.buf);
        return -1;
    }
    skip_with("/", path, " not in ramfs, and neither is /", key);
    return -1;
}

int test_probe_lookup(const char *path, const void **blob, size_t *size) {
    return test_image_lookup(path, "bin/joey", blob, size);
}

static void *g_test_scratch[TEST_SCRATCH_MAX];
static u64 g_test_scratch_freed;

void *test_scratch(size_t n) {
    for (u32 k = 0; k < TEST_SCRATCH_MAX; k++) {
        if (g_test_scratch[k]) continue;
        if (n == 0) {
            test_fail("test_scratch: a zero-byte buffer");
            return NULL;
        }
        // kmalloc-8 objects are only 8-aligned; kmalloc-16 and up are aligned to
        // their size. Zeroed: the start a static gives.
        void *p = kzalloc(n < 16 ? 16 : n, 0);
        if (!p) {
            test_fail("test_scratch: the heap refused the buffer");
            return NULL;
        }
        if (((uintptr_t)p & 15u) != 0) {
            kfree(p);
            test_fail("test_scratch: the heap returned a buffer under 16-byte alignment");
            return NULL;
        }
        g_test_scratch[k] = p;
        return p;
    }
    test_fail("test_scratch: the test already holds TEST_SCRATCH_MAX buffers");
    return NULL;
}

void *test_fixture(void **slot, size_t n) {
    void *p = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (p) return p;
    // Zeroed: the start a static gives. kmalloc-16 and up are aligned to their
    // size, a page-backed block to its page.
    p = kzalloc(n < 16 ? 16 : n, 0);
    if (!p) extinction("test_fixture: the heap refused a fixture");
    if (((uintptr_t)p & 15u) != 0)
        extinction("test_fixture: the heap returned a fixture under 16-byte alignment");
    void *won = NULL;
    if (__atomic_compare_exchange_n(slot, &won, p, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return p;
    kfree(p);   // another thread published first; its block is the fixture
    return won;
}

int test_probe_stage(const char *path, const void **blob, size_t *size) {
    const void *src = NULL;
    size_t n = 0;
    if (test_probe_lookup(path, &src, &n) != 0) return -1;
    u8 *dst = test_scratch(n);
    if (!dst) return -2;
    const u8 *s = (const u8 *)src;
    for (size_t i = 0; i < n; i++) dst[i] = s[i];
    *blob = dst;
    *size = n;
    return 0;
}

// The stray sweep's last wait_pid_for answer: only -1 says the runner has no
// child at all. 0 is a live child; WAIT_PID_NOTEINTR never comes to a WNOHANG
// wait, and is not an answer about children either.
static bool test_sweep_childless(int rc) {
    return rc == -1;
}

// An exec child reads its image from scratch, so a buffer is freed only when no
// child of the suite is left alive; while one may be, it is held, never reused.
static u32 test_scratch_release(bool childless) {
    u32 held = 0;
    for (u32 k = 0; k < TEST_SCRATCH_MAX; k++) {
        if (!g_test_scratch[k]) continue;
        if (childless) {
            kfree(g_test_scratch[k]);
            g_test_scratch_freed++;
        } else {
            held++;
        }
        g_test_scratch[k] = NULL;
    }
    return held;
}

static u32 test_scratch_live(void) {
    u32 live = 0;
    for (u32 k = 0; k < TEST_SCRATCH_MAX; k++) live += g_test_scratch[k] != NULL;
    return live;
}

// harness.scratch_is_runner_owned, then harness.scratch_freed_after_its_test:
// the second row must follow the first. The first returns holding a buffer; with
// no child alive, the runner frees it before the second runs.
static u64 g_scratch_pair_freed;

static void test_harness_scratch_is_runner_owned(void) {
    u8 *p = test_scratch(4096);
    TEST_ASSERT(p != NULL, "test_scratch(4096) failed");
    for (u32 i = 0; i < 4096u; i++) p[i] = (u8)i;
    TEST_ASSERT(test_scratch_live() == 1, "the buffer is not on the runner's list");
    g_scratch_pair_freed = g_test_scratch_freed;
}

static void test_harness_scratch_freed_after_its_test(void) {
    TEST_ASSERT(test_scratch_live() == 0, "a buffer from the previous test is still on the runner's list");
    TEST_ASSERT(g_test_scratch_freed == g_scratch_pair_freed + 1,
        "the previous test's scratch was not freed after it returned: the runner held or leaked it");
}

// harness.fixture_made_once, then harness.fixture_outlives_its_test: the second
// row must follow the first. The first makes a fixture and marks it; the second
// finds the same block with the marks intact, and the runner freed nothing.
static void *g_fixture_probe;
static u64 g_fixture_pair_freed;

static void test_harness_fixture_made_once(void) {
    u8 *p = test_fixture(&g_fixture_probe, 64);
    TEST_ASSERT(p == g_fixture_probe, "the fixture was not published in its slot");
    TEST_ASSERT(((uintptr_t)p & 15u) == 0, "the fixture is under 16-byte alignment");
    bool zero = true;
    for (u32 i = 0; i < 64u; i++) zero = zero && p[i] == 0;
    TEST_ASSERT(zero, "a new fixture did not start zeroed");
    TEST_ASSERT(test_fixture(&g_fixture_probe, 64) == p, "a second call made a second fixture");
    for (u32 i = 0; i < 64u; i++) p[i] = (u8)(i ^ 0x5au);
    TEST_ASSERT(test_scratch_live() == 0, "a fixture went on the runner's scratch list");
    g_fixture_pair_freed = g_test_scratch_freed;
}

static void test_harness_fixture_outlives_its_test(void) {
    u8 *p = g_fixture_probe;
    TEST_ASSERT(p != NULL, "the previous test's fixture is gone from its slot");
    TEST_ASSERT(test_fixture(&g_fixture_probe, 64) == p, "the fixture was made again");
    bool intact = true;
    for (u32 i = 0; i < 64u; i++) intact = intact && p[i] == (u8)(i ^ 0x5au);
    TEST_ASSERT(intact, "the fixture's bytes did not survive its test");
    TEST_ASSERT(g_test_scratch_freed == g_fixture_pair_freed,
        "the runner freed a buffer after a test that held only a fixture");
}

// The hold branch, the one that keeps a buffer from a child that may still be
// reading it. A green suite never reaches it (every child is reaped before its
// test returns), so it is driven here directly.
static void test_harness_scratch_held_while_a_child_may_read(void) {
    TEST_ASSERT(test_sweep_childless(-1), "no child at all did not read as childless");
    TEST_ASSERT(!test_sweep_childless(0) && !test_sweep_childless(7) &&
                !test_sweep_childless(WAIT_PID_NOTEINTR),
                "a live child, a reaped one or an interrupted wait read as childless");
    u8 *p = test_scratch(64);
    TEST_ASSERT(p != NULL, "test_scratch(64) failed");
    u64 freed = g_test_scratch_freed;
    u32 held = test_scratch_release(false);
    bool off_list = test_scratch_live() == 0;
    bool kept = g_test_scratch_freed == freed;
    if (kept) {   // only a held buffer is still this test's to touch and free
        for (u32 i = 0; i < 64u; i++) p[i] = 0xa5;
        kfree(p);
    }
    TEST_ASSERT(kept, "the release freed a buffer a child may still read");
    TEST_ASSERT(held == 1, "the release did not count the held buffer");
    TEST_ASSERT(off_list, "a held buffer stayed on the runner's list");
}

bool test_requires(bool present, const char *token, u32 nth, bool exact, const char *absent) {
    u32 declared = dtb_bootargs_count(token);
    struct composer c = failure();
    if (present) {
        if (!exact || declared > nth) return true;
        compose(&c, token); compose_instances(&c, nth);
        compose(&c, " is attached, but the launcher did not declare it");
        test_fail(c.buf);
        return false;
    }
    if (declared > nth) {
        compose(&c, "the launcher declared "); compose(&c, token); compose_instances(&c, nth);
        compose(&c, " but "); compose(&c, absent);
        test_fail(c.buf);
        return false;
    }
    char instances[16];
    struct composer t = { instances, sizeof(instances), 0 };
    compose_instances(&t, nth);
    skip_with(token, instances, ": the launcher did not declare it", NULL);
    return false;
}

bool test_on_virt(void) { return dtb_has_compat("linux,dummy-virt"); }

bool test_board_has(bool present, const char *what) {
    if (present) return true;
    if (test_on_virt()) {
        struct composer c = failure();
        compose(&c, "QEMU's virt machine has "); compose(&c, what);
        compose(&c, ", and this boot found none");
        test_fail(c.buf);
    } else {
        skip_with(what, ": this board has none", NULL, NULL);
    }
    return false;
}

struct virtio_mmio_dev *test_virtio_device(u32 device_id, const char *token) {
    struct virtio_mmio_dev *dev = virtio_mmio_find_by_device_id(device_id);
    return test_requires(dev != NULL, token, 0, true,
                         "no virtio-mmio slot carries its DeviceID") ? dev : NULL;
}

bool test_strong_entropy(void) {
    if (kern_random_seeded()) return true;
    test_fail(kern_random_rndr_available()
              ? "RNDR is present, yet no strong source seeded the pool"
              : "the pool is unseeded, yet the boot did not refuse userspace before the suite");
    return false;
}

#define TEST_STRAY_WAIT_NS TEST_YIELD_BUDGET_NS

// The runner's children that live on after the test that left them, by pid. Such a one has been
// reported, and is looked for no more.
#define TEST_STANDING_MAX 64u
struct test_standing {
    u32 n;
    int pid[TEST_STANDING_MAX];
};

// Alive before any test ran: nobody's stray, and not the runner's to kill.
static struct test_standing g_from_boot;

// What a test left of the runner's children: how many were reaped, how many had to be killed for
// it, how many live on even so (and the pid of one), and whether there is no child at all. And of
// the strays that stand, whether one is still there, and whether one has ended since the last sweep.
struct test_strays {
    u32  reaped, killed, alive;
    int  pid;
    bool childless, standing, ended;
};

static bool test_child_stands(const struct test_standing *known, int pid) {
    for (u32 i = 0; i < known->n; i++)
        if (known->pid[i] == pid) return true;
    return false;
}

static void test_children_note(struct test_standing *now) {
    now->n = proc_test_children(now->pid, TEST_STANDING_MAX);
    if (now->n > TEST_STANDING_MAX) now->n = TEST_STANDING_MAX;
}

// Reaps the caller's dead children. A dying one gets `wait_ns` to finish. One that is alive then is
// killed: asleep, or stopped, it would wait for something that only its test could do. Its own children
// come to the caller when it ends, and each is killed once in its turn. What does not end within
// `kill_ns` after the last kill, or in TEST_KILL_ROUNDS times that, is told once, and stands: the later
// tests are not held up for it, nor blamed for it when it ends, nor for what comes to light with that.
#define TEST_KILL_ROUNDS 8u
static struct test_strays test_sweep_strays(struct test_standing *known, u64 wait_ns, u64 kill_ns) {
    struct test_strays s = { 0, 0, 0, 0, false, false, false };
    struct test_standing killed;
    killed.n = 0;
    u64 deadline = timer_now_ns() + wait_ns, last = 0;      // `last` is set once the killing has begun
    for (;;) {
        int status = -1;
        int rc = wait_pid_for(-1, WAIT_WNOHANG, &status);
        if (rc > 0) {
            if (!test_child_stands(known, rc)) s.reaped++;
            for (u32 i = 0; i < killed.n; i++)
                if (killed.pid[i] == rc) killed.pid[i] = killed.pid[--killed.n];
            continue;
        }
        struct test_standing now;
        test_children_note(&now);
        u64 t = timer_now_ns();
        if (last == 0 && t >= deadline) last = t + TEST_KILL_ROUNDS * kill_ns;
        u32 left = 0;
        for (u32 i = 0; i < now.n; i++) {
            if (test_child_stands(known, now.pid[i])) continue;
            left++;
            s.pid = now.pid[i];
            if (last == 0 || t >= last || killed.n == TEST_STANDING_MAX || test_child_stands(&killed, now.pid[i]))
                continue;
            killed.pid[killed.n++] = now.pid[i];
            if (proc_test_kill_child(now.pid[i])) s.killed++;
            deadline = t + kill_ns;
        }
        if (left == 0 || (last != 0 && (t >= deadline || t >= last))) {
            s.alive = left;
            s.childless = test_sweep_childless(rc);
            for (u32 i = 0; i < known->n; i++)
                if (!test_child_stands(&now, known->pid[i]) && !test_child_stands(&g_from_boot, known->pid[i]))
                    s.ended = true;
            known->n = now.n;
            for (u32 i = 0; i < now.n; i++) {
                known->pid[i] = now.pid[i];
                if (!test_child_stands(&g_from_boot, now.pid[i])) s.standing = true;
            }
            return s;
        }
        sched();
    }
}

static const u64 k_soon = 1000000ull;
static struct test_standing g_stood_known;
static struct test_strays g_stood_first[3], g_stood_again[2], g_stood_last;
static bool g_stood_may_go, g_stood_end_seen, g_stood_old_excuses;
static u32 g_stood_blamed;

// It looks at nothing but the word, so that a kill does not end it.
static void stood_child(void *arg) {
    (void)arg;
    TEST_YIELD_UNTIL_PROC(__atomic_load_n(&g_stood_may_go, __ATOMIC_ACQUIRE));
    exits("ok");
}

// A parent of its own: the runner may have had a child since before the suite.
static void stood_parent(void *arg) {
    (void)arg;
    for (u32 k = 0; k < 2u; k++) {
        if (rfork(RFPROC, stood_child, NULL) <= 0) exits("no child");
        g_stood_first[k] = test_sweep_strays(&g_stood_known, k_soon, k_soon);
        g_stood_again[k] = test_sweep_strays(&g_stood_known, k_soon, k_soon);
    }
    __atomic_store_n(&g_stood_may_go, true, __ATOMIC_RELEASE);
    do {
        g_stood_last = test_sweep_strays(&g_stood_known, k_soon, k_soon);
        g_stood_blamed += g_stood_last.reaped + g_stood_last.alive;
        if (g_stood_last.ended) g_stood_end_seen = true;
        sched();
    } while (!g_stood_last.childless);

    // One that was there before the first test ends as well, and that excuses nobody.
    int old = g_from_boot.n < TEST_STANDING_MAX ? rfork(RFPROC, stood_child, NULL) : -1;
    if (old <= 0) exits("no child");
    g_from_boot.pid[g_from_boot.n++] = old;
    g_stood_known.pid[g_stood_known.n++] = old;
    struct test_strays s;
    do {
        s = test_sweep_strays(&g_stood_known, k_soon, k_soon);
        if (s.ended || s.standing || s.reaped != 0 || s.alive != 0) g_stood_old_excuses = true;
        sched();
    } while (!s.childless);
    g_from_boot.n--;
    exits("ok");
}

static void test_harness_a_child_that_stands_is_told_once(void) {
    __atomic_store_n(&g_stood_may_go, false, __ATOMIC_RELEASE);
    g_stood_known.n = 0;
    g_stood_blamed = 0;
    g_stood_end_seen = g_stood_old_excuses = false;
    int pid = rfork(RFPROC, stood_parent, NULL);
    TEST_ASSERT(pid > 0, "rfork of the parent failed");
    int status = -1;
    TEST_EXPECT_EQ(wait_pid_for(pid, 0, &status), pid, "the parent was not reaped");
    TEST_EXPECT_EQ(status, 0, "the parent did not come to its end");
    for (u32 k = 0; k < 2u; k++) {
        TEST_ASSERT(g_stood_first[k].alive == 1u && !g_stood_first[k].childless,
                    k == 0 ? "a child that stays alive was not reported"
                           : "a second one was not, beside the first");
        TEST_ASSERT(g_stood_first[k].killed == 1u, "one that stays alive was not killed first, and alone");
        TEST_ASSERT(g_stood_again[k].alive == 0 && g_stood_again[k].killed == 0 &&
                    !g_stood_again[k].childless,
                    "one that stands was told or killed twice, or taken for gone");
        TEST_ASSERT(g_stood_first[k].standing && g_stood_again[k].standing &&
                    !g_stood_first[k].ended && !g_stood_again[k].ended,
                    "the runner does not know that one stands, or takes it for ended");
    }
    TEST_ASSERT(g_stood_known.n == 0, "one that ended was not forgotten");
    TEST_ASSERT(g_stood_blamed == 0, "the end of one that stood was laid to a later test");
    TEST_ASSERT(g_stood_end_seen && !g_stood_last.standing, "the runner does not know that one ended");
    TEST_ASSERT(!g_stood_old_excuses, "a child that no test left counts as a stray");
}

static bool g_left_ready;

static int left_never(void *arg) {
    (void)arg;
    return 0;
}

// Asleep for longer than any sweep waits.
static void left_child(void *arg) {
    (void)arg;
    if (proc_setpgid(current_thread()->proc, 0, 0) != 0) exits("setpgid failed");
    struct Rendez r;
    rendez_init(&r);
    __atomic_store_n(&g_left_ready, true, __ATOMIC_RELEASE);
    (void)tsleep(&r, left_never, NULL, timer_now_ns() + TEST_FAR_NS);
    exits("ok");
}

static void soon_done_child(void *arg) {
    (void)arg;
    struct Rendez r;
    rendez_init(&r);
    (void)tsleep(&r, left_never, NULL, timer_now_ns() + 5ull * 1000000ull);
    exits("ok");
}

static void left_parent(void *arg) {
    (void)arg;
    for (u32 k = 0; k < 2u; k++) {
        __atomic_store_n(&g_left_ready, false, __ATOMIC_RELEASE);
        int pid = rfork(RFPROC, left_child, NULL);
        if (pid <= 0) exits("no child");
        TEST_YIELD_UNTIL_PROC(__atomic_load_n(&g_left_ready, __ATOMIC_ACQUIRE));
        if (k == 1u && proc_job_stop_pgrp((u32)pid) != 1) exits("not stopped");
        g_stood_first[k] = test_sweep_strays(&g_stood_known, k_soon, TEST_STRAY_WAIT_NS);
    }
    if (rfork(RFPROC, soon_done_child, NULL) <= 0) exits("no child");
    g_stood_first[2] = test_sweep_strays(&g_stood_known, TEST_STRAY_WAIT_NS, k_soon);
    exits("ok");
}

// A child asleep with a child asleep: that one comes to the sweeper when its parent has ended.
static struct test_strays g_left_line;
static void left_line_child(void *arg) {
    if (rfork(RFPROC, left_child, NULL) <= 0) exits("no child");
    TEST_YIELD_UNTIL_PROC(__atomic_load_n(&g_left_ready, __ATOMIC_ACQUIRE));
    left_child(arg);
}
static void test_harness_a_strays_own_child_is_ended_too(void) {
    struct test_standing known;
    test_children_note(&known);
    __atomic_store_n(&g_left_ready, false, __ATOMIC_RELEASE);
    TEST_ASSERT(rfork(RFPROC, left_line_child, NULL) > 0, "rfork of the child failed");
    TEST_YIELD_UNTIL(__atomic_load_n(&g_left_ready, __ATOMIC_ACQUIRE));
    g_left_line = test_sweep_strays(&known, k_soon, TEST_STRAY_WAIT_NS);
    TEST_ASSERT(g_left_line.alive == 0, "the child of a child that was killed lives on");
    TEST_ASSERT(g_left_line.killed == 2u && g_left_line.reaped == 2u, "each was not killed once, and reaped");
    TEST_ASSERT(!g_left_line.ended, "a test that leaves children is excused by their end");
}

// The same line behind a child that looks at no kill. What it leaves comes to the runner tests
// later, in the sweep that sees its end.
static void stood_line_child(void *arg) {
    if (rfork(RFPROC, left_child, NULL) <= 0) exits("no child");
    TEST_YIELD_UNTIL_PROC(__atomic_load_n(&g_left_ready, __ATOMIC_ACQUIRE));
    stood_child(arg);
}
static void test_harness_a_strays_end_excuses_the_test_of_that_moment(void) {
    struct test_standing known;
    test_children_note(&known);
    __atomic_store_n(&g_stood_may_go, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_left_ready, false, __ATOMIC_RELEASE);
    TEST_ASSERT(rfork(RFPROC, stood_line_child, NULL) > 0, "rfork of the child failed");
    TEST_YIELD_UNTIL(__atomic_load_n(&g_left_ready, __ATOMIC_ACQUIRE));
    struct test_strays left = test_sweep_strays(&known, k_soon, k_soon);
    struct test_strays between = test_sweep_strays(&known, k_soon, k_soon);
    __atomic_store_n(&g_stood_may_go, true, __ATOMIC_RELEASE);
    struct test_strays s;
    struct test_limit deadline = test_limit(TEST_STRAY_WAIT_NS);
    do {
        sched();
        s = test_sweep_strays(&known, k_soon, TEST_STRAY_WAIT_NS);
    } while (s.reaped == 0 && !s.ended && test_limit_left(&deadline));
    struct test_strays after = test_sweep_strays(&known, k_soon, k_soon);
    TEST_ASSERT(left.alive == 1u && !left.ended, "the child that heeds no kill was not reported");
    TEST_ASSERT(between.standing && !between.ended && between.reaped == 0 && between.alive == 0,
                "a test that ran beside it was held to account");
    TEST_ASSERT(s.reaped == 1u && s.killed == 1u, "the child that it left was not ended");
    TEST_ASSERT(s.ended, "and the test of that moment is blamed for it");
    TEST_ASSERT(!after.ended, "a later test is excused too");
}

static void test_harness_a_child_left_waiting_is_ended(void) {
    g_stood_known.n = 0;
    int pid = rfork(RFPROC, left_parent, NULL);
    TEST_ASSERT(pid > 0, "rfork of the parent failed");
    int status = -1;
    TEST_EXPECT_EQ(wait_pid_for(pid, 0, &status), pid, "the parent was not reaped");
    TEST_EXPECT_EQ(status, 0, "the parent did not come to its end");
    for (u32 k = 0; k < 2u; k++)
        TEST_ASSERT(g_stood_first[k].killed == 1u && g_stood_first[k].reaped == 1u &&
                    g_stood_first[k].alive == 0 && g_stood_first[k].childless,
                    k == 0 ? "a child left asleep was not ended" : "a child left stopped was not ended");
    TEST_ASSERT(g_stood_first[2].killed == 0 && g_stood_first[2].reaped == 1u,
                "a child that was about to end was not let");
}

// Boot's kthreads are still queued when the suite starts, since nothing has
// switched yet, and a test's first line may assert an empty run tree. Letting
// them run here keeps that premise from depending on which test came first. A
// thread that never sleeps is left for that assertion to name.
static void test_drain_run_tree(void) {
    for (unsigned i = 0; i < 4096u && sched_runnable_count() != 0u; i++)
        sched();
}

// A failing assertion returns past the lines that would have waited for the test's threads. One
// that has not run yet, or that runs on another CPU, goes on to its sleep or its end here, over
// what its own test set up. Later it would do so over what the next test has set up anew: the
// tests of one file share their counters. Asked only after a red test, since a green one that
// leaves a thread is for the next empty-tree assertion to name.
//
// The wait is over as soon as all is at rest. A thread that comes to neither its sleep nor its end
// is left after a second, and after 64 turns at least: a machine that stood still for the second
// has not shown that the thread would not come to rest.
#define TEST_REST_WAIT_NS 1000000000ull
#define TEST_REST_TURNS 64u
static bool test_let_threads_rest(u64 ns) {
    struct test_limit t0 = test_limit(ns);
    for (u32 turns = 0; !sched_at_rest_for_test(); turns++) {
        if (turns >= TEST_REST_TURNS && !test_limit_left(&t0)) return false;
        sched();
    }
    return true;
}

static volatile bool g_rest_began, g_rest_came, g_rest_exited;
static volatile unsigned g_rest_cpu;

static void rest_entry(void) {
    __atomic_store_n(&g_rest_cpu, smp_cpu_idx_self(), __ATOMIC_RELAXED);
    __atomic_store_n(&g_rest_began, true, __ATOMIC_RELEASE);
    const u64 t0 = timer_now_ns();
    while (timer_now_ns() - t0 < 5000000ull) { }
    __atomic_store_n(&g_rest_came, true, __ATOMIC_RELEASE);
    test_thread_park_terminal(&g_rest_exited);
}

// Three threads left behind: one queued here; one queued here when no time is left, so that the
// turns alone bring it to its end; and one that runs on another CPU, where no tree holds it.
static void test_harness_a_thread_left_running_comes_to_rest(void) {
    enum { QUEUED, NO_TIME, ELSEWHERE, LEGS };
    const unsigned self = smp_cpu_idx_self(), ncpu = smp_cpu_online_count(), peer = (self + 1u) % ncpu;
    const u32 legs = ncpu > 1u ? LEGS : ELSEWHERE;
    bool made = true, came[LEGS] = { true, true, true }, at_home = true, seen = true, taking = false;
    const bool rests = test_let_threads_rest(TEST_YIELD_BUDGET_NS);
    if (ncpu > 1u) taking = sched_at_rest_as_cpu_takes_for_test(peer);
    for (u32 leg = 0; leg < legs; leg++) {
        g_rest_began = false;
        g_rest_came = false;
        g_rest_exited = false;
        const unsigned cpu = leg == ELSEWHERE ? peer : self;
        struct Proc *p = proc_alloc();
        TEST_ASSERT(p != NULL, "proc_alloc failed");
        struct Thread *t = thread_create(p, rest_entry);
        if (t) {
            t->cpu_pinned = true;   // it runs where the leg says: no other CPU steals it
            ready_on(cpu, t);
            if (cpu != self) {
                (void)gic_send_ipi(cpu, IPI_RESCHED);
                struct test_limit t0 = test_limit(TEST_YIELD_BUDGET_NS);
                while (!__atomic_load_n(&g_rest_began, __ATOMIC_ACQUIRE) && test_limit_left(&t0)) { }
            }
            // Asked while the thread has not come to its end; when it has by now, the answer says nothing.
            if (sched_at_rest_for_test() && !__atomic_load_n(&g_rest_came, __ATOMIC_ACQUIRE)) seen = false;
            (void)test_let_threads_rest(leg == NO_TIME ? 0u : TEST_YIELD_BUDGET_NS);
            came[leg] = __atomic_load_n(&g_rest_came, __ATOMIC_ACQUIRE);
            test_thread_join_last(p, &g_rest_exited);
            if (g_rest_cpu != cpu) at_home = false;
        }
        made = made && t != NULL;
        test_proc_free_drained(p);
    }
    TEST_ASSERT(made, "thread_create failed");
    TEST_ASSERT(rests, "nothing runs and nothing is queued, and it is said not to be at rest");
    TEST_ASSERT(!taking, "a CPU that may be taking a thread was said to be at rest");
    TEST_ASSERT(at_home, "a leg's thread ran on another CPU than the leg says");
    TEST_ASSERT(seen, "a thread was queued or ran, and all was said to be at rest");
    TEST_ASSERT(came[QUEUED], "a queued thread had not come to its end when the next test would have started");
    TEST_ASSERT(came[NO_TIME], "a queued thread was left because the time was over, before it had its turns");
    TEST_ASSERT(came[ELSEWHERE], "a running thread had not come to its end when the next test would have started");
}

// The kernel's own threads rest while nothing is asked of them, so a test may assert that
// nothing is runnable. Two can still be busy when a test is over. The pressure teller comes back
// by itself: it sleeps a gap after each walk, and is runnable for a moment when that is over, in
// whichever test runs by then. The writer of the lines that an episode kept back is on its way to
// sleep after the last of them. So both are waited for between two tests; the answer names one that
// does not come to rest. An idle closer of the 9P client does the same while a retired peer waits for it,
// and its tests wait for that.
static const char *test_own_threads_rest(void) {
    struct test_limit t0 = test_limit(TEST_STRAY_WAIT_NS);
    for (;;) {
        const char *awake = !pressure_teller_rests_for_test() ? "TELLER-AWAKE "
                          : !cons_test_held_rests() ? "HELD-WRITER-AWAKE " : NULL;
        if (!awake || !test_limit_left(&t0)) return awake;
        sched();
    }
}

// #134's child-Proc wait expiries, named where they are observed: after every
// test, and before a halt ends the run.
static void report_proc_wait_timeouts(void) {
    if (__atomic_load_n(&g_test_proc_wait_timeouts, __ATOMIC_ACQUIRE) != 0) {
        const char *what = __atomic_load_n(&g_test_proc_wait_what,
                                           __ATOMIC_ACQUIRE);
        uart_puts("PROC-WAIT-TIMEOUT(");
        uart_puts(what ? what : "(unrecorded)");
        uart_puts(") [observed here; the owner is whichever test set that "
                  "condition] ");
        __atomic_store_n(&g_test_proc_wait_timeouts, 0u, __ATOMIC_RELEASE);
        proc_wait_timeout_total++;
    }
}

// The boot thread is pinned. A test that moves it voids every later test's
// reading of "this CPU", and in the end hangs the boot's tick wait. Nothing moves
// it back, so only the first test to return off CPU 0 answers for it.
static void check_boot_cpu(void) {
    if (smp_cpu_idx_self() != 0 && !boot_thread_moved) {
        boot_thread_moved = true;
        uart_puts("OFF-CPU0 ");
        if (!current_test->failed) {
            current_test->failed = true;
            current_test->fail_msg = "the boot thread ended this test off CPU 0";
        }
    }
}

// A lock that a failing assertion walked out of. This thread's count of them stays up, and
// where the lock masked interrupts no tick comes: the next sleep or wait would end the run,
// at a test that did nothing. First of all the sweeps, since they sleep. The lock itself
// stays taken: nearly always it is the test's own, and else the name says who has it.
static irq_state_t g_test_irqs;

static u32 test_locks_release(void) {
    struct Thread *t = current_thread();
    u32 left = 0;
    for (; t->preempt_count != 0; left++) spin_preempt_dec();
    for (; t->defer_depth != 0; left++) poll_defer_exit();
    if (irqs_masked()) {
        spin_unlock_irqrestore(NULL, g_test_irqs);
        left++;
    }
    return left;
}

// What kproc held before the first test, a bit for each number, and what a test left open
// in its table: closed, and counted.
#define TEST_KPROC_HANDLES 4096u
static u64 g_kproc_standing[TEST_KPROC_HANDLES / 64u];

static u32 test_kproc_handles(bool note) {
    struct HandleTable *t = kproc()->handles;
    u32 n = 0;
    if (!t) return 0;
    for (hidx_t h = 0; h < (hidx_t)TEST_KPROC_HANDLES; h++) {
        handle_table_lock(t);
        bool live = handle_next_live(t, &h) != NULL;
        handle_table_unlock(t);
        if (!live || h >= (hidx_t)TEST_KPROC_HANDLES) break;
        u64 bit = 1ull << ((u32)h % 64u);
        if (note) g_kproc_standing[(u32)h / 64u] |= bit;
        else if (!(g_kproc_standing[(u32)h / 64u] & bit)) {
            (void)handle_close(kproc(), h);
            n++;
        }
    }
    return n;
}

static bool leftover_handles(void) { return test_kproc_handles(false) != 0; }

// kproc's flags before the first test. The kernel's own threads run in it, and a flag that a
// test leaves there changes what they are for the rest of the boot (cons_caller_frozen).
static u32 g_kproc_flags;

static bool leftover_flags(void) {
    u32 *flags = &kproc()->proc_flags;
    if (__atomic_load_n(flags, __ATOMIC_ACQUIRE) == g_kproc_flags) return false;
    __atomic_fetch_and(flags, g_kproc_flags, __ATOMIC_RELAXED);
    __atomic_fetch_or(flags, g_kproc_flags, __ATOMIC_RELAXED);
    return true;
}

// A device function first: its interrupts name it, and it holds the claims on its windows.
static bool leftover_hw_claims(void) {
    u32 n = kobj_irq_test_release();
    n += kobj_pci_test_release();
    n += kobj_mmio_test_release();
    return n != 0;
}

static bool leftover_weft(void) { return weft_test_release() != 0; }

static bool leftover_weft_hook(void) { return weft_test_release_hook(); }

static bool leftover_images(void) { return image_cache_test_release() != 0; }

static bool leftover_ptys(void) { return pts_test_release() != 0; }

// The rows of /ctl/9p-sessions.
static bool test_a_session(const char *label, int id, u32 msize, u32 owner, u32 server,
                           const struct p9_client_ctl *snap, void *arg) {
    (void)label; (void)id; (void)msize; (void)owner; (void)server; (void)snap;
    *(bool *)arg = true;
    return false;
}

static bool test_a_conn(const struct srvconn_ctl_row *row, void *arg) {
    (void)row;
    *(bool *)arg = true;
    return false;
}

// The kernel's own threads may be the last to let a session go: a closer that has just sent
// its clunks, or the poll pump that read for a server held up by a full ring. They get a
// moment, and what is there after it has been left.
static bool test_sessions_end(u64 wait_ns) {
    struct test_limit deadline = test_limit(wait_ns);
    for (;;) {
        bool any = false;
        p9_attached_ctl_iterate(test_a_session, &any);
        if (!any) srvconn_ctl_iterate(test_a_conn, &any);
        if (!any) return false;
        if (!test_limit_left(&deadline)) break;
        sched();
    }
    (void)p9_attached_test_unlist();
    (void)srvconn_test_unlist();
    return true;
}

static bool leftover_sessions(void) { return test_sessions_end(TEST_STRAY_WAIT_NS); }

// State that every later test shares, and that a test undoes on its last lines: a failing
// assertion returns before them. Each is put back after the test, passed or failed, named,
// and red for a test that passed and left it. The handles go before the claims they hold, the
// terminals before the connections.
// `frees`: it takes the thing from whoever has it, and so waits while a child that a test left lives on
// and may have it. That test is red already. When the child has ended, all that was left meanwhile is
// named, and laid to no test.
static const struct {
    const char *name;
    bool      (*release)(void);
    const char *why;
    bool        frees;
} g_test_leftovers[] = {
    { "KPROC-NARROWED ", allowance_test_release, "test left kproc's allowance narrowed (see KPROC-NARROWED)", false },
    { "KPROC-FLAGS ", leftover_flags, "test left kproc with other flags than it had (see KPROC-FLAGS)", false },
    { "KPROC-HANDLE ", leftover_handles, "test left a handle open in kproc's table (see KPROC-HANDLE)", false },
    { "HW-CLAIM ", leftover_hw_claims, "test left a claim on hardware (see HW-CLAIM)", true },
    { "WEFT-LEFT ", leftover_weft, "test left a weft share or binding (see WEFT-LEFT)", true },
    { "WEFT-HOOK ", leftover_weft_hook, "test left the weft reaper's window hook set (see WEFT-HOOK)", false },
    { "DEMAND-KNOB ", demand_page_test_release, "test left a page-in knob set (see DEMAND-KNOB)", false },
    { "CLOCK-STEPPED ", clock_test_release, "test left the wall clock stepped (see CLOCK-STEPPED)", false },
    { "IMAGE-LEFT ", leftover_images, "test left an image of the cache held (see IMAGE-LEFT)", true },
    { "PTS-LEFT ", leftover_ptys, "test left a terminal in the registry (see PTS-LEFT)", true },
    { "SESSION-LEFT ", leftover_sessions, "test left a 9P session or connection (see SESSION-LEFT)", false },
};

// Each hook finds nothing here, finds what is made for it, and then nothing again; and what
// a later test asks of that state is granted.
#define LEFT_PA 0xF00100000ull      // no device and no RAM (test_mmio_handle.c)
static void left_window(void) {}
static void test_release_leftovers(bool standing, bool ended);
static void test_harness_leftovers_are_put_back(void) {
    bool none = true, found[11], again = true;
    for (u32 k = 0; k < sizeof(g_test_leftovers) / sizeof(g_test_leftovers[0]); k++)
        none = !g_test_leftovers[k].release() && none;

    u32 irq[1] = { 40 };
    bool narrow = proc_confer_allowance(kproc(), NULL, 0, irq, 1, 0, NULL, 0) == 0;
    found[0] = allowance_test_release() && kproc()->allowance == NULL;

    struct KObj_MMIO *held = kobj_mmio_create(LEFT_PA, PAGE_SIZE, NULL);
    hidx_t h = held ? handle_alloc(kproc(), KOBJ_MMIO, RIGHT_READ, held) : -1;
    found[1] = leftover_handles() && !kobj_mmio_pa_claimed(LEFT_PA, PAGE_SIZE);

    struct KObj_MMIO *mmio = kobj_mmio_create(LEFT_PA, PAGE_SIZE, NULL);
    struct KObj_IRQ *sgi = kobj_irq_create(IPI_IRQFWD_TEST, NULL);
    bool made = mmio != NULL && sgi != NULL;
    if (mmio) kobj_mmio_ref(mmio);      // a mapping's
    test_release_leftovers(true, false);
    bool waits = kobj_mmio_pa_claimed(LEFT_PA, PAGE_SIZE) && kobj_irq_intid_claimed(IPI_IRQFWD_TEST);
    found[2] = leftover_hw_claims() && !kobj_mmio_pa_claimed(LEFT_PA, PAGE_SIZE) &&
               !kobj_irq_intid_claimed(IPI_IRQFWD_TEST);

    timer_reset_wallclock_anchor_ns(timer_realtime_ns() + 60000000000ull);
    found[3] = clock_test_release();

    struct SrvConn *cn = srvconn_create(0xAAAAu, 4242, PRINCIPAL_INVALID, false, 0,
                                        PRINCIPAL_INVALID, SRVCONN_MSIZE);
    s64 pts = cn ? pts_mint(kproc(), cn, 1) : -1;
    found[5] = leftover_ptys() && pts_free(kproc(), (u64)pts) == -T_E_INVAL;
    found[4] = test_sessions_end(0);
    if (cn) srvconn_unref(cn);      // unlisted already, and freed all the same

    struct Burrow *ring = burrow_create_anon(PAGE_SIZE, false);
    u64 share = ring ? weft_share_register(kproc(), ring) : 0;
    if (ring) burrow_unref(ring);       // the share has its own
    found[6] = leftover_weft() && weft_share_claim_from(share, proc_stripes(kproc()), NULL) == NULL;
    weft_reap_test_set_window_hook(left_window);
    bool hook = false;                  // by one that waits for no stray
    for (u32 k = 0; k < sizeof(g_test_leftovers) / sizeof(g_test_leftovers[0]); k++)
        if (!g_test_leftovers[k].frees) hook = g_test_leftovers[k].release() || hook;
    found[7] = hook && !leftover_weft_hook();

    demand_page_test_leave();
    found[8] = demand_page_test_release();

    // One time a flag is missing, one time there is one too many.
    const u32 flags = g_kproc_flags, odd = PROC_FLAG_CONSOLE_ATTACHED | PROC_FLAG_POWER_KEEPER;
    g_kproc_flags = flags ^ odd;
    found[10] = leftover_flags() && kproc()->proc_flags == (flags ^ odd);
    g_kproc_flags = flags;
    found[10] = leftover_flags() && kproc()->proc_flags == flags && found[10];

    // A lock of its own, which stays taken.
    static spin_lock_t left_lock;
    spin_lock_init(&left_lock);
    (void)spin_lock_irqsave(&left_lock);
    u32 locks = test_locks_release();
    found[9] = locks == 2u && !irqs_masked() && test_locks_release() == 0;

    for (u32 k = 0; k < sizeof(g_test_leftovers) / sizeof(g_test_leftovers[0]); k++)
        again = !g_test_leftovers[k].release() && again;

    TEST_ASSERT(none, "nothing is left at the start");
    TEST_ASSERT(narrow && found[0], "kproc is broad again");
    TEST_ASSERT(h >= 0 && found[1], "a handle in kproc's table is closed, and its claim is gone");
    TEST_ASSERT(made && waits, "a claim is taken while a child lives that may have it");
    TEST_ASSERT(made && found[2], "claims with no handle are given back, a second reference or not");
    TEST_ASSERT(found[3], "a stepped clock is put back");
    TEST_ASSERT(pts > 0 && found[5], "a terminal left in the registry is freed");
    TEST_ASSERT(cn != NULL && found[4], "a connection left listed is taken off the list");
    TEST_ASSERT(share != 0 && found[6], "a weft share left registered is dropped");
    TEST_ASSERT(found[7], "and so is a window hook left set");
    TEST_ASSERT(found[8], "a page-in knob left set is put back");
    TEST_ASSERT(found[9], "a lock walked out of, with its interrupts, is taken off this thread");
    TEST_ASSERT(found[10], "kproc has the flags again that it had before the first test");
    TEST_ASSERT(again, "and nothing is left then");
}

// Reddens the test that has just run, unless it is excused: a stray has ended since the last sweep, and
// what was found may be that one's, or what another test left while it lived.
static void test_blame(const char *why, bool excused) {
    if (excused) uart_puts("(laid to no test: a stray has ended) ");
    else if (!current_test->failed) test_fail(why);
}

static void test_release_leftovers(bool standing, bool ended) {
    for (u32 k = 0; k < sizeof(g_test_leftovers) / sizeof(g_test_leftovers[0]); k++) {
        if (standing && g_test_leftovers[k].frees) continue;
        if (!g_test_leftovers[k].release()) continue;
        uart_puts(g_test_leftovers[k].name);
        test_blame(g_test_leftovers[k].why, ended && g_test_leftovers[k].frees);
    }
}

// After the sweeps and the releases, which give charges back themselves.
static void check_accounts(bool excused) {
    // A charge and its return no longer pair. Nothing else would say so, because at
    // MM-1 no decision reads this ledger.
    if (account_unpaired() != 0u) {
        uart_puts("ACCOUNT-UNPAIRED ");
        test_blame("a ledger pairing broke (see ACCOUNT-UNPAIRED)", excused);
        account_unpaired_rewind_for_test(0u);
    }

    // The same for an address space's own counts, which floor at zero: an
    // over-refund reads as a smaller count wherever the count sat low.
    if (addrspace_overrefunds_take_for_test() != 0u) {
        uart_puts("ADDRSPACE-OVERREFUND ");
        test_blame("an address space count was refunded past zero (see ADDRSPACE-OVERREFUND)", excused);
    }

    // A kernel thread took pages and did not say whose they are, so no limit was asked.
    if (account_unnamed_take_for_test() != 0u) {
        uart_puts("ACCOUNT-UNNAMED ");
        test_blame("a kernel thread allocated user pages without naming an account (see ACCOUNT-UNNAMED)", excused);
    }
}

// CPU 0 went without a tick for this long at a stretch: the host had it stopped, or it ran with
// interrupts masked. The limits on the tests' waits leave such a time out (test.h), so it is said here.
#define TEST_STOP_SAID_MS 200u
static u32 g_stops_said;
u64 g_test_yield_budget_ns = TEST_YIELD_BUDGET_NS;
static void say_a_stop(void) {
    u64 ms = timer_longest_gap_ms_for_test();
    if (ms < g_stop_met_ms) ms = g_stop_met_ms;
    g_stop_met_ms = 0;
    if (ms < TEST_STOP_SAID_MS) return;
    g_stops_said++;
    uart_puts("CPU0-STOOD(");
    uart_putdec(ms);
    uart_puts(" ms) ");
}

// The waits have limits far above what they take, so a kernel that has become slow would pass unseen.
// And a call that its timeout ended may give the right answer all the same, for it looks once more
// then: a test in which one took that long is red.
#define TEST_LONG_SAID_MS 2000u
static void say_a_long_test(u64 begun_ns) {
    const u64 ms = (timer_now_ns() - begun_ns) / 1000000u;
    if (ms < TEST_LONG_SAID_MS) return;
    uart_puts("TOOK(");
    uart_putdec(ms);
    uart_puts(" ms) ");
    if (ms >= TEST_FAR_MS && !current_test->failed)
        test_fail("it took as long as the timeout of a call that something else has to end (see TOOK)");
}

// A timed sleep whose deadline found its condition met: a wake was lost, or its waker came just then,
// or time itself makes the condition true. The last two are no fault, so this is said and not judged;
// a test of a wake sets the deadline far. Silence says nothing of a list walk that is lost: there the
// walk sets the flag that is the sleeper's condition.
static void say_a_rescue(void) {
    int (*cond)(void *arg);
    const u32 n = sched_rescued_take_for_test(&cond);
    if (!n) return;
    u64 at = 0;
    const char *name = halls_symbolize(halls_link_addr((u64)(uintptr_t)cond, kaslr_get_offset()), &at);
    uart_puts("RESCUED(");
    uart_putdec(n);
    uart_puts(" ");
    uart_puts(name ? name : "?");
    uart_puts(") ");
}

void test_run_all(void) {
    // Legacy console transition tests require the serial recovery posture.
    // Select it explicitly for the fixture; the real boot policy is restored
    // before userspace and tested independently by graphical E2E.
    int serial_posture = proc_test_serial_sak(1);
    test_drain_run_tree();
    passed_count = 0;
    failed_count = 0;
    total_count  = 0;
    soft_warn_count = 0;
    skipped_count = 0;
    proc_wait_timeout_total = 0;
    __atomic_store_n(&g_test_proc_wait_timeouts, 0u, __ATOMIC_RELEASE);

    static struct test_standing standing;
    test_children_note(&standing);
    test_children_note(&g_from_boot);
    (void)test_kproc_handles(true);
    g_kproc_flags = __atomic_load_n(&kproc()->proc_flags, __ATOMIC_ACQUIRE);
    g_test_irqs = spin_lock_irqsave(NULL);
    spin_unlock_irqrestore(NULL, g_test_irqs);
    clock_test_note();
    phys_doubt_clean_for_test(true);
    block_search_anew_for_test();

    bool own_thread_awake = false;
    (void)test_own_threads_rest();
    for (int i = 0; g_tests[i].fn != NULL; i++) {
        current_test = &g_tests[i];
        current_test->failed = false;
        current_test->fail_msg = NULL;
        g_test_skipped = false;
        total_count++;

        uart_puts("    [test] ");
        uart_puts(current_test->name);
        uart_puts(" ... ");
        fwscreen_turn();            // the painter is no thread yet: it would sleep with an alarm among tests that count those

        (void)timer_longest_gap_ms_for_test();
        int (*between)(void *arg);
        (void)sched_rescued_take_for_test(&between);
        g_test_yield_budget_ns = TEST_YIELD_BUDGET_NS;
        const u64 begun = timer_now_ns();
        current_test->fn();
        say_a_stop();
        say_a_long_test(begun);
        say_a_rescue();

        // A lock first, since what follows may sleep, which ends the boot under one. An assertion
        // between a lock and its unlock leaves it held, and every demand fault is refused from there on.
        u32 locks_left = test_locks_release();
        if (locks_left != 0) {
            uart_puts("LOCK-HELD(");
            uart_putdec(locks_left);
            uart_puts(") ");
            if (!current_test->failed)
                test_fail("test returned with a lock held or interrupts masked (see LOCK-HELD)");
        }

        // #130-R2 F2: release console/UART state the test left armed, and FAIL
        // the test that left it. Every one of these is armed for a window and
        // released at the end, with TEST_ASSERT (= `test_fail(); return;`) in
        // between -- so one failing assert inside a window skips the release and
        // costs the console, or the boot, for every test after it. The leaked
        // state destroys the diagnosis of the very failure that caused it.
        //
        // Per-site discipline is still right (see test_cons.c) but cannot cover
        // a site that does not exist yet; this covers the class. Reporting is
        // the point -- a silent auto-repair would hide the leak, so this names
        // the state and reddens the test even when its assertions all passed.
        // The UART stall lives in the arch layer, not the cons layer, so it gets
        // a bit here rather than in the CONS_TEST_OWNED_* set.
        #define TEST_OWNED_UART_TX_STALL (1u << 4)
        // The side queue of the RX path has no bit: it is production state (a
        // person typing into a full ring fills it), so cons_test_reset clears it
        // and no sweep keys on it (the #136-audit F2 lesson).
        u32 owned = cons_test_release_owned_state();
        if (uart_test_tx_stalled()) {
            uart_test_tx_stall(false);
            owned |= TEST_OWNED_UART_TX_STALL;
        }
        if (owned != 0) {
            // Bit 6 = CONS_TEST_OWNED_EPISODE (cons.h; IM-1): the table spans
            // the cons set AND the arch bit above, so it is indexed by the
            // UNION's bit numbers.
            static const char *const names[9] = {
                "echo-capture", "tx-role", "mgr-hold", "reader-busy", "uart-tx-stall",
                "held-hold", "episode", "window-hook", "room-wait-far"
            };
            uart_puts("LEAKED-STATE(");
            bool first = true;
            for (int b = 0; b < 9; b++) {
                if (!(owned & (1u << b))) continue;
                if (!first) uart_puts(",");
                uart_puts(names[b]);
                first = false;
            }
            uart_puts(") ");
            if (!current_test->failed)
                test_fail("test left global console state armed (see LEAKED-STATE)");
        }

        if (handle_grow_disarm_for_test()) {
            uart_puts("GROW-HOOK-ARMED ");
            if (!current_test->failed)
                test_fail("test left a handle table's growth hook armed (see GROW-HOOK-ARMED)");
        }
        if (handle_refuse_install_disarm_for_test() && !current_test->failed)
            test_fail("test left a refused install armed, which the next open would have met");

        // Its next store to a user address would walk tables that may be freed by
        // then, and die in whichever test makes it.
        if (!runner_kept_its_root()) {
            uart_puts("RUNNER-OFF-ITS-ROOT ");
            if (!current_test->failed)
                test_fail("the runner was switched out while lent to another Proc (see test_lend)");
        }

        // A ticking secondary steals test threads (the #810 class), and a test
        // that raises the preemption flag can leave one armed. Undo it, name
        // it, redden the test that left it.
        if (smp_test_armed_mask() != 0u) {
            uart_puts("SECONDARY-ARMED ");
            (void)smp_test_disarm_secondaries();
            if (!current_test->failed)
                test_fail("a secondary's tick was left armed (see SECONDARY-ARMED)");
        }

        // The user pool's test park is the seventh piece of that state. A
        // capacity test parks the pool to its edge, asserts, and unparks on its
        // last line, so the first failing assert left the pool FULL and every
        // allocation after it refused: one red test became a hundred and
        // seventy under the nowantstrip and noshortfall sabotages. Same
        // discipline: release it, name it, redden a test that passed leaking it.
        u32 parked = capacity_pool_unpark_all_for_test();
        pool_alone(false);
        block_search_anew_for_test();   // a search in vain is no fault, and the next test's is not to rest for it
        if (parked != 0) {
            uart_puts("POOL-PARKED(");
            uart_putdec(parked);
            uart_puts(" pages released) ");
            if (!current_test->failed)
                test_fail("test left the pool parked (see POOL-PARKED)");
        }

        // The readiness knobs are two more. A shortened snapshot bound is also a
        // QUIET one, so left set it would hide every later fail-safe from the
        // gates that grep for them; a poll collector left skipping or held
        // stops every later stranded arm's teardown.
        bool knob_bound = poll_test_snap_bound_release();
        bool knob_gc    = dev9p_poll_test_gc_release();
        bool knob_walk  = poll_test_wake_hook_release();
        bool knob_arm   = dev9p_poll_test_prepared_release();
        bool knob_list  = p9_attached_test_unlisted_release();
        if (knob_bound || knob_gc || knob_walk || knob_arm || knob_list) {
            uart_puts("POLL-KNOB(");
            if (knob_bound) uart_puts("snap-bound,");
            if (knob_gc) uart_puts("gc-mode,");
            if (knob_walk) uart_puts("wake-hook,");
            if (knob_arm) uart_puts("arm-hook,");
            if (knob_list) uart_puts("unlisted-hook,");
            uart_puts(") ");
            if (!current_test->failed)
                test_fail("test left a poll test knob set (see POLL-KNOB)");
        }

        if (devsrv_test_poll_hook_release()) {
            uart_puts("DEVSRV-POLL-HOOK ");
            if (!current_test->failed)
                test_fail("test left the devsrv poll hook set (see DEVSRV-POLL-HOOK)");
        }

        if (sched_sender_for_test(NULL)) {
            uart_puts("CALL-HOOK ");
            if (!current_test->failed)
                test_fail("test left its own sender of a CPU's calls (see CALL-HOOK)");
        }

        if (torpor_test_release_hooks()) {
            uart_puts("TORPOR-KNOB ");
            if (!current_test->failed)
                test_fail("test left a torpor stall armed (see TORPOR-KNOB)");
        }

        // And the closer's and write-behind's knobs: an allocation failure left
        // armed fails a later test's close, a held spawn parks its closer, a
        // quiet flag hides every later lost run's or refused clunk's line from
        // the gates that read them, and a window left set calls into a frame
        // that has returned.
        u32 wb_knobs     = dev9p_wb_test_release_knobs();
        u32 closer_knobs = p9_closer_test_release_knobs();
        if (wb_knobs != 0 || closer_knobs != 0) {
            uart_puts("CLOSER-KNOB(");
            if (wb_knobs & DEV9P_TEST_KNOB_CLOSE_JOB)     uart_puts("close-job,");
            if (wb_knobs & DEV9P_TEST_KNOB_BUDGET)        uart_puts("budget,");
            if (wb_knobs & DEV9P_TEST_KNOB_BUFFER)        uart_puts("run-buffer,");
            static const char *const windows[DEV9P_WINDOWS] = {
                "look-window,", "leg-window,", "sweep-window,", "report-window,", "serve-window,",
                "given-window,",
            };
            for (u32 w = 0; w < DEV9P_WINDOWS; w++)
                if (wb_knobs & (DEV9P_TEST_KNOB_WINDOW << w)) uart_puts(windows[w]);
            if (closer_knobs & P9_CLOSER_TEST_KNOB_SPAWN) uart_puts("closer-spawn,");
            if (closer_knobs & P9_CLOSER_TEST_KNOB_NODE)  uart_puts("closer-node,");
            if (closer_knobs & P9_CLOSER_TEST_KNOB_HOLD)  uart_puts("spawn-hold,");
            if (closer_knobs & P9_CLOSER_TEST_KNOB_QUIET) uart_puts("quiet,");
            if (closer_knobs & P9_CLOSER_TEST_KNOB_CLUNK_QUIET) uart_puts("clunk-quiet,");
            uart_puts(") ");
            if (!current_test->failed)
                test_fail("test left a closer or write-behind test knob set (see CLOSER-KNOB)");
        }

        // And the 9P client suite's Loom fan-in knobs: a thread held at the
        // stall is deaf to its kill and to the dead latch.
        if (test_9p_client_release_knobs()) {
            uart_puts("P9-KNOB(fanin) ");
            if (!current_test->failed)
                test_fail("test left a Loom fan-in knob set (see P9-KNOB)");
        }

        // The threads a red test left come to rest first, now that no knob holds one.
        if (current_test->failed) (void)test_let_threads_rest(TEST_REST_WAIT_NS);

        // The test threads: after the knobs that may be what holds one, before
        // any fixture release, each of which could free what a running thread
        // uses (test_dying_sweep, then test_kthread_sweep for the kernel
        // threads). A thread its test left unreaped reddens the test. One the
        // sweep could not end, one no suite's release covers, or a kernel thread
        // still running or asleep leaves state no later test may run over: the
        // suite stops here, skipping the releases below.
        const char *thread_why = NULL, *thread_swept = NULL, *kthread_swept = NULL;
        const char *thread_left = test_dying_sweep(&thread_why, &thread_swept);
        // The dev9p readiness fixture: a test that fails before its teardown
        // leaves the fixture's client, file, hooks and poller thread up, and the
        // next setup must not re-initialise a client the poll kthread may still
        // pump. Its release joins that poller, a kernel thread, before it frees
        // anything, so it runs before the kernel-thread sweep, which would stop
        // the suite at a poller still in its bounded poll.
        bool np_left = !thread_left && test_dev9p_np_release();
        // A kernel thread its test left waiting on the test's own flags is let go
        // first, by its suite's ender, so the sweep finds it exited rather than
        // stopping the suite at it.
        if (!thread_left && test_kthreads_live(NULL)) (void)test_kthreads_end();
        if (!thread_left) thread_left = test_kthread_sweep(&thread_why, &kthread_swept);
        if (thread_left) {
            uart_puts("THREAD-LEFT(");
            uart_puts(thread_left);
            uart_puts(") ");
            if (!current_test->failed)
                test_fail("test left a thread unreaped, and the suite stops (see THREAD-LEFT)");
            check_accounts(false);
            report_proc_wait_timeouts();
            check_boot_cpu();
            uart_puts("FAIL: ");
            uart_puts(current_test->fail_msg ? current_test->fail_msg : "(no message)");
            uart_puts("\n");
            failed_count++;
            uart_puts("    SUITE-HALTED: a thread that ");
            uart_puts(thread_left);
            uart_puts(" started ");
            uart_puts(thread_why ? thread_why : "is stranded");
            uart_puts("; no later test runs\n");
            break;
        }
        if (thread_swept) {
            uart_puts("THREAD-SWEPT(");
            uart_puts(thread_swept);
            uart_puts(") ");
            if (!current_test->failed)
                test_fail("test left a thread unreaped (see THREAD-SWEPT)");
        }
        if (kthread_swept) {
            uart_puts("KTHREAD-SWEPT(");
            uart_puts(kthread_swept);
            uart_puts(") ");
            if (!current_test->failed)
                test_fail("test left a kernel thread unjoined (see KTHREAD-SWEPT)");
        }
        if (np_left) {
            uart_puts("NP-FIXTURE ");
            if (!current_test->failed)
                test_fail("test left the dev9p readiness fixture up (see NP-FIXTURE)");
        }

        // And the write-behind holder registry: a test that fails with a holder
        // registered on the dev9p suite's shared client leaves an entry naming
        // it, and the next test's fixture, at the same address, finds a holder.
        if (test_dev9p_wb_release()) {
            uart_puts("WB-REGISTRY ");
            if (!current_test->failed)
                test_fail("test left a write-behind holder registered (see WB-REGISTRY)");
        }

        // And the 9P client suite's shared client: a test that fails before its
        // destroy leaves g_client and its transports up (its op threads are the
        // sweep's, above, which has ended them or stopped the suite).
        if (test_9p_client_release()) {
            uart_puts("P9-FIXTURE ");
            if (!current_test->failed)
                test_fail("test left the 9P client fixture up (see P9-FIXTURE)");
        }

        // And the blocking-pipe suite's ends: a test that fails before its
        // closes leaves them open (its consumers are the sweep's, above).
        if (test_pipe_blocking_release()) {
            uart_puts("PIPE-FIXTURE ");
            if (!current_test->failed)
                test_fail("test left the blocking-pipe fixture up (see PIPE-FIXTURE)");
        }

        // And the hypha suite's, the same way.
        if (test_hypha_release()) {
            uart_puts("HYPHA-FIXTURE ");
            if (!current_test->failed)
                test_fail("test left a hypha open (see HYPHA-FIXTURE)");
        }

        // And a fixture Proc a test linked: one that fails before its unlink
        // leaves it in the table, and the next wait for any child
        // waits on it for good (a live one never exits) or extincts on it
        // (a fabricated zombie has no exiting thread to reap) -- a red test took
        // the boot down tens of tests later, and nothing after it was reported.
        // Same discipline: release it, name it, redden a test that passed
        // leaking it.
        int leaked_pid[4];
        u32 leaked = proc_test_release_leaked(leaked_pid, 4u);
        if (leaked != 0) {
            uart_puts("LEAKED-PROC(");
            for (u32 k = 0; k < leaked && k < 4u; k++) {
                if (k != 0) uart_puts(",");
                uart_putdec((u64)leaked_pid[k]);
            }
            if (leaked > 4u) uart_puts(",...");
            uart_puts(") ");
            if (!current_test->failed)
                test_fail("test left a fabricated Proc linked (see LEAKED-PROC)");
        }

        // And a real child: one a failing assert walked past, or an orphan this
        // thread adopted. Its next reap-any takes that child in place of its own, so
        // every later wait is one behind and the reds land far from the cause.
        struct test_strays strays =
            test_sweep_strays(&standing, TEST_STRAY_WAIT_NS, TEST_STRAY_WAIT_NS);
        if (strays.reaped != 0 || strays.alive != 0) {
            uart_puts("STRAY-CHILD(");
            uart_putdec(strays.reaped);
            uart_puts(" reaped");
            if (strays.killed != 0) {
                uart_puts(", ");
                uart_putdec(strays.killed);
                uart_puts(" killed");
            }
            if (strays.alive != 0) {
                uart_puts(", ");
                uart_putdec(strays.alive);
                uart_puts(" alive, pid ");
                uart_putdec((u64)strays.pid);
            }
            uart_puts(") ");
            test_blame("test left a child behind (see STRAY-CHILD)", strays.ended);
        }

        // After the threads, the Procs and the children, which may hold any of it.
        test_release_leftovers(strays.standing, strays.ended);
        check_accounts(strays.ended);

        // Held while any child of the runner lives. A test's own stray is already
        // red; a child standing since the suite began reds only the scratch
        // witnesses, and every later test's buffers are held under its verdict.
        u32 scratch_held = test_scratch_release(strays.childless);
        if (scratch_held != 0) {
            uart_puts("SCRATCH-HELD(");
            uart_putdec(scratch_held);
            uart_puts(") ");
        }

        // Last, for a release above can be news for it. One that never rests would cost
        // every later test the same wait, so it is waited for no more.
        const char *awake = own_thread_awake ? NULL : test_own_threads_rest();
        if (awake) {
            own_thread_awake = true;
            uart_puts(awake);
            if (!current_test->failed)
                test_fail("a thread of the kernel's own does not come to rest (see .. -AWAKE)");
        }

        // #134: a bounded wait inside a CHILD PROC's entry thunk cannot fail the
        // test directly -- TEST_ASSERT's `return` would park the thunk on the
        // trampoline's WFE forever, and test_fail from a foreign Proc races the
        // runner (test.h). So the thunk exits() and leaves the condition here;
        // the runner is the one that reports it, on the right thread.
        //
        // It does NOT fail `current_test`, because the runner cannot know whose
        // wait expired. Measured: sabotaging one wait made a test fail, which
        // returned early and so never released ITS OWN spinner thunks, which
        // then expired 2 s later -- and the runner was by then two tests along,
        // so blaming current_test reddened an innocent bystander. That is the
        // #136-F2 shape (a diagnostic reaching into state it does not own), and
        // guessing wrong is worse than not guessing: the real failure is already
        // red on its own, so a false red adds noise and no information.
        //
        // Instead the condition is named where it is observed, and the count
        // fails the SUITE (test_all_passed). Nothing silently absorbs it, and no
        // individual test is accused on the strength of timing.
        report_proc_wait_timeouts();

        check_boot_cpu();

        if (current_test->failed) {
            uart_puts("FAIL: ");
            uart_puts(current_test->fail_msg ? current_test->fail_msg : "(no message)");
            uart_puts("\n");
            failed_count++;
        } else if (g_test_skipped) {
            uart_puts("SKIP\n");
            skipped_count++;
        } else {
            uart_puts("PASS\n");
            passed_count++;
        }
    }

    phys_doubt_clean_for_test(false);

    // The waits' positive control (test.h). "spun" counts guards that actually
    // had to wait; a zero there means every one of them is inert on this
    // config, which no pass/fail signal would ever reveal.
    uart_puts("    [test] yield-waits: ");
    uart_putdec(g_test_yield_calls);
    uart_puts(" invoked, ");
    uart_putdec(g_test_yield_spun);
    uart_puts(" actually waited, ");
    uart_putdec(g_test_yield_deep);
    uart_puts(" needed >1 yield, ");
    uart_putdec(proc_wait_timeout_total);
    uart_puts(" child-Proc expiries, ");
    uart_putdec(g_stops_said);
    uart_puts(" tests in which CPU 0 stood\n");

    current_test = NULL;
    (void)proc_test_serial_sak(serial_posture);
}

unsigned g_test_yield_calls;
unsigned g_test_yield_spun;
unsigned g_test_yield_deep;

// #134: written by TEST_YIELD_UNTIL_PROC from a CHILD PROC, read by the runner
// on the boot thread. See test.h for why a thunk cannot use TEST_ASSERT.
volatile unsigned    g_test_proc_wait_timeouts;
const char *volatile g_test_proc_wait_what;

u64 test_free_pages_settled(void) {
    // A peer can refill a set this walk has already passed, so one drained read
    // can be short. A real leak stays short on every read, so two agreeing reads
    // keep it red. The bound only stops a peer that never pauses.
    magazines_drain_all();
    u64 count = phys_free_pages();
    for (int i = 0; i < 16; i++) {
        magazines_drain_all();
        u64 again = phys_free_pages();
        if (again == count) break;
        count = again;
    }
    return count;
}

bool test_all_passed(void) {
    // #134: a child-Proc wait expiry fails the suite even when every individual
    // test passed. The runner cannot safely attribute it to one test, but it is
    // never allowed to be silently absorbed -- an unbounded wait that now
    // expires is exactly the boot-hang this item removed, and it must be loud.
    return failed_count == 0 && proc_wait_timeout_total == 0;
}

unsigned test_total(void)  { return total_count; }
unsigned test_passed(void) { return passed_count; }
unsigned test_failed(void) { return failed_count; }
unsigned test_soft_warns(void) { return soft_warn_count; }
unsigned test_skipped(void) { return skipped_count; }

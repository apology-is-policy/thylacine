// Thread descriptor + context-switch wrapper (P2-A).
//
// Per ARCHITECTURE.md §7.3 + §8.5 (wakeup atomicity sketch — refined at
// P2-B). thread_create allocates a Thread + 16 KiB kernel stack and lays
// out the saved context so the FIRST cpu_switch_context into it lands at
// thread_trampoline, which then blr's the entry function.
//
// "current thread" is parked in TPIDR_EL1 (the per-CPU OS-reserved
// register) — accessed via inline mrs/msr in thread.h. thread_init
// installs kthread (TID 0) there as the boot CPU's current.
//
// thread_switch is the test-only direct-switch primitive (no scheduler
// dispatch); production multitasking is sched(). #101: it MUST mask IRQs
// across its switch, exactly like sched() — the timer IRQ now drives
// preemption (vectors.S IRQ-from-EL1 tail -> preempt_check_irq -> sched()),
// so an unmasked switch left the set_current_thread(next)-before-cpu_switch_
// context torn window preemptible and a tick there corrupted the switch. The
// old "no IRQ masking, reentrancy is trivially safe" claim here was the
// false premise that caused the bug (P2-B never actually added the mask).

#include <thylacine/context.h>
#include <thylacine/extinction.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/visibility.h>

#include "../arch/arm64/exception.h" // struct exception_context -- a first entry's EL0 frame
#include "../arch/arm64/mmu.h"
#include "../arch/arm64/timer.h"   // #101: timer_now_ns for the test-window spin hook
#include "../mm/phys.h"
#include "../mm/slub.h"

// A stack's span: 4 pages of guard with nothing behind them under 4 pages of stack.
_Static_assert(THREAD_KSTACK_PAGES * PAGE_SIZE == THREAD_KSTACK_SIZE,
               "THREAD_KSTACK_PAGES must back THREAD_KSTACK_SIZE bytes");
_Static_assert(THREAD_KSTACK_GUARD_PAGES * PAGE_SIZE == THREAD_KSTACK_GUARD_SIZE,
               "THREAD_KSTACK_GUARD_PAGES * PAGE_SIZE must equal THREAD_KSTACK_GUARD_SIZE");

static struct kmem_cache *g_thread_cache;
static struct Thread     *g_kthread;
static u64                g_thread_created;
static u64                g_thread_destroyed;
// #788: count of thread_free calls that had to spin for an in-flight
// cpu_switch_context away from the victim (on_cpu==true at entry). >0 proves
// the SLEEPING/EXITING-but-still-on_cpu free window is real + the gate caught
// it. Diagnostic stat; read via thread_free_oncpu_waits().
static u64                g_thread_free_oncpu_waits;

// #101 regression hook (test-only; 0 in production). When set to N ns, thread_switch
// busy-spins N ns inside its torn window (after set_current_thread, before
// cpu_switch_context) so a timer-tick preempt is GUARANTEED to land there.
// context.switch_irq_safe sets this, runs a round trip, resets it -> a
// deterministic fail-pre/pass-post guard for the #101 IRQ-mask discipline.
VISIBLE_IF_KERNEL_TESTS volatile u64              g_thread_switch_test_window_ns;

#ifdef KERNEL_TESTS
// Tests only: a reaped thread of the Proc with this pid records the pool's
// charge as thread_reap_dead found it and as it stood at the unlink. 0 watches
// nothing (kproc's threads never come here).
volatile int              g_thread_reap_watch_pid;
volatile u32              g_thread_reap_pool_found;
volatile u32              g_thread_reap_pool_at_unlink;
struct Thread *volatile   g_thread_reap_by;             // and who freed it
#endif
u64 thread_free_oncpu_waits(void) {
    return __atomic_load_n(&g_thread_free_oncpu_waits, __ATOMIC_RELAXED);
}

// The tid a new thread of `proc` is born with, or -1 once the id space is
// spent for its payer (`exempt`: the TCB's tail is open to it). Procs and
// threads share one id space (proc_id_alloc) and a Proc's
// first thread takes the pid, so a main thread's tid is its pid (ARCH 7.3.4);
// every later thread draws. The first create to set PROC_FLAG_MAIN_TID wins
// the pid, so it goes to exactly one thread even if two creates race. kproc's
// threads always draw: its 0 is the boot thread's.
static int thread_id_for(struct Proc *proc, bool exempt) {
    if (proc != kproc() &&
        !(__atomic_fetch_or(&proc->proc_flags, PROC_FLAG_MAIN_TID, __ATOMIC_RELAXED) &
          PROC_FLAG_MAIN_TID))
        return proc->pid;
    return proc_id_alloc(exempt);
}

// The thread list and its counts live under the Proc's own threads_lock
// (thread-model C3, ARCH 7.3.1). 9a audit F1 first put link/unlink under a lock
// (g_proc_table_lock then) so a walker on a weakly ordered CPU never sees the
// head published before the new head's next link; every walker holds the same
// lock, so (head, links, thread_count, live_threads) is one linearizable
// observation. kproc is allocated by proc_init before thread_init's first link,
// and KP_ZERO leaves its lock unlocked.
void thread_link_into_proc_locked(struct Thread *t, struct Proc *p) {
    ASSERT_TL_HELD(p);
    if (t->state == THREAD_EXITING) extinction("thread_link: linking an EXITING thread");
    // The compositor's leg of ARCH 8.3 and its bound. The role is untrusted and free to
    // make threads, so the band is rationed where each joins, under the lock, before it
    // can be placed: two joining at once cannot both read room for one.
    if ((__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_SEAT_CLIENT) &&
        p->live_threads < SEAT_CLIENT_BAND_THREADS)
        t->band = SCHED_BAND_INTERACTIVE;
    t->prev_in_proc = NULL;
    t->next_in_proc = p->threads;
    if (p->threads) p->threads->prev_in_proc = t;
    p->threads = t;
    // #65 audit F6: atomic to match the sibling page_count/child_count counters
    // so the LOCKLESS cross-Proc /proc reader (devproc, which holds no lock) gets
    // a coherent snapshot. The write stays under the lock; the atomic only adds
    // the release the lockless reader's acquire pairs with. Under-lock readers
    // stay plain -- the lock serializes them.
    __atomic_fetch_add(&p->thread_count, 1, __ATOMIC_RELEASE);
    p->live_threads++;
}

static void thread_link_into_proc(struct Thread *t, struct Proc *p) {
    irq_state_t s = proc_threads_lock(p);
    thread_link_into_proc_locked(t, p);
    proc_threads_unlock(p, s);
}

// The caller holds t->proc->threads_lock. Split out so thread_reap_dead folds a
// dead thread into its Proc and unlinks it in one hold.
static void thread_unlink_from_proc_locked(struct Thread *t) {
    struct Proc *p = t->proc;
    ASSERT_TL_HELD(p);
    if (t->prev_in_proc) {
        t->prev_in_proc->next_in_proc = t->next_in_proc;
    } else {
        if (p->threads != t)
            extinction("thread_unlink: list head mismatch");
        p->threads = t->next_in_proc;
    }
    if (t->next_in_proc) {
        t->next_in_proc->prev_in_proc = t->prev_in_proc;
    }
    t->next_in_proc = NULL;
    t->prev_in_proc = NULL;
    __atomic_fetch_sub(&p->thread_count, 1, __ATOMIC_RELEASE);   // #65 audit F6
    // A thread freed without ever exiting (a create its caller abandoned, a
    // test's never-readied thread) still counted as live.
    if (t->state != THREAD_EXITING) {
        if (p->live_threads <= 0) extinction("thread_unlink: live_threads underflow");
        p->live_threads--;
        proc_exec_live_dropped_locked(p);
    }
}

static void thread_unlink_from_proc(struct Thread *t) {
    struct Proc *p = t->proc;
    irq_state_t s = proc_threads_lock(p);
    // A freed thread's time stays in its Proc's total, as a reaped one's does:
    // cpu_ns never goes backwards (a reader takes a drop for a reused pid).
    p->reaped_run_ns += __atomic_load_n(&t->run_ns, __ATOMIC_RELAXED);
    thread_unlink_from_proc_locked(t);
    proc_threads_unlock(p, s);
}

// The one writer of THREAD_EXITING (ARCH 7.3.1). Under the Proc's
// threads_lock, so live_threads and every walk agree on which threads are live:
// a walk that finds t RUNNING under the lock knows t has not committed.
void thread_commit_exiting_locked(struct Thread *t) {
    struct Proc *p = t->proc;
    ASSERT_TL_HELD(p);
    if (t->state == THREAD_EXITING) extinction("thread_commit_exiting: already EXITING");
    if (p->live_threads <= 0)       extinction("thread_commit_exiting: live_threads underflow");
    t->state = THREAD_EXITING;
    p->live_threads--;
    proc_exec_live_dropped_locked(p);
#ifdef KERNEL_TESTS
    if (proc_count_live_peers_locked(p, NULL) != p->live_threads)
        extinction("thread_commit_exiting: live_threads disagrees with the thread list");
    // I-48's bound: each CPU holds at most one exited thread not yet freed, the
    // one running its exit tail or the one its resume path is freeing.
    if (p != kproc() &&
        p->thread_count - p->live_threads > (int)smp_cpu_online_count())
        extinction("thread_commit_exiting: more exited threads than CPUs (I-48)");
#endif
}

// A kernel thread's terminal commit: the caller masks IRQs across this, its
// exited-flag RELEASE and its final sched(), so its joiner never finds it
// EXITING and still preemptible.
void thread_kthread_retire(void) {
    struct Thread *self = current_thread();
    if (!self || !self->proc) extinction("thread_kthread_retire with no current thread");
    irq_state_t s = proc_threads_lock(self->proc);
    thread_commit_exiting_locked(self);
    proc_threads_unlock(self->proc, s);
}

// The kernel-stack watermark (ARCH 8.12). See thread.h for why it exists.
//
// The usable region is [base + GUARD_SIZE, base + TOTAL_SIZE): base is the LOW
// address and the guard pages sit below the usable stack, which grows DOWN
// from the top. So the first non-poison word scanning UPWARD from the guard is
// the deepest point ever touched.
static void kstack_poison(void *base) {
    u64 *p   = (u64 *)((char *)base + THREAD_KSTACK_GUARD_SIZE);
    u64 *end = (u64 *)((char *)base + THREAD_KSTACK_TOTAL_SIZE);
    while (p < end)
        *p++ = THREAD_KSTACK_POISON;
}

// The kernel stack range's slots. One word per L3 table's worth of stacks, so a
// word's first bit and the table it needs are the same question. Lowest first, so
// the tables in use follow the peak number of stacks and not the history.
#define KSTACK_SLOT_WORD_BITS 64u
#define KSTACK_SLOT_WORDS     ((u32)(KSTACK_RANGE_SIZE >> 21))
_Static_assert((1u << 21) / THREAD_KSTACK_TOTAL_SIZE == KSTACK_SLOT_WORD_BITS,
               "a slot word covers exactly one L3 table's stacks");
_Static_assert((KSTACK_RANGE_BASE & (THREAD_KSTACK_TOTAL_SIZE - 1u)) == 0,
               "every slot is aligned to its own size, which vectors.S's one-bit test needs");
_Static_assert(KSTACK_RANGE_SIZE / THREAD_KSTACK_TOTAL_SIZE >=
               RAM_USED_MAX / THREAD_KSTACK_SIZE,
               "RAM runs out before slots do, so the range refuses no thread the pool admits");

// A leaf: guards the cache and the slot map. Nothing is taken under it. A scan of
// the map runs under it with IRQs off, 64 KiB at the very worst, and only when
// nearly every slot in the machine is taken.
static spin_lock_t g_kstack_lock = SPIN_LOCK_INIT;
static u64         g_kstack_slots[KSTACK_SLOT_WORDS];  // a set bit is a slot in use
static u32         g_kstack_slot_hint;                 // no word below it has a clear bit

// The stack cache. A freed stack waits here mapped, so a create that finds one and
// a free that finds room touch no page table and invalidate nothing. At most
// THREAD_KSTACK_CACHE_MAX; past that a freed stack is unmapped and its pages and
// slot go back. LIFO, so the stack reused is the one written most recently.
static void       *g_kstack_cache[THREAD_KSTACK_CACHE_MAX];
static u32         g_kstack_cache_n;

#ifdef KERNEL_TESTS
static u32 g_kstack_pages_for_test;      // pages behind the range now
static u32 g_kstack_refuse_step;         // the step of kstack_new to refuse, once
#endif

static bool kstack_step_refused(u32 step) {
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&g_kstack_refuse_step, __ATOMIC_RELAXED) == step) {
        __atomic_store_n(&g_kstack_refuse_step, 0u, __ATOMIC_RELAXED);
        return true;
    }
#endif
    (void)step;
    return false;
}

static void *kstack_cache_pop(void) {
    void *base = NULL;
    irq_state_t s = spin_lock_irqsave(&g_kstack_lock);
    if (g_kstack_cache_n != 0)
        base = g_kstack_cache[--g_kstack_cache_n];
    spin_unlock_irqrestore(&g_kstack_lock, s);
    return base;
}

static u64 kstack_slot_take(void) {
    u64 va = 0;
    irq_state_t s = spin_lock_irqsave(&g_kstack_lock);
    for (u32 w = g_kstack_slot_hint; w < KSTACK_SLOT_WORDS; w++) {
        if (g_kstack_slots[w] == ~0ull) continue;
        u32 bit = (u32)__builtin_ctzll(~g_kstack_slots[w]);
        g_kstack_slots[w] |= 1ull << bit;
        g_kstack_slot_hint = w;
        va = KSTACK_RANGE_BASE +
             ((u64)w * KSTACK_SLOT_WORD_BITS + bit) * THREAD_KSTACK_TOTAL_SIZE;
        break;
    }
    spin_unlock_irqrestore(&g_kstack_lock, s);
    return va;
}

static void kstack_slot_put(u64 va) {
    u64 i = (va - KSTACK_RANGE_BASE) / THREAD_KSTACK_TOTAL_SIZE;
    u32 w = (u32)(i / KSTACK_SLOT_WORD_BITS);
    u64 bit = 1ull << (i % KSTACK_SLOT_WORD_BITS);
    irq_state_t s = spin_lock_irqsave(&g_kstack_lock);
    if (!(g_kstack_slots[w] & bit))
        extinction_with_addr("kstack slot freed twice", (uintptr_t)va);
    g_kstack_slots[w] &= ~bit;
    if (w < g_kstack_slot_hint) g_kstack_slot_hint = w;
    spin_unlock_irqrestore(&g_kstack_lock, s);
}

static void kstack_pages_counted(int delta) {
#ifdef KERNEL_TESTS
    __atomic_add_fetch(&g_kstack_pages_for_test, (u32)delta, __ATOMIC_RELAXED);
#endif
    (void)delta;
}

// A slot and four pages, mapped. No KP_ZERO: the poison covers them whole. The
// pages need not be contiguous, so a fragmented buddy refuses no thread. NULL on
// OOM, with everything given back.
static void *kstack_new(void) {
    paddr_t pa[THREAD_KSTACK_PAGES];
    u32 got = 0;
    for (; got < THREAD_KSTACK_PAGES; got++) {
        struct page *pg = kstack_step_refused(got + 1u) ? NULL : alloc_pages(0, 0);
        if (!pg) goto fail;
        pa[got] = page_to_pa(pg);
        kstack_pages_counted(1);
    }
    u64 va = kstack_step_refused(THREAD_KSTACK_PAGES + 1u) ? 0 : kstack_slot_take();
    if (!va) goto fail;
    if (kstack_step_refused(THREAD_KSTACK_PAGES + 2u) ||
        !mmu_kstack_map(va + THREAD_KSTACK_GUARD_SIZE, pa, THREAD_KSTACK_PAGES)) {
        kstack_slot_put(va);
        goto fail;
    }
    return (void *)(uintptr_t)va;
fail:
    while (got != 0) {
        free_pages_unwritten(pa_to_page(pa[--got]), 0);
        kstack_pages_counted(-1);
    }
    return NULL;
}

// A kernel stack for a new thread: the cached one freed last, else a new one.
// Either way the whole usable region is poison, which is the watermark's zero:
// a cached one had it when it came back. NULL on OOM.
static void *kstack_alloc(void) {
    void *base = kstack_cache_pop();
    if (base) return base;
    base = kstack_new();
    if (base) kstack_poison(base);
    return base;
}

// Its pages and its slot go back only after no CPU can translate it: the slot's
// next owner maps other pages there, and these go to whoever asks next.
static void kstack_release(void *base) {
    u64 va = (u64)(uintptr_t)base;
    paddr_t pa[THREAD_KSTACK_PAGES];
    mmu_kstack_unmap(va + THREAD_KSTACK_GUARD_SIZE, pa, THREAD_KSTACK_PAGES);
    for (u32 i = 0; i < THREAD_KSTACK_PAGES; i++)
        free_pages(pa_to_page(pa[i]), 0);
    kstack_pages_counted(-(int)THREAD_KSTACK_PAGES);
    kstack_slot_put(va);
}

// A dead thread's stack: cached, still mapped, while there is room, released
// otherwise. The caller has seen the thread's last switch-out complete (on_cpu
// clear), so nothing executes on it any more. Poisoned here and not when it is
// handed out again: its frames hold what its last calls carried, and neither the
// next thread nor the machine's memory is to have that.
static void kstack_free(void *base) {
    kstack_poison(base);
    irq_state_t s = spin_lock_irqsave(&g_kstack_lock);
    if (g_kstack_cache_n < THREAD_KSTACK_CACHE_MAX) {
        g_kstack_cache[g_kstack_cache_n++] = base;
        base = NULL;
    }
    spin_unlock_irqrestore(&g_kstack_lock, s);
    if (base)
        kstack_release(base);
}

#ifdef KERNEL_TESTS
u32 thread_kstack_cache_count(void) {
    irq_state_t s = spin_lock_irqsave(&g_kstack_lock);
    u32 n = g_kstack_cache_n;
    spin_unlock_irqrestore(&g_kstack_lock, s);
    return n;
}

u32 thread_kstack_cache_drain(void) {
    u32 n = 0;
    for (void *base; (base = kstack_cache_pop()) != NULL; n++)
        kstack_release(base);
    return n;
}

u32 thread_kstack_slots_in_use(void) {
    u32 n = 0;
    irq_state_t s = spin_lock_irqsave(&g_kstack_lock);
    for (u32 w = 0; w < KSTACK_SLOT_WORDS; w++)
        n += (u32)__builtin_popcountll(g_kstack_slots[w]);
    spin_unlock_irqrestore(&g_kstack_lock, s);
    return n;
}

u32 thread_kstack_pages_in_use(void) {
    return __atomic_load_n(&g_kstack_pages_for_test, __ATOMIC_RELAXED);
}

void thread_kstack_refuse_step(u32 step) {
    __atomic_store_n(&g_kstack_refuse_step, step, __ATOMIC_RELAXED);
}

u32 thread_kstack_refuse_pending(void) {
    return __atomic_load_n(&g_kstack_refuse_step, __ATOMIC_RELAXED);
}
#endif // KERNEL_TESTS

// Bytes of kernel stack this thread has ever used. 0 for a thread with no
// kstack of its own (the bootstrap/idle threads run on a per-CPU BSS stack and
// leave kstack_base NULL).
//
// A word of live stack data that happens to EQUAL the poison would be read as
// untouched, making the answer shallower than the truth. With a 64-bit
// distinctive constant that is a measure-zero concern, and it errs in the
// direction a reader can detect: the static bound (ARCH 8.12) is the other
// side of the same question, and the two disagreeing is itself the signal.
//
// BUDGETED because the scan's cost is INVERTED and that is a DoS lever (ARCH
// 8.12 audit F2): a SHALLOW thread costs MORE, since the walk stops at the
// first touched word and a shallow thread has a long untouched prefix. The
// only in-tree caller walks every live Proc with IRQs MASKED, so an unbounded
// scan is a masked window an unprivileged program can inflate by spawning
// threads. `budget_words` (NULL = unlimited, for tests and one-off callers)
// is decremented per word examined; a caller that finds it 0 on return MUST
// DROP the answer: a scan cut short stopped below the true frontier, so it
// reads DEEPER than the truth. What such a caller may still report is its
// figure over the threads it scanned whole, and that one is a lower bound.
u32 thread_kstack_used(const struct Thread *t, u32 *budget_words) {
    if (!t || !t->kstack_base)
        return 0;
    const u64 *p   = (const u64 *)((const char *)t->kstack_base
                                   + THREAD_KSTACK_GUARD_SIZE);
    const u64 *end = (const u64 *)((const char *)t->kstack_base
                                   + THREAD_KSTACK_TOTAL_SIZE);
    while (p < end && *p == THREAD_KSTACK_POISON) {
        if (budget_words) {
            if (*budget_words == 0u) break;     // exhausted: the answer overstates
            (*budget_words)--;
        }
        p++;
    }
    return (u32)((const char *)end - (const char *)p);
}

void thread_init(void) {
    if (g_thread_cache) extinction("thread_init called twice");
    if (!kproc())       extinction("thread_init before proc_init");

    // R12-FP audit close (F165 P2): align via `_Alignof(struct Thread)`
    // rather than the prior hardcoded 8. struct Thread's `_Alignas(16)`
    // on its embedded Context.fp_v requires alignof=16 for the STP/LDP-Q
    // pairs in cpu_switch_context (ARM ARM C7.2.348: STP/LDP-Q at
    // [Xn, #offset] require Xn + offset to be 16-aligned). With align=8,
    // adjacent SLUB slab objects work today only because sizeof(struct
    // Thread)=784 happens to be a multiple of 16 — a future field
    // addition that produces a non-multiple-of-16 sizeof would silently
    // misalign object N>0 and corrupt the first context switch.
    g_thread_cache = kmem_cache_create("thread",
                                       sizeof(struct Thread),
                                       _Alignof(struct Thread),
                                       0);
    if (!g_thread_cache) extinction("kmem_cache_create(thread) returned NULL");

    g_kthread = kmem_cache_alloc(g_thread_cache, KP_ZERO);
    if (!g_kthread) extinction("kmem_cache_alloc(kthread) failed");

    // KP_ZERO leaves every field 0/NULL on entry. Only the non-zero-
    // default values get explicit setters (magic, state, proc, weight,
    // band). The boot CPU is already running on the boot stack from
    // start.S; kthread doesn't own a separately-allocated stack —
    // kstack_base stays NULL via KP_ZERO. thread_free's free_pages
    // call is gated on kstack_base != NULL.
    //
    // EEVDF defaults: vd_t = 0 (via KP_ZERO), a slice granted at boot; its
    // first sched() grants the next. weight = 1 (the weighted math is not
    // built, ARCH 8.2). band = SCHED_BAND_NORMAL.
    g_kthread->magic  = THREAD_MAGIC;
    g_kthread->tid    = 0;
    g_kthread->state  = THREAD_RUNNING;
    g_kthread->proc   = kproc();
    g_kthread->weight = 1;
    g_kthread->band   = SCHED_BAND_NORMAL;
    g_kthread->slice_remaining = THREAD_SLICE_NS;
    g_kthread->on_cpu = true;       // P2-Cf: kthread is the boot CPU's running thread
    // SMP redesign: kthread runs on cpu0's _boot_stack (kstack_base==NULL); it
    // is CPU-pinned so try_steal's new !cpu_pinned gate never migrates it off
    // cpu0 (the boot-stack-thread non-migration rule the old kstack_base==NULL
    // gate enforced; ARCH 8.4.2).
    g_kthread->cpu_pinned = true;

    // P3-Bdb: pre-populate ctx.ttbr0 with the kernel-only TTBR0 root
    // (l0_ttbr0 PA + ASID 0). kthread is the boot CPU's running thread
    // at thread_init time; the FIRST cpu_switch_context FROM kthread
    // would capture the live TTBR0_EL1 anyway, but pre-populating
    // protects the path where some peer CPU switches INTO kthread (via
    // work-stealing or kproc-bound work) before kthread has switched-
    // out once — that load would otherwise read ctx.ttbr0 = 0 (KP_ZERO)
    // and write 0 to TTBR0_EL1, faulting on any kernel-mode kstack
    // access via SP=high VA → TTBR1 (which is fine — TTBR1 is alive)
    // BUT also breaking any later transition to user-mode (TTBR0 = 0
    // points at PA 0, garbage). Defense-in-depth.
    g_kthread->ctx.ttbr0 = (u64)mmu_kernel_ttbr0_pa();

    thread_link_into_proc(g_kthread, kproc());
    __atomic_fetch_add(&g_thread_created, 1u, __ATOMIC_RELAXED);

    // Park kthread in TPIDR_EL1 as the current thread. From now on,
    // current_thread() returns g_kthread (until the first thread_switch).
    set_current_thread(g_kthread);
}

struct Thread *kthread(void) {
    return g_kthread;
}

struct Thread *thread_init_per_cpu_idle(unsigned cpu_idx) {
    if (!g_thread_cache) extinction("thread_init_per_cpu_idle before thread_init");
    if (!kproc())        extinction("thread_init_per_cpu_idle before proc_init");
    if (cpu_idx == 0)    extinction("thread_init_per_cpu_idle: cpu_idx 0 reserved for kthread");

    struct Thread *t = kmem_cache_alloc(g_thread_cache, KP_ZERO);
    if (!t) return NULL;

    // Same skeleton as thread_init's kthread setup. KP_ZERO already
    // cleared kstack_base (NULL — this thread runs on the per-CPU
    // secondary boot stack from start.S, the current SP_EL1; the
    // kernel runs uniformly at EL1h, so SP_EL1 is the live kernel
    // stack — ARCHITECTURE.md §12.1, I-21), ctx (zero; first
    // cpu_switch_context save fills it in), runnable_{next,prev}
    // (NULL; not in any tree until the idle loop yields once).
    //
    // kstack_base == NULL marks this as a CPU-pinned bootstrap thread:
    // it has no portable per-thread kstack, so try_steal must never
    // migrate it (sched.c, audit F2 / I-21).
    t->magic  = THREAD_MAGIC;
    t->tid    = proc_id_alloc(true);
    if (t->tid < 0) extinction("thread_init: id space spent at boot");
    t->state  = THREAD_RUNNING;
    t->proc   = kproc();
    t->weight = 1;
    t->band   = SCHED_BAND_IDLE;          // lowest priority band; only
                                          // runs when nothing else
                                          // is runnable on this CPU.
    t->slice_remaining = THREAD_SLICE_NS;
    t->on_cpu = true;                     // P2-Cf: per-CPU idle is
                                          // the executing thread on
                                          // this CPU at sched_init.
    // SMP redesign: a secondary's idle runs on its boot stack
    // (kstack_base==NULL) and is CPU-pinned -- try_steal's !cpu_pinned gate
    // never migrates it (ARCH 8.4.2; was the kstack_base==NULL skip).
    t->cpu_pinned = true;

    // P3-Bdb: kernel-only TTBR0 root. See thread_init for rationale.
    t->ctx.ttbr0 = (u64)mmu_kernel_ttbr0_pa();

    thread_link_into_proc(t, kproc());
    __atomic_fetch_add(&g_thread_created, 1u, __ATOMIC_RELAXED);
    return t;
}

// SMP redesign (deep-smp-review, ARCH 8.4.2): allocate the boot CPU's idle
// Thread. Unlike a secondary's idle -- which is BORN RUNNING (per_cpu_main IS
// the idle thread) and never needs a first switch-in -- cpu0's idle is
// switched INTO when kthread first blocks (joey_run/wait_pid), so it needs the
// first-switch-in ctx (thread_trampoline -> blr entry), exactly like a
// thread_create'd thread. But it runs on a caller-provided DEDICATED BSS stack
// (g_bootcpu_idle_stack) -- NOT an alloc_pages kstack -- so kstack_base stays
// NULL (it owns no per-thread kstack; symmetric with the secondaries' idles).
// It is CPU-pinned + lives in cpu0's run_tree[IDLE] (readied by
// sched_install_bootcpu_idle), retiring the old off-tree real-kstack
// g_bootcpu_idle + its deadlock-path dispatch (the #860 root cause).
//
// `stack_top` is the high edge (SP grows down) of the dedicated BSS stack,
// 16-byte aligned. The entry runs the per-CPU idle loop and must not return.
struct Thread *thread_create_bootcpu_idle(void (*entry)(void), void *stack_top) {
    if (!g_thread_cache) extinction("thread_create_bootcpu_idle before thread_init");
    if (!kproc())        extinction("thread_create_bootcpu_idle before proc_init");
    if (!entry)          extinction("thread_create_bootcpu_idle: NULL entry");
    if (!stack_top)      extinction("thread_create_bootcpu_idle: NULL stack_top");
    if (((uintptr_t)stack_top & 0xfu) != 0)
        extinction("thread_create_bootcpu_idle: stack_top not 16-aligned");

    struct Thread *t = kmem_cache_alloc(g_thread_cache, KP_ZERO);
    if (!t) return NULL;

    // kstack_base stays NULL (KP_ZERO) -- runs on the dedicated BSS stack, owns
    // no per-thread kstack (thread_free's free_pages is gated on kstack_base).
    t->magic  = THREAD_MAGIC;
    t->tid    = proc_id_alloc(true);
    if (t->tid < 0) extinction("thread_create_bootcpu_idle: id space spent at boot");
    t->state  = THREAD_RUNNABLE;           // ready()-able by sched_install_bootcpu_idle
    t->proc   = kproc();
    t->weight = 1;
    t->band   = SCHED_BAND_IDLE;           // lowest band; runs only when nothing
                                           // else is runnable on cpu0.
    t->cpu_pinned = true;                  // unstealable (ARCH 8.4.2)
    t->slice_remaining = THREAD_SLICE_NS;

    // First-switch-in ctx: cpu_switch_context's `ret` lands at thread_trampoline,
    // which releases the run-tree lock + unmasks IRQs + `blr`s entry. Same layout
    // as thread_create_internal but on the caller's BSS stack (no alloc_pages).
    t->ctx.x21   = (u64)(uintptr_t)entry;
    t->ctx.lr    = (u64)(uintptr_t)thread_trampoline;
    t->ctx.sp    = (u64)(uintptr_t)stack_top;
    t->ctx.ttbr0 = (u64)mmu_kernel_ttbr0_pa();   // kproc thread: kernel-only TTBR0

    thread_link_into_proc(t, kproc());
    __atomic_fetch_add(&g_thread_created, 1u, __ATOMIC_RELAXED);
    return t;
}

// What a thread's kernel memory costs the user pool (ARCH 7.3.5): its stack
// block and its slot, the slot as a whole page though the slab packs two.
_Static_assert(sizeof(struct Thread) <= PAGE_SIZE, "a thread's slot is charged as one page");
_Static_assert(THREAD_POOL_PAGES <= 255, "Thread.pool_pages is a u8");

// Tests count the pool by who took a page, and a thread's pages come back by whoever frees it: from here
// until it says NULL the calling thread gives back t's.
static void thread_pages_of(const struct Thread *t) {
#ifdef KERNEL_TESTS
    capacity_pool_thread_freed_for_test(t);
#else
    (void)t;
#endif
}

static void thread_pool_return(u32 pool, struct MemoryAccount *sponsor) {
    if (!pool) return;
    capacity_uncharge(pool);
    account_refund(sponsor, CLASS_META, pool);
    account_unref(sponsor);
}

// A new thread of `proc` whose kernel memory `payer` is charged for, with the
// fields every create shares set: the tid, the pool charge, the slot and the
// stack, in that order, each undone if a later one fails. NULL when the id
// space is spent, a limit on `payer`'s account or the pool refuses, or memory is
// short. kproc pays nothing (its threads are the reserve's); the pool counts an
// exempt payer and never refuses it, as in alloc_user_pages.
static struct Thread *thread_new(struct Proc *proc, struct Proc *payer) {
    // The tid first: a spent id space refuses before anything is allocated
    // (one a later failure burns is skipped, never reused).
    int tid = thread_id_for(proc, proc_resource_exempt(payer));
    if (tid < 0) return NULL;

    u32 pool = (payer == kproc()) ? 0u : THREAD_POOL_PAGES;
    struct MemoryAccount *sponsor = pool ? payer->account : NULL;
    if (!account_admit(sponsor, CLASS_META, pool)) return NULL;
    if (pool && !capacity_charge(pool, proc_resource_exempt(payer))) {
        account_refund(sponsor, CLASS_META, pool);
        account_refused(sponsor);
        return NULL;
    }
    if (sponsor) account_ref(sponsor);

    struct Thread *t = kmem_cache_alloc(g_thread_cache, KP_ZERO);
    if (!t) {
        account_refused(sponsor);
        thread_pool_return(pool, sponsor);
        return NULL;
    }

    // kstack_alloc hands the stack out mapped and poisoned.
    void *kalloc_base = kstack_alloc();
    if (!kalloc_base) {
        kmem_cache_free(g_thread_cache, t);
        account_refused(sponsor);
        thread_pool_return(pool, sponsor);
        return NULL;
    }

    // KP_ZERO leaves every field 0/NULL; only the non-zero-default
    // values get explicit setters. EEVDF defaults: weight=1, band=
    // NORMAL. vd_t stays 0: the ready() that first queues the thread
    // grants its slice, behind the threads that already wait.
    t->magic       = THREAD_MAGIC;
    t->tid         = tid;
    t->state       = THREAD_RUNNABLE;
    t->proc        = proc;
    t->kstack_base = kalloc_base;          // P2-Dc: lowest page (guard)
    t->kstack_size = THREAD_KSTACK_TOTAL_SIZE;
    t->weight      = 1;
    t->band        = SCHED_BAND_NORMAL;
    t->slice_remaining = THREAD_SLICE_NS;
    t->pool_pages  = (u8)pool;
    t->pool_sponsor = sponsor;
#ifdef KERNEL_TESTS
    capacity_pool_thread_made_for_test(t);
#endif
    return t;
}

// Internal: shared body of thread_create + thread_create_with_arg.
// `entry_void` is the entry pointer (no arg or void* arg form — the
// trampoline doesn't distinguish; x0 is loaded from x20 unconditionally).
// `arg` is parked in ctx.x20; for no-arg entries pass NULL and the entry
// just ignores x0 (caller-saved).
//
// A stack's span, low to high:
//
//   [base, base + 16 KiB)   the guard: address space with nothing behind it
//   [base + 16 KiB, top)    usable: four pages; ctx.sp starts at the top
//
// It grows DOWN, and the vector catches a frame that would land in the guard
// (vectors.S el1h_sync).
static struct Thread *thread_create_internal(struct Proc *proc,
                                             struct Proc *payer,
                                             void *entry_void,
                                             void *arg) {
    if (!g_thread_cache) extinction("thread_create before thread_init");
    if (!proc)           extinction("thread_create with NULL proc");
    if (!entry_void)     extinction("thread_create with NULL entry");
    if (proc->magic != PROC_MAGIC)
        extinction("thread_create with corrupted proc");
    if (!payer || payer->magic != PROC_MAGIC)
        extinction("thread_create with a NULL or corrupted payer");

    struct Thread *t = thread_new(proc, payer);
    if (!t) return NULL;
    void *kalloc_base = t->kstack_base;

    // Lay out the initial saved context so the first cpu_switch_context
    // into this thread lands at thread_trampoline, which blr's entry.
    //
    //   ctx.x20 = arg           — trampoline does `mov x0, x20` (P2-D)
    //   ctx.x21 = entry         — trampoline does `blr x21`
    //   ctx.lr  = trampoline    — cpu_switch_context's `ret` lands here
    //   ctx.sp  = top of kstack — page 7's top edge = kalloc_base +
    //                              THREAD_KSTACK_TOTAL_SIZE (P2-Dc).
    //                              Stack grows down through pages 7→4
    //                              (16 KiB usable) then hits guard.
    //   ctx.ttbr0 = kernel TTBR0 (ASID 0) — RW-1 B-F1. The real user value
    //                              (rolling ASID << 48 | pgtable_root) is
    //                              installed by the context-switch pre-hook
    //                              (sched_install_asid_ttbr0) before the first
    //                              switch into this thread; the ASID is not
    //                              known until switch time. Baking the kernel
    //                              TTBR0 makes a never-reached missing-pre-hook
    //                              path fault SAFELY (no EL0 mappings under the
    //                              kernel root) instead of aliasing ASID 0 onto
    //                              a user page table. kproc threads run on it.
    //
    // Other ctx fields stay zero via KP_ZERO.
    t->ctx.x20 = (u64)(uintptr_t)arg;
    t->ctx.x21 = (u64)(uintptr_t)entry_void;
    t->ctx.lr  = (u64)(uintptr_t)thread_trampoline;
    t->ctx.sp  = (u64)((uintptr_t)kalloc_base + THREAD_KSTACK_TOTAL_SIZE);
    t->ctx.ttbr0 = (u64)mmu_kernel_ttbr0_pa();

    thread_link_into_proc(t, proc);
    __atomic_fetch_add(&g_thread_created, 1u, __ATOMIC_RELAXED);
    return t;
}

struct Thread *thread_create(struct Proc *proc, void (*entry)(void)) {
    return thread_create_internal(proc, proc, (void *)(uintptr_t)entry, NULL);
}

struct Thread *thread_create_with_arg(struct Proc *proc,
                                      void (*entry)(void *),
                                      void *arg) {
    return thread_create_internal(proc, proc, (void *)(uintptr_t)entry, arg);
}

struct Thread *thread_create_kthread_for(struct Proc *owner,
                                         void (*entry)(void *),
                                         void *arg) {
    return thread_create_internal(kproc(), owner, (void *)(uintptr_t)entry, arg);
}

// The EL0 frame a thread's first entry erets from, carved off the TOP of its
// own fresh kernel stack: the exact address KERNEL_ENTRY would have put it at
// had the thread taken a real exception (SP_EL1 at entry, minus
// EXCEPTION_CTX_SIZE). thread_user_trampoline hands it to the shared
// EL0-return tail, whose KERNEL_EXIT loads are sp-relative and whose
// `add sp, sp, #EXCEPTION_CTX_SIZE` lands exactly on the stack top, as from
// any other return. sizeof(struct exception_context) is EXCEPTION_CTX_SIZE
// (288), a multiple of 16, and THREAD_KSTACK_TOTAL_SIZE is page-aligned, so
// the frame is 16-aligned without rounding -- checked rather than assumed,
// because a misaligned SP at the eret is an alignment fault at EL1 with the
// frame half-restored.
static struct exception_context *thread_first_frame(void *kalloc_base) {
    u64 ktop = (u64)(uintptr_t)kalloc_base + THREAD_KSTACK_TOTAL_SIZE;
    struct exception_context *cf =
        (struct exception_context *)(uintptr_t)(ktop - sizeof(*cf));
    if (((u64)(uintptr_t)cf & 15u) != 0)
        extinction("thread_first_frame: misaligned first exception frame");
    return cf;
}

// P6-pouch-threads (sub-chunk 9): a Thread whose first dispatch enters EL0 --
// the substrate for pthread_create. Its frame is a fresh one (every field zero,
// ELR = entry, SPSR = EL0t with DAIF clear, SP_EL0 = sp; el0_birth_frame_init)
// with x0 = arg, and TPIDR_EL0 comes from ctx, which cpu_switch_context loads
// at the switch-in. The first switch-in lands in thread_user_trampoline, which
// takes the EL0-return tail over the frame (thread-model C7, F-7), so a thread
// spawned into a stopped Proc parks before its first instruction.
//
// TTBR0 is baked to the kernel value (ASID 0) at create exactly as in
// thread_create_internal (RW-1 B-F1); the rolling-ASID user value is installed
// by the context-switch pre-hook before the first switch. A userspace Proc
// always has pgtable_root != 0 post-exec_setup; the syscall handler rejects
// thread_spawn from threads not on a userspace Proc upstream.
struct Thread *thread_alloc_user(struct Proc *proc,
                                 u64 user_entry_va,
                                 u64 user_sp_va,
                                 u64 user_arg,
                                 u64 user_tls_va) {
    if (!g_thread_cache) extinction("thread_alloc_user before thread_init");
    if (!proc)           extinction("thread_alloc_user with NULL proc");
    if (proc->magic != PROC_MAGIC)
        extinction("thread_alloc_user with corrupted proc");

    struct Thread *t = thread_new(proc, proc);
    if (!t) return NULL;
    void *kalloc_base = t->kstack_base;

    struct exception_context *cf = thread_first_frame(kalloc_base);
    el0_birth_frame_init(cf, user_entry_va, user_sp_va);
    cf->regs[0] = user_arg;

    t->ctx.sp  = (u64)(uintptr_t)cf;
    t->ctx.lr  = (u64)(uintptr_t)thread_user_trampoline;
    t->ctx.tpidr_el0 = user_tls_va;
    // RW-1 B-F1: kernel TTBR0 (ASID 0); the pre-hook installs the rolling-ASID
    // user value before the first switch. See thread_create_internal.
    t->ctx.ttbr0 = (u64)mmu_kernel_ttbr0_pa();

    __atomic_fetch_add(&g_thread_created, 1u, __ATOMIC_RELAXED);
    return t;
}

struct Thread *thread_create_user(struct Proc *proc,
                                  u64 user_entry_va,
                                  u64 user_sp_va,
                                  u64 user_arg,
                                  u64 user_tls_va) {
    struct Thread *t = thread_alloc_user(proc, user_entry_va, user_sp_va,
                                         user_arg, user_tls_va);
    if (t) thread_link_into_proc(t, proc);
    return t;
}

// LINEAGE L-3b. Contract + rationale in thread.h; this is deliberately the
// whole of the decision, so a test can reach it without a Proc.
VISIBLE_IF_KERNEL_TESTS
void fork_frame_init(struct exception_context *dst,
                     const struct exception_context *src,
                     u64 child_sp) {
    if (!dst || !src) extinction("fork_frame_init with a NULL frame");

    // Field-by-field, not `*dst = *src`. A 288-byte struct assignment compiles
    // to a memcpy call the freestanding kernel does not link (context.h says the
    // same about the FP block), and writing the copy out makes the "everything
    // else verbatim" claim visible where a `=` would hide it.
    for (int i = 0; i < 31; i++) dst->regs[i] = src->regs[i];
    dst->elr  = src->elr;
    dst->spsr = src->spsr;
    dst->esr  = src->esr;
    dst->far  = src->far;

    // The two edits.
    dst->regs[0] = 0;
    dst->sp      = child_sp;
}

struct Thread *thread_alloc_forked(struct Proc *proc,
                                   const struct exception_context *frame,
                                   u64 child_sp,
                                   u64 child_tls) {
    if (!g_thread_cache) extinction("thread_alloc_forked before thread_init");
    if (!proc)           extinction("thread_alloc_forked with NULL proc");
    if (proc->magic != PROC_MAGIC)
        extinction("thread_alloc_forked with corrupted proc");
    if (!frame)          extinction("thread_alloc_forked with NULL frame");

    struct Thread *t = thread_new(proc, proc);
    if (!t) return NULL;
    void *kalloc_base = t->kstack_base;

    struct exception_context *cf = thread_first_frame(kalloc_base);
    fork_frame_init(cf, frame, child_sp);

    // The trampoline runs on this same stack BELOW the frame, so its own C
    // calls cannot disturb it.
    t->ctx.sp  = (u64)(uintptr_t)cf;
    t->ctx.lr  = (u64)(uintptr_t)thread_user_trampoline;
    // Programmed VERBATIM, exactly as thread_alloc_user does. The "0 means
    // inherit the caller's TLS" ABI decision belongs to the syscall handler,
    // which has the caller in scope; resolving it here would need this layer to
    // read a live system register on the caller's behalf.
    t->ctx.tpidr_el0 = child_tls;
    // RW-1 B-F1: kernel TTBR0 (ASID 0); the sched pre-switch hook installs the
    // rolling-ASID user value before the first switch. Same as
    // thread_create_user -- and note the child's AS is the PARENT's under
    // RFMEM, so the hook resolves the SAME context_id, which is exactly right:
    // one address space is one ASID however many Threads reach it (I-31).
    t->ctx.ttbr0 = (u64)mmu_kernel_ttbr0_pa();

    // POSIX fork copies FP/SIMD state. Take it from the LIVE registers, not
    // from the caller's saved Context -- the caller is running, so its Context
    // holds its last switch-OUT values, which are stale. struct Context's FP
    // block (fp_v @128 / fpsr @640 / fpcr @644) is byte-identical to the
    // 520-byte area fp_save_area writes, and _Alignas(16) on fp_v satisfies its
    // alignment requirement.
    fp_save_area(&t->ctx.fp_v[0]);

    __atomic_fetch_add(&g_thread_created, 1u, __ATOMIC_RELAXED);
    return t;
}

struct Thread *thread_create_forked(struct Proc *proc,
                                    const struct exception_context *frame,
                                    u64 child_sp,
                                    u64 child_tls) {
    struct Thread *t = thread_alloc_forked(proc, frame, child_sp, child_tls);
    if (t) thread_link_into_proc(t, proc);
    return t;
}

static void thread_release(struct Thread *t, bool unlink);

// The last step of every free. Nothing can reach t any more.
static void thread_destroy(struct Thread *t) {
    u32 pool = t->pool_pages;
    struct MemoryAccount *sponsor = t->pool_sponsor;
    if (t->kstack_base)
        kstack_free(t->kstack_base);
    if (pool) thread_pages_of(t);       // while the address is still t's
    kmem_cache_free(g_thread_cache, t);
    thread_pool_return(pool, sponsor);
    if (pool) thread_pages_of(NULL);
    __atomic_fetch_add(&g_thread_destroyed, 1u, __ATOMIC_RELAXED);
}

// ARCH 7.3.2. The caller is the resume path of t's last switch-out: it read t
// EXITING while on_cpu still pinned it, then cleared on_cpu and released the
// run-queue lock, and IRQs stay masked. Nothing else frees a user thread, so no
// claim is needed. Nothing writes a dead stack, so its depth is read before the
// lock. t->proc outlives the unlock: wait_pid frees it only after reading
// thread_count 0 under the same lock.
void thread_reap_dead(struct Thread *t) {
    if (t->magic != THREAD_MAGIC)    extinction("thread_reap_dead of a corrupted or freed Thread");
    if (t->state != THREAD_EXITING)  extinction("thread_reap_dead of a thread that has not exited");
    struct Proc *p = t->proc;
    if (!p || p == kproc())          extinction("thread_reap_dead of a kernel thread");
    u32 used = thread_kstack_used(t, NULL);
#ifdef KERNEL_TESTS
    bool watched = p->pid == __atomic_load_n(&g_thread_reap_watch_pid, __ATOMIC_ACQUIRE);
    if (watched) g_thread_reap_pool_found = capacity_pool_charged();
    if (watched) g_thread_reap_by = current_thread();
#endif
    // The pool charge returns before the unlink, not at thread_destroy: once
    // thread_count reads 0 a waiter frees the Proc and returns, and the pool
    // it then reads must hold nothing of the child's. The memory follows a
    // moment later; the reserve covers that slack (one thread per CPU).
    u32 pool = t->pool_pages;
    struct MemoryAccount *sponsor = t->pool_sponsor;
    t->pool_pages = 0;
    t->pool_sponsor = NULL;
    thread_pages_of(t);
    thread_pool_return(pool, sponsor);
    thread_pages_of(NULL);
    irq_state_t s = proc_threads_lock(p);
    p->reaped_run_ns += __atomic_load_n(&t->run_ns, __ATOMIC_RELAXED);
    if (used > p->reaped_kstack_peak) {
        p->reaped_kstack_peak = used;
        p->reaped_kstack_tid  = t->tid;
    }
    // The debug focus is validated by pointer against p->threads; a freed slot
    // recycled into a new Thread of p would match it.
    if (__atomic_load_n(&p->debug_focus_thread, __ATOMIC_ACQUIRE) == t)
        __atomic_store_n(&p->debug_focus_thread, NULL, __ATOMIC_RELEASE);
    thread_unlink_from_proc_locked(t);
#ifdef KERNEL_TESTS
    if (watched) g_thread_reap_pool_at_unlink = capacity_pool_charged();
#endif
    proc_threads_unlock(p, s);
    thread_destroy(t);
}

// Only a dead thread is freed: one that has exited, or one no run tree has held
// since it was made or claimed off one. A readied thread that has not exited may
// be on a CPU, on a wait list or in a tree, and a free there is a use after free.
VISIBLE_IF_KERNEL_TESTS
bool thread_free_allowed(const struct Thread *t) {
    return __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == THREAD_EXITING ||
           __atomic_load_n(&t->queue_mark, __ATOMIC_RELAXED) != THREAD_QUEUE_QUEUED;
}

void thread_free(struct Thread *t) {
    thread_release(t, true);
}

// For a Thread allocated and never admitted to a list (a spawn refused at
// admission). Nothing can find it; the gates below still run.
void thread_free_unlinked(struct Thread *t) {
    if (t && (t->next_in_proc || t->prev_in_proc || (t->proc && t->proc->threads == t)))
        extinction("thread_free_unlinked of a Thread still on its Proc's list");
    thread_release(t, false);
}

static void thread_release(struct Thread *t, bool unlink) {
    if (!t)                       extinction("thread_free(NULL)");
    // Magic check catches double-free and corrupt-Thread passes. SLUB's
    // freelist write at kmem_cache_free clobbers magic; subsequent free
    // reads the clobbered value and trips here.
    if (t->magic != THREAD_MAGIC) extinction("thread_free of corrupted or already-freed Thread");
    if (t == g_kthread)           extinction("thread_free attempted on kthread");
    if (t == current_thread())    extinction("thread_free of currently-running thread");
    if (t->state == THREAD_STATE_INVALID)
                                  extinction("thread_free of uninitialized Thread");
    if (t->state == THREAD_RUNNING)
                                  extinction("thread_free of RUNNING thread");
    // The next tick would walk it: tsleep's way out is the only way off a timer base.
    if (t->timer_base_cpu)        extinction("thread_free of a thread on a timer base");
    // ChainDrained (specs/poll_owed.tla, poll_defer.tla): a thread leaves every
    // lock it held, and each release drained what it owed.
    if (t->defer_depth || t->lock_owed.head || t->table_owed.head)
                                  extinction("thread_free of a thread still owing hook walks");
    // An exited user thread belongs to the resume path of its last switch-out
    // (ARCH 7.3.2); a second free here would race it.
    if (t->state == THREAD_EXITING && t->proc != kproc())
                                  extinction("thread_free of an exited user thread (its resume path frees it)");
    // A readied thread that has not exited may be stolen, run or put to sleep at
    // any moment, and no walk of the run trees here could stop that: a steal
    // that took it before the walk sets it RUNNING after, and it may then sleep
    // on a wait list before the on_cpu spin below lets the free go on. Plan 9
    // frees a Proc only once it is dead. A test that must free a queued thread
    // claims it off its tree first (sched_claim_for_test), under that tree's lock.
    if (!thread_free_allowed(t))  extinction("thread_free of a readied thread that has not exited");
    if (__atomic_load_n(&t->run_tree_owner, __ATOMIC_RELAXED))
                                  extinction("thread_free of a thread a run tree still holds");

    // #788: wait for any in-flight cpu_switch_context AWAY from t to finish
    // before reclaiming its Thread slot + kstack. The gates above prove t will
    // not be PICKED again (not RUNNING; exited, or held by no run tree since it
    // was made or claimed) -- but a thread that just went EXITING, or was
    // claimed just after a preemption queued it, can still
    // be on_cpu==true: t's OWN sched() is mid-flight on a peer CPU, physically
    // executing on t's kstack and about to do the register-SAVE half of
    // cpu_switch_context into t->ctx. on_cpu is cleared only by the
    // destination CPU's resume frame AFTER that switch completes (sched.c
    // prev_to_clear_on_cpu). No pick can reach t, but its own switch away may
    // still be in flight. Freeing here returns t's SLUB
    // slot + order-3 kstack to the allocators while the peer is still writing
    // them: a buddy-LIFO recycle (the very next rfork's thread_create) aliases
    // t's slot/kstack, and the peer's stale register-save corrupts the
    // recycled thread's ctx (sp/lr/callee-saved) -> the recycled thread
    // resumes onto a wild SP and faults in its own guard ("kernel stack
    // overflow"). That is the #788 race: SMP-only (needs a secondary running
    // the freed thread -- 0/20 at -smp 1 vs 2/20 at -smp 4), ~10-20% on the
    // exact clean binary, riding the #789 E-core host-stall that widens the
    // SLEEPING..on_cpu-cleared window past the caller's drain. on_cpu is the
    // canonical "stack/ctx still in use" signal; gate on it. thread_free is
    // always called lock-free, so the spin cannot deadlock; it is bounded by
    // the single in-flight switch (the peer always resumes and clears on_cpu).
    if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&g_thread_free_oncpu_waits, 1u, __ATOMIC_RELAXED);
        while (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) {
            __asm__ __volatile__("yield" ::: "memory");
        }
    }

#ifdef KERNEL_TESTS
    // The suite reads a listed thread under the list's lock, which this takes:
    // so it never reads one freed here.
    if (t->proc == kproc()) test_kthread_forget(t);
#endif

    if (unlink)
        thread_unlink_from_proc(t);

    thread_destroy(t);
}

void thread_switch(struct Thread *next) {
    struct Thread *prev = current_thread();
    if (!prev)            extinction("thread_switch with no current thread");
    if (!next)            extinction("thread_switch(NULL)");
    if (next->magic != THREAD_MAGIC)
        extinction("thread_switch into corrupted or freed Thread");
    if (prev == next)     return;
    if (next->state == THREAD_STATE_INVALID)
        extinction("thread_switch into uninitialized Thread");
    if (next->state == THREAD_EXITING)
        extinction("thread_switch into EXITING thread");
    // #101-audit F1: thread_switch's SAFE-USE CONTRACT is narrower than the
    // gates above -- `next` MUST be off-CPU AND off-tree. Off-CPU: switching
    // into a thread still mid-ctx-save on a peer CPU (on_cpu==true) loads a
    // half-written ctx (the #788 class the on_cpu protocol exists to close);
    // gate it loudly. Off-tree: a tree-resident target would stay
    // dispatchable by a peer pick_next after we mark it RUNNING+on_cpu -> two
    // CPUs on one kstack. run_tree_owner names the tree that holds it, which
    // the links cannot (a lone band head has none); gated too. All current
    // callers satisfy both (fresh threads never ready()'d, or the round-trip
    // partner whose on_cpu the destination's sched_finish_task_switch cleared
    // in program order before this runs).
    if (__atomic_load_n(&next->on_cpu, __ATOMIC_ACQUIRE))
        extinction("thread_switch into an on_cpu thread (half-saved ctx)");
    if (__atomic_load_n(&next->run_tree_owner, __ATOMIC_RELAXED))
        extinction("thread_switch into a queued thread");

    // #101: mask IRQs across the ENTIRE mutate+switch+resume window. The
    // set_current_thread(next)-before-cpu_switch_context sequence leaves a
    // TORN state: current_thread()==next while the CPU still runs prev's
    // ctx (prev's SP + registers). A timer-tick preempt landing there drives
    // preempt_check_irq -> sched(), which reads current==next and saves prev's
    // live state into next->ctx -> corruption -> a canary smash when a thread
    // later resumes on a wrong ctx.sp. sched() masks IRQs around its own
    // switch for exactly this reason; thread_switch (the test-only direct
    // primitive, written for single-CPU + no-preemption) never did -- though
    // the RW-1 comment below CLAIMED it. The test phase runs IRQs-unmasked
    // (main.c daifclr #2) and preemptible (vectors.S IRQ-from-EL1 tail ->
    // preempt_check_irq), so the window was live. cpu_switch_context does NOT
    // touch DAIF, so the mask is carried across the switch by the live CPU:
    // a fresh `next` reached via cpu_switch_context's ret runs
    // thread_trampoline, which `msr daifclr #2`s BEFORE the entry -> the entry
    // is preemptible; only the switch itself is atomic. The saved `s` lives on
    // prev's kstack and is restored (spin_unlock_irqrestore below) when prev
    // is switched back to -- balanced per-thread exactly like sched()'s resume.
    irq_state_t sw_irq = spin_lock_irqsave(NULL);

    // State + current pointer updates BEFORE the asm switch. From the
    // outgoing thread's perspective these writes are observed by it
    // again only when some peer switches BACK into it (and at that
    // point, the peer's writes have set prev->state = RUNNING and
    // current_thread = prev). The window between these writes and the
    // cpu_switch_context call is now IRQ-masked (#101), so no preempt
    // observes the torn state.
    prev->state = THREAD_RUNNABLE;
    next->state = THREAD_RUNNING;

    // P2-Cf: same on_cpu handoff as sched(). thread_switch is a P2-A
    // direct-switch primitive that bypasses the scheduler; we still
    // need on_cpu transitions so wakeup() observes correct state if
    // a thread_switch'd thread later participates in Rendez-based
    // wait/wake. Use sched's per-CPU prev_to_clear_on_cpu via the
    // public arm/consume helpers.
    __atomic_store_n(&next->on_cpu, true, __ATOMIC_RELAXED);
    sched_note_switch_in(next, (u16)smp_cpu_idx_self());
    sched_arm_clear_on_cpu(prev);
    set_current_thread(next);

    // RW-1 B-F1: install next's rolling-ASID TTBR0 before the asm switch,
    // uniform with sched()'s switch path: the asm reads the ASID this composes
    // to know whether next holds V state, and B-2e2's record of the CPU's space
    // must be true at every switch. IRQs are masked here (#101 above).
    sched_install_asid_ttbr0(next);

    // #101 regression hook (test-only; g_thread_switch_test_window_ns is 0 in
    // production). When set, spin this many ns HERE -- inside the torn window,
    // AFTER set_current_thread(next), so a timer-tick preempt is GUARANTEED to
    // land in the window. With the #101 irqsave above, IRQs are masked -> the
    // spin is harmless (the tick is deferred, no in-window sched()) and the
    // round-trip completes. WITHOUT the irqsave (pre-fix), the spin runs with
    // IRQs on -> a preempt corrupts the switch -> canary smash. Drives a
    // deterministic fail-pre/pass-post guard (context.switch_irq_safe).
    u64 spin_ns = __atomic_load_n(&g_thread_switch_test_window_ns, __ATOMIC_RELAXED);
    if (spin_ns) {
        u64 t0 = timer_now_ns();
        volatile u64 spin = 0;
        // #101-audit F2: unconditional iteration backstop (the RNG-audit F1
        // shape) so a frozen/misconfigured CNTVCT cannot hang the boot IRQ-
        // masked. 1<<30 dwarfs any real 30ms window (~1e5 iters, each doing a
        // CNTVCT read) with >1e4x headroom; a frozen counter exits early ->
        // the test window is merely short, never a hang. The wall-clock cond
        // is the real terminator on a healthy counter.
        u64 iters = 0;
        while (timer_now_ns() - t0 < spin_ns && iters < (1ull << 30)) {
            spin++;
            iters++;
        }
        (void)spin;
    }

    cpu_switch_context(&prev->ctx, &next->ctx);

    // Resumption point: prev was switched back to. current_thread() now
    // points to prev (set by whichever peer called thread_switch(prev)),
    // and prev->state = RUNNING.
    //
    // P2-Cf: clear PREV's on_cpu now that cpu_switch_context completed.
    // Mirrors sched()'s C-side resume path. Skips lock release because
    // thread_switch never took the per-CPU run-tree lock; the helper
    // sched_finish_task_switch's NULL-guard handles that.
    sched_finish_task_switch();

    // #101: restore prev's IRQ state, balanced with the irqsave above. `sw_irq`
    // is prev's own (captured before the switch on prev's kstack); this runs
    // when prev is switched back to, so it restores prev's pre-switch DAIF.
    spin_unlock_irqrestore(NULL, sw_irq);
}

#ifdef KERNEL_TESTS
u64 thread_total_created(void)   { return __atomic_load_n(&g_thread_created, __ATOMIC_RELAXED); }
u64 thread_total_destroyed(void) { return __atomic_load_n(&g_thread_destroyed, __ATOMIC_RELAXED); }
#endif // KERNEL_TESTS

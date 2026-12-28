// The last thread out leaves the address space before its Proc is a ZOMBIE (ARCH 7.9). Every Proc
// here runs and dies for real; what is asked at the instant of the leaving is asked by a hook, on
// the thread that leaves, before anything of the space is freed.
//
//   exit_space.memory_goes_before_the_wait   by exits() and by the last of two threads
//   exit_space.nothing_is_translated         no tables, no record of the CPU's, no user word, also
//                                            after the thread has been switched out and back
//   exit_space.waits_for_a_peers_tail        a peer that has left the count and not its CPU
//   exit_space.the_last_word_is_written      the clear-child-tid word of a space that lives on
//   exit_space.who_has_left_is_no_sharer     a parent may gain authority again at once, after a
//                                            vfork child's exit and after its exec
//   exit_space.answers_for_the_image_it_left the caps and the seals of who still has it

#include "test.h"

#include <thylacine/addrspace.h>
#include <thylacine/burrow.h>
#include <thylacine/caps.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vma.h>

#include "../../arch/arm64/gic.h"
#include "../../arch/arm64/mmu.h"
#include "../../arch/arm64/timer.h"
#include "../../arch/arm64/uaccess.h"

#define XS_VA    0x10000000ull
#define XS_PAGES 16u
#define XS_LONG  TEST_YIELD_BUDGET_NS
#define XS(c, msg) do { if (!(c)) return msg; } while (0)

static struct {
    struct Proc *volatile p;            // who leaves
    struct Proc *volatile parent;
    const char  *volatile error;
    volatile bool         go, hooked, two, resumed;
    volatile int          pid;
} g_xs;

// XS_PAGES of memory at XS_VA, held by the mapping alone, with a leaf for the first page.
static bool xs_map(struct Proc *p) {
    struct Burrow *b = burrow_create_anon(XS_PAGES * PAGE_SIZE, true);
    if (!b) return false;
    spin_lock(&p->as->lock);
    int rc = burrow_map(p, b, XS_VA, XS_PAGES * PAGE_SIZE, VMA_PROT_RW);
    spin_unlock(&p->as->lock);
    burrow_unref(b);
    return rc == 0 && uaccess_store_u32(XS_VA, 7u) == 0;
}
static bool xs_is(struct Proc *p, enum proc_state want) {
    irq_state_t s = proc_table_lock_acquire();
    bool is = p->state == want;
    proc_table_lock_release(s);
    return is;
}
static bool xs_until(const volatile bool *flag) {
    struct test_limit from = test_limit(XS_LONG);
    while (!__atomic_load_n(flag, __ATOMIC_ACQUIRE)) {
        if (!test_limit_left(&from)) return false;
        sched();
    }
    return true;
}
static int xs_run(void (*entry)(void *), void *arg) {
    g_xs.p = g_xs.parent = NULL;
    g_xs.error = NULL;
    g_xs.go = g_xs.hooked = false;
    return rfork(RFPROC, entry, arg);
}
static void xs_end(const char *error) {
    g_xs.error = error;
    exits(error ? "failed" : "ok");
}

// ---------------------------------------------------------------------------
static void xs_peer(void *arg) { (void)arg; thread_exit_self(); }
static void xs_dies(void *arg) {
    (void)arg;
    struct Proc *p = current_thread()->proc;
    if (!xs_map(p)) xs_end("memory for the child");
    struct Thread *t = g_xs.two ? thread_create_with_arg(p, xs_peer, NULL) : NULL;
    if (g_xs.two && !t) xs_end("a second thread");
    g_xs.p = p;
    if (!t) exits("ok");
    ready(t);
    thread_exit_self();
}
void test_exit_space_memory_goes_before_the_wait(void) {
    for (int two = 0; two < 2; two++) {
        const u64 was = burrow_total_destroyed();
        g_xs.two = two != 0;
        int pid = xs_run(xs_dies, NULL), status = -1;
        TEST_ASSERT(pid > 0, "rfork failed");
        struct test_limit from = test_limit(XS_LONG);
        while ((!g_xs.p || !xs_is(g_xs.p, PROC_STATE_ZOMBIE)) && !g_xs.error && test_limit_left(&from)) sched();
        const bool dead = g_xs.p && xs_is(g_xs.p, PROC_STATE_ZOMBIE);
        const bool none = dead && g_xs.p->as == NULL;
        const u64 gone  = burrow_total_destroyed() - was;
        TEST_EXPECT_EQ(wait_pid(&status), pid, "the child is reaped");
        TEST_ASSERT(!g_xs.error, g_xs.error);
        TEST_ASSERT(dead, "premise: the child is dead, and nobody has waited for it");
        TEST_ASSERT(none, "a dead Proc has no address space");
        TEST_ASSERT(gone >= 1u, "and its memory is back");
        TEST_EXPECT_EQ(status, 0, "a clean exit");
    }
}

// ---------------------------------------------------------------------------
static bool xs_on_nothing(void) {
    u64 ttbr;
    __asm__ __volatile__("mrs %0, ttbr0_el1" : "=r"(ttbr));
    irq_state_t s = spin_lock_irqsave(NULL);
    const bool recorded = sched_cpu_space(smp_cpu_idx_self()) != NULL;
    spin_unlock_irqrestore(NULL, s);
    return ttbr == (u64)mmu_kernel_ttbr0_pa() && !recorded;
}
static const char *xs_nothing(void) {
    XS(current_thread()->proc->as == NULL && xs_is(g_xs.p, PROC_STATE_ALIVE), "the Proc is alive and has no space");
    XS(xs_on_nothing(), "its CPU translates through a root that maps nothing");
    XS(uaccess_store_u32(XS_VA, 8u) != 0, "a user word is refused, and does not end the kernel");
    for (u32 i = 0; i < 3; i++) sched();
    XS(xs_on_nothing(), "nor does it after a switch out and back");
    return NULL;
}
static void xs_nothing_hook(void) {
    g_xs.error  = xs_nothing();
    g_xs.hooked = true;
}
static void xs_dies_hooked(void *arg) {
    struct Proc *p = current_thread()->proc;
    if (!xs_map(p)) xs_end("memory for the child");
    g_xs.p = p;
    proc_left_space_test_set_hook(p, (void (*)(void))(uintptr_t)arg);
    exits("ok");
}
void test_exit_space_nothing_is_translated(void) {
    int pid = xs_run(xs_dies_hooked, (void *)(uintptr_t)xs_nothing_hook), status = -1;
    TEST_ASSERT(pid > 0, "rfork failed");
    TEST_EXPECT_EQ(wait_pid(&status), pid, "the child is reaped");
    proc_left_space_test_set_hook(NULL, NULL);
    TEST_ASSERT(!g_xs.error, g_xs.error);
    TEST_ASSERT(g_xs.hooked, "the hook ran");
}

// ---------------------------------------------------------------------------
static struct { volatile bool in_tail, waited, early, late; volatile u64 waits; } g_xt;
static bool xt_left(void) {
    irq_state_t s = proc_table_lock_acquire();
    bool left = g_xs.p->as == NULL;
    proc_table_lock_release(s);
    return left;
}
static void xt_tail(void) {
    proc_exit_tail_test_set_hook(NULL);
    __atomic_store_n(&g_xt.in_tail, true, __ATOMIC_RELEASE);
    struct test_limit from = test_limit(XS_LONG);
    while (proc_peer_waits_for_test() == g_xt.waits && !xt_left() && test_limit_left(&from))
        __asm__ __volatile__("yield" ::: "memory");
    g_xt.waited = proc_peer_waits_for_test() != g_xt.waits;
    struct test_limit hold = test_limit(20000000ull);
    while (test_limit_left(&hold)) __asm__ __volatile__("yield" ::: "memory");
    g_xt.early = xt_left();
}
static void xt_peer(void *arg) {
    (void)arg;
    proc_exit_tail_test_set_hook(xt_tail);
    thread_exit_self();
}
static void xt_entry(void *arg) {
    const unsigned cpu = (unsigned)(uintptr_t)arg;
    struct Proc *p = current_thread()->proc;
    struct Thread *peer = thread_create_with_arg(p, xt_peer, NULL);
    if (!peer) xs_end("a peer");
    g_xs.p     = p;
    g_xt.waits = proc_peer_waits_for_test();
    peer->cpu_pinned = true;
    ready_on(cpu, peer);
    (void)gic_send_ipi(cpu, IPI_RESCHED);
    if (!xs_until(&g_xt.in_tail)) g_xt.late = true;
    exits("ok");
}
void test_exit_space_waits_for_a_peers_tail(void) {
    const unsigned self = smp_cpu_idx_self();
    unsigned cpu = DTB_MAX_CPUS;
    for (unsigned c = 0; c < smp_cpu_count() && c < DTB_MAX_CPUS; c++)
        if (c != self && g_cpu_alive[c]) { cpu = c; break; }
    if (!test_requires(cpu != DTB_MAX_CPUS, "thylacine.smp", 0, true, "no peer CPU is alive")) return;
    g_xt.in_tail = g_xt.waited = g_xt.early = g_xt.late = false;
    int pid = xs_run(xt_entry, (void *)(uintptr_t)cpu), status = -1;
    TEST_ASSERT(pid > 0, "rfork failed");
    TEST_EXPECT_EQ(wait_pid(&status), pid, "the child is reaped");
    proc_exit_tail_test_set_hook(NULL);
    TEST_ASSERT(!g_xs.error, g_xs.error);
    TEST_ASSERT(!g_xt.late, "premise: the peer came to its tail");
    TEST_ASSERT(!g_xt.early, "the space stays while a peer's tail may still write its word there");
    TEST_ASSERT(g_xt.waited, "because the last thread waits for it");
}

// ---------------------------------------------------------------------------
// A Proc E with memory, and children on its space, as vfork makes them.
static void xs_word(void *arg) {
    (void)arg;
    current_thread()->clear_child_tid = XS_VA;
    exits("ok");
}
static const char *xs_word_goes(struct Proc *e) {
    XS(xs_map(e), "memory for the parent");
    u32 word = 0;
    XS(uaccess_load_u32(XS_VA, &word) == 0 && word == 7u, "premise: the word is set");
    int pid = rfork(RFPROC | RFMEM, xs_word, NULL), status = -1;
    XS(pid > 0 && wait_pid(&status) == pid, "a child on the same space, dead");
    XS(uaccess_load_u32(XS_VA, &word) == 0, "the space of the parent lives on");
    XS(word == 0u, "its last thread cleared the word before it left the space");
    return NULL;
}
static void xs_word_parent(void *arg) { (void)arg; xs_end(xs_word_goes(current_thread()->proc)); }
void test_exit_space_the_last_word_is_written(void) {
    int pid = xs_run(xs_word_parent, NULL), status = -1;
    TEST_ASSERT(pid > 0, "rfork failed");
    TEST_EXPECT_EQ(wait_pid(&status), pid, "the parent is reaped");
    TEST_ASSERT(!g_xs.error, g_xs.error);
}

// ---------------------------------------------------------------------------
static volatile bool g_xs_allowed;
static void xs_allowed_hook(void) {
    irq_state_t s = proc_table_lock_acquire();
    g_xs_allowed = proc_elevation_allowed_locked(g_xs.parent);
    proc_table_lock_release(s);
    g_xs.hooked = true;
}
static void xs_sharer(void *arg) {
    struct Proc *p = current_thread()->proc;
    g_xs.p = p;
    if (!xs_until(&g_xs.go)) exits("never asked to go");
    proc_left_space_test_set_hook(p, xs_allowed_hook);
    if (arg) {
        struct AddrSpace *nas = addrspace_alloc(p->page_budget);
        if (!nas) exits("no second space");
        proc_exec_replace(p, nas, p->phenotype);
        proc_left_space_test_set_hook(NULL, NULL);
        // A child that has exec'd lives on, so its death does not end the parent's suspend.
        if (!xs_until(&g_xs.resumed)) exits("the parent is still suspended");
    }
    exits("ok");
}
static const char *xs_no_sharer(struct Proc *e, bool execs) {
    g_xs.parent = e;
    g_xs.p = NULL;
    g_xs.go = g_xs.hooked = g_xs.resumed = g_xs_allowed = false;
    irq_state_t s = proc_table_lock_acquire();
    bool before = proc_elevation_allowed_locked(e);
    proc_table_lock_release(s);
    XS(before, "control: alone on its space it may gain authority");
    int pid = rfork(RFPROC | RFMEM, xs_sharer, execs ? &g_xs : NULL), status = -1;
    XS(pid > 0, "a child on the same space");
    s = proc_table_lock_acquire();
    bool beside = proc_elevation_allowed_locked(e);
    proc_table_lock_release(s);
    __atomic_store_n(&g_xs.go, true, __ATOMIC_RELEASE);
    vfork_await_release_for_test(e, pid);
    __atomic_store_n(&g_xs.resumed, true, __ATOMIC_RELEASE);
    s = proc_table_lock_acquire();
    bool after = proc_elevation_allowed_locked(e);
    proc_table_lock_release(s);
    XS(wait_pid(&status) == pid && status == 0, "the child ends well, and its leaving ended the suspend");
    XS(!beside, "control: beside a living sharer it may not");
    XS(g_xs.hooked && g_xs_allowed, "from the moment the child has left");
    XS(after, "and when its suspend ends, though it has waited for nobody");
    return NULL;
}
static void xs_sharer_parent(void *arg) {
    struct Proc *e = current_thread()->proc;
    xs_end(xs_no_sharer(e, arg != NULL));
}
void test_exit_space_who_has_left_is_no_sharer(void) {
    for (int execs = 0; execs < 2; execs++) {
        int pid = xs_run(xs_sharer_parent, execs ? &g_xs : NULL), status = -1;
        TEST_ASSERT(pid > 0, "rfork failed");
        TEST_EXPECT_EQ(wait_pid(&status), pid, "the parent is reaped");
        proc_left_space_test_set_hook(NULL, NULL);
        TEST_ASSERT(!g_xs.error, g_xs.error);
    }
}

// ---------------------------------------------------------------------------
static struct ProcImageJoin g_xs_join;
static void xs_join_hook(void) {
    irq_state_t s = proc_table_lock_acquire();
    proc_image_join_locked(g_xs.p, &g_xs_join);
    g_xs_join.flags |= g_xs.p->proc_flags;
    proc_table_lock_release(s);
    g_xs.hooked = true;
}
static void xs_capless(void *arg) {
    (void)arg;
    struct Proc *p = current_thread()->proc;
    g_xs.p = p;
    proc_left_space_test_set_hook(p, xs_join_hook);
    exits("ok");
}
static const char *xs_answers(struct Proc *e) {
    __atomic_fetch_or(&e->caps, CAP_KILL, __ATOMIC_RELEASE);
    __atomic_fetch_or(&e->proc_flags, PROC_FLAG_NOTRACE, __ATOMIC_RELEASE);
    int pid = rfork_with_caps(RFPROC | RFMEM, xs_capless, NULL, CAP_NONE), status = -1;
    XS(pid > 0 && wait_pid(&status) == pid, "a child on the same space, dead");
    XS(g_xs.hooked, "the hook ran");
    XS((g_xs_join.caps & CAP_KILL) != 0, "who would debug it needs what the image's owner has");
    XS((g_xs_join.flags & PROC_FLAG_NOTRACE) != 0, "and the owner's seal refuses it");
    XS(!g_xs_join.shared, "though nobody shares anything with it");
    return NULL;
}
static void xs_answers_parent(void *arg) { (void)arg; xs_end(xs_answers(current_thread()->proc)); }
void test_exit_space_answers_for_the_image_it_left(void) {
    int pid = xs_run(xs_answers_parent, NULL), status = -1;
    TEST_ASSERT(pid > 0, "rfork failed");
    TEST_EXPECT_EQ(wait_pid(&status), pid, "the parent is reaped");
    proc_left_space_test_set_hook(NULL, NULL);
    TEST_ASSERT(!g_xs.error, g_xs.error);
}

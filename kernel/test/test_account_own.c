// A limit on what a program allocates for itself, MM-2 step (f) (docs/SHARED-MEMORY-ACCOUNTING.md
// section 16): account_admit and its four callers. What a voucher or a claim asks of a limit is
// test_voucher.c's and test_retain.c's.
#include "test.h"

#include <thylacine/9p_attach.h>
#include <thylacine/9p_session.h>
#include <thylacine/addrspace.h>
#include <thylacine/allowance.h>
#include <thylacine/burrow.h>
#include <thylacine/dma_handle.h>
#include <thylacine/errno.h>
#include <thylacine/exec.h>
#include <thylacine/larder.h>
#include <thylacine/loom.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vma.h>
#include <thylacine/voucher.h>

#include "../../arch/arm64/fault.h"
#include "../../arch/arm64/gic.h"
#include "../../arch/arm64/timer.h"
#include "../../arch/arm64/uart.h"
#include "../../mm/phys.h"

#define USED(a) account_used((a), CLASS_ALLOC)
#define META(a) account_used((a), CLASS_META)
#define HELD(a) account_reserved_for_test((a), CLASS_ALLOC)
#define KEPT(a) account_used((a), CLASS_RETAIN)
#define OWN_META 1u         // what an account costs the one above it, and the pool
#define OC(c, msg) do { if (!(c)) { error = msg; goto done; } } while (0)

// An account below another, and what the machine counted before them.
struct own {
    struct MemoryAccount *up, *a;
    u64 metas, unpaired;
    u32 pool, all;
    bool helped;            // another thread charges or frees for the test: judged by the whole pool
};
static bool own_begin(struct own *o) {
    *o = (struct own){ .metas = META(account_root()), .unpaired = account_unpaired(),
                        .pool = test_pool_own(), .all = capacity_pool_charged() };
    o->up = account_child(account_root());
    o->a  = o->up ? account_child(o->up) : NULL;
    return o->a != NULL;
}
static const char *own_end(struct own *o, const char *error) {
    if (!error && o->a && (USED(o->a) || USED(o->up) || HELD(o->a) || HELD(o->up) || META(o->a)))
        error = "a charge is left on an account";
    if (o->a) account_unref(o->a);
    if (o->up) account_unref(o->up);
    if (!error && META(account_root()) != o->metas) error = "an account is left";
    if (!error && account_unpaired() != o->unpaired) error = "a refund had no charge";
    if (!error && (o->helped ? capacity_pool_charged() != o->all : test_pool_own() != o->pool))
        error = "a page is left on the pool";
    return error;
}
static bool own_limit(struct MemoryAccount *a, unsigned cls, u64 pages) {
    u64 lim[ACCOUNT_CLASSES];
    for (unsigned c = 0; c < ACCOUNT_CLASSES; c++) lim[c] = ACCOUNT_LIMIT_NONE;
    if (pages != ACCOUNT_LIMIT_NONE) lim[cls] = pages << PAGE_SHIFT;
    return account_set_limits(a, lim) == 0;
}
static struct page *own_block(struct MemoryAccount *a, unsigned order, bool exempt) {
    return alloc_user_pages_for(a, order, 0, exempt);
}

void test_account_own_pages_stop_at_the_limit(void) {
    struct own o;
    const char *error = NULL;
    struct page *two = NULL, *more = NULL, *no = NULL;
    OC(own_begin(&o), "two accounts");
    OC(own_limit(o.a, CLASS_ALLOC, 4), "four pages");
    OC((two = own_block(o.a, 1, false)) && (more = own_block(o.a, 1, false)), "are had in two blocks");
    OC(USED(o.a) == 4u && USED(o.up) == 4u && test_pool_own() == o.pool + 2u * OWN_META + 4u,
       "and counted once at each level and in the pool");
    OC(!(no = own_block(o.a, 0, false)), "a fifth is refused");
    OC(!(no = own_block(o.a, 0, true)), "to a payer that the pool never refuses too");
    OC(USED(o.a) == 4u && USED(o.up) == 4u && test_pool_own() == o.pool + 2u * OWN_META + 4u,
       "and charged nowhere");
    free_pages(two, 1);
    two = NULL;
    OC(!(no = own_block(o.a, 2, false)) && USED(o.a) == 2u, "a block is refused whole");
    OC((two = own_block(o.a, 1, false)), "what was freed may be had again");
    free_pages(two, 1);
    two = NULL;

    // The limit of the account above binds this one, which has none of its own.
    OC(own_limit(o.a, CLASS_ALLOC, ACCOUNT_LIMIT_NONE) && own_limit(o.up, CLASS_ALLOC, 3), "three for all below");
    OC(!(no = own_block(o.a, 1, false)), "two more are over that");
    OC(USED(o.a) == 2u && USED(o.up) == 2u, "and the account below was not charged for them");
    // Lowered below what is used: that stays, and nothing is added.
    OC(own_limit(o.up, CLASS_ALLOC, 1) && USED(o.a) == 2u && !(no = own_block(o.a, 0, false)), "one, and two are in use");
    OC(own_limit(o.up, CLASS_META, 1) && (two = own_block(o.a, 1, false)), "another class's limit is not asked");
done:
    if (no) free_pages(no, no->order);
    if (two) free_pages(two, 1);
    if (more) free_pages(more, 1);
    error = own_end(&o, error);
    TEST_ASSERT(error == NULL, error);
}

void test_account_own_pages_see_what_is_set_aside(void) {
    struct own o;
    const char *error = NULL;
    struct page *one = NULL, *no = NULL;
    u64 aside = 0;
    OC(own_begin(&o), "two accounts");
    OC(own_limit(o.up, CLASS_ALLOC, 4), "four pages");
    OC(account_reserve(o.a, CLASS_ALLOC, 3, true), "three are set aside for a voucher");
    aside = 3;
    OC(!(no = own_block(o.a, 1, false)), "two of its own would take the third");
    OC((one = own_block(o.a, 0, false)), "one would not");
    OC(!account_reserve(o.a, CLASS_ALLOC, 1, true), "and leaves nothing to set aside");
    account_unreserve(o.a, CLASS_ALLOC, 3);
    aside = 0;
    OC(account_reserve(o.a, CLASS_ALLOC, 3, true), "until the three are given back");
    aside = 3;
done:
    if (aside) account_unreserve(o.a, CLASS_ALLOC, aside);
    if (one) free_pages(one, 0);
    if (no) free_pages(no, no->order);
    error = own_end(&o, error);
    TEST_ASSERT(error == NULL, error);
}

// The limit is asked before the pool, whose refusal comes after a reclaim, and what the pool or
// the allocator refuses is taken off the account again.
static void own_never(void *arg) { (void)arg; }
static u32 g_own_reclaims;
static u32 own_reclaim(u32 npages) { (void)npages; g_own_reclaims++; return 0; }

void test_account_own_limit_is_asked_before_the_pool(void) {
    struct own o;
    const char *error = NULL;
    struct page *no = NULL;
    struct Thread *t = NULL;
    u32 parked = 0;
    g_own_reclaims = 0;
    capacity_reclaim_only_for_test(own_reclaim);
    struct Proc *p = proc_alloc();
    OC(own_begin(&o) && p, "two accounts and a Proc");
    test_proc_adopt(p, o.a);
    OC(own_limit(o.a, CLASS_ALLOC, 2), "two pages");
    parked = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(parked);
    OC(!(no = own_block(o.a, 2, false)) && g_own_reclaims == 0u, "four are refused, and a full pool is not asked");
    OC(!(no = own_block(o.a, 1, false)) && g_own_reclaims == 1u, "two are the pool's to refuse, after a reclaim");
    OC(USED(o.a) == 0u && USED(o.up) == 0u, "and are not charged");
    OC(own_limit(o.a, CLASS_ALLOC, ACCOUNT_LIMIT_NONE) && !(no = own_block(o.a, 0, false)) && USED(o.a) == 0u,
       "nor without a limit");
    OC(!account_child_as(o.a, false) && META(o.a) == 0u, "nor an account");
    t = thread_create_with_arg(p, own_never, NULL);
    OC(!t && META(o.a) == 0u, "nor a thread");
done:
    if (t) thread_free(t);
    if (parked) capacity_pool_unpark_for_test(parked);
    capacity_reclaim_restore_for_test();
    if (p) {
        p->state = PROC_STATE_ZOMBIE;
        proc_free(p);
    }
    if (no) free_pages(no, no->order);
    error = own_end(&o, error);
    TEST_ASSERT(error == NULL, error);
}

void test_account_threads_and_children_stop_at_the_meta_limit(void) {
    struct own o;
    const char *error = NULL;
    struct Thread *t = NULL, *second = NULL;
    struct MemoryAccount *c = NULL, *no = NULL;
    struct Proc *p = proc_alloc();
    OC(own_begin(&o) && p, "two accounts and a Proc");
    test_proc_adopt(p, o.a);
    OC(own_limit(o.a, CLASS_META, THREAD_POOL_PAGES + OWN_META), "a thread's pages and an account's");
    OC((t = thread_create_with_arg(p, own_never, NULL)), "a thread");
    OC(!(second = thread_create_with_arg(p, own_never, NULL)), "a second is refused");
    OC(META(o.a) == (u64)THREAD_POOL_PAGES, "and not charged");
    OC((c = account_child_as(o.a, true)), "an account");
    OC(!(no = account_child_as(o.a, true)), "a second is refused, to a payer that the pool never refuses");
    OC(META(o.a) == (u64)THREAD_POOL_PAGES + OWN_META, "and not charged");
    thread_free(t);
    t = NULL;
    OC((no = account_child_as(o.a, true)), "what the thread gave back may be had again");
done:
    if (t) thread_free(t);
    if (second) thread_free(second);
    if (c) account_unref(c);
    if (no) account_unref(no);
    if (p) {
        p->state = PROC_STATE_ZOMBIE;
        proc_free(p);
    }
    error = own_end(&o, error);
    TEST_ASSERT(error == NULL, error);
}

// What asks the current Proc's account runs in a Proc of its own, under `a`.
static const char *(*volatile g_own_body)(struct MemoryAccount *a);
static struct MemoryAccount *volatile g_own_account;
static const char *volatile g_own_error;

static void own_child(void *arg) {
    (void)arg;
    test_proc_adopt(current_thread()->proc, g_own_account);
    g_own_error = g_own_body(g_own_account);
    exits("ok");
}
static const char *own_run(const char *(*body)(struct MemoryAccount *a)) {
    struct own o;
    const char *error = NULL;
    OC(own_begin(&o), "two accounts");
    o.helped = true;
    g_own_body = body;
    g_own_account = o.a;
    g_own_error = "the Proc did not get to its end";
    int pid = rfork(RFPROC, own_child, NULL), status = -1;
    OC(pid > 0 && wait_pid(&status) == pid, "a Proc");
    error = g_own_error;
done:
    return own_end(&o, error);
}

static enum fault_result own_touch(struct Proc *p, u64 va) {
    struct fault_info fi = { .vaddr = va, .ec = 0x24, .fsc = 0x07, .fault_level = 3,
                             .from_user = true, .is_write = true, .is_translation = true };
    return userland_demand_page(p, &fi);
}

// A first touch takes five: the page, the map's node and three tables. Refused at any of them,
// the fault says what it says for want of memory, and the next try goes on from there.
#define OWN_FIRST 5u
#define OWN_LEN   (256u * (u64)PAGE_SIZE)
static const char *own_faults(struct MemoryAccount *a) {
    const char *error = NULL;
    s64 va = -1;
    struct Proc *p = proc_alloc();
    OC(p, "a Proc to fault for");
    u64 base = USED(a);
    for (u64 room = 0; room < OWN_FIRST; room++) {
        OC(own_limit(a, CLASS_ALLOC, ACCOUNT_LIMIT_NONE), "no limit");
        va = sys_burrow_reserve_for_proc(p, OWN_LEN, VMA_PROT_RW, 0);
        OC(va > 0 && USED(a) == base, "a reservation takes no page");
        OC(own_limit(a, CLASS_ALLOC, base + room), "less than a first touch takes");
        OC(own_touch(p, (u64)va) == FAULT_UNHANDLED_USER, "is refused");
        OC(USED(a) <= base + room, "within the limit");
        OC(own_limit(a, CLASS_ALLOC, base + OWN_FIRST), "as much as it takes");
        OC(own_touch(p, (u64)va) == FAULT_HANDLED && USED(a) == base + OWN_FIRST, "is had, and no more");
        OC(own_touch(p, (u64)va + PAGE_SIZE) == FAULT_UNHANDLED_USER, "the page beside it is not");
        OC(own_limit(a, CLASS_ALLOC, base + OWN_FIRST + 1u) && own_touch(p, (u64)va + PAGE_SIZE) == FAULT_HANDLED,
           "until there is room for one");
        OC(sys_burrow_detach_for_proc(p, (u64)va, OWN_LEN) == 0 && USED(a) == base, "all of it comes back");
        va = -1;
    }
done:
    (void)own_limit(a, CLASS_ALLOC, ACCOUNT_LIMIT_NONE);
    if (p) {
        if (va > 0) (void)sys_burrow_detach_for_proc(p, (u64)va, OWN_LEN);
        p->state = PROC_STATE_ZOMBIE;
        proc_free(p);
    }
    return error;
}
void test_account_a_fault_stops_at_the_limit(void) {
    const char *error = own_run(own_faults);
    TEST_ASSERT(error == NULL, error);
}

// What a ring keeps has no mapping to be counted by once its buffer is detached and once its Proc
// has gone on in another address space. The account pays until the ring lets go.
#define OWN_BUF_PAGES 64u
#define OWN_BUF       (OWN_BUF_PAGES * (u64)PAGE_SIZE)
static struct Burrow *volatile g_own_foreign;
static const char *own_ring_keeps(struct MemoryAccount *a) {
    const char *error = NULL;
    struct Proc *me = current_thread()->proc;
    struct loom_params kp;
    hidx_t fd = -1;
    OC(sys_loom_setup_for_proc(me, 8, 0, &kp, &fd) == 0, "a ring");
    u64 ring = burrow_backing_pages((size_t)kp.ring_size);
    s64 va = sys_burrow_attach_for_proc(me, OWN_BUF);
    OC(va > 0, "a buffer");
    struct loom_buf_reg buf = { .va = (u64)va, .len = OWN_BUF };
    u64 full = USED(a);
    OC(sys_loom_register_buffers_for_proc(me, fd, &buf, 1) == 0 && USED(a) == full, "what is paid for is not paid for again");
    OC(sys_burrow_detach_for_proc(me, (u64)va, OWN_BUF) == 0 && USED(a) == full, "the ring keeps the detached buffer");

    struct AddrSpace *next = addrspace_alloc(me->page_budget);
    OC(next, "another address space");
    proc_exec_replace(me, next, me->phenotype);
    u64 after = USED(a);
    OC(after >= OWN_BUF_PAGES + ring, "the ring and its buffer are paid for after an exec");
    OC(own_limit(a, CLASS_ALLOC, after + OWN_BUF_PAGES / 2u), "a limit");
    OC(sys_burrow_attach_for_proc(me, OWN_BUF) < 0, "so they are no room for as much again");
    OC(own_limit(a, CLASS_ALLOC, ACCOUNT_LIMIT_NONE), "no limit");

    OC(handle_close(me, fd) == 0, "the ring goes");
    fd = -1;
    OC(USED(a) + OWN_BUF_PAGES + ring <= after, "and all that it kept with it");
done:
    (void)own_limit(a, CLASS_ALLOC, ACCOUNT_LIMIT_NONE);
    if (fd >= 0) (void)handle_close(me, fd);
    return error;
}
// A block that somebody else pays for.
static const char *own_ring_keeps_foreign(struct MemoryAccount *a) {
    const char *error = NULL;
    struct Proc *me = current_thread()->proc;
    struct loom_params kp;
    hidx_t fd = -1;
    u64 va = 0;
    OC(sys_loom_setup_for_proc(me, 8, 0, &kp, &fd) == 0, "a ring");
    u64 base = KEPT(a);
    spin_lock(&me->as->lock);
    int rc = vma_find_gap(me, OWN_BUF, EXEC_USER_BURROW_BASE, EXEC_USER_BURROW_TOP, &va);
    if (rc == 0) rc = burrow_share_into(me, g_own_foreign, va, VMA_PROT_RW);
    spin_unlock(&me->as->lock);
    OC(rc == 0, "a share");
    struct loom_buf_reg buf = { .va = va, .len = OWN_BUF };
    OC(KEPT(a) == base && own_limit(a, CLASS_RETAIN, base + OWN_BUF_PAGES - 1u), "room for less than the block");
    OC(sys_loom_register_buffers_for_proc(me, fd, &buf, 1) == -T_E_NOMEM && KEPT(a) == base, "refuses it whole");
    OC(own_limit(a, CLASS_RETAIN, base + OWN_BUF_PAGES), "room for the block");
    OC(sys_loom_register_buffers_for_proc(me, fd, &buf, 1) == 0, "lets it in");
    OC(KEPT(a) == base + OWN_BUF_PAGES, "the ring's claim is on this account");
    OC(sys_burrow_detach_for_proc(me, va, OWN_BUF) == 0 && KEPT(a) == base + OWN_BUF_PAGES, "and stays when the mapping goes");
    OC(sys_loom_register_buffers_for_proc(me, fd, NULL, 0) == 0 && KEPT(a) == base, "until the ring lets go");
done:
    (void)own_limit(a, CLASS_RETAIN, ACCOUNT_LIMIT_NONE);
    if (fd >= 0) (void)handle_close(me, fd);
    return error;
}
void test_account_a_ring_pays_for_what_it_keeps(void) {
    const char *error = own_run(own_ring_keeps);
    TEST_ASSERT(error == NULL, error);
    g_own_foreign = burrow_create_anon(OWN_BUF, false);
    TEST_ASSERT(g_own_foreign != NULL, "a block of this Proc's");
    error = own_run(own_ring_keeps_foreign);
    burrow_unref(g_own_foreign);
    TEST_ASSERT(error == NULL, error);
}

// Two full blocks and one of four pages, for a buffer of three pages more than the two.
#define OWN_DMA_SIZE  (2u * SKEIN_BLOCK + 3u * PAGE_SIZE)
#define OWN_DMA_PAGES (2u * SKEIN_BLOCK_PAGES + 4u)
static const char *own_device_memory(struct MemoryAccount *a) {
    const char *error = NULL;
    struct KObj_DMA *k = NULL;
    int err = 0;
    u64 base = USED(a), made = kobj_dma_live_count();
    struct Proc *self = current_thread()->proc;
    OC(own_limit(a, CLASS_ALLOC, base + OWN_DMA_PAGES - 1u), "a page less than it takes");
    OC(!(k = kobj_dma_create_gpu_bo(OWN_DMA_SIZE, &err)) && err == -T_E_NOMEM && USED(a) == base, "is refused whole");
    OC(own_limit(a, CLASS_ALLOC, base + OWN_DMA_PAGES), "what it takes");
    static const enum hw_fault dry[] = { HW_FAULT_OOM, HW_FAULT_OOM_LATER };     // the first block, the second
    for (u32 i = 0; i < 2u; i++) {
        u64 told = a->refused;
        (void)hw_create_fault_arm_for_test(dry[i], self);
        k = kobj_dma_create_gpu_bo(OWN_DMA_SIZE, &err);
        OC(!hw_create_fault_arm_for_test(dry[i], NULL) && !k && err == -T_E_NOMEM, "without memory for a block");
        OC(USED(a) == base && kobj_dma_live_count() == made, "is not charged");
        OC(a->refused == told + 1u, "and can be polled for");
    }
    OC((k = kobj_dma_create_gpu_bo(OWN_DMA_SIZE, &err)) && USED(a) == base + OWN_DMA_PAGES, "is had, and no more");
    kobj_dma_unref(k);
    k = NULL;
    OC(USED(a) == base, "and comes back");
done:
    if (k) kobj_dma_unref(k);
    (void)own_limit(a, CLASS_ALLOC, ACCOUNT_LIMIT_NONE);
    return error;
}
void test_account_own_device_memory_is_asked_whole(void) {
    const char *error = own_run(own_device_memory);
    TEST_ASSERT(error == NULL, error);
}

// A kernel thread has no account of its own. The suite's threads are on its list and are not
// counted, so the one that stands for the kernel's own is taken off it.
static volatile bool g_payer_exited;
static struct MemoryAccount *volatile g_payer_found;
static void payer_asks(void *arg) {
    (void)arg;
    g_payer_found = account_current();
    test_kthread_park_terminal(&g_payer_exited);
}

void test_account_a_kernel_thread_names_the_payer(void) {
    const char *error = NULL;
    for (u32 own = 0; own < 2u; own++) {
        g_payer_exited = false;
        g_payer_found = NULL;
        struct Thread *t = test_kthread_create_with_arg(payer_asks, NULL);
        OC(t, "a thread");
        if (own) test_kthread_forget(t);
        ready(t);
        if (!test_kthread_join_free(t, &g_payer_exited)) return;    // the test has failed
        u32 counted = account_unnamed_take_for_test();
        OC(g_payer_found == account_root(), "it is given the root");
        OC(counted == own, own ? "the kernel's own is counted" : "the suite's is not");
    }
done:
    TEST_ASSERT(error == NULL, error);
}

// A limit is set while a charge that found none is on its way: it comes after that charge and counts
// it. In the later rounds another caller, who sets the same account's limits meanwhile, takes away what
// was announced: by lifting every limit, by asking for one too high, which is refused, and by moving
// one that stands on another class.
enum { LATE_ALONE, LATE_LIFTED, LATE_REFUSED, LATE_BESIDE, LATES };
#define LATE_WAIT_NS TEST_YIELD_BUDGET_NS
static struct {
    struct MemoryAccount *up;
    volatile bool go, set, exited;
    bool other, announced, early;       // `other`: what the other caller was answered
    u32 round;
} g_late;
static void late_setter(void *arg) {
    (void)arg;
    struct test_limit since = test_limit(2u * LATE_WAIT_NS);
    while (!__atomic_load_n(&g_late.go, __ATOMIC_ACQUIRE) && test_limit_left(&since)) { }
    __atomic_store_n(&g_late.set, own_limit(g_late.up, CLASS_ALLOC, 10), __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_late.exited);
}
static void late_window(struct MemoryAccount *a) {
    (void)a;
    __atomic_store_n(&g_late.go, true, __ATOMIC_RELEASE);
    u64 since = timer_now_ns();
    struct test_limit since_limit = test_limit(LATE_WAIT_NS);
    while (!(g_late.announced = account_announced_for_test(g_late.up, CLASS_ALLOC)))
        if (!test_limit_left(&since_limit)) return;
    switch (g_late.round) {
    case LATE_LIFTED:  g_late.other = own_limit(g_late.up, CLASS_ALLOC, ACCOUNT_LIMIT_NONE); break;
    case LATE_REFUSED: g_late.other = own_limit(g_late.up, CLASS_ALLOC, (u64)capacity_pool_pages() + 1u); break;
    case LATE_BESIDE:  g_late.other = own_limit(g_late.up, CLASS_META, 90); break;
    default: break;
    }
    since = timer_now_ns();             // time enough for a setter that does not wait
    while (!g_late.early && timer_now_ns() - since < 2000000ull)
        g_late.early = __atomic_load_n(&g_late.set, __ATOMIC_ACQUIRE);
}
void test_account_a_late_limit_counts_what_was_on_its_way(void) {
    if (smp_cpu_online_count() < 2u) {
        uart_puts("    account.a_late_limit_counts_what_was_on_its_way: NOT RUN, one CPU\n");
        return;
    }
    struct own o;
    const char *error = NULL;
    u64 ours = 0;
    OC(own_begin(&o), "two accounts");
    o.helped = true;
    for (u32 round = 0; round < LATES; round++) {
        g_late.up = o.up;
        g_late.round = round;
        g_late.go = g_late.set = g_late.exited = g_late.other = g_late.announced = g_late.early = false;
        OC(round != LATE_BESIDE || own_limit(o.up, CLASS_META, 100), "a limit on another class");
        u32 waits = account_limit_waits_for_test();
        struct Thread *t = test_kthread_create_with_arg(late_setter, NULL);
        OC(t, "the one that sets the limit");
        unsigned peer = (smp_cpu_idx_self() + 1u) % smp_cpu_count();
        ready_on(peer, t);
        (void)gic_send_ipi(peer, IPI_RESCHED);
        account_admit_hook_for_test(o.a, late_window);
        ours = account_admit(o.a, CLASS_ALLOC, 10) ? 10 : 0;
        account_admit_hook_for_test(NULL, NULL);
        if (!test_kthread_join_free(t, &g_late.exited)) TEST_ASSERT(false, "the setter ends");
        waits = account_limit_waits_for_test() - waits;
        OC(g_late.announced, "a limit is announced before it is set");
        OC(!g_late.early, "and set only when no charge is on its way");
        OC(ours == 10u && USED(o.a) == 10u && USED(o.up) == 10u, "the charge that found none stands");
        OC(g_late.other == (round == LATE_LIFTED || round == LATE_BESIDE), "the other caller is refused once");
        OC(g_late.set && waits == (round == LATE_ALONE ? 1u : 2u), "and the limit comes, announced again if that was undone");
        OC(!account_admit(o.a, CLASS_ALLOC, 1), "with all of its room taken by that charge");
        account_refund(o.a, CLASS_ALLOC, ours);
        ours = account_admit(o.a, CLASS_ALLOC, 10) ? 10 : 0;
        OC(ours == 10u, "control: which can be had again once it is back");
        account_refund(o.a, CLASS_ALLOC, ours);
        ours = 0;
        OC(own_limit(o.up, CLASS_ALLOC, ACCOUNT_LIMIT_NONE), "the limit goes");
        OC(!account_announced_for_test(o.up, CLASS_ALLOC), "and with it the way by the lock");
        ours = account_admit(o.a, CLASS_ALLOC, 11) ? 11 : 0;
        OC(ours == 11u, "control: with no limit the charge stands");
        account_refund(o.a, CLASS_ALLOC, ours);
        ours = 0;
    }
    // What is refused announces nothing that stays.
    OC(own_limit(o.up, CLASS_ALLOC, 4) && !own_limit(o.a, CLASS_ALLOC, 5), "a limit above its parent's is refused");
    OC(!account_announced_for_test(o.a, CLASS_ALLOC), "and is not announced for ever");
done:
    if (ours) account_refund(o.a, CLASS_ALLOC, ours);
    error = own_end(&o, error);
    TEST_ASSERT(error == NULL, error);
}

// One page of room, one CPU that charges it and one that sets it aside. In each round both ask at
// once. One of them gets it and is alone with it until the other has been refused; the other goes on
// asking while it is given back, and has it next. Left to ask and give back as they like, one of
// them can be refused for as long as anybody cares to try: a hypervisor that has only one CPU for
// the two takes it from each while that one has the page.
// That hypervisor also makes each of a round's waits last milliseconds, so the rounds have a time.
#define RACERS       2u
#define RACE_LATE    32u                    // in a round of each, one asks after the other has
#define RACE_LEAST   (RACERS * RACE_LATE)
#define RACE_ROUNDS  20000u
#define RACE_FOR_NS  1000000000ull
#define RACE_WAIT_NS TEST_YIELD_BUDGET_NS
static struct MemoryAccount *volatile g_race_a;
static volatile bool g_race_exited[RACERS], g_race_done[RACERS];
static volatile u32  g_race_at[RACERS], g_race_asked[RACERS], g_race_refused[RACERS], g_race_first[RACERS];
static volatile u32  g_race_last;
static const char *volatile g_race_error;

static void race_wrong(const char *what) {
    const char *none = NULL;
    __atomic_compare_exchange_n(&g_race_error, &none, what, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

static void race_alone(const struct MemoryAccount *a) {
    if (USED(a) + HELD(a) != 1u) race_wrong("a page was charged and set aside at once");
}

static bool race_ask(struct MemoryAccount *a, u32 id) {
    if (!(id ? account_reserve(a, CLASS_ALLOC, 1, true) : account_admit(a, CLASS_ALLOC, 1))) return false;
    race_alone(a);
    return true;
}

static void race_give_back(struct MemoryAccount *a, u32 id) {
    race_alone(a);
    if (id) account_unreserve(a, CLASS_ALLOC, 1);
    else    account_refund(a, CLASS_ALLOC, 1);
}

static bool race_await(const volatile u32 *at, u32 round, const char *or_else) {
    struct test_limit since = test_limit(RACE_WAIT_NS);
    while (__atomic_load_n(at, __ATOMIC_ACQUIRE) < round) {
        if (!test_limit_left(&since)) race_wrong(or_else);
        if (__atomic_load_n(&g_race_error, __ATOMIC_ACQUIRE)) return false;
    }
    return true;
}

static void racer(void *arg) {
    u32 id = (u32)(uintptr_t)arg, other = 1u - id;
    struct MemoryAccount *a = g_race_a;
    u64 born = timer_now_ns();
    for (u32 round = 1; round <= __atomic_load_n(&g_race_last, __ATOMIC_RELAXED); round++) {
        // Before it comes to the round, so that the other knows when it has met this one there.
        if (id == 0u && round >= RACE_LEAST && timer_now_ns() - born > RACE_FOR_NS)
            __atomic_store_n(&g_race_last, round, __ATOMIC_RELAXED);
        __atomic_store_n(&g_race_at[id], round, __ATOMIC_RELEASE);
        if (!race_await(&g_race_at[other], round, "the other does not come")) break;
        // One of them a little later than the other, by another while each time.
        u32 late = round % RACE_LEAST;
        if (late / RACE_LATE == id) {
            if (late % RACE_LATE == 0u) (void)race_await(&g_race_asked[other], round, "the other does not ask");
            for (volatile u32 n = 8u * (late % RACE_LATE); n; n--) { }
        }
        bool first = race_ask(a, id);
        __atomic_store_n(&g_race_asked[id], round, __ATOMIC_RELEASE);
        if (first) {
            __atomic_fetch_add(&g_race_first[id], 1u, __ATOMIC_RELAXED);
            (void)race_await(&g_race_refused[other], round, "nobody is refused while the page is taken");
            race_give_back(a, id);
            continue;
        }
        __atomic_store_n(&g_race_refused[id], round, __ATOMIC_RELEASE);
        struct test_limit since = test_limit(RACE_WAIT_NS);
        bool got;
        while (!(got = race_ask(a, id)) && !__atomic_load_n(&g_race_error, __ATOMIC_ACQUIRE))
            if (!test_limit_left(&since)) race_wrong("a page that was given back is not had again");
        if (got) race_give_back(a, id);
    }
    __atomic_store_n(&g_race_done[id], true, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_race_exited[id]);
}

void test_account_one_page_has_one_owner(void) {
    if (smp_cpu_online_count() < RACERS + 1u) {         // the racers have a CPU each, and the suite one
        uart_puts("    account.one_page_has_one_owner: NOT RUN, fewer than three CPUs\n");
        return;
    }
    struct own o;
    const char *error = NULL;
    struct Thread *t[RACERS] = { NULL };
    OC(own_begin(&o), "two accounts");
    o.helped = true;
    OC(own_limit(o.up, CLASS_ALLOC, 1), "one page");
    g_race_a = o.a;
    g_race_error = NULL;
    unsigned me = smp_cpu_idx_self(), ncpu = smp_cpu_count();
    for (u32 i = 0; i < RACERS; i++) {
        g_race_exited[i] = g_race_done[i] = false;
        g_race_at[i] = g_race_asked[i] = g_race_refused[i] = g_race_first[i] = 0;
    }
    g_race_last = RACE_ROUNDS;
    for (u32 i = 0; i < RACERS; i++) {
        t[i] = test_kthread_create_with_arg(racer, (void *)(uintptr_t)i);
        OC(t[i], "a racer");
    }
    for (u32 i = 0; i < RACERS; i++) {
        unsigned peer = (me + 1u + i) % ncpu;
        ready_on(peer, t[i]);
        (void)gic_send_ipi(peer, IPI_RESCHED);
    }
    // A join waits no longer than a racer does before it says what is wrong.
    struct test_limit since = test_limit(2u * RACE_WAIT_NS);
    for (u32 i = 0; i < RACERS; i++)
        while (!__atomic_load_n(&g_race_done[i], __ATOMIC_ACQUIRE) && test_limit_left(&since))
            sched();
    bool joined = true;
    for (u32 i = 0; i < RACERS; i++)
        if (!test_kthread_join_free(t[i], &g_race_exited[i])) joined = false;
    if (!joined) return;                // the test has failed, and a racer may still use the accounts
    if (g_race_last != RACE_ROUNDS) {
        uart_putdec(g_race_last);
        uart_puts(" of ");
        uart_putdec(RACE_ROUNDS);
        uart_puts(" rounds, for the CPUs are slow or shared ... ");
    }
    error = g_race_error;
    OC(error == NULL, error);
    OC(g_race_first[0] + g_race_first[1] == g_race_last, "one of the two gets a page that is free");
    OC(g_race_first[0] && g_race_first[1], "and not always the same one");
done:
    if (error && t[RACERS - 1u]) {
        uart_puts("round ");
        uart_putdec(g_race_at[0]);
        uart_puts(" of ");
        uart_putdec(g_race_last);
        uart_puts(", first charged ");
        uart_putdec(g_race_first[0]);
        uart_puts(" times and set aside ");
        uart_putdec(g_race_first[1]);
        uart_puts(", left charged ");
        uart_putdec(USED(o.a));
        uart_puts(" and set aside ");
        uart_putdec(HELD(o.a));
        uart_puts("\n");
    }
    error = own_end(&o, error);
    TEST_ASSERT(error == NULL, error);
}

// Two programs with an account each, under one parent, draw on its room in the three ways there
// are: pages of their own, pages set aside, and a block bought with those. What only one of them
// changes reads exactly as it left it, and both together are never past the limit.
#define SIBS      2u
#define SIB_ROOM  8u
#define SIB_HOLDS 4u
#define SIB_TURNS 10000u
struct sib_hold {
    struct page *block;
    u64          id;            // or a voucher's number
    u32          pages;         // 0: nothing
};
static struct sib {
    struct MemoryAccount *a;
    struct voucher_maker *maker;
    struct voucher_list   l;
    struct sib_hold       hold[SIB_HOLDS];
    u32                   had, refused;
    const char           *error;
    volatile u32          at;
    volatile u32          turn;
    u32                   beside;       // own turns in which the other had one too
    volatile bool         exited;
} g_sib[SIBS];
static struct MemoryAccount *g_sib_up;

static bool sib_take(struct sib *s, struct sib_hold *h, u32 way, u32 order) {
    struct page *block = NULL;
    u64 id = 0, left = 0;
    u32 pages = 1u << order;
    if (way == 0u)
        block = own_block(s->a, order, true);
    else if (voucher_make(&s->l, s->a, s->maker, VOUCHER_EXEMPT, CLASS_ALLOC, pages, &id) != 0)
        id = 0;
    if (way == 1u && id) {
        struct funding f = { 0 };
        if (voucher_draw(&s->l, id, CLASS_ALLOC, pages, &f, &left) == 0 && (block = alloc_pages(order, 0)))
            funding_spend(&f, block);
        funding_end(&f, &s->l);
        (void)voucher_close(&s->l, id, s->a);
        id = 0;
    }
    h->block = block;
    h->id    = id;
    h->pages = block || id ? pages : 0u;
    return h->pages != 0u;
}

static void sib_give(struct sib *s, struct sib_hold *h, u32 order) {
    if (h->block) free_pages(h->block, order);
    else if (h->id && voucher_close(&s->l, h->id, s->a) != 0) s->error = "a voucher is there until it is closed";
    h->pages = 0u;
}

static void sib_meet(struct sib *s, u32 at) {
    const struct sib *other = &g_sib[s == g_sib];
    __atomic_store_n(&s->at, at, __ATOMIC_RELEASE);
    struct test_limit since = test_limit(RACE_WAIT_NS);
    while (__atomic_load_n(&other->at, __ATOMIC_ACQUIRE) < at && !s->error)
        if (!test_limit_left(&since)) s->error = "the other does not come";
}

static void sib_run(void *arg) {
    struct sib *s = arg;
    u32 rnd = 0x9e3779b9u * (u32)(1 + (s - g_sib));
    u64 aside = 0, used = 0;
    const struct sib *other = &g_sib[s == g_sib];
    u32 seen = 0;
    // Each has a page while the other has one, whatever the turns after that make of it.
    if (!sib_take(s, &s->hold[0], 0u, 0u)) s->error = "a page of eight for each";
    else used = 1u;
    sib_meet(s, 1u);
    if (!s->error && USED(g_sib_up) != SIBS) s->error = "above them is counted what both have";
    sib_meet(s, 2u);
    for (u32 i = 0; i < SIB_TURNS && !s->error; i++) {
        rnd = rnd * 1664525u + 1013904223u;
        __atomic_store_n(&s->turn, i + 1u, __ATOMIC_RELAXED);
        u32 theirs = __atomic_load_n(&other->turn, __ATOMIC_RELAXED);
        if (theirs != seen) s->beside++;
        seen = theirs;
        struct sib_hold *h = &s->hold[(rnd >> 30) % SIB_HOLDS];
        u32 pages = h->pages;
        if (pages) {
            *(h->id ? &aside : &used) -= pages;
            sib_give(s, h, h->block ? h->block->order : 0u);
        } else if (sib_take(s, h, (rnd >> 24 & 0xffu) % 3u, (rnd >> 16 & 0xffu) % 3u)) {
            *(h->id ? &aside : &used) += h->pages;
            s->had++;
        } else {
            s->refused++;
        }
        struct account_query q;
        account_query_fill(g_sib_up, &q);
        u64 all = (q.c[CLASS_ALLOC].used + q.c[CLASS_ALLOC].reserved) >> PAGE_SHIFT;
        if (s->error) break;
        if (USED(s->a) != used || HELD(s->a) != aside) s->error = "each account counts what its own program has";
        else if (all > SIB_ROOM)     s->error = "both together are never past their parent's limit";
        else if (all < used + aside) s->error = "which counts what each of them has";
    }
    for (u32 i = 0; i < SIB_HOLDS; i++)
        if (s->hold[i].pages) sib_give(s, &s->hold[i], s->hold[i].block ? s->hold[i].block->order : 0u);
    test_kthread_park_terminal(&s->exited);
}

void test_account_siblings_share_one_limit(void) {
    if (smp_cpu_online_count() < SIBS + 1u) {
        uart_puts("    account.siblings_share_one_limit: NOT RUN, fewer than three CPUs\n");
        return;
    }
    struct own o;
    const char *error = NULL;
    struct MemoryAccount *b = NULL;
    struct Thread *t[SIBS] = { NULL };
    struct page *whole = NULL;
    u64 vouchers = voucher_live_for_test(), makers = voucher_makers_live_for_test();
    for (u32 i = 0; i < SIBS; i++) {
        struct sib *s = &g_sib[i];
        s->maker = NULL;
        s->error = NULL;
        s->had = s->refused = s->beside = 0u;
        s->exited = false;
        s->at = s->turn = 0u;
        for (u32 j = 0; j < SIB_HOLDS; j++) s->hold[j].pages = 0u;
    }
    OC(own_begin(&o) && (b = account_child(o.up)), "two accounts under one");
    o.helped = true;
    OC(own_limit(o.up, CLASS_ALLOC, SIB_ROOM), "room for eight pages above them");
    g_sib_up = o.up;
    g_sib[0].a = o.a;
    g_sib[1].a = b;
    for (u32 i = 0; i < SIBS; i++) {
        OC((g_sib[i].maker = voucher_maker_new()), "a program");
        t[i] = test_kthread_create_with_arg(sib_run, &g_sib[i]);
        OC(t[i], "with a thread");
    }
    unsigned me = smp_cpu_idx_self(), ncpu = smp_cpu_count();
    for (u32 i = 0; i < SIBS; i++) {
        unsigned peer = (me + 1u + i) % ncpu;
        ready_on(peer, t[i]);
        (void)gic_send_ipi(peer, IPI_RESCHED);
    }
    bool joined = true;
    for (u32 i = 0; i < SIBS; i++)
        if (!test_kthread_join_free(t[i], &g_sib[i].exited)) joined = false;
    if (!joined) return;                // the test has failed, and a program may still use the accounts
    // Two CPUs of a guest can share one real one, and each then has all its turns by itself. That
    // is no fault, and shows nothing of two at once.
    if (!g_sib[0].beside || !g_sib[1].beside)
        uart_puts("    account.siblings_share_one_limit: the two never had a turn beside each other\n");
    for (u32 i = 0; i < SIBS; i++) {
        OC(!g_sib[i].error, g_sib[i].error);
        OC(g_sib[i].had && g_sib[i].refused, "each had some of the room, and was refused some");
        OC(g_sib[i].l.n == 0u, "and leaves no voucher");
    }
    OC(USED(o.up) == 0u && HELD(o.up) == 0u && USED(b) == 0u && HELD(b) == 0u, "all of it is back");
    OC((whole = own_block(b, 3, true)) && !own_block(o.a, 0, true), "one alone may have the whole, and the other then nothing");
done:
    if (whole) free_pages(whole, 3);
    for (u32 i = 0; i < SIBS; i++)
        if (g_sib[i].maker) voucher_maker_unref(g_sib[i].maker);
    if (b) account_unref(b);
    error = own_end(&o, error);
    if (!error && (voucher_live_for_test() != vouchers || voucher_makers_live_for_test() != makers)) error = "a voucher is left";
    TEST_ASSERT(error == NULL, error);
}

// A 9P session of a user's. What it costs from the start is asked of the attacher's limits. What
// its tables grow by is on whoever makes them grow, or, where a thread of the kernel's does, on
// the attacher; where that one has a limit they do not grow by themselves (9p_client.*_a_limit
// has them asked for). What the session caches is on neither: it is the system cache's.
#define SES_TAGS (3u * P9_TAG_CHUNK)
#define SES_GROW 4u         // two pages of directory, and two chunks
static struct p9_session g_ses;
static struct larder g_ses_cache;
static struct MemoryAccount *volatile g_ses_user;
static volatile u64 g_ses_grew, g_ses_read, g_ses_cached;
static u8 g_ses_page[LARDER_PAGE_SIZE];
static bool ses_open(struct MemoryAccount *payer) {
    if (p9_session_init(&g_ses, 0, 8192) != 0) return false;
    p9_session_use_pool(&g_ses, payer, NULL, 0);
    return true;
}
static void ses_program(void *arg) {
    (void)arg;
    struct MemoryAccount *a = g_ses_user, *cache = account_system_cache();
    test_proc_adopt(current_thread()->proc, a);
    u64 was = USED(a);
    bool grown = p9_session_reserve_tags(&g_ses, SES_TAGS) == 0;
    g_ses_grew = grown ? USED(a) - was : 0u;
    was = USED(a);
    u64 cached = USED(cache);
    larder_page_install(&g_ses_cache, larder_gen_snapshot(&g_ses_cache), 7, 0, 1, g_ses_page, LARDER_PAGE_SIZE);
    g_ses_read   = USED(a) - was;
    g_ses_cached = g_ses_cache.page_bufs == 1u ? USED(cache) - cached : 0u;
    exits("ok");
}

void test_account_own_a_session_and_what_it_caches(void) {
    struct own o;
    const char *error = NULL;
    struct p9_session_charge c = { 0, NULL };
    bool open = false;
    struct Proc *p = proc_alloc();
    larder_init(&g_ses_cache);
    larder_use_pool(&g_ses_cache);
    g_ses_grew = g_ses_read = g_ses_cached = 0u;
    OC(own_begin(&o) && p, "two accounts and a Proc");
    o.helped = true;
    test_proc_adopt(p, o.a);

    OC(p9_session_charge(p, 4096, 4096, &c) && c.pages != 0u && META(o.a) == c.pages, "a session is on the attacher");
    u32 price = c.pages;
    p9_session_refund(&c);
    OC(META(o.a) == 0u, "until it ends");
    OC(own_limit(o.up, CLASS_META, price + OWN_META - 1u), "one page too few for it");
    u32 pool = capacity_pool_charged();
    u64 told = o.a->refused;
    OC(!p9_session_charge(p, 4096, 4096, &c) && c.pages == 0u, "is a refusal");
    OC(META(o.a) == 0u && capacity_pool_charged() == pool && o.a->refused > told, "that costs nothing and is told");
    OC(own_limit(o.up, CLASS_META, ACCOUNT_LIMIT_NONE), "no limit");
    u32 parked = capacity_pool_pages() - capacity_pool_charged();
    capacity_reclaim_only_for_test(NULL);
    capacity_pool_park_for_test(parked);
    told = o.a->refused;
    bool had = p9_session_charge(p, 4096, 4096, &c);
    capacity_pool_unpark_for_test(parked);
    capacity_reclaim_restore_for_test();
    OC(!had && META(o.a) == 0u && o.a->refused == told + 1u, "a full pool's refusal leaves nothing either");

    // This thread is the kernel's.
    OC(own_limit(o.a, CLASS_ALLOC, SES_GROW), "a limit with room for all of it");
    OC((open = ses_open(o.a)) && p9_session_reserve_tags(&g_ses, SES_TAGS) != 0, "is not asked where a lock is held");
    OC(USED(o.a) == 0u, "so nothing is taken");
    OC(own_limit(o.a, CLASS_ALLOC, ACCOUNT_LIMIT_NONE), "no limit");
    OC(p9_session_reserve_tags(&g_ses, SES_TAGS) == 0, "tables that a kernel thread makes grow");
    OC(USED(o.a) == SES_GROW, "are the attacher's");
    p9_session_destroy(&g_ses);
    open = false;
    OC(USED(o.a) == 0u, "until the session ends");
    u64 root = USED(account_root());
    OC((open = ses_open(NULL)) && p9_session_reserve_tags(&g_ses, SES_TAGS) == 0 && USED(account_root()) >= root + SES_GROW,
       "and the root's, where the system attached it");
    p9_session_destroy(&g_ses);
    open = false;

    OC((open = ses_open(o.up)), "a session that somebody else attached");
    g_ses_user = o.a;
    int status = -1, pid = rfork(RFPROC, ses_program, NULL);
    OC(pid > 0 && wait_pid(&status) == pid, "a program with an account of its own");
    OC(g_ses_grew == SES_GROW, "what it makes the tables grow by is on its account");
    OC(USED(o.a) == SES_GROW, "and stays there past its end");
    OC(g_ses_cached > 1u && g_ses_read == 0u, "what it reads into the cache is the system cache's alone");
done:
    if (open) p9_session_destroy(&g_ses);
    larder_destroy(&g_ses_cache);
    p9_session_refund(&c);
    if (p) {
        p->state = PROC_STATE_ZOMBIE;
        proc_free(p);
    }
    error = own_end(&o, error);
    TEST_ASSERT(error == NULL, error);
}

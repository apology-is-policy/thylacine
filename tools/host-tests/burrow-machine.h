// The rest of the kernel to kernel/burrow.c, vma.c, pagemap.c, addrspace.c and retain.c when they are
// compiled for the host: locks that are counted, pages and structs that are watched, and
// nothing that sleeps. For burrow-ranges.c, burrow-files.c and user-tables.c, which add what
// a file is to them, and look_at_records(), called wherever the CPU is offered with no lock
// held. REAL_TABLES: the page tables are the kernel's own; table_page_freed() and hold_ends() are told.
// WINDOWS: the file has device buffers of its own. COMMITS: it has the fault arm for a commit, and
// what that asks of the tables; without it no test here commits. BLOCKS: block_gone() is told of
// each struct before it is freed.
#pragma once

#include <thylacine/types.h>
#include <thylacine/addrspace.h>
#include <thylacine/burrow.h>
#include <thylacine/errno.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/pagemap.h>
#include <thylacine/poll.h>
#include <thylacine/proc.h>
#include <thylacine/retain.h>
#include <thylacine/sched.h>
#include <thylacine/spoor.h>
#include <thylacine/thread.h>
#include <thylacine/vma.h>
#include "../arch/arm64/mmu.h"
#include "../mm/phys.h"

extern int   printf(const char *, ...);
extern int   dprintf(int, const char *, ...);
extern int   snprintf(char *, unsigned long, const char *, ...);
extern void  exit(int) __attribute__((noreturn));
extern void *calloc(unsigned long, unsigned long);
extern void  free(void *);
extern int   posix_memalign(void **, unsigned long, unsigned long);
extern unsigned long strtoul(const char *, char **, int);

void burrow_init(void);
void vma_init(void);

#define PAGES    16384u                 // the machine's memory

static u32 g_op;
#define FAIL(...) do { dprintf(2, "FAIL at call %u: ", g_op); dprintf(2, __VA_ARGS__); \
                       dprintf(2, "\n"); exit(1); } while (0)

static u64 g_rng;
static u32 rnd(u32 n) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (u32)((g_rng >> 11) & 0xFFFFFFFFu) % n;
}

// ---- What a hold of the lock did ------------------------------------------------------

enum { LEAVES, FREED, STRUCTS, PASSED, PUT, COSTS };
static int  g_locks;
static bool g_no_struct;                // refused in this hold
static bool g_wait_owed;                // leaves were cleared, and nobody has waited for the CPUs yet
static u32  g_wait_epoch = 1;           // the waits so far, and one
static u32 g_hold[COSTS], g_longest[COSTS];

static void cost(int what) {
    if (g_locks && !g_no_struct && ++g_hold[what] > g_longest[what]) g_longest[what] = g_hold[what];
}
void spin_preempt_inc(void) {
    if (g_locks++ > 0) return;
    g_no_struct = false;
    for (int i = 0; i < COSTS; i++) g_hold[i] = 0;
}
#ifdef REAL_TABLES
static void hold_ends(void);
#else
static void hold_ends(void) {}
#endif
void spin_preempt_dec(void) {
    if (g_locks == 1) hold_ends();
    if (g_locks == 1 && g_wait_owed) FAIL("a hold ends before the wait for the other CPUs");
    if (--g_locks < 0) FAIL("an unlock of nothing");
}
void spin_waits(void) {}

static bool g_may_die, g_dying;
bool sched_loop_pause(size_t i) {
    if (i % SCHED_LOOP_STRIDE != SCHED_LOOP_STRIDE - 1u) return false;
    if (g_locks) FAIL("a pause under a lock");
    if (g_may_die && rnd(8) == 0) g_dying = true;
    return g_dying;
}
static void look_at_records(void);
void sched_loop_offer(size_t i) {
    (void)i;
    if (!g_locks) look_at_records();
}
bool thread_die_pending(struct Thread *t) {
    (void)t;
    if (g_may_die && rnd(8) == 0) g_dying = true;
    return g_dying;
}

// Which thread runs: a sibling's turn is a call made in the middle of another's, and that one
// is a thread of its own, which dies alone.
static struct Thread g_threads[32], *g_thread = g_threads;
void *host_thread(void) { return g_thread; }
__attribute__((unused)) static void siblings(u32 most, void (*call)(void)) {
    const bool dying = g_dying;
    if (++g_thread == g_threads + 32) FAIL("too many threads for this program");
    for (u32 k = rnd(most); k > 0; k--) {
        g_dying = false;
        call();
    }
    g_thread--;
    g_dying = dying;
}

// The wait for the end of a fork's copy (ARCH 6.5). That copy is further up this very stack and
// cannot go on, so whoever would wait is to die, and leaves the space as it is; a fork that
// would wait for its turn too. A wait that ends is for kernel/test/test_fork_copy.c.
//
// The fork whose turn it is looks again and again while somebody holds copies off, and that one
// goes on in one of its sleeps. Now and then it is a page fault that has waited for a copy, and the
// space rests after it.
static u64 g_copy_waits, g_holds_waited, g_now, g_rests;
static struct AddrSpace *g_held;                // a space whose copies somebody holds off
static u32 g_looks;                             // sleeps of forks since the last that did, let go
static void holder_lets_go(void) {
    struct AddrSpace *as = g_held;
    g_held  = NULL;
    g_looks = 0;
    addrspace_let_copies(as);
    if (rnd(2)) return;
    spin_lock(&as->lock);
    addrspace_rest_from_copies(as);
    spin_unlock(&as->lock);
}
static int waits_for_a_copy(const char *what) {
    if (g_locks) FAIL("a sleep under a lock");
    if (g_thread == g_threads) FAIL("no copy runs, and a thread waits %s", what);
    g_dying = true;
    g_copy_waits++;
    return SLEEP_INTR;
}
u64 timer_now_ns(void) { return g_now; }
#ifdef COMMITS
static bool held_beneath(void);         // by a call that this one runs inside, which goes on only after it
#else
static bool held_beneath(void) { return false; }
#endif
int tsleep(struct Rendez *r, int (*cond)(void *), void *arg, u64 until) {
    (void)r;
    if (cond(arg)) FAIL("a fork is called, and nobody has ended a copy");
    if (!until) return waits_for_a_copy("for its turn") == SLEEP_INTR ? TSLEEP_INTR : TSLEEP_AWOKEN;
    if (g_locks) FAIL("a sleep under a lock");
    if (until <= g_now) FAIL("a sleep that is over before it begins");
    if (held_beneath()) return waits_for_a_copy("for a call that holds copies off") == SLEEP_INTR ? TSLEEP_INTR : TSLEEP_AWOKEN;
    g_now = until;
    if (!g_held) {
        g_rests++;
        if (++g_looks > 32) FAIL("a fork waits, and nobody holds copies off");     // each space rests once
    } else if (rnd(2)) {
        holder_lets_go();
        g_holds_waited++;
    }
    return TSLEEP_TIMEDOUT;
}
// What a helper's end wakes is an unmap, and nobody else.
static bool unmap_waits(const struct Rendez *r);
__attribute__((unused)) static bool unmap_of(const struct AddrSpace *as, const struct Rendez *r) {
    const struct vma_gone *g = as->leaving;
    while (g && &g->unhelped != r) g = g->next;
    return g != NULL;
}
int  wakeup(struct Rendez *r) {
    if (!unmap_waits(r)) FAIL("a fork waits for a turn that another gives back");
    return 0;
}
int  poll_block_brief_locked(struct poll_waiter_list *l, spin_lock_t *lock) { (void)l; spin_unlock(lock); return waits_for_a_copy("for its end"); }
void poll_waiter_list_init(struct poll_waiter_list *l) { (void)l; }
void poll_waiter_list_wake(struct poll_waiter_list *l) { (void)l; }
int  proc_stop_sleeper_park(struct Thread *t) { (void)t; FAIL("nobody is stopped here"); return SLEEP_INTR; }
bool sched_yield_hint(void) { FAIL("nobody waits awake here"); return false; }

// One thread: a call that waits for one below it on this stack would wait for ever. So it is
// told what a thread that is to die is told, and counted.
static u64 g_let_go;
int sleep_brief(struct Rendez *r, int (*cond)(void *), void *arg) {
    (void)r;
    if (g_locks) FAIL("a sleep under a lock");
    if (cond(arg)) return SLEEP_OK;
    g_let_go++;
    return SLEEP_INTR;
}

struct sched_body sched_body_begin(void) { return (struct sched_body){ 0 }; }
void sched_body_end(struct sched_body was) { (void)was; }

// ---- Memory ---------------------------------------------------------------------------

struct page *_g_struct_pages;
paddr_t      _g_zone_base_pfn;
static u8   *g_arena;
static bool  g_used[PAGES];
static bool  g_data[PAGES];             // a program's page, not an index node (a few to a page at most)
static u32   g_leaves_of[PAGES];        // how many leaves name the page
static u32   g_unwaited[PAGES];         // g_wait_epoch when a leaf of the page was cleared without its wait
static u32   g_nused, g_fail_pages, g_fail_structs;
static u32   g_born[PAGES], g_births;   // which use of the page this is

static u64 *words(const struct page *pg) { return (u64 *)pa_to_kva(page_to_pa(pg)); }
static void fill(const struct page *pg, u64 with) {
    for (u32 i = 0; i < PAGE_SIZE / sizeof(u64); i++) words(pg)[i] = with;
}

struct page *alloc_user_pages(unsigned order, unsigned flags, bool exempt) {
    (void)exempt;
    const u32 n = 1u << order, from = rnd(PAGES);
    if (g_fail_pages && rnd(g_fail_pages) == 0) return NULL;
    for (u32 t = 0; t < 2u * PAGES / n; t++) {
        const u32 at = ((from / n + t) * n) % PAGES;
        u32 k = 0;
        while (k < n && at + n <= PAGES && !g_used[at + k]) k++;
        if (k < n) continue;
        for (k = 0; k < n; k++) {
            g_used[at + k] = true;
            g_born[at + k] = ++g_births;
            fill(&_g_struct_pages[at + k], flags & KP_ZERO ? 0 : 0xAAAAAAAAAAAAAAAAull);
        }
        g_nused += n;
        _g_struct_pages[at].order = order;
        return &_g_struct_pages[at];
    }
    return NULL;
}
struct page *alloc_user_pages_for(struct MemoryAccount *a, unsigned order, unsigned flags, bool exempt) {
    (void)a;
    return alloc_user_pages(order, flags, exempt);
}
#ifdef REAL_TABLES
static void table_page_freed(const struct page *pg);
#endif
static void spare_page_goes(void);      // each fixture's own
void free_pages(struct page *p, unsigned order) {
    const u32 at = (u32)(p - _g_struct_pages), n = 1u << order;
    if (p->flags & PG_SPARE) spare_page_goes();
    p->flags &= ~PG_SPARE;
#ifdef REAL_TABLES
    if (!g_data[at]) table_page_freed(p);
#endif
    for (u32 k = at; k < at + n; k++) {
        if (!g_used[k])     FAIL("page %u is freed twice", k);
        if (g_unwaited[k] == g_wait_epoch) FAIL("page %u is freed before the wait for the other CPUs", k);
        if (g_leaves_of[k]) FAIL("page %u is freed while %u leaves name it", k, g_leaves_of[k]);
        g_used[k] = false;
        fill(&_g_struct_pages[k], 0xDEADDEADDEADDEADull);
    }
    g_nused -= n;
    if (g_data[at]) cost(FREED);
    g_data[at] = false;
}
void free_pages_in_turns(struct page *p, unsigned order) { free_pages(p, order); }
// Not wiped by the kernel, so it holds what it was handed out with: zeros, or here what no caller may count on.
void free_pages_unwritten(struct page *p, unsigned order) {
    for (u32 k = 0; k < 1u << order; k++)
        for (u32 i = 0; i < PAGE_SIZE / sizeof(u64); i++)
            if (words(p + k)[i] != 0 && words(p + k)[i] != 0xAAAAAAAAAAAAAAAAull) FAIL("page %u goes back unwiped and was written to", (u32)(p + k - _g_struct_pages));
    free_pages(p, order);
}
// What a commit pays for ahead: `n` pages in one step, and then each as it is fetched.
static u64 g_paid;                      // paid for, and not fetched yet
static u64 g_payments, g_fetched;
static u64 g_short, g_heard;             // pages the machine did not have, and who heard of it
u64 phys_total_pages(void)    { return PAGES; }
u64 phys_free_pages(void)     { return PAGES - g_nused; }
u32 capacity_pool_pages(void) { return PAGES; }
int user_pages_pay(struct MemoryAccount *a, u32 n, bool exempt) {
    (void)a; (void)exempt;
    if (g_locks) FAIL("a payment under a lock");
    if (g_fail_pages && rnd(g_fail_pages / 20u) == 0) return -(int)T_E_NOMEM;
    g_payments++;
    g_paid += n;
    return 0;
}
void user_pages_unpay(struct MemoryAccount *a, u32 n) {
    (void)a;
    if (g_paid < n) FAIL("%u pages go back, and %llu are paid for", n, g_paid);
    g_paid -= n;
}
struct page *alloc_user_page_paid(struct MemoryAccount *a, unsigned flags) {
    (void)a;
    if (g_locks) FAIL("a commit fetches a page under a lock");
    if (!g_paid) FAIL("a commit fetches a page that it has not paid for");
    struct page *pg = alloc_user_pages(0, flags, false);
    if (!pg) { g_short++; return NULL; }
    g_paid--;
    g_fetched++;
    return pg;
}
void account_refused(struct MemoryAccount *a) { (void)a; g_heard++; }

void pages_zero(struct page *p, size_t n) {
    for (size_t k = 0; k < n; k++) fill(p + k, 0);
}
void cow_page_set_sole(struct page *p) {
    p->cow_share = 1;
    g_data[p - _g_struct_pages] = true;
}
void cow_page_get(struct page *p) {
    if (!p->cow_share) FAIL("a share of a page that nobody holds");
    p->cow_share++;
}
bool cow_page_break_is_sole(struct page *p) {
    if (!p->cow_share) FAIL("a page that nobody holds is asked for its holders");
    return p->cow_share == 1;
}
bool cow_page_put(struct page *p) {
    if (!p->cow_share) FAIL("a share put twice");
    return --p->cow_share == 0;
}

// An object knows its cache, as a page of the slab's does.
struct kmem_cache { size_t size; };
struct object { struct kmem_cache *cache; u64 pad; u64 words[]; };
static u64 g_structs;
struct kmem_cache *kmem_cache_create(const char *name, size_t size, size_t align, unsigned flags) {
    (void)name; (void)align; (void)flags;
    struct kmem_cache *c = calloc(1, sizeof(*c));
    c->size = size;
    return c;
}
void *kmem_cache_alloc(struct kmem_cache *c, unsigned flags) {
    (void)flags;
    if (g_fail_structs && rnd(g_fail_structs) == 0) {
        g_no_struct = true;
        return NULL;
    }
    struct object *o = calloc(1, sizeof(*o) + c->size);
    o->cache = c;
    g_structs++;
    return o->words;
}
static struct object *object_of(const void *p) {
    return (struct object *)((u8 *)(uintptr_t)p - __builtin_offsetof(struct object, words));
}
struct kmem_cache *kmem_cache_of(const void *p) { return object_of(p)->cache; }
#ifdef BLOCKS
static void block_gone(const void *p);
#else
static void block_gone(const void *p) { (void)p; }
#endif
void kmem_cache_free(struct kmem_cache *c, void *p) {
    if (kmem_cache_of(p) != c) FAIL("a struct goes back to another cache than its own");
    block_gone(p);
    g_structs--;
    cost(STRUCTS);
    free(object_of(p));
}
void *kmalloc(size_t n, unsigned flags) { (void)flags; return calloc(1, n); }
void *kzalloc(size_t n, unsigned flags) { (void)flags; return calloc(1, n); }
void  kfree(const void *p)              { free((void *)p); }

// ---- Who pays for a claim (retain.c) --------------------------------------------------

// Two programs' accounts and, as the last one, the session's above them. The references are
// the fixture's own and never the last.
#define PROGRAMS 2
static struct MemoryAccount g_account[PROGRAMS + 1] = {
    { .parent = &g_account[PROGRAMS], .refs = 1, .depth = 1 },
    { .parent = &g_account[PROGRAMS], .refs = 1, .depth = 1 },
    { .refs = 1 },
};
static bool g_tree_locked;
static u32  g_no_room;                  // of so many looks at a limit, one finds none
static u64  g_claims_refused;

irq_state_t account_tree_lock(void) {
    if (g_locks || g_tree_locked) FAIL("the accounts' lock is taken under another");
    g_tree_locked = true;
    return 0;
}
void account_tree_unlock(irq_state_t irq) { (void)irq; g_tree_locked = false; }
void account_ref(struct MemoryAccount *a) { a->refs++; }
void account_unref(struct MemoryAccount *a) {
    if (g_locks || g_tree_locked) FAIL("an account is let go under a lock");
    if (--a->refs == 0) FAIL("an account lost a reference that it did not have");
}
bool account_retain_fits(const struct MemoryAccount *a, u64 pages) {
    (void)a; (void)pages;
    return !g_no_room || rnd(g_no_room) != 0;
}
static void account_move(struct MemoryAccount *a, u64 pages, bool back) {
    if (!g_tree_locked)                             FAIL("an account is charged without the accounts' lock");
    if (back && a->used[CLASS_RETAIN] < pages)      FAIL("a claim is given back twice");
    a->used[CLASS_RETAIN] += back ? -pages : pages;
}
void account_retain_charge(struct MemoryAccount *a, u64 pages) { account_move(a, pages, false); }
void account_retain_refund(struct MemoryAccount *a, u64 pages) { account_move(a, pages, true); }
void account_retain_refused(struct MemoryAccount *a, struct MemoryAccount *by) {
    (void)a; (void)by;
    g_claims_refused++;
}
void account_count_unpaired(void) { FAIL("a claim is settled that nobody took"); }

// ---- The rest of the kernel -----------------------------------------------------------

u64 __stack_chk_guard = 1;
void extinction(const char *why) { FAIL("extinction: %s", why); }

#define NOT_REACHED(name) void name(void) { FAIL(#name " was called"); }
#ifndef WINDOWS
NOT_REACHED(kobj_dma_pa_at)
NOT_REACHED(kobj_dma_ref)
NOT_REACHED(kobj_dma_retainee)
NOT_REACHED(kobj_dma_unref)
#endif
NOT_REACHED(kobj_mmio_ref)
NOT_REACHED(kobj_mmio_unref)
NOT_REACHED(kobj_pci_bar_mmio)
NOT_REACHED(kobj_pci_ref)
NOT_REACHED(kobj_pci_unref)
NOT_REACHED(kobj_pci_user_range)
#ifndef COMMITS
NOT_REACHED(userland_put_in)
#ifndef REAL_TABLES
bool mmu_user_pte_admits(struct AddrSpace *as, u64 va, bool write, bool exec) { FAIL("no test here commits"); }
u32  mmu_tables_lacking(const struct AddrSpace *as, u64 va, u64 prev)         { FAIL("no test here commits"); }
#endif
#endif

#ifndef REAL_TABLES
#ifndef COMMITS
int mmu_install_user_run(struct AddrSpace *as, bool exempt, u64 vaddr,
                         const paddr_t *pa, u32 n, u32 prot, u32 mair_idx) {
    FAIL("mmu_install_user_run was called");
}
#endif
paddr_t proc_pgtable_create(void)                { return 0x1000; }
void    proc_pgtable_destroy(paddr_t root)       { (void)root; }
#endif
struct MemoryAccount *account_current(void)      { return NULL; }
struct MemoryAccount *account_system_cache(void) { return NULL; }
struct Burrow *vdso_clock_burrow(void)           { return NULL; }
int     addrspace_quiesce_mapped_devices(struct AddrSpace *as) { (void)as; return 0; }
bool    proc_resource_exempt(const struct Proc *p) { (void)p; return false; }
bool proc_shared_map_charge(struct Proc *p, u32 n)   { return addrspace_charge_shared_map(p->as, n, false); }
void proc_shared_map_uncharge(struct Proc *p, u32 n) { addrspace_uncharge_shared_map(p->as, n); }

// The memory account tree and its physical ledger, MM-1: see <thylacine/memaccount.h>.
#include <thylacine/memaccount.h>

#include <thylacine/dtb.h>
#include <thylacine/extinction.h>
#include <thylacine/page.h>
#include <thylacine/poll.h>
#include <thylacine/pressure.h>
#include <thylacine/proc.h>
#include <thylacine/smp.h>
#include <thylacine/spinlock.h>
#include <thylacine/thread.h>

#include "../arch/arm64/timer.h"
#include "../mm/phys.h"
#include "../mm/slub.h"

static u64 g_account_unpaired;
// Sponsored pages outside the capacity pool, which is what separates the two totals.
static u64 g_account_unpooled;
static struct kmem_cache *g_account_cache, *g_watch_cache;
// Section 6's tree lock. A leaf: nothing is allocated, sleeps or takes another lock inside.
static spin_lock_t g_account_tree_lock = SPIN_LOCK_INIT;

// What an account costs its parent, as a thread's slot costs a whole page: a Proc holding
// a table of handles to empty accounts is a bound on the pool and not a hole in it.
#define ACCOUNT_META_PAGES 1u

_Static_assert(ACCOUNT_CLASSES == 4, "the static accounts name every class's limit");
#define ACCOUNT_LIMITS_UNSET \
    { ACCOUNT_LIMIT_NONE, ACCOUNT_LIMIT_NONE, ACCOUNT_LIMIT_NONE, ACCOUNT_LIMIT_NONE }

static struct MemoryAccount g_account_root = {
    .incarnation = 1,
    .parent = NULL,
    .refs = 1,
    .depth = 0,
    .limit = ACCOUNT_LIMITS_UNSET,
};

static struct MemoryAccount g_account_system_cache = {
    .incarnation = 2,
    .parent = &g_account_root,
    .refs = 1,
    .depth = 1,
    .limit = ACCOUNT_LIMITS_UNSET,
};

struct MemoryAccount *account_root(void) { return &g_account_root; }
struct MemoryAccount *account_system_cache(void) { return &g_account_system_cache; }

#ifdef KERNEL_TESTS
// A kernel thread's Proc is kproc, whose account is the root. So a page that one takes for a
// program without naming that program's account passes every limit on it by. The suite's own
// threads, the boot thread and those on its list, take pages for nobody.
static u32 g_account_unnamed;
static void count_unnamed(const struct Thread *t) {
    if (t->proc == kproc() && t->tid != 0 && !test_kthread_is_listed(t))
        __atomic_fetch_add(&g_account_unnamed, 1u, __ATOMIC_RELAXED);
}
u32 account_unnamed_take_for_test(void) {
    return __atomic_exchange_n(&g_account_unnamed, 0u, __ATOMIC_RELAXED);
}
#else
static inline void count_unnamed(const struct Thread *t) { (void)t; }
#endif

struct MemoryAccount *account_current(void) {
    struct Thread *t = current_thread();
    if (!t || !t->proc || !t->proc->account) return &g_account_root;
    count_unnamed(t);
    return t->proc->account;
}

struct MemoryAccount *account_current_or(struct MemoryAccount *behind) {
    const struct Thread *t = current_thread();
    if (t && t->proc != kproc()) return account_current();
    return behind ? behind : &g_account_root;
}

void account_init(void) {
    if (g_account_cache) extinction("account_init called twice");
    g_account_cache = kmem_cache_create("memory_account", sizeof(struct MemoryAccount), 8, 0);
    if (!g_account_cache) extinction("kmem_cache_create(memory_account) returned NULL");
    g_watch_cache = kmem_cache_create("account_watch", sizeof(struct account_watch), 8, 0);
    if (!g_watch_cache) extinction("kmem_cache_create(account_watch) returned NULL");
}

// 1 and 2 are the two static accounts. The counter is 64 bits and only ever rises, so
// no account in a boot's life shares an incarnation with one that came before it.
static u64 g_account_incarnation = 3;

// A payer exempt from the pool's refusal, as in thread_new, is counted and never refused.
static bool account_payer_exempt(void) {
    struct Thread *t = current_thread();
    return t && t->proc && proc_resource_exempt(t->proc);
}

// What a handle keeps of an account costs `payer` a page of CLASS_META, and the pool that page.
static void *meta_new(struct kmem_cache *cache, struct MemoryAccount *payer, bool exempt) {
    if (!account_admit(payer, CLASS_META, ACCOUNT_META_PAGES)) return NULL;
    void *o = NULL;
    if (capacity_charge(ACCOUNT_META_PAGES, exempt)) {
        o = kmem_cache_alloc(cache, KP_ZERO);
        if (!o) capacity_uncharge(ACCOUNT_META_PAGES);
    }
    if (!o) {
        account_refund(payer, CLASS_META, ACCOUNT_META_PAGES);
        account_refused(payer);
    }
    return o;
}

static void meta_free(struct kmem_cache *cache, struct MemoryAccount *payer, void *o) {
    kmem_cache_free(cache, o);
    capacity_uncharge(ACCOUNT_META_PAGES);
    account_refund(payer, CLASS_META, ACCOUNT_META_PAGES);
}

VISIBLE_IF_KERNEL_TESTS
struct MemoryAccount *account_child_as(struct MemoryAccount *parent, bool exempt) {
    if (parent->depth + 1u >= ACCOUNT_MAX_DEPTH) return NULL;
    struct MemoryAccount *a = meta_new(g_account_cache, parent, exempt);
    if (!a) return NULL;
    a->incarnation = __atomic_fetch_add(&g_account_incarnation, 1u, __ATOMIC_RELAXED);
    a->parent = parent;
    a->refs = 1;
    a->depth = parent->depth + 1u;
    for (unsigned cls = 0; cls < ACCOUNT_CLASSES; cls++)
        a->limit[cls] = ACCOUNT_LIMIT_NONE;
    account_ref(parent);
    return a;
}

struct MemoryAccount *account_child(struct MemoryAccount *parent) {
    return account_child_as(parent, account_payer_exempt());
}

struct account_watch *account_watch_new(struct MemoryAccount *a) {
    struct account_watch *w = meta_new(g_watch_cache, a, account_payer_exempt());
    if (!w) return NULL;
    account_ref(a);
    w->account = a;
    w->refs = 1;
    return w;
}

void account_watch_ref(struct account_watch *w) {
    if (__atomic_fetch_add(&w->refs, 1u, __ATOMIC_RELAXED) == 0u)
        extinction("account_watch_ref of a dead watch");
}

void account_watch_unref(struct account_watch *w) {
    u32 was = __atomic_fetch_sub(&w->refs, 1u, __ATOMIC_ACQ_REL);
    if (was == 0u) extinction("account_watch_unref of a dead watch");
    if (was != 1u) return;
    struct MemoryAccount *a = w->account;
    meta_free(g_watch_cache, a, w);
    account_unref(a);
}

bool account_within(const struct MemoryAccount *a, const struct MemoryAccount *top) {
    while (a->depth > top->depth) a = a->parent;
    return a == top;
}

void account_ref(struct MemoryAccount *a) {
    if (__atomic_fetch_add(&a->refs, 1u, __ATOMIC_RELAXED) == 0u)
        extinction("account_ref of a dead account");
}

// A loop, so a chain of last references costs no stack. The static two start with a
// reference nothing drops, so neither reaches the free. A last reference can be a block's,
// so this runs wherever free_pages does, and the slab's lock and the pool's are leaves there.
void account_unref(struct MemoryAccount *a) {
    while (a) {
        u32 was = __atomic_fetch_sub(&a->refs, 1u, __ATOMIC_ACQ_REL);
        if (was == 0u) extinction("account_unref of a dead account");
        if (was != 1u) return;
        struct MemoryAccount *parent = a->parent;
        for (unsigned cls = 0; cls < ACCOUNT_CLASSES; cls++) {
            if (__atomic_load_n(&a->used[cls], __ATOMIC_RELAXED) != 0u || a->reserved[cls] != 0u)
                __atomic_fetch_add(&g_account_unpaired, 1u, __ATOMIC_RELAXED);
        }
        // A slot's record holds a reference, so slots still counted here were never refunded.
        if (__atomic_load_n(&a->fids, __ATOMIC_RELAXED) != 0u)
            __atomic_fetch_add(&g_account_unpaired, 1u, __ATOMIC_RELAXED);
        meta_free(g_account_cache, parent, a);
        a = parent;
    }
}

// account_charge, for a caller that may hold the tree lock and delivers what is to be told once
// it has dropped it.
static void charge(struct MemoryAccount *a, unsigned cls, u64 pages) {
    for (; a; a = a->parent)
        pressure_rose(&a->pressure[cls], __atomic_add_fetch(&a->used[cls], pages, __ATOMIC_SEQ_CST));
}

void account_charge(struct MemoryAccount *a, unsigned cls, u64 pages) {
    charge(a, cls, pages);
    pressure_deliver();
}

// `a` has been refused something; pressure_deliver is still owed. Counted before it is told, so
// whoever the teller wakes for it finds it.
static void refused(struct MemoryAccount *a) {
    __atomic_fetch_add(&a->refused, 1u, __ATOMIC_SEQ_CST);
    pressure_tell();
}

void account_refused(struct MemoryAccount *a) {
    if (!a) return;
    refused(a);
    pressure_deliver();
}

void account_refund(struct MemoryAccount *a, unsigned cls, u64 pages) {
    for (; a; a = a->parent) {
        u64 cur = __atomic_load_n(&a->used[cls], __ATOMIC_RELAXED);
        do {
            if (cur < pages) {
                __atomic_fetch_add(&g_account_unpaired, 1u, __ATOMIC_RELAXED);
                pressure_deliver();
                return;
            }
        } while (!__atomic_compare_exchange_n(&a->used[cls], &cur, cur - pages, true,
                                              __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
        pressure_fell(&a->pressure[cls], cur - pages);
    }
    pressure_deliver();
}

void account_fid_charge(struct MemoryAccount *a) {
    for (; a; a = a->parent)
        __atomic_fetch_add(&a->fids, 1u, __ATOMIC_RELAXED);
}

// account_refund's rule: a parent's count covers its child's, so one past zero is counted
// and goes no further up.
void account_fid_refund(struct MemoryAccount *a) {
    for (; a; a = a->parent) {
        u64 cur = __atomic_load_n(&a->fids, __ATOMIC_RELAXED);
        do {
            if (cur == 0u) {
                __atomic_fetch_add(&g_account_unpaired, 1u, __ATOMIC_RELAXED);
                return;
            }
        } while (!__atomic_compare_exchange_n(&a->fids, &cur, cur - 1u, true,
                                              __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    }
}

VISIBLE_IF_KERNEL_TESTS
u64 account_used(const struct MemoryAccount *a, unsigned cls) {
    return __atomic_load_n(&a->used[cls], __ATOMIC_RELAXED);
}

// Section 4's unconfined default: a RAM class may reach the pool, and nothing bounds
// device storage here.
static u64 class_limit_bytes(unsigned cls) {
    if (cls == CLASS_DEVICE) return ~0ull;
    return (u64)capacity_pool_pages() << PAGE_SHIFT;
}

// Pages on the ledger that the pool did not pay for.
VISIBLE_IF_KERNEL_TESTS
u64 account_unpooled(void) { return __atomic_load_n(&g_account_unpooled, __ATOMIC_RELAXED); }

// The caller holds the tree lock.
static u64 own_limit(const struct MemoryAccount *a, unsigned cls) {
    return a->limit[cls] == ACCOUNT_LIMIT_NONE ? class_limit_bytes(cls) : a->limit[cls];
}

// The level of the limit on `a` in `cls`, judged afresh. The caller holds the tree lock. A level
// with no limit has nothing to judge.
static void judge(struct MemoryAccount *a, unsigned cls) {
    if (a->limit[cls] == ACCOUNT_LIMIT_NONE) return;
    pressure_judge(&a->pressure[cls], a->limit[cls] >> PAGE_SHIFT, a->reserved[cls], &a->used[cls]);
}

static void judge_pool(void) {
    pressure_judge(capacity_pressure(), capacity_pool_pages(), 0u, capacity_pool_count());
}

// The nearest limit on `a` or above it, or the root. The caller holds the tree lock.
static struct MemoryAccount *nearest(struct MemoryAccount *a, unsigned cls) {
    while (a->limit[cls] == ACCOUNT_LIMIT_NONE && a->parent)
        a = a->parent;
    return a;
}

// Whether what is read for `cls` at `up`, its nearest limit, reaches the pool. Device storage has
// none, so leaving that class open reads nothing of the machine's RAM.
static bool reaches_pool(const struct MemoryAccount *up, unsigned cls) {
    return up->limit[cls] == ACCOUNT_LIMIT_NONE && cls != CLASS_DEVICE;
}

// Which levels a look of an account's has read, eight bits a class: how deep its nearest limit is,
// which names one ancestor, and whether it reaches the pool.
static u64 read_at(const struct MemoryAccount *up, unsigned cls) {
    return (((u64)up->depth << 1) | (reaches_pool(up, cls) ? 1u : 0u)) << (8u * cls);
}
_Static_assert(ACCOUNT_CLASSES <= 8 && ACCOUNT_MAX_DEPTH <= 128u, "a look's reads fit in 64 bits");

static u64 changes(const struct pressure *p) { return __atomic_load_n(&p->gen, __ATOMIC_SEQ_CST); }

// A charge that takes no lock looks for a limit and charges with its CPU's count odd and with
// preemption off, so it is over in a moment. Whoever is about to set a limit announces that first
// (`bounded`), which sends every later charge to the lock, and then waits for the ones that looked
// before. So no charge is on its way when the limit comes, and none has to be taken back.
static struct { _Alignas(64) u32 n; } g_admitting[DTB_MAX_CPUS];
#ifdef KERNEL_TESTS
static u32 g_limit_waits;
u32 account_limit_waits_for_test(void) { return __atomic_load_n(&g_limit_waits, __ATOMIC_ACQUIRE); }
bool account_announced_for_test(const struct MemoryAccount *a, unsigned cls) {
    return (__atomic_load_n(&a->bounded, __ATOMIC_ACQUIRE) >> cls) & 1u;
}
#endif

static void await_admitting(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);        // the announcement before these looks
    for (u32 cpu = 0; cpu < DTB_MAX_CPUS; cpu++) {
        u32 n = __atomic_load_n(&g_admitting[cpu].n, __ATOMIC_ACQUIRE);
        while ((n & 1u) && __atomic_load_n(&g_admitting[cpu].n, __ATOMIC_ACQUIRE) == n)
            __asm__ __volatile__("yield" ::: "memory");
    }
#ifdef KERNEL_TESTS
    __atomic_fetch_add(&g_limit_waits, 1u, __ATOMIC_RELEASE);
#endif
}

static u32 limited_classes(const u64 limit[ACCOUNT_CLASSES]) {
    u32 classes = 0;
    for (unsigned cls = 0; cls < ACCOUNT_CLASSES; cls++)
        if (limit[cls] != ACCOUNT_LIMIT_NONE) classes |= 1u << cls;
    return classes;
}

// Under the tree lock. Whoever waits on an announcement that this takes away makes it again.
static void announce(struct MemoryAccount *a, u32 classes) {
    if (a->bounded & ~classes) a->withdrawn++;
    __atomic_store_n(&a->bounded, classes, __ATOMIC_RELAXED);
}

// Every class against every ancestor under one hold with the store, so an ancestor lowered at the
// same moment is ordered with this: before it, this answer sees the lowered ceiling, and after
// it, the lowering leaves a child above its parent, so a refusal has to read every ancestor.
static bool below_ceilings(const struct MemoryAccount *a, const u64 want[ACCOUNT_CLASSES]) {
    for (unsigned cls = 0; cls < ACCOUNT_CLASSES; cls++) {
        if (want[cls] == ACCOUNT_LIMIT_NONE) continue;
        for (const struct MemoryAccount *up = a->parent; up; up = up->parent)
            if (want[cls] > own_limit(up, cls)) return false;
    }
    return true;
}

int account_set_limits(struct MemoryAccount *a, const u64 limit[ACCOUNT_CLASSES]) {
    u64 want[ACCOUNT_CLASSES];
    for (unsigned cls = 0; cls < ACCOUNT_CLASSES; cls++) {
        want[cls] = limit[cls] == ACCOUNT_LIMIT_NONE ? ACCOUNT_LIMIT_NONE
                                                     : limit[cls] & ~(u64)(PAGE_SIZE - 1u);
    }
    bool waited = false;
    u32 withdrawn = 0;
    irq_state_t s = account_tree_lock();
    for (;;) {
        if (!below_ceilings(a, want)) {
            announce(a, limited_classes(a->limit));
            account_tree_unlock(s);
            return -1;
        }
        u32 first = limited_classes(want) & ~limited_classes(a->limit);
        if (!first || (waited && a->withdrawn == withdrawn)) break;
        announce(a, a->bounded | first);
        withdrawn = a->withdrawn;
        account_tree_unlock(s);
        await_admitting();
        waited = true;
        s = account_tree_lock();
    }
    announce(a, limited_classes(want));
    for (unsigned cls = 0; cls < ACCOUNT_CLASSES; cls++) {
        bool had = a->limit[cls] != ACCOUNT_LIMIT_NONE, has = want[cls] != ACCOUNT_LIMIT_NONE;
        // Whoever reads this level reads less far from now on, or further.
        if (had != has) pressure_bump(&a->pressure[cls]);
        if (had && !has) pressure_clear(&a->pressure[cls]);
        a->limit[cls] = want[cls];
        judge(a, cls);
    }
    account_tree_unlock(s);
    return 0;
}

// The tightest of what bounds an account, for section 8: the highest level, and among equals the
// least room. `each` is the room of every class.
struct tightest {
    u64 each[ACCOUNT_CLASSES];      // bytes
    u32 level;
    u32 cls;
    u64 room;       // bytes
    u64 target;     // bytes
};

static void tighten(struct tightest *t, u32 cls, u32 level, u64 room, u64 target) {
    if (level < t->level || (level == t->level && room >= t->room)) return;
    t->level = level;
    t->cls = cls;
    t->room = room;
    t->target = target;
}

// Each class reads up to its nearest limit and no further, so an account with limits of its own
// sees its own figures and not the machine's; the figure can then overstate the room, and a
// refusal is what tells the truth. A level this crosses has no limit, so it has the default
// ceiling and counts no more than the level above it: the level this stops at is the tightest of
// them. The caller holds the tree lock.
//
// Returns the generation, which is `a`'s own count of the looks that found something changed. Each of
// the counters that a look adds up only rises, so with the same ones read an equal sum is an equal
// every one of them: what an earlier look has found cannot come back. It is never 0, for the first
// look finds something: `reads` is 0 for the root alone, with a limit on each class of RAM, and each
// of those was counted as it came.
static u64 look(struct MemoryAccount *a, struct tightest *t) {
    *t = (struct tightest){ .cls = CLASS_ALLOC, .room = ~0ull };
    u64 reads = 0u, heard = 0u;
    bool reads_pool = false;
    for (unsigned cls = 0; cls < ACCOUNT_CLASSES; cls++) {
        struct MemoryAccount *up = nearest(a, cls);
        judge(up, cls);
        reads |= read_at(up, cls);
        heard += changes(&up->pressure[cls]);       // after the judgement, which can raise it
        u64 limit = own_limit(up, cls), pages = account_used(up, cls) + up->reserved[cls];
        // With no limit it is the pool that bounds, and a driver's DMA is on the ledger and not in the pool.
        if (cls == CLASS_ALLOC && reaches_pool(up, cls)) {
            const u64 unpooled = account_unpooled();
            pages = pages > unpooled ? pages - unpooled : 0u;
        }
        u64 used = pages << PAGE_SHIFT, room = limit > used ? limit - used : 0u;
        u32 level = up->pressure[cls].level;
        t->each[cls] = room;
        tighten(t, cls, level, room,
                level == ACCOUNT_NORMAL ? 0u : pressure_excess(limit >> PAGE_SHIFT, pages) << PAGE_SHIFT);
        if (reaches_pool(up, cls)) reads_pool = true;
    }
    if (reads_pool) {
        judge_pool();
        u64 pool = capacity_pool_pages(), charged = capacity_pool_charged();
        u32 level = capacity_pressure()->level;
        const u64 left = (pool > charged ? pool - charged : 0u) << PAGE_SHIFT;
        for (unsigned cls = 0; cls < ACCOUNT_CLASSES; cls++)
            if ((reads >> (8u * cls)) & 1u && t->each[cls] > left) t->each[cls] = left;
        tighten(t, CLASS_ALLOC, level, left,
                level == ACCOUNT_NORMAL ? 0u : pressure_excess(pool, charged) << PAGE_SHIFT);
        heard += changes(capacity_pressure());
    }
    heard += __atomic_load_n(&a->refused, __ATOMIC_SEQ_CST);
    if (heard != a->heard || reads != a->reads) {
        a->heard = heard;
        a->reads = reads;
        a->generation++;
    }
    return a->generation;
}

// Field by field: the tree has no memset for the compiler to call on a large aggregate.
static void fill(struct MemoryAccount *a, struct account_query *q, struct tightest *t) {
    q->h.version = ACCOUNT_VERSION;
    q->h.size = (u32)sizeof(*q);
    q->h.flags = 0u;
    q->h.pad = 0u;
    q->h.incarnation = a->incarnation;
    q->retained_after_exit = 0u;
    q->awaiting_device = 0u;
    irq_state_t s = spin_lock_irqsave(&g_account_tree_lock);
    q->generation = look(a, t);
    for (unsigned cls = 0; cls < ACCOUNT_CLASSES; cls++) {
        q->c[cls].used = account_used(a, cls) << PAGE_SHIFT;
        q->c[cls].reserved = a->reserved[cls] << PAGE_SHIFT;
        q->c[cls].limit = own_limit(nearest(a, cls), cls);
    }
    account_tree_unlock(s);
    q->level = t->level;
    q->limiting = t->cls;
    q->headroom = t->room;
    q->reclaim_target = t->target;
}

void account_query_fill(struct MemoryAccount *a, struct account_query *q) {
    struct tightest t;
    fill(a, q, &t);
}

void account_seen(struct account_reader *r, u64 generation) {
    __atomic_store_n(&r->seen_at, timer_now_ns(), __ATOMIC_RELAXED);
    __atomic_store_n(&r->seen, generation, __ATOMIC_RELAXED);
}

short account_poll(struct MemoryAccount *a, const struct account_reader *r, short events,
                   struct poll_waiter *pw) {
    if (!(events & POLLIN)) return 0;
    if (pw) pressure_watch(pw);
    struct tightest t;
    irq_state_t s = spin_lock_irqsave(&g_account_tree_lock);
    u64 generation = look(a, &t);
    account_tree_unlock(s);
    if (generation == __atomic_load_n(&r->seen, __ATOMIC_RELAXED)) return 0;
    // What is unread waits until the last read is as old as the teller's rest is long. A program
    // that is refused without end would otherwise keep whoever watches it from ever sleeping.
    u64 seen_at = __atomic_load_n(&r->seen_at, __ATOMIC_RELAXED), due = seen_at + PRESSURE_WALK_GAP_NS;
    if (timer_now_ns() >= due) return POLLIN;
    poll_waiter_due(pw, due);
    return 0;
}

static void fill2(struct MemoryAccount *a, struct account_query2 *q, struct tightest *t) {
    fill(a, &q->q, t);
    q->q.h.version = ACCOUNT_QUERY_VERSION2;
    q->q.h.size = (u32)sizeof(*q);
    q->fids.used = __atomic_load_n(&a->fids, __ATOMIC_RELAXED);
    q->fids.reserved = 0u;
    q->fids.limit = ACCOUNT_LIMIT_NONE;
}

void account_query2_fill(struct MemoryAccount *a, struct account_query2 *q) {
    struct tightest t;
    fill2(a, q, &t);
}

void account_query3_fill(struct MemoryAccount *a, struct account_query3 *q) {
    struct tightest t;
    fill2(a, &q->q, &t);
    q->q.q.h.version = ACCOUNT_QUERY_VERSION3;
    q->q.q.h.size = (u32)sizeof(*q);
    for (unsigned cls = 0; cls < ACCOUNT_CLASSES; cls++) q->room[cls] = t.each[cls];
}

// A caller that knows only version 1 sends 168 bytes and is answered in 168, so a new
// version never writes past a record its caller sized.
u32 account_record_version(u64 op, u64 size) {
    switch (op) {
    case ACCOUNT_QUERY:
        if (size == sizeof(struct account_query)) return ACCOUNT_VERSION;
        if (size == sizeof(struct account_query2)) return ACCOUNT_QUERY_VERSION2;
        if (size == sizeof(struct account_query3)) return ACCOUNT_QUERY_VERSION3;
        return 0u;
    case ACCOUNT_CHILD:
        return size == sizeof(struct account_child_rec) ? ACCOUNT_VERSION : 0u;
    case ACCOUNT_SET_LIMITS:
        return size == sizeof(struct account_limits_rec) ? ACCOUNT_VERSION : 0u;
    case VOUCHER_CREATE:
    case VOUCHER_CLOSE:
        return size == sizeof(struct account_voucher_rec) ? ACCOUNT_VERSION : 0u;
    case ALLOCATE_FUNDED:
        return size == sizeof(struct account_fund_rec) ? ACCOUNT_VERSION : 0u;
    case ACCOUNT_WATCH:
        return size == sizeof(struct account_watch_rec) ? ACCOUNT_VERSION : 0u;
    default:
        return 0u;
    }
}

bool account_rec_hdr_ok(u64 op, u64 rec_size, const struct account_rec_hdr *h) {
    u32 version = account_record_version(op, rec_size);
    return version != 0u && h->version == version && h->size == rec_size &&
           h->flags == 0u && h->pad == 0u;
}

irq_state_t account_tree_lock(void) { return spin_lock_irqsave(&g_account_tree_lock); }
void account_tree_unlock(irq_state_t irq) {
    spin_unlock_irqrestore(&g_account_tree_lock, irq);
    pressure_deliver();
}

// Whether `a`, which counts `taken` pages, may count `pages` more; under the tree lock. Only a
// limit that somebody set is asked. An unset one is more than there is and not the pool's size:
// `used` has the device blocks that never came out of the pool, so at that size it would refuse
// for memory the pool still has, and the TCB for the reserve that is kept for it.
static bool limit_fits(const struct MemoryAccount *a, unsigned cls, u64 taken, u64 pages) {
    u64 limit = a->limit[cls] >> PAGE_SHIFT;
    return taken <= limit && pages <= limit - taken;
}

bool account_retain_fits(const struct MemoryAccount *a, u64 pages) {
    return limit_fits(a, CLASS_RETAIN, account_used(a, CLASS_RETAIN), pages);
}

void account_retain_charge(struct MemoryAccount *a, u64 pages) {
    pressure_rose(&a->pressure[CLASS_RETAIN],
                  __atomic_add_fetch(&a->used[CLASS_RETAIN], pages, __ATOMIC_SEQ_CST));
}

void account_retain_refund(struct MemoryAccount *a, u64 pages) {
    if (__atomic_load_n(&a->used[CLASS_RETAIN], __ATOMIC_RELAXED) < pages)
        account_count_unpaired();
    else
        pressure_fell(&a->pressure[CLASS_RETAIN],
                      __atomic_sub_fetch(&a->used[CLASS_RETAIN], pages, __ATOMIC_SEQ_CST));
}

// The limit at `by`, on `a` or above it, has refused `a`. Whoever reads that limit hears of it, and
// `a` does whether it reads that one or a nearer one. The caller holds the tree lock.
static void limit_refused(struct MemoryAccount *a, struct MemoryAccount *by, unsigned cls) {
    pressure_bump(&by->pressure[cls]);
    refused(a);
}

void account_retain_refused(struct MemoryAccount *a, struct MemoryAccount *by) {
    limit_refused(a, by, CLASS_RETAIN);
}

// The first account, `a` or above it, whose limit has no room for `pages` beside what is used and
// set aside there. The caller holds the tree lock.
static struct MemoryAccount *chain_full_at(struct MemoryAccount *a, unsigned cls, u64 pages) {
    while (a && limit_fits(a, cls, account_used(a, cls) + a->reserved[cls], pages)) a = a->parent;
    return a;
}

// Whether there is none. One is told of as refusing. The caller holds the tree lock.
static bool chain_fits(struct MemoryAccount *a, unsigned cls, u64 pages) {
    struct MemoryAccount *full = chain_full_at(a, cls, pages);
    if (full) limit_refused(a, full, cls);
    return !full;
}

bool account_limited(const struct MemoryAccount *a, unsigned cls) {
    for (; a; a = a->parent)
        if (__atomic_load_n(&a->bounded, __ATOMIC_RELAXED) & (1u << cls)) return true;
    return false;
}

#ifdef KERNEL_TESTS
static void (*g_admit_hook)(struct MemoryAccount *a);
static struct MemoryAccount *g_admit_hook_a;
void account_admit_hook_for_test(struct MemoryAccount *a, void (*fn)(struct MemoryAccount *a)) {
    __atomic_store_n(&g_admit_hook, fn, __ATOMIC_RELAXED);
    __atomic_store_n(&g_admit_hook_a, fn ? a : NULL, __ATOMIC_RELEASE);
}
// Between a look that found no limit and its charge, once.
static void admit_test_window(struct MemoryAccount *a) {
    struct MemoryAccount *want = a;
    if (!a || !__atomic_compare_exchange_n(&g_admit_hook_a, &want, NULL, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    void (*fn)(struct MemoryAccount *) = __atomic_load_n(&g_admit_hook, __ATOMIC_RELAXED);
    fn(a);
}
#else
static inline void admit_test_window(const struct MemoryAccount *a) { (void)a; }
#endif

// See g_admitting.
bool account_admit_unlimited(struct MemoryAccount *a, unsigned cls, u64 pages) {
    spin_preempt_inc();
    u32 *n = &g_admitting[smp_cpu_idx_self()].n;
    __atomic_store_n(n, *n + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);        // the count before the look
    bool unlimited = !account_limited(a, cls);
    if (unlimited) {
        admit_test_window(a);
        charge(a, cls, pages);
    }
    __atomic_store_n(n, *n + 1u, __ATOMIC_RELEASE); // the charge before the count
    spin_preempt_dec();
    // Where no limit is no level can change: what this delivers another has told.
    if (unlimited) pressure_deliver();
    return unlimited;
}

// Every charge of a chain with a limit is made under the tree lock, with the question, so two
// cannot both take the last room. A refund takes no lock and can only make room.
static bool admit(struct MemoryAccount *a, unsigned cls, u64 pages, bool quiet) {
    if (account_admit_unlimited(a, cls, pages)) return true;
    irq_state_t s = account_tree_lock();
    bool room = quiet ? !chain_full_at(a, cls, pages) : chain_fits(a, cls, pages);
    if (room) charge(a, cls, pages);
    account_tree_unlock(s);
    return room;
}

bool account_admit(struct MemoryAccount *a, unsigned cls, u64 pages) {
    return admit(a, cls, pages, false);
}

bool account_admit_quiet(struct MemoryAccount *a, unsigned cls, u64 pages) {
    return admit(a, cls, pages, true);
}

bool account_has_room(struct MemoryAccount *a, unsigned cls, u64 pages) {
    if (!account_limited(a, cls)) return true;
    irq_state_t s = account_tree_lock();
    const bool room = chain_fits(a, cls, pages);
    account_tree_unlock(s);
    return room;
}

// After what is set aside on `a` and above it has changed. The caller holds the tree lock.
static void judge_chain(struct MemoryAccount *a, unsigned cls) {
    for (; a; a = a->parent)
        judge(a, cls);
}

// The caller holds the tree lock, and judges the chain when all that it moves has been moved.
static void unreserve(struct MemoryAccount *a, unsigned cls, u64 pages) {
    for (; a; a = a->parent) {
        if (a->reserved[cls] < pages) {
            account_count_unpaired();
            return;
        }
        a->reserved[cls] -= pages;
    }
}

bool account_reserve(struct MemoryAccount *a, unsigned cls, u64 pages, bool exempt) {
    irq_state_t s = account_tree_lock();
    bool room = chain_fits(a, cls, pages);
    for (struct MemoryAccount *up = a; up && room; up = up->parent)
        up->reserved[cls] += pages;
    if (room) judge_chain(a, cls);
    account_tree_unlock(s);
    // The pool last and with no lock held: a charge that finds it full reclaims first, which a
    // request past somebody's limit should not set off. More than the whole pool is nobody's.
    if (!room || cls != CLASS_ALLOC) return room;
    if (pages <= capacity_pool_pages() &&
        (exempt ? capacity_charge((u32)pages, true) : capacity_charge_in_turns((u32)pages))) return true;
    s = account_tree_lock();
    unreserve(a, cls, pages);
    judge_chain(a, cls);
    account_tree_unlock(s);
    if (pages <= capacity_pool_pages()) account_refused(a);
    return false;
}

void account_unreserve(struct MemoryAccount *a, unsigned cls, u64 pages) {
    irq_state_t s = account_tree_lock();
    unreserve(a, cls, pages);
    judge_chain(a, cls);
    account_tree_unlock(s);
    if (cls == CLASS_ALLOC) capacity_uncharge((u32)pages);
}

void account_count_unpaired(void) {
    __atomic_fetch_add(&g_account_unpaired, 1u, __ATOMIC_RELAXED);
}

u64 account_unpaired(void) {
    return __atomic_load_n(&g_account_unpaired, __ATOMIC_RELAXED);
}

#ifdef KERNEL_TESTS
u64 account_reserved_for_test(const struct MemoryAccount *a, unsigned cls) {
    irq_state_t s = account_tree_lock();
    u64 pages = a->reserved[cls];
    account_tree_unlock(s);
    return pages;
}
void account_unpool_for_test(s64 pages) {
    __atomic_fetch_add(&g_account_unpooled, (u64)pages, __ATOMIC_RELAXED);
}
void account_unpaired_rewind_for_test(u64 count) {
    __atomic_store_n(&g_account_unpaired, count, __ATOMIC_RELAXED);
}
#endif

// The figures are read a moment apart, so a DMA block landing between them can make
// unpooled the larger of the two for this one reading.
u64 account_pool_share(void) {
    u64 alloc = account_used(&g_account_root, CLASS_ALLOC);
    u64 unpooled = account_unpooled();
    irq_state_t s = account_tree_lock();
    u64 reserved = g_account_root.reserved[CLASS_ALLOC];
    account_tree_unlock(s);
    return (alloc > unpooled ? alloc - unpooled : 0u) + reserved +
           account_used(&g_account_root, CLASS_META) + capacity_pool_aside();
}

// The block's record, once its pages are on the account.
static void sponsor_mark(struct page *head, struct MemoryAccount *a, u64 pages) {
    account_ref(a);
    if (!(head->flags & PG_USER))
        __atomic_fetch_add(&g_account_unpooled, pages, __ATOMIC_RELAXED);
    head->holder.sponsor = a;
    head->flags |= PG_SPONSORED;
}

void account_sponsor_admitted(struct page *head, struct MemoryAccount *a) {
    sponsor_mark(head, a, 1ull << head->order);
}

void account_sponsor_reserved(struct page *head, struct MemoryAccount *a) {
    u64 pages = 1ull << head->order;
    irq_state_t s = account_tree_lock();
    unreserve(a, CLASS_ALLOC, pages);
    charge(a, CLASS_ALLOC, pages);
    judge_chain(a, CLASS_ALLOC);
    account_tree_unlock(s);
    head->flags |= PG_USER;
    sponsor_mark(head, a, pages);
}

void account_block_pooled_locked(struct page *head) {
    __atomic_fetch_sub(&g_account_unpooled, 1ull << head->order, __ATOMIC_RELAXED);
    head->flags |= PG_USER;
}

// The caller's order is only compared. The block's own is what was charged, and the pool
// refunds the caller's, so a wrong order leaves the two totals apart as well as counted.
void account_release_block(struct page *head, unsigned order) {
    struct MemoryAccount *a = head->holder.sponsor;
    u64 pages = 1ull << head->order;
    if (order != head->order)
        __atomic_fetch_add(&g_account_unpaired, 1u, __ATOMIC_RELAXED);
    head->holder.sponsor = NULL;
    head->flags &= ~PG_SPONSORED;
    if (!(head->flags & PG_USER))
        __atomic_fetch_sub(&g_account_unpooled, pages, __ATOMIC_RELAXED);
    account_refund(a, CLASS_ALLOC, pages);
    account_unref(a);
}

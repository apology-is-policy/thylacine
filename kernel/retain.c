// Retention claims, MM-2a: see <thylacine/retain.h>.
#include <thylacine/retain.h>

#include <thylacine/extinction.h>
#include <thylacine/memaccount.h>
#include <thylacine/sched.h>
#include <thylacine/spinlock.h>
#include <thylacine/thread.h>

#include "../mm/slub.h"

// The memberships are guarded by the account tree lock.
struct retain_member {
    struct retain_member *next;
    struct retain_member **link;    // what points at this one
    struct MemoryAccount *account;  // holds a reference
    u64 claims;                     // by this account and its descendants; never 0 in a list
};

struct retain_unit {
    u64 refs;                       // the object's, one per membership, one per named claim
    u64 pages;                      // what each account in `members` was charged; fixed
    struct retain_member *members;
};

struct retain_hold {
    struct retain_claim claim;      // named from birth
    u32 refs;                       // 0 in a list: owed
    struct retain_hold *next;       // once it is owed
};

static struct kmem_cache *g_unit_cache;
static struct kmem_cache *g_member_cache;
static struct kmem_cache *g_hold_cache;
#ifdef KERNEL_TESTS
static u64 g_refused;
static u64 g_units_live, g_members_live, g_holds_live;
#define LIVE(counter, d) __atomic_fetch_add(&(counter), (u64)(d), __ATOMIC_RELAXED)
static u64 g_walked;                // memberships that one thread's claims have looked at
static struct Thread *g_walker;
#define WALKED() do { if (g_walker == current_thread()) g_walked++; } while (0)
static u64 (*g_watched)(void);      // read at each refund by one thread
static struct Thread *g_watcher;
static u64 g_seen;
static void refunded(void) {
    if (!g_watched || g_watcher != current_thread()) return;
    u64 now = g_watched();
    if (g_seen == RETAIN_NO_REFUND || now > g_seen) g_seen = now;
}
#define REFUNDED() refunded()
#else
#define REFUNDED() ((void)0)
#define LIVE(counter, d) ((void)0)
#define WALKED() ((void)0)
#endif

void retain_init(void) {
    if (g_unit_cache) extinction("retain_init called twice");
    g_unit_cache = kmem_cache_create("retain_unit", sizeof(struct retain_unit), 8, 0);
    g_member_cache = kmem_cache_create("retain_member", sizeof(struct retain_member), 8, 0);
    g_hold_cache = kmem_cache_create("retain_hold", sizeof(struct retain_hold), 8, 0);
    if (!g_unit_cache || !g_member_cache || !g_hold_cache)
        extinction("kmem_cache_create(retain) returned NULL");
}

static void unit_free(struct retain_unit *u) {
    if (!u) return;
    kmem_cache_free(g_unit_cache, u);
    LIVE(g_units_live, -1);
}

static void unit_unref(struct retain_unit *u, u64 n) {
    u64 was = __atomic_fetch_sub(&u->refs, n, __ATOMIC_ACQ_REL);
    if (was < n) extinction("retain: a unit has lost more references than it had");
    if (was == n) unit_free(u);
}

static void members_free(struct retain_member *m) {
    while (m) {
        struct retain_member *next = m->next;
        // A spare has no account. The last reference to one can free it, which takes the
        // slab's and the pool's locks, so never under the tree lock.
        if (m->account) account_unref(m->account);
        kmem_cache_free(g_member_cache, m);
        LIVE(g_members_live, -1);
        m = next;
    }
}

bool retain_prepare(struct retain_spares *s, const struct MemoryAccount *a) {
    s->members = NULL;
    s->unit = kmem_cache_alloc(g_unit_cache, KP_ZERO);
    if (!s->unit) return false;
    LIVE(g_units_live, 1);
    for (u32 level = 0; level <= a->depth; level++) {
        struct retain_member *m = kmem_cache_alloc(g_member_cache, KP_ZERO);
        if (!m) {
            retain_spares_free(s);
            return false;
        }
        LIVE(g_members_live, 1);
        m->next = s->members;
        s->members = m;
    }
    return true;
}

void retain_spares_free(struct retain_spares *s) {
    unit_free(s->unit);
    members_free(s->members);
    s->unit = NULL;
    s->members = NULL;
}

// The memberships of a and of everything above it, by depth; NULL where there is none. One
// walk of the list, which has an entry for each account of each holder's chain.
static void chain_find(const struct retain_unit *u, const struct MemoryAccount *a,
                       struct retain_member *at[ACCOUNT_MAX_DEPTH]) {
    const struct MemoryAccount *chain[ACCOUNT_MAX_DEPTH];
    for (const struct MemoryAccount *up = a; up; up = up->parent) {
        chain[up->depth] = up;
        at[up->depth]    = NULL;
    }
    u32 left = a->depth + 1u;
    for (struct retain_member *m = u->members; m && left; m = m->next) {
        WALKED();
        u32 depth = m->account->depth;
        if (depth > a->depth || chain[depth] != m->account) continue;
        at[depth] = m;
        left--;
    }
}

// Whether each account that a claim by `a` would charge has room, under the tree lock. One with
// a membership is not asked: the claim costs it nothing, however far past its limit it stands.
// Returns the account that has no room, or NULL.
static struct MemoryAccount *chain_full(struct retain_member *const at[ACCOUNT_MAX_DEPTH],
                                        struct MemoryAccount *a, u64 pages) {
    for (; a; a = a->parent)
        if (!at[a->depth] && !account_retain_fits(a, pages)) return a;
    return NULL;
}

// One more claim on u for a and everything above it, under the tree lock. False, with nothing
// changed, past a limit.
static bool unit_claim(struct retain_unit *u, struct MemoryAccount *a, struct retain_spares *s) {
    struct retain_member *at[ACCOUNT_MAX_DEPTH];
    chain_find(u, a, at);
    struct MemoryAccount *full = chain_full(at, a, u->pages);
    if (full) {
        account_retain_refused(a, full);
#ifdef KERNEL_TESTS
        g_refused++;
#endif
        return false;
    }
    for (struct MemoryAccount *up = a; up; up = up->parent) {
        struct retain_member *m = at[up->depth];
        if (!m) {
            m = s->members;
            if (!m) extinction("retain: a claim without spares");
            s->members = m->next;
            account_ref(up);
            m->account = up;
            m->link = &u->members;
            m->next = u->members;
            if (m->next) m->next->link = &m->next;
            u->members = m;
            __atomic_fetch_add(&u->refs, 1u, __ATOMIC_RELAXED);
            account_retain_charge(up, u->pages);
        }
        m->claims++;
    }
    return true;
}

bool retain_take(struct retainee r, struct MemoryAccount *a, struct retain_spares *s) {
    if (r.pages == 0u) extinction("retain_take of an object that keeps nothing");
    irq_state_t irq = account_tree_lock();
    struct retain_unit *u = *r.slot;
    if (!u) {
        u = s->unit;
        if (!u) extinction("retain_take without spares");
        u->refs = 1u;
        u->pages = r.pages;
    } else if (u->pages != r.pages) {
        extinction("retain: memory with claims on it has changed its size");
    }
    bool ok = unit_claim(u, a, s);
    if (ok && u == s->unit) {
        s->unit = NULL;
        __atomic_store_n(r.slot, u, __ATOMIC_RELEASE);
    }
    account_tree_unlock(irq);
    return ok;
}

bool retain_fits(struct retainee r, struct MemoryAccount *a) {
    if (r.pages == 0u) return true;
    struct retain_member *at[ACCOUNT_MAX_DEPTH] = { 0 };
    irq_state_t irq = account_tree_lock();
    if (*r.slot) chain_find(*r.slot, a, at);
    bool fits = !chain_full(at, a, r.pages);
    account_tree_unlock(irq);
    return fits;
}

bool retain(struct retainee r, struct MemoryAccount *a) {
    if (r.pages == 0u) return true;
    struct retain_spares s;
    if (!retain_prepare(&s, a)) return false;
    bool ok = retain_take(r, a, &s);
    retain_spares_free(&s);
    return ok;
}

// The object is held, so its own reference keeps the unit until this one stands. A claim's
// membership keeps the unit too, but not for who takes the name to claim from it, after
// both have gone (retain_from), nor for the path that forgot to claim, whose settle must
// find a unit to be counted against and not freed memory.
struct retain_claim retain_name(struct retainee r, struct MemoryAccount *a) {
    struct retain_unit *u = r.pages ? __atomic_load_n(r.slot, __ATOMIC_ACQUIRE) : NULL;
    if (u) __atomic_fetch_add(&u->refs, 1u, __ATOMIC_RELAXED);
    return (struct retain_claim){ .unit = u, .account = r.pages ? a : NULL };
}

void retain_unname(struct retain_claim *c) {
    if (c->unit) unit_unref(c->unit, 1u);
    *c = (struct retain_claim){ 0 };
}

// The reference that the name took keeps the unit, whatever its object and the claim it was
// named for have come to, and stays as the new name's.
bool retain_from(struct retain_claim *c, struct MemoryAccount *a) {
    if (!c->account) return true;   // nothing to pay for
    if (!c->unit) {
        account_count_unpaired();   // the claim it was named for was never taken
        *c = (struct retain_claim){ 0 };
        return true;
    }
    struct retain_spares s;
    if (!retain_prepare(&s, a)) {
        retain_unname(c);
        return false;
    }
    irq_state_t irq = account_tree_lock();
    bool ok = unit_claim(c->unit, a, &s);
    account_tree_unlock(irq);
    retain_spares_free(&s);
    if (ok) c->account = a;
    else    retain_unname(c);
    return ok;
}

void retain_settle(struct retain_claim *c) {
    struct retain_unit *u = c->unit;
    struct MemoryAccount *a = c->account;
    *c = (struct retain_claim){ 0 };
    if (!a) return;                 // nothing to pay for
    if (!u) {
        account_count_unpaired();   // the object had no claim to name
        return;
    }
    u64 left = 1u;                  // the reference the name took
    struct retain_member *gone = NULL, *at[ACCOUNT_MAX_DEPTH];
    irq_state_t irq = account_tree_lock();
    chain_find(u, a, at);
    for (struct MemoryAccount *up = a; up; up = up->parent) {
        struct retain_member *m = at[up->depth];
        if (!m) {
            // account_refund's rule: a claim nobody took goes no further up.
            account_count_unpaired();
            break;
        }
        if (--m->claims != 0u) continue;
        *m->link = m->next;
        if (m->next) m->next->link = m->link;
        m->next = gone;
        gone = m;
        left++;
        account_retain_refund(up, u->pages);
        REFUNDED();
    }
    account_tree_unlock(irq);
    members_free(gone);
    unit_unref(u, left);
}

// Nobody else can reach the slot: the last reference to the object is gone.
void retain_object_gone(struct retain_unit **slot) {
    struct retain_unit *u = *slot;
    *slot = NULL;
    if (u) unit_unref(u, 1u);
}

static void hold_free(struct retain_hold *h) {
    kmem_cache_free(g_hold_cache, h);
    LIVE(g_holds_live, -1);
}

bool retain_hold_new(struct retainee r, struct MemoryAccount *a, struct retain_hold **out) {
    *out = NULL;
    if (r.pages == 0u) return true;
    struct retain_hold *h = kmem_cache_alloc(g_hold_cache, KP_ZERO);
    if (!h) return false;
    LIVE(g_holds_live, 1);
    if (!retain(r, a)) {
        hold_free(h);
        return false;
    }
    h->claim = retain_name(r, a);
    h->refs  = 1u;
    *out = h;
    return true;
}

struct retain_hold *retain_hold_get(struct retain_hold *h) {
    if (h && __atomic_fetch_add(&h->refs, 1u, __ATOMIC_RELAXED) == 0u)
        extinction("retain_hold_get of a claim that is owed");
    return h;
}

static void hold_settle(struct retain_hold *h) {
    retain_settle(&h->claim);
    hold_free(h);
}

void retain_hold_drop(struct retain_hold *h, struct retain_hold **owed) {
    if (!h) return;
    u32 was = __atomic_fetch_sub(&h->refs, 1u, __ATOMIC_ACQ_REL);
    if (was == 0u) extinction("a retain_hold put more often than got");
    if (was != 1u) return;
    h->next = *owed;
    *owed   = h;
}

void retain_hold_put(struct retain_hold *h) {
    struct retain_hold *owed = NULL;
    retain_hold_drop(h, &owed);
    retain_settle_owed(owed);
}

// An unmap owes a claim for each mapping that went in its hold: up to a piece of waterholes',
// and every one that another Proc shared in.
void retain_settle_owed(struct retain_hold *owed) {
    for (size_t i = 0; owed; i++) {
        struct retain_hold *h = owed;
        owed = h->next;
        hold_settle(h);
        sched_loop_offer(i);
    }
}

#ifdef KERNEL_TESTS
u64 retain_refused_for_test(void) {
    irq_state_t irq = account_tree_lock();
    u64 refused = g_refused;
    account_tree_unlock(irq);
    return refused;
}
u64 retain_walked_for_test(bool begin) {
    u64 walked = g_walked;
    g_walked = 0;
    g_walker = begin ? current_thread() : NULL;
    return walked;
}
u64 retain_watch_for_test(u64 (*read)(void)) {
    u64 seen  = g_seen;
    g_watcher = NULL;
    g_seen    = RETAIN_NO_REFUND;
    g_watched = read;
    if (read) g_watcher = current_thread();
    return seen;
}
void retain_live_for_test(u64 *units, u64 *members, u64 *holds) {
    *holds = __atomic_load_n(&g_holds_live, __ATOMIC_RELAXED);
    *units = __atomic_load_n(&g_units_live, __ATOMIC_RELAXED);
    *members = __atomic_load_n(&g_members_live, __ATOMIC_RELAXED);
}
#endif

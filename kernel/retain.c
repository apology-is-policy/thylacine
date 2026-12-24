// Retention claims, MM-2a: see <thylacine/retain.h>.
#include <thylacine/retain.h>

#include <thylacine/extinction.h>
#include <thylacine/memaccount.h>
#include <thylacine/spinlock.h>

#include "../mm/slub.h"

// The memberships are guarded by the account tree lock.
struct retain_member {
    struct retain_member *next;
    struct MemoryAccount *account;  // holds a reference
    u64 claims;                     // by this account and its descendants; never 0 in a list
};

struct retain_unit {
    u64 refs;                       // the object's, one per membership, one per named claim
    u64 pages;                      // what each account in `members` was charged
    struct retain_member *members;
};

struct retain_hold {
    struct retain_claim claim;      // named from birth
    u32 refs;                       // 0 in a list: owed
    const void *of;                 // what a list finds it by; once owed, whose it is to settle
    struct retain_hold *next;
};

static struct kmem_cache *g_unit_cache;
static struct kmem_cache *g_member_cache;
static struct kmem_cache *g_hold_cache;
static u64 g_over_limit;
#ifdef KERNEL_TESTS
static u64 g_units_live, g_members_live, g_holds_live;
#define LIVE(counter, d) __atomic_fetch_add(&(counter), (u64)(d), __ATOMIC_RELAXED)
#else
#define LIVE(counter, d) ((void)0)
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

// The link to `a`'s membership, or to the NULL that ends the list.
static struct retain_member **member_link(struct retain_unit *u, const struct MemoryAccount *a) {
    struct retain_member **at = &u->members;
    while (*at && (*at)->account != a) at = &(*at)->next;
    return at;
}

// Private memory may grow between two claims, while an earlier one is still being settled:
// whoever is charged for the old size is charged for the new, and will be refunded that.
static void unit_resize(struct retain_unit *u, u64 pages) {
    for (struct retain_member *m = u->members; m; m = m->next) {
        if (pages > u->pages) (void)account_retain_charge(m->account, pages - u->pages);
        else                  account_retain_refund(m->account, u->pages - pages);
    }
    u->pages = pages;
}

// One more claim on u for a and everything above it, under the tree lock. How many of them it
// put past their limit.
static unsigned unit_claim(struct retain_unit *u, struct MemoryAccount *a, struct retain_spares *s) {
    unsigned over = 0;
    for (struct MemoryAccount *up = a; up; up = up->parent) {
        struct retain_member *m = *member_link(u, up);
        if (!m) {
            m = s->members;
            if (!m) extinction("retain: a claim without spares");
            s->members = m->next;
            account_ref(up);
            m->account = up;
            m->next = u->members;
            u->members = m;
            __atomic_fetch_add(&u->refs, 1u, __ATOMIC_RELAXED);
            if (account_retain_charge(up, u->pages)) over++;
        }
        m->claims++;
    }
    if (over) __atomic_fetch_add(&g_over_limit, 1u, __ATOMIC_RELAXED);
    return over;
}

unsigned retain_take(struct retainee r, struct MemoryAccount *a, struct retain_spares *s) {
    if (r.pages == 0u) extinction("retain_take of an object that keeps nothing");
    irq_state_t irq = account_tree_lock();
    struct retain_unit *u = *r.slot;
    if (!u) {
        u = s->unit;
        if (!u) extinction("retain_take without spares");
        s->unit = NULL;
        u->refs = 1u;
        u->pages = r.pages;
        __atomic_store_n(r.slot, u, __ATOMIC_RELEASE);
    } else if (u->pages != r.pages) {
        unit_resize(u, r.pages);
    }
    unsigned over = unit_claim(u, a, s);
    account_tree_unlock(irq);
    return over;
}

bool retain(struct retainee r, struct MemoryAccount *a) {
    if (r.pages == 0u) return true;
    struct retain_spares s;
    if (!retain_prepare(&s, a)) return false;
    (void)retain_take(r, a, &s);
    retain_spares_free(&s);
    return true;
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
    (void)unit_claim(c->unit, a, &s);
    account_tree_unlock(irq);
    retain_spares_free(&s);
    c->account = a;
    return true;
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
    struct retain_member *gone = NULL;
    irq_state_t irq = account_tree_lock();
    for (struct MemoryAccount *up = a; up; up = up->parent) {
        struct retain_member **at = member_link(u, up);
        struct retain_member *m = *at;
        if (!m) {
            // account_refund's rule: a claim nobody took goes no further up.
            account_count_unpaired();
            break;
        }
        if (--m->claims != 0u) continue;
        *at = m->next;
        m->next = gone;
        gone = m;
        left++;
        account_retain_refund(up, u->pages);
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

void retain_hold_put(struct retain_hold *h) {
    if (!h) return;
    u32 was = __atomic_fetch_sub(&h->refs, 1u, __ATOMIC_ACQ_REL);
    if (was == 0u) extinction("retain_hold_put more often than got");
    if (was == 1u) hold_settle(h);
}

void retain_list_file(struct retain_hold **list, struct retain_hold *h, const void *of) {
    if (h->refs != 1u) extinction("retain_list_file of a shared hold");
    h->of   = of;
    h->next = *list;
    *list   = h;
}

// Two holds for one object are one account's two claims on it, so either will do. An owed
// one goes by whose it is, not by its object, which may be gone and the address another's.
static struct retain_hold *list_find(struct retain_hold *h, const void *of) {
    while (h && h->of != of) h = h->next;
    if (!h) extinction("retain: no hold in the list for this object");
    return h;
}

void retain_list_more(struct retain_hold *list, const void *of) {
    list_find(list, of)->refs++;
}

void retain_list_less(struct retain_hold *list, const void *of, const void *by) {
    struct retain_hold *h = list_find(list, of);
    if (--h->refs == 0u) h->of = by;
}

struct retain_hold *retain_list_owed(struct retain_hold **list, const void *by) {
    struct retain_hold *owed = NULL;
    for (struct retain_hold **at = list; *at;) {
        struct retain_hold *h = *at;
        if (h->of != by) {
            at = &h->next;
            continue;
        }
        *at = h->next;
        h->next = owed;
        owed = h;
    }
    return owed;
}

void retain_settle_owed(struct retain_hold *owed) {
    while (owed) {
        struct retain_hold *h = owed;
        owed = h->next;
        hold_settle(h);
    }
}

u64 retain_over_limit(void) {
    return __atomic_load_n(&g_over_limit, __ATOMIC_RELAXED);
}

#ifdef KERNEL_TESTS
void retain_live_for_test(u64 *units, u64 *members, u64 *holds) {
    *holds = __atomic_load_n(&g_holds_live, __ATOMIC_RELAXED);
    *units = __atomic_load_n(&g_units_live, __ATOMIC_RELAXED);
    *members = __atomic_load_n(&g_members_live, __ATOMIC_RELAXED);
}
#endif

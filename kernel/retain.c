// Retention claims, MM-2a: see <thylacine/retain.h>.
#include <thylacine/retain.h>

#include <thylacine/extinction.h>
#include <thylacine/memaccount.h>
#include <thylacine/spinlock.h>

#include "../mm/slub.h"

// Everything below is guarded by the account tree lock, but for the two caches.
struct retain_member {
    struct retain_member *next;
    struct MemoryAccount *account;  // holds a reference
    u64 claims;                     // by this account and its descendants; never 0 in a list
};

struct retain_unit {
    u64 refs;                       // the object's, one per membership, one per named claim
    u64 pages;
    struct retain_member *members;
};

static struct kmem_cache *g_unit_cache;
static struct kmem_cache *g_member_cache;
static u64 g_over_limit;
#ifdef KERNEL_TESTS
static u64 g_units_live, g_members_live;
#define LIVE(counter, d) __atomic_fetch_add(&(counter), (u64)(d), __ATOMIC_RELAXED)
#else
#define LIVE(counter, d) ((void)0)
#endif

void retain_init(void) {
    if (g_unit_cache) extinction("retain_init called twice");
    g_unit_cache = kmem_cache_create("retain_unit", sizeof(struct retain_unit), 8, 0);
    g_member_cache = kmem_cache_create("retain_member", sizeof(struct retain_member), 8, 0);
    if (!g_unit_cache || !g_member_cache) extinction("kmem_cache_create(retain) returned NULL");
}

static void unit_free(struct retain_unit *u) {
    if (!u) return;
    kmem_cache_free(g_unit_cache, u);
    LIVE(g_units_live, -1);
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

unsigned retain_take(struct retain_unit **slot, u64 pages, struct MemoryAccount *a,
                     struct retain_spares *s) {
    if (pages == 0u) extinction("retain_take of an object that keeps nothing");
    unsigned over = 0;
    irq_state_t irq = account_tree_lock();
    struct retain_unit *u = *slot;
    if (!u) {
        u = s->unit;
        if (!u) extinction("retain_take without spares");
        s->unit = NULL;
        u->refs = 1u;
        u->pages = pages;
        *slot = u;
    } else if (u->pages != pages) {
        account_count_unpaired();   // charged at its first size, and refunded at that
    }
    for (struct MemoryAccount *up = a; up; up = up->parent) {
        struct retain_member *m = *member_link(u, up);
        if (!m) {
            m = s->members;
            if (!m) extinction("retain_take without spares");
            s->members = m->next;
            account_ref(up);
            m->account = up;
            m->next = u->members;
            u->members = m;
            u->refs++;
            if (account_retain_charge(up, u->pages)) over++;
        }
        m->claims++;
    }
    account_tree_unlock(irq);
    if (over) __atomic_fetch_add(&g_over_limit, 1u, __ATOMIC_RELAXED);
    return over;
}

struct retain_claim retain_name(struct retain_unit **slot, struct MemoryAccount *a) {
    irq_state_t irq = account_tree_lock();
    struct retain_unit *u = *slot;
    if (u) u->refs++;
    account_tree_unlock(irq);
    return (struct retain_claim){ .unit = u, .account = a };
}

void retain_settle(struct retain_claim *c) {
    struct retain_unit *u = c->unit;
    c->unit = NULL;
    if (!u) {
        account_count_unpaired();   // the object had no claim to name
        return;
    }
    struct retain_member *gone = NULL;
    irq_state_t irq = account_tree_lock();
    for (struct MemoryAccount *up = c->account; up; up = up->parent) {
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
        u->refs--;
        account_retain_refund(up, u->pages);
    }
    bool last = --u->refs == 0u;
    account_tree_unlock(irq);
    members_free(gone);
    if (last) unit_free(u);
}

void retain_object_gone(struct retain_unit **slot) {
    irq_state_t irq = account_tree_lock();
    struct retain_unit *u = *slot;
    *slot = NULL;
    bool last = u && --u->refs == 0u;
    account_tree_unlock(irq);
    if (last) unit_free(u);
}

u64 retain_over_limit(void) {
    return __atomic_load_n(&g_over_limit, __ATOMIC_RELAXED);
}

#ifdef KERNEL_TESTS
void retain_live_for_test(u64 *units, u64 *members) {
    *units = __atomic_load_n(&g_units_live, __ATOMIC_RELAXED);
    *members = __atomic_load_n(&g_members_live, __ATOMIC_RELAXED);
}
#endif

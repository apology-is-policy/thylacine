// Allocation vouchers, MM-2c: see <thylacine/voucher.h>.
#include <thylacine/voucher.h>

#include <thylacine/errno.h>
#include <thylacine/extinction.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/random.h>

#include "../mm/slub.h"

struct voucher_maker {
    u64 refs;           // the program's, one for each voucher, one for each draw
    u64 pages;
};

struct voucher {
    struct voucher       *next;
    u64                   id;
    struct MemoryAccount *account;      // holds a reference
    struct voucher_maker *maker;        // holds one too
    u64                   left;         // pages, reserved on the account's chain
    u32                   cls;
};

static struct kmem_cache *g_voucher_cache, *g_maker_cache;
#ifdef KERNEL_TESTS
static u64 g_live, g_makers_live;
#define LIVE(what, d) __atomic_fetch_add(&(what), (u64)(d), __ATOMIC_RELAXED)
#else
#define LIVE(what, d) ((void)0)
#endif

void voucher_init(void) {
    if (g_voucher_cache) extinction("voucher_init called twice");
    g_voucher_cache = kmem_cache_create("voucher", sizeof(struct voucher), 8, 0);
    g_maker_cache = kmem_cache_create("voucher_maker", sizeof(struct voucher_maker), 8, 0);
    if (!g_voucher_cache || !g_maker_cache) extinction("kmem_cache_create(voucher) returned NULL");
}

struct voucher_maker *voucher_maker_new(void) {
    struct voucher_maker *m = kmem_cache_alloc(g_maker_cache, KP_ZERO);
    if (!m) return NULL;
    LIVE(g_makers_live, 1);
    m->refs = 1u;
    return m;
}

static struct voucher_maker *maker_ref(struct voucher_maker *m) {
    __atomic_fetch_add(&m->refs, 1u, __ATOMIC_RELAXED);
    return m;
}

void voucher_maker_unref(struct voucher_maker *m) {
    u64 was = __atomic_fetch_sub(&m->refs, 1u, __ATOMIC_ACQ_REL);
    if (was == 0u) extinction("a voucher_maker let go more often than held");
    if (was != 1u) return;
    if (__atomic_load_n(&m->pages, __ATOMIC_RELAXED) != 0u) account_count_unpaired();
    kmem_cache_free(g_maker_cache, m);
    LIVE(g_makers_live, -1);
}

// Threads of one program come here at once, so the bound is asked and taken in one step.
static bool maker_charge(struct voucher_maker *m, u64 pages, u64 most) {
    u64 now = __atomic_load_n(&m->pages, __ATOMIC_RELAXED);
    do {
        if (now > most || pages > most - now) return false;
    } while (!__atomic_compare_exchange_n(&m->pages, &now, now + pages, true,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    return true;
}

static void maker_uncharge(struct voucher_maker *m, u64 pages) {
    __atomic_fetch_sub(&m->pages, pages, __ATOMIC_RELAXED);
}

static void give_back(struct MemoryAccount *a, struct voucher_maker *m, u32 cls, u64 pages) {
    if (pages) {
        account_unreserve(a, cls, pages);
        maker_uncharge(m, pages);
    }
    account_unref(a);
    voucher_maker_unref(m);
}

void vouchers_end(struct voucher *v) {
    while (v) {
        struct voucher *next = v->next;
        give_back(v->account, v->maker, v->cls, v->left);
        kmem_cache_free(g_voucher_cache, v);
        LIVE(g_live, -1);
        v = next;
    }
}

// The number is drawn and not counted up: the programs of a session share a connection, and
// one that could name another's voucher would have the server spend that one's memory.
static int voucher_enter(struct voucher_list *l, struct voucher *v, u64 *id) {
    for (;;) {
        u64 r = 0;
        if (kern_random_bytes(&r, (long)sizeof(r)) != (long)sizeof(r)) return -(int)T_E_AGAIN;
        bool taken = r == 0u;
        u32 mine = 0;
        spin_lock(&l->lock);
        for (const struct voucher *w = l->head; w; w = w->next) {
            if (w->id == r)            taken = true;
            if (w->maker == v->maker) mine++;
        }
        int rc = l->closed ? -(int)T_E_PIPE
               : mine >= VOUCHERS_PER_MAKER || l->n >= VOUCHERS_PER_LIST ? -(int)T_E_NOSPC
               : 0;
        if (rc == 0 && !taken) {
            // Reachable from here on, and a sibling may close it at once.
            v->id   = r;
            v->next = l->head;
            l->head = v;
            l->n++;
            *id = r;
        }
        spin_unlock(&l->lock);
        if (rc != 0 || !taken) return rc;
    }
}

int voucher_make(struct voucher_list *l, struct MemoryAccount *a, struct voucher_maker *maker,
                 u64 most, u32 cls, u64 pages, u64 *id) {
    struct voucher *v = kmem_cache_alloc(g_voucher_cache, KP_ZERO);
    if (!v) return -(int)T_E_NOMEM;
    LIVE(g_live, 1);
    account_ref(a);
    v->account = a;
    v->maker   = maker_ref(maker);
    v->cls     = cls;
    int rc = -(int)T_E_NOMEM;
    if (maker_charge(maker, pages, most)) {
        if (account_reserve(a, cls, pages, most == VOUCHER_EXEMPT)) {
            v->left = pages;
            rc = voucher_enter(l, v, id);
        } else {
            maker_uncharge(maker, pages);
        }
    }
    if (rc != 0) vouchers_end(v);
    return rc;
}

static struct voucher *find_locked(const struct voucher_list *l, u64 id) {
    struct voucher *v = l->head;
    while (v && v->id != id) v = v->next;
    return v;
}

int voucher_draw(struct voucher_list *l, u64 id, u32 cls, u64 pages, struct funding *f,
                 u64 *left) {
    *f = (struct funding){ 0 };
    *left = 0;
    int rc = -(int)T_E_STALE;
    spin_lock(&l->lock);
    struct voucher *v = find_locked(l, id);
    if (v && v->cls == cls) {
        *left = v->left;
        rc = -(int)T_E_NOMEM;
        if (v->left >= pages) {
            v->left -= pages;
            account_ref(v->account);
            *f = (struct funding){ .account = v->account, .maker = maker_ref(v->maker),
                                   .pages = pages, .id = id, .cls = cls };
            rc = 0;
        }
    }
    spin_unlock(&l->lock);
    return rc;
}

void funding_spend(struct funding *f, struct page *head) {
    u64 pages = 1ull << head->order;
    if (f->cls != CLASS_ALLOC || f->pages < pages)
        extinction("funding_spend: a block that was not drawn for");
    account_sponsor_reserved(head, f->account);
    maker_uncharge(f->maker, pages);
    f->pages -= pages;
}

void funding_end(struct funding *f, struct voucher_list *l) {
    struct funding was = *f;
    *f = (struct funding){ 0 };
    if (!was.account) return;
    if (was.pages) {
        spin_lock(&l->lock);
        struct voucher *v = find_locked(l, was.id);
        // Its payer, maker and class too: the number may have been drawn again since.
        if (v && v->account == was.account && v->maker == was.maker && v->cls == was.cls) {
            v->left  += was.pages;
            was.pages = 0;
        }
        spin_unlock(&l->lock);
    }
    give_back(was.account, was.maker, was.cls, was.pages);
}

int voucher_close(struct voucher_list *l, u64 id, const struct MemoryAccount *a) {
    struct voucher *gone = NULL;
    spin_lock(&l->lock);
    for (struct voucher **at = &l->head; *at; at = &(*at)->next) {
        if ((*at)->id != id || (*at)->account != a) continue;
        gone = *at;
        *at = gone->next;
        gone->next = NULL;
        l->n--;
        break;
    }
    spin_unlock(&l->lock);
    vouchers_end(gone);
    return gone ? 0 : -(int)T_E_STALE;
}

void voucher_take_maker(struct voucher_list *l, const struct voucher_maker *maker,
                        struct voucher **gone) {
    spin_lock(&l->lock);
    for (struct voucher **at = &l->head; *at;) {
        struct voucher *v = *at;
        if (v->maker != maker) {
            at = &v->next;
            continue;
        }
        *at = v->next;
        v->next = *gone;
        *gone = v;
        l->n--;
    }
    spin_unlock(&l->lock);
}

void voucher_list_close(struct voucher_list *l) {
    spin_lock(&l->lock);
    struct voucher *gone = l->head;
    l->head   = NULL;
    l->n      = 0;
    l->closed = true;
    spin_unlock(&l->lock);
    vouchers_end(gone);
}

#ifdef KERNEL_TESTS
u64 voucher_live_for_test(void) { return __atomic_load_n(&g_live, __ATOMIC_RELAXED); }
u64 voucher_makers_live_for_test(void) { return __atomic_load_n(&g_makers_live, __ATOMIC_RELAXED); }
u64 voucher_maker_pages_for_test(const struct voucher_maker *m) {
    return __atomic_load_n(&m->pages, __ATOMIC_RELAXED);
}
#endif

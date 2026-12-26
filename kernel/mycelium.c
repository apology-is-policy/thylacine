// Offer and claim: see mycelium.h for what it promises, docs/BROWSER-IPC-DESIGN.md
// section 6 for why, and specs/mycelium.tla for the rule that no set of waiting
// offers keeps itself alive.
//
// Whoever takes an offer off its box owns it and releases it. That happens under the
// box's lock, so it happens once, and the release runs under no lock at all, because
// the last descriptor of a file may close there. A program also chooses how much there
// is to release, for whoever closes the end it waits at: the release yields as it goes.

#include <thylacine/dev.h>
#include <thylacine/errno.h>
#include <thylacine/extinction.h>
#include <thylacine/handle.h>
#include <thylacine/mycelium.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>
#include <thylacine/types.h>

#include "../mm/slub.h"

struct offer {
    struct offer       *next;       // in its box, then in the list being released
    struct HandleTable *by;         // who made it: a reference
    u64                 number;
    u32                 n;
    struct {
        struct Spoor *c;            // a reference and a descriptor's count
        rights_t      rights;       // the most a claimer may have
    } file[];
};

_Static_assert(SYS_OFFER_FILES_MAX <= OFFER_WAITING_MAX, "the largest offer can wait");
_Static_assert(SYS_OFFER_FILES_MAX == HANDLE_GROUP_MAX, "the largest offer is one group");

static struct kmem_cache *g_offered_cache;
static u64                g_offers_live;
static u64                g_files_live;

#ifdef KERNEL_TESTS
static u32 g_fail_nth;      // 1: the next allocation fails; 0: none does

u32 mycelium_fail_alloc_for_test(u32 nth) {
    return __atomic_exchange_n(&g_fail_nth, nth, __ATOMIC_RELAXED);
}

static bool alloc_refused(void) {
    u32 n = __atomic_load_n(&g_fail_nth, __ATOMIC_RELAXED);
    while (n && !__atomic_compare_exchange_n(&g_fail_nth, &n, n - 1, false,
                                             __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
    return n == 1;
}

static struct Proc *g_looked_proc;
static void       (*g_looked_fn)(void *);
static void        *g_looked_arg;

void mycelium_looked_hook_for_test(struct Proc *p, void (*fn)(void *), void *arg) {
    g_looked_fn  = fn;
    g_looked_arg = arg;
    __atomic_store_n(&g_looked_proc, p, __ATOMIC_RELEASE);
}

static void looked_for_test(struct Proc *p) {
    if (__atomic_compare_exchange_n(&g_looked_proc, &p, NULL, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        g_looked_fn(g_looked_arg);
}

u64 mycelium_offers_live(void) {
    return __atomic_load_n(&g_offers_live, __ATOMIC_RELAXED);
}

u64 mycelium_files_live(void) {
    return __atomic_load_n(&g_files_live, __ATOMIC_RELAXED);
}
#else
static bool alloc_refused(void) { return false; }
static void looked_for_test(struct Proc *p) { (void)p; }
#endif

// =============================================================================
// The box. Its lock is a leaf: under it, only counts and links change.
// =============================================================================

static void box_lock(struct offer_box *b) {
    spin_lock(&b->lock);
    spin_leaf_enter();
}

static void box_unlock(struct offer_box *b) {
    spin_leaf_exit();
    spin_unlock(&b->lock);
}

static struct offer_box *box_of(struct Spoor *c, u32 *side) {
    return c->dev && c->dev->offers ? c->dev->offers(c, side) : NULL;
}

// The end that handle h names, with every right in `need`, or NULL. Under t's lock.
static struct offer_box *box_of_handle_locked(struct HandleTable *t, hidx_t h,
                                              rights_t need, u32 *side) {
    const struct Handle *s = handle_slot_locked(t, h);
    if (!s || s->kind != KOBJ_SPOOR || !s->obj || (s->rights & need) != need) return NULL;
    return box_of(s->obj, side);
}

static void box_put(struct offer_box *b, u32 side, struct offer *o) {
    struct offer **at = b->tail[side] ? b->tail[side] : &b->waiting[side];
    o->number = ++b->last;
    o->next   = NULL;
    *at = o;
    b->tail[side]   = &o->next;
    b->files[side] += o->n;
}

// The link that leads to offer `number` at end `side`, or to NULL.
static struct offer **box_find(struct offer_box *b, u32 side, u64 number) {
    struct offer **at = &b->waiting[side];
    while (*at && (*at)->number != number) at = &(*at)->next;
    return at;
}

static struct offer *box_take(struct offer_box *b, u32 side, struct offer **at) {
    struct offer *o = *at;
    *at = o->next;
    if (b->tail[side] == &o->next) b->tail[side] = at;
    b->files[side] -= o->n;
    o->next = NULL;
    return o;
}

struct offer *offer_box_shut(struct offer_box *b, u32 side) {
    box_lock(b);
    struct offer *list = b->waiting[side];
    b->closed[side]  = true;
    b->waiting[side] = NULL;
    b->tail[side]    = NULL;
    b->files[side]   = 0;
    // Every table that offered through this end has let go of it by now.
    if (b->waiting[!side])
        extinction("offer_box_shut: an offer has outlived its maker's end");
    box_unlock(b);
    return list;
}

struct offer *mycelium_left_locked(struct HandleTable *t, struct Spoor *c) {
    if (!t->offering) return NULL;
    u32 side;
    struct offer_box *b = box_of(c, &side);
    if (!b) return NULL;

    struct offer *list = NULL;
    box_lock(b);
    for (struct offer **at = &b->waiting[!side]; *at; ) {
        if ((*at)->by != t) {
            at = &(*at)->next;
            continue;
        }
        struct offer *o = box_take(b, !side, at);
        o->next = list;
        list = o;
    }
    box_unlock(b);
    return list;
}

// =============================================================================
// What a table has offered (struct offered). Under its lock.
// =============================================================================

static u32 offered_bucket(const struct Spoor *c) {
    _Static_assert(HANDLE_OFFERED_BUCKETS == 128, "the top seven bits");
    return (u32)(((u64)(uintptr_t)c * 0x9E3779B97F4A7C15ull) >> 57);
}

struct offered *offered_find_locked(const struct HandleTable *t, const struct Spoor *c) {
    struct offered *e = t->offered[offered_bucket(c)];
    while (e && e->c != c) e = e->next;
    return e;
}

// One more file of t's offers is c, which a slot of t names. Takes a new record from
// *spare when c has none.
static void offered_add_locked(struct HandleTable *t, struct Spoor *c,
                               struct offered **spare) {
    t->offering++;
    struct offered *e = offered_find_locked(t, c);
    if (!e) {
        e = *spare;
        *spare = e->next;
        *e = (struct offered){ .next = t->offered[offered_bucket(c)], .c = c };
        t->offered[offered_bucket(c)] = e;
    }
    e->refs++;
}

// One file fewer is c. The pages that t pays for no longer, which stay counted until
// the caller has given them back (handle_held_gone).
static u32 offered_drop(struct HandleTable *t, struct Spoor *c, u32 pages) {
    struct offered *gone = NULL;
    u32 give = 0;
    handle_table_lock(t);
    struct offered **at = &t->offered[offered_bucket(c)];
    while (*at && (*at)->c != c) at = &(*at)->next;
    if (!*at) extinction("offered_drop: the maker has no record of the file");
    t->offering--;
    if (--(*at)->refs == 0) {
        gone = *at;
        *at  = gone->next;
        if (gone->loose) give = pages;
    }
    handle_table_unlock(t);
    if (gone) kmem_cache_free(g_offered_cache, gone);
    return give;
}

static void spare_free(struct offered *spare) {
    while (spare) {
        struct offered *e = spare;
        spare = e->next;
        kmem_cache_free(g_offered_cache, e);
    }
}

static bool spare_alloc(struct offered **spare, u32 n) {
    *spare = NULL;
    for (u32 i = 0; i < n; i++) {
        struct offered *e = alloc_refused() ? NULL : kmem_cache_alloc(g_offered_cache, 0);
        if (!e) {
            spare_free(*spare);
            return false;
        }
        e->next = *spare;
        *spare  = e;
    }
    return true;
}

// =============================================================================
// Release.
// =============================================================================

#define RELEASE_FILE   64u      // what a file costs to give back, beside its pages
#define RELEASE_STRIDE 4096u    // and how much of that goes between two yields

// Gives back one file of an offer. If that was its last descriptor the file closes
// here, and when it is an end, what waited at it joins `more`: its own close then
// finds nothing left to release, so the depth never grows.
//
// Its maker's claim is named while the record of the file stands: until that has gone
// somebody owes the claim, and only then is it known whether this release does.
static struct offer *file_release(struct HandleTable *by, struct Spoor *c,
                                  struct offer *more, u32 *work) {
    u32 pages = (u32)c->dev->held(c).pages;
    struct retain_claim own = handle_claim_name(by, KOBJ_SPOOR, c);
    *work += RELEASE_FILE + pages;
    if (spoor_fd_drop(c)) {
        u32 side;
        struct offer_box *b = box_of(c, &side);
        struct offer *ended = b ? offer_box_shut(b, side) : NULL;
        while (ended) {
            struct offer *o = ended;
            ended   = o->next;
            o->next = more;
            more    = o;
        }
        (void)c->dev->fd_close(c, /*heard=*/false);
    }
    // Before the clunk: another file may take c's address after it.
    u32 give = offered_drop(by, c, pages);
    spoor_clunk(c);
    if (give) {
        handle_held_gone(by, give);
        retain_settle(&own);
    }
    retain_unname(&own);
    return more;
}

void mycelium_release(struct offer *list) {
    u32 work = 0;
    while (list) {
        struct offer *o = list;
        list = o->next;
        for (u32 i = 0; i < o->n; i++) {
            list = file_release(o->by, o->file[i].c, list, &work);
            if (work >= RELEASE_STRIDE) {
                work = 0;
                (void)sched_yield_hint();
            }
        }
        __atomic_fetch_sub(&g_files_live, o->n, __ATOMIC_RELAXED);
        __atomic_fetch_sub(&g_offers_live, 1u, __ATOMIC_RELAXED);
        handle_table_put(o->by);
        kfree(o);
    }
}

// =============================================================================
// Offer.
// =============================================================================

static int offer_check_locked(struct HandleTable *t, const struct handle_file *f,
                              struct offer *o) {
    for (u32 i = 0; i < o->n; i++) {
        const struct Handle *s = handle_slot_locked(t, f[i].h);
        if (!s) return -T_E_BADF;
        struct Spoor *c = s->kind == KOBJ_SPOOR ? s->obj : NULL;
        if (!c || !c->dev || !c->dev->offer_kind) return -T_E_OPNOTSUPP;
        rights_t need = f[i].rights | RIGHT_TRANSFER;
        if ((s->rights & need) != need) return -T_E_ACCES;
        u64 size;
        if (!c->dev->offer_kind(c, &size)) return -T_E_INVAL;
        o->file[i].c      = c;
        o->file[i].rights = f[i].rights;
    }
    return t->offering > OFFER_MADE_MAX - o->n ? -T_E_AGAIN : 0;
}

static s64 offer_locked(struct HandleTable *t, hidx_t end, const struct handle_file *f,
                        struct offer *o, struct offered **spare) {
    u32 side;
    struct offer_box *b = box_of_handle_locked(t, end, RIGHT_WRITE, &side);
    if (!b) return -T_E_BADF;
    s64 rc = offer_check_locked(t, f, o);
    if (rc < 0) return rc;

    box_lock(b);
    if (b->closed[!side])                                   rc = -T_E_PIPE;
    else if (b->files[!side] > OFFER_WAITING_MAX - o->n)    rc = -T_E_AGAIN;
    else {
        for (u32 i = 0; i < o->n; i++) {
            spoor_ref(o->file[i].c);
            spoor_fd_ref(o->file[i].c);
        }
        handle_table_get(t);
        o->by = t;
        __atomic_fetch_add(&g_files_live, o->n, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_offers_live, 1u, __ATOMIC_RELAXED);
        box_put(b, !side, o);
        rc = (s64)o->number;
    }
    box_unlock(b);
    // Now it may be claimed, but not gone: a release needs t's lock for the first of
    // these records. The peer's claims do not wait for them all to be found.
    if (rc > 0)
        for (u32 i = 0; i < o->n; i++) offered_add_locked(t, o->file[i].c, spare);
    return rc;
}

s64 mycelium_offer(struct Proc *p, hidx_t end, const struct handle_file *f, u32 n) {
    if (n == 0 || n > SYS_OFFER_FILES_MAX) extinction("mycelium_offer: bad count");
    struct offered *spare;
    struct offer *o = alloc_refused() ? NULL
                    : kmalloc(sizeof(*o) + n * sizeof(o->file[0]), 0);
    if (!o) return -T_E_NOMEM;
    if (!spare_alloc(&spare, n)) {
        kfree(o);
        return -T_E_NOMEM;
    }
    o->n = n;

    struct HandleTable *t = p->handles;
    handle_table_lock(t);
    s64 rc = offer_locked(t, end, f, o, &spare);
    handle_table_unlock(t);

    spare_free(spare);
    if (rc < 0) kfree(o);
    return rc;
}

// =============================================================================
// Claim and drop.
// =============================================================================

// What file i of o is, for a claimer to read.
static struct t_claim_file claim_answer(const struct offer *o, u32 i, hidx_t h) {
    struct Spoor *c = o->file[i].c;
    struct t_claim_file is = { .rights = o->file[i].rights, .fd = h };
    is.kinds = c->dev->offer_kind(c, &is.size);
    return is;
}

static bool claim_accepts(const struct offer *o, const struct t_claim_file *w) {
    for (u32 i = 0; i < o->n; i++) {
        struct t_claim_file is = claim_answer(o, i, -1);
        if (!(w[i].kinds & is.kinds) || w[i].size < is.size ||
            (w[i].rights & is.rights) != w[i].rights) return false;
    }
    return true;
}

// A claim looks at the offer twice, because the claimer's claims on the memory of its files
// (retain.h) allocate and so are made under no lock. The first look names the maker's
// claim on each file, to make them from: the files may go in between, and what a claim is
// made on does not. The second look installs. The claimer pays before the maker stops.
struct claiming {
    struct Spoor       *end;    // the claimer's: a reference, for `number` is one of its box's
    struct offer_box   *box;
    u32                 side;
    struct handle_group g;
    struct retain_claim own[];
};

static s64 claim_look_locked(struct claiming *k, u64 number, struct t_claim_file *w, u32 n,
                             bool *told) {
    struct offer *o = *box_find(k->box, k->side, number);
    if (!o)        return -T_E_NOENT;
    if (o->n != n) return -T_E_RANGE;
    if (!claim_accepts(o, w)) {
        for (u32 i = 0; i < n; i++) w[i] = claim_answer(o, i, -1);
        *told = true;
        return -T_E_INVAL;
    }
    for (u32 i = 0; i < n; i++)
        k->own[i] = handle_claim_name(o->by, KOBJ_SPOOR, o->file[i].c);
    return 0;
}

// The box is the one that was looked at, and no number is used twice, so what waits under
// this one is the offer that was accepted.
static s64 claim_locked(struct Proc *p, struct claiming *k, u64 number,
                        struct t_claim_file *w, u32 n, bool cloexec, struct Spoor **got,
                        struct offer **taken) {
    struct handle_group *g = &k->g;
    struct offer **at = box_find(k->box, k->side, number);
    struct offer  *o  = *at;
    if (!o) return -T_E_NOENT;
    // The new handles take references of their own, and the offer's go as they do
    // when it is dropped: one way out for every offer.
    for (u32 i = 0; i < n; i++)
        g->f[i] = (struct handle_file){ .h = -1, .rights = w[i].rights, .c = o->file[i].c };
    int rc = handle_install_group_locked(p, g, n, cloexec);
    if (rc < 0) return rc;

    for (u32 i = 0; i < n; i++) {
        got[i] = o->file[i].c;
        spoor_ref(got[i]);
        w[i] = claim_answer(o, i, g->f[i].h);
    }
    *taken = box_take(k->box, k->side, at);
    return 0;
}

s64 mycelium_claim(struct Proc *p, hidx_t end, u64 number, struct t_claim_file *w,
                   u32 n, bool cloexec, struct Spoor **got, bool *told) {
    if (n == 0 || n > SYS_OFFER_FILES_MAX) extinction("mycelium_claim: bad count");
    *told = false;
    struct claiming *k = alloc_refused() ? NULL
                       : kmalloc(sizeof(*k) + n * sizeof(k->own[0]), 0);
    if (!k) return -T_E_NOMEM;

    struct HandleTable *t = p->handles;
    s64 rc = -T_E_BADF;
    handle_table_lock(t);
    k->box = box_of_handle_locked(t, end, RIGHT_READ, &k->side);
    if (k->box) {
        k->end = handle_slot_locked(t, end)->obj;
        spoor_ref(k->end);
        box_lock(k->box);
        rc = claim_look_locked(k, number, w, n, told);
        box_unlock(k->box);
    }
    handle_table_unlock(t);
    if (rc < 0) {
        if (k->box) spoor_clunk(k->end);
        kfree(k);
        return rc;
    }

    u32 paid = 0;
    while (paid < n && retain_from(&k->own[paid], p->account)) paid++;
    looked_for_test(p);

    struct offer *taken = NULL;
    if (paid < n) rc = -T_E_NOMEM;
    else do {
        rc = -T_E_BADF;
        u32 side;
        handle_table_lock(t);
        if (box_of_handle_locked(t, end, RIGHT_READ, &side) == k->box && side == k->side) {
            box_lock(k->box);
            rc = claim_locked(p, k, number, w, n, cloexec, got, &taken);
            box_unlock(k->box);
        }
        handle_table_unlock(t);
        // No room without another block, which no lock may be held to make. By then
        // the end, the offer or the room may be gone: all of it is asked again.
    } while (rc == -T_E_AGAIN && (rc = handle_group_grow(p, &k->g)) == 0);

    for (u32 i = 0; i < n; i++) {
        // Past `paid` they are the maker's still, and one that entered is the table's.
        if (i < paid && !(rc == 0 && k->g.enters[i])) retain_settle(&k->own[i]);
        else                                          retain_unname(&k->own[i]);
    }
    spoor_clunk(k->end);
    kfree(k);
    mycelium_release(taken);
    return rc;
}

s64 mycelium_drop(struct Proc *p, hidx_t end, u64 number) {
    struct HandleTable *t = p->handles;
    struct offer *taken = NULL;
    s64 rc = -T_E_BADF;
    u32 side;
    handle_table_lock(t);
    struct offer_box *b = box_of_handle_locked(t, end, RIGHT_NONE, &side);
    if (b) {
        rights_t rights = handle_slot_locked(t, end)->rights, need = RIGHT_READ;
        box_lock(b);
        u32 where = side;
        struct offer **at = box_find(b, where, number);
        if (!*at) {
            where = !side;
            need  = RIGHT_WRITE;
            at    = box_find(b, where, number);
        }
        if (!*at || (where != side && (*at)->by != t)) rc = -T_E_NOENT;
        else if (rights & need) {
            taken = box_take(b, where, at);
            rc = 0;
        }
        box_unlock(b);
    }
    handle_table_unlock(t);
    mycelium_release(taken);
    return rc;
}

void mycelium_init(void) {
    if (g_offered_cache) return;
    g_offered_cache = kmem_cache_create("offered", sizeof(struct offered), 8, 0);
    if (!g_offered_cache) extinction("kmem_cache_create(offered) returned NULL");
}

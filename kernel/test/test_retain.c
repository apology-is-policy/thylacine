// The retention claim, docs/SHARED-MEMORY-ACCOUNTING.md section 16: what an account pays for
// an object it can keep alive. The objects here are a pointer to a unit and nothing else; the
// holders have tests of their own, each beside its owner.

#include "test.h"

#include "../../arch/arm64/gic.h"
#include "../../arch/arm64/timer.h"
#include "../../arch/arm64/uart.h"
#include "../../mm/phys.h"
#include "../../mm/slub.h"

#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/retain.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

static u64 kept(const struct MemoryAccount *a) { return account_used(a, CLASS_RETAIN); }

// What a holder does to take a claim, and to give it up with nothing between.
static bool take(struct retain_unit **obj, u64 pages, struct MemoryAccount *a) {
    struct retain_spares s;
    if (!retain_prepare(&s, a)) return false;
    bool ok = retain_take((struct retainee){ obj, pages }, a, &s);
    retain_spares_free(&s);
    return ok;
}
static u64 told_of(struct MemoryAccount *a) {
    struct account_query q;
    account_query_fill(a, &q);
    return q.generation;
}
static struct retain_claim name(struct retain_unit **obj, struct MemoryAccount *a) {
    return retain_name((struct retainee){ obj, 1 }, a);
}
static void drop(struct retain_unit **obj, struct MemoryAccount *a) {
    struct retain_claim c = name(obj, a);
    retain_settle(&c);
}

void test_retain_an_alias_costs_nothing(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    struct retain_unit *obj = NULL;
    u64 root0 = kept(account_root());

    TEST_ASSERT(take(&obj, 20, a), "a first claim");
    TEST_EXPECT_EQ(kept(a), 20ull, "costs the whole object");
    TEST_ASSERT(take(&obj, 20, a), "a second");
    TEST_EXPECT_EQ(kept(a), 20ull, "costs nothing more");
    TEST_EXPECT_EQ(kept(account_root()) - root0, 20ull, "nor above");

    drop(&obj, a);
    TEST_EXPECT_EQ(kept(a), 20ull, "one of the two still holds it");
    drop(&obj, a);
    TEST_EXPECT_EQ(kept(a), 0ull, "and the last gives it back");
    TEST_EXPECT_EQ(kept(account_root()), root0, "to the root");
    retain_object_gone(&obj);
    account_unref(a);
    TEST_ASSERT(test_retained_same(&was), "no record or account is left and every pair closed");
}

void test_retain_a_parent_pays_for_the_union(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *p = account_child(account_root());
    TEST_ASSERT(p != NULL, "a parent");
    struct MemoryAccount *a = account_child(p), *b = account_child(p);
    TEST_ASSERT(a != NULL && b != NULL, "two children");
    struct retain_unit *x = NULL, *y = NULL;

    take(&x, 20, a);
    take(&x, 20, b);
    take(&y, 5, a);
    TEST_EXPECT_EQ(kept(a), 25ull, "one child holds both objects");
    TEST_EXPECT_EQ(kept(b), 20ull, "the other the shared one");
    TEST_EXPECT_EQ(kept(p), 25ull, "their parent each object once");

    drop(&x, a);
    TEST_EXPECT_EQ(kept(a), 5ull, "the child that let go pays no more");
    TEST_EXPECT_EQ(kept(p), 25ull, "the parent does, while a child holds it");
    drop(&x, b);
    TEST_EXPECT_EQ(kept(p), 5ull, "and stops with the last of them");
    drop(&y, a);
    TEST_EXPECT_EQ(kept(p), 0ull, "nothing held, nothing paid");

    retain_object_gone(&x);
    retain_object_gone(&y);
    account_unref(a);
    account_unref(b);
    account_unref(p);
    TEST_ASSERT(test_retained_same(&was), "no record or account is left and every pair closed");
}

// The last reference frees the object before its claim is settled.
void test_retain_settles_after_the_object_is_gone(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    struct retain_unit *obj = NULL;
    take(&obj, 7, a);

    struct retain_claim c = name(&obj, a);
    retain_object_gone(&obj);
    TEST_ASSERT(obj == NULL, "the object has let its unit go");
    TEST_EXPECT_EQ(kept(a), 7ull, "the account pays until the claim is settled");
    retain_settle(&c);
    TEST_EXPECT_EQ(kept(a), 0ull, "and no longer");
    account_unref(a);
    TEST_ASSERT(test_retained_same(&was), "no record or account is left and every pair closed");
}

// Section 4: an account nobody names any more stays charged for what is still held.
void test_retain_an_orphan_stays_charged(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *p = account_child(account_root());
    TEST_ASSERT(p != NULL, "a parent");
    struct MemoryAccount *a = account_child(p);
    TEST_ASSERT(a != NULL, "its child");
    struct retain_unit *obj = NULL;
    take(&obj, 9, a);
    u64 inc = a->incarnation;

    account_unref(a);
    TEST_EXPECT_EQ(a->incarnation, inc, "the claim keeps the account");
    TEST_EXPECT_EQ(kept(p), 9ull, "and its parent pays on");
    drop(&obj, a);
    TEST_EXPECT_EQ(kept(p), 0ull, "until it is settled");
    retain_object_gone(&obj);
    account_unref(p);
    TEST_ASSERT(test_retained_same(&was), "no record or account is left and every pair closed");
}

void test_retain_charges_every_level_of_a_full_chain(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *chain[ACCOUNT_MAX_DEPTH];
    chain[0] = account_root();
    u64 root0 = kept(chain[0]);
    unsigned made = 1;
    for (; made < ACCOUNT_MAX_DEPTH; made++) {
        chain[made] = account_child(chain[made - 1]);
        if (!chain[made]) break;
    }
    unsigned wrong = 0, left = 0;
    struct retain_unit *obj = NULL;
    if (made == ACCOUNT_MAX_DEPTH) {
        take(&obj, 3, chain[made - 1]);
        if (kept(chain[0]) != root0 + 3u) wrong++;
        for (unsigned i = 1; i < made; i++) if (kept(chain[i]) != 3u) wrong++;
        drop(&obj, chain[made - 1]);
        if (kept(chain[0]) != root0) left++;
        for (unsigned i = 1; i < made; i++) if (kept(chain[i]) != 0u) left++;
        retain_object_gone(&obj);
    }
    for (unsigned i = made; i-- > 1;) account_unref(chain[i]);
    TEST_EXPECT_EQ(made, ACCOUNT_MAX_DEPTH, "a chain as deep as the tree allows");
    TEST_EXPECT_EQ(wrong, 0u, "each of the sixteen pays");
    TEST_EXPECT_EQ(left, 0u, "and each is paid back");
    TEST_ASSERT(test_retained_same(&was), "no record or account is left and every pair closed");
}

static bool room(struct MemoryAccount *a, u64 pages) {
    u64 limit[ACCOUNT_CLASSES];
    for (unsigned c = 0; c < ACCOUNT_CLASSES; c++) limit[c] = ACCOUNT_LIMIT_NONE;
    limit[CLASS_RETAIN] = pages << PAGE_SHIFT;
    return account_set_limits(a, limit) == 0;
}
#define RC(c, msg) do { if (!(c)) { error = msg; goto done; } } while (0)

// A limit anywhere on the chain refuses a claim whole, for each of the three ways to make one,
// and what an account pays for already it may hold in more ways.
void test_retain_past_a_limit_is_refused_whole(void) {
    struct test_retained was = test_retained_now();
    const char *error = NULL;
    struct retain_unit *x = NULL, *y = NULL;
    struct retain_claim c = { 0 };
    struct retain_hold *h = NULL;
    struct retain_unit *z = NULL;
    u32 xs = 0, xb = 0, ys = 0, zs = 0;     // claims that stand
    u32 beside = 0;
    struct MemoryAccount *p = account_child(account_root());
    struct MemoryAccount *a = p ? account_child(p) : NULL, *b = p ? account_child(p) : NULL;
    u64 refused = retain_refused_for_test();
    RC(a && b && room(p, 10), "a parent that may keep ten pages, and two children");
    RC(take(&x, 10, a) && ++xs, "control: ten pages are within ten");
    RC(retain_refused_for_test() == refused, "and nothing was refused");
    RC(room(b, 5), "a child with a limit of its own");
    u64 at_a = told_of(a), at_b = told_of(b);
    RC(!take(&y, 1, a), "one more is past the parent's limit alone");
    RC(retain_refused_for_test() == refused + 1u, "for its limit and not for want of memory");
    RC(told_of(a) == at_a + 1u, "whoever reads that limit can poll for it");
    RC(told_of(b) == at_b, "and one with a nearer limit does not hear of it");
    RC(!take(&y, 1, b) && told_of(b) == at_b + 1u, "but it does when it is the one refused");
    RC(account_set_limits(b, (const u64[ACCOUNT_CLASSES]){ ACCOUNT_LIMIT_NONE, ACCOUNT_LIMIT_NONE,
                                                           ACCOUNT_LIMIT_NONE, ACCOUNT_LIMIT_NONE }) == 0,
       "its own limit goes again");
    RC(kept(p) == 10u && kept(a) == 10u && !y, "and the child, which has room, pays nothing either");
    RC(!retain_hold_new((struct retainee){ &y, 1 }, b, &h) && !h && !y, "nor is there a hold on it");
    RC(take(&x, 10, a) && ++xs, "an alias costs nothing");
    RC(take(&x, 10, b) && ++xb && kept(p) == 10u && kept(b) == 10u, "nor does a brother's cost the parent");

    RC(room(p, 4), "the parent is lowered below what it keeps");
    RC(take(&x, 10, a) && ++xs, "an alias still costs nothing");
    RC(!take(&y, 1, b) && kept(b) == 10u, "and one page is one too many");
    while (xs) { drop(&x, a); xs--; }
    while (xb) { drop(&x, b); xb--; }
    RC(kept(p) == 0u && take(&y, 4, a) && ++ys, "with all of it gone, four fit");

    RC(room(p, 100) && room(b, 3), "a child with less than its parent");
    c = name(&y, a);
    RC(!retain_from(&c, b) && !c.unit && !c.account, "makes no claim from another's name");
    RC(kept(b) == 0u && kept(p) == 4u, "and pays nothing");
    RC(room(b, 4), "as much as it takes");
    c = name(&y, a);
    RC(retain_from(&c, b) && c.account == b && kept(b) == 4u && kept(p) == 4u, "control: is enough");

    // Nobody set the root a limit, and what it keeps is no measure of the pool: device memory
    // that never came out of it is in there too.
    beside = capacity_pool_pages();
    account_charge(account_root(), CLASS_RETAIN, beside);
    RC(take(&z, 7, account_root()) && ++zs, "where no limit was set a claim finds room");
done:
    if (beside) account_refund(account_root(), CLASS_RETAIN, beside);
    while (zs) { drop(&z, account_root()); zs--; }
    retain_object_gone(&z);
    if (c.account) retain_settle(&c);
    retain_hold_put(h);
    while (xs) { drop(&x, a); xs--; }
    while (xb) { drop(&x, b); xb--; }
    while (ys) { drop(&y, a); ys--; }
    retain_object_gone(&x);
    retain_object_gone(&y);
    if (a) account_unref(a);
    if (b) account_unref(b);
    if (p) account_unref(p);
    TEST_ASSERT(error == NULL, error);
    TEST_ASSERT(test_retained_same(&was), "no record or account is left and every pair closed");
}
#undef RC

// A claim nobody took is counted and takes nothing from the account.
void test_retain_an_unpaired_drop_is_counted(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *a = account_child(account_root()), *b = account_child(account_root());
    TEST_ASSERT(a != NULL && b != NULL, "two accounts");
    struct retain_unit *obj = NULL, *bare = NULL;
    u64 root0 = kept(account_root());
    take(&obj, 4, a);

    drop(&obj, b);
    u64 stranger = account_unpaired() - was.unpaired;
    u64 root1 = kept(account_root()) - root0;
    drop(&bare, a);
    u64 none = account_unpaired() - was.unpaired;
    account_unpaired_rewind_for_test(was.unpaired);
    TEST_EXPECT_EQ(stranger, 1ull, "an account that never held it");
    TEST_EXPECT_EQ(root1, 4ull, "leaves the root's share alone");
    TEST_EXPECT_EQ(none, 2ull, "and an object nobody ever claimed");

    drop(&obj, a);
    retain_object_gone(&obj);
    account_unref(a);
    account_unref(b);
    TEST_ASSERT(test_retained_same(&was), "no record or account is left and every pair closed");
}

// The one step that can fail for want of memory, refused at each of its allocations.
void test_retain_prepare_sets_aside_all_or_nothing(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account two levels deep");
    struct test_retained with = test_retained_now();
    static const struct { const char *cache; unsigned skip; } at[] = {
        { "retain_unit", 0 }, { "retain_member", 0 }, { "retain_member", 1 },
    };
    unsigned asked = 0, refused = 0, clean = 0;
    for (unsigned i = 0; i < 3; i++) {
        struct retain_spares s;
        kmem_cache_test_refuse(at[i].cache, at[i].skip);
        bool ok = retain_prepare(&s, a);
        if (kmem_cache_test_refused()) asked++;
        if (!ok) refused++;
        else retain_spares_free(&s);
        if (test_retained_same(&with)) clean++;
    }
    struct retain_spares s;
    bool ok = retain_prepare(&s, a);
    u64 units, members, holds;
    retain_live_for_test(&units, &members, &holds);
    if (ok) retain_spares_free(&s);
    account_unref(a);
    TEST_EXPECT_EQ(asked, 3u, "each allocation was the one refused");
    TEST_EXPECT_EQ(refused, 3u, "and refused the whole");
    TEST_EXPECT_EQ(clean, 3u, "with nothing left behind");
    TEST_ASSERT(ok, "control: with memory it succeeds");
    TEST_EXPECT_EQ(units - was.units, 1ull, "one unit");
    TEST_EXPECT_EQ(members - was.members, 2ull, "and a membership for each level");
    TEST_ASSERT(test_retained_same(&was), "all given back");
}

// The list has an entry for each account of each holder's chain, and one lock for the machine
// is held while it is walked: once, however deep the claimer's own chain is.
void test_retain_a_claim_walks_the_list_once(void) {
    struct test_retained was = test_retained_now();
    enum { DEEP = ACCOUNT_MAX_DEPTH - 1, MORE = 6 };
    struct MemoryAccount *deep[DEEP] = { NULL }, *more[MORE] = { NULL };
    struct retain_unit *obj = NULL;
    struct retainee r = { &obj, 2 };
    bool made = true;
    for (unsigned i = 0; i < DEEP; i++)
        made = made && (deep[i] = account_child(i ? deep[i - 1] : account_root())) != NULL;
    // The deepest claims first, so its chain is what a walk reaches last.
    made = made && retain(r, deep[DEEP - 1]);
    unsigned claimed = 0;
    for (unsigned i = 0; made && i < MORE; i++)
        if ((more[i] = account_child(account_root())) != NULL && retain(r, more[i])) claimed++;
    u64 all = test_retained_now().members - was.members, again = 0, back = 0;
    if (made) {
        (void)retain_walked_for_test(true);
        made  = retain(r, deep[DEEP - 1]);
        again = retain_walked_for_test(true);
        struct retain_claim c = retain_name(r, deep[DEEP - 1]);
        retain_settle(&c);
        back  = retain_walked_for_test(false);
        c = retain_name(r, deep[DEEP - 1]);
        retain_settle(&c);
    }
    for (unsigned i = 0; i < claimed; i++) {
        struct retain_claim c = retain_name(r, more[i]);
        retain_settle(&c);
    }
    retain_object_gone(&obj);
    for (unsigned i = 0; i < MORE; i++) if (more[i]) account_unref(more[i]);
    for (unsigned i = DEEP; i-- > 0;) if (deep[i]) account_unref(deep[i]);
    TEST_ASSERT(made && claimed == MORE, "sixteen levels and six neighbours claim one object");
    TEST_EXPECT_EQ(all, (u64)(ACCOUNT_MAX_DEPTH + MORE), "one membership for each account, the root's shared");
    TEST_EXPECT_EQ(again, all, "a claim looks at each once");
    TEST_EXPECT_EQ(back, all, "and so does a settle");
    TEST_ASSERT(test_retained_same(&was), "no record or account is left and every pair closed");
}

// A close can name a claim and then find that the account goes on holding the object.
void test_retain_a_name_can_be_taken_back(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    struct retain_unit *obj = NULL;
    take(&obj, 5, a);
    struct retain_claim c = name(&obj, a);
    retain_unname(&c);
    TEST_EXPECT_EQ(kept(a), 5ull, "the claim stands");
    c = name(&obj, a);
    retain_object_gone(&obj);
    retain_settle(&c);
    TEST_EXPECT_EQ(kept(a), 0ull, "and is settled once");
    retain_unname(&c);
    retain_settle(&c);
    account_unref(a);
    TEST_ASSERT(test_retained_same(&was), "a claim settled twice or unnamed after is nothing");
}

// A claim made from somebody else's, whose holder and object are gone by then: what an offer's
// claimer does (kernel/mycelium.c).
void test_retain_a_claim_from_anothers(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *a = account_child(account_root()), *b = account_child(account_root());
    TEST_ASSERT(a && b, "two accounts");
    struct retain_unit *obj = NULL;
    TEST_ASSERT(take(&obj, 7, a), "one holds an object");
    struct retain_claim c[5];
    for (u32 i = 0; i < 5; i++) c[i] = name(&obj, a);
    drop(&obj, a);
    retain_object_gone(&obj);
    u64 none = kept(a);
    account_unref(a);

    static const struct { const char *cache; u32 skip; } at[3] = {
        { "retain_unit", 0 }, { "retain_member", 0 }, { "retain_member", 1 },
    };
    u32 refused = 0;
    for (u32 i = 0; i < 3; i++) {
        kmem_cache_test_refuse(at[i].cache, at[i].skip);
        bool ok = retain_from(&c[i], b);
        if (kmem_cache_test_refused() && !ok && !c[i].unit && !c[i].account && kept(b) == 0u) refused++;
    }
    bool one = retain_from(&c[3], b);
    u64  p1  = kept(b);
    bool two = retain_from(&c[4], b);
    u64  p2  = kept(b);
    retain_settle(&c[3]);
    u64  p3  = kept(b);
    retain_settle(&c[4]);
    u64  p4  = kept(b);

    struct retain_claim nothing = { 0 }, missed = { .unit = NULL, .account = b };
    u64  unpaired = account_unpaired();
    bool free0 = retain_from(&nothing, b) && !nothing.account && account_unpaired() == unpaired;
    bool miss  = retain_from(&missed, b) && !missed.account && account_unpaired() == unpaired + 1u;
    account_unpaired_rewind_for_test(was.unpaired);
    account_unref(b);

    TEST_EXPECT_EQ(none, 0ull, "which has gone, and its holder's claim with it");
    TEST_EXPECT_EQ(refused, 3u, "refused at each allocation it names nothing and costs nothing");
    TEST_ASSERT(one && p1 == 7u, "another claims what it was, on its own account");
    TEST_ASSERT(two && p2 == 7u && p3 == 7u && p4 == 0u, "twice for the price of one, until the last");
    TEST_ASSERT(free0, "from no claim on an object without pages: none");
    TEST_ASSERT(miss, "from one that was never taken: counted, and none");
    TEST_ASSERT(test_retained_same(&was), "and nothing is left");
}

void test_retain_a_hold_is_one_claim_for_many(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    struct retain_unit *obj = NULL;
    struct retainee r = { &obj, 8 };
    struct retain_hold *h = NULL, *none = NULL;

    TEST_ASSERT(retain_hold_new(r, a, &h) && h != NULL, "a hold");
    TEST_EXPECT_EQ(kept(a), 8ull, "is a claim");
    TEST_ASSERT(retain_hold_get(h) == h && retain_hold_get(h) == h, "two more references");
    retain_hold_put(h);
    retain_hold_put(h);
    TEST_EXPECT_EQ(kept(a), 8ull, "one is left, so the account pays");
    retain_object_gone(&obj);
    retain_hold_put(h);
    TEST_EXPECT_EQ(kept(a), 0ull, "and with the last it stops");

    // A device window: true, and no claim.
    TEST_ASSERT(retain_hold_new((struct retainee){ 0 }, a, &none), "nothing to pay for");
    TEST_ASSERT(none == NULL && retain_hold_get(none) == NULL, "is no hold");
    retain_hold_put(none);
    TEST_ASSERT(retain((struct retainee){ 0 }, a), "and no claim");
    struct retain_claim c = retain_name((struct retainee){ 0 }, a);
    retain_settle(&c);
    account_unref(a);
    TEST_ASSERT(test_retained_same(&was), "no record or account is left and every pair closed");
}

// What a removal of mappings hands back: the last piece of one goes under the space's lock,
// and its claim is settled after that and after the pages.
void test_retain_a_list_owes_what_lost_its_last(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    struct retain_unit *x = NULL, *y = NULL;
    struct retain_hold *owed = NULL, *other = NULL, *h[2] = { NULL };
    TEST_ASSERT(retain_hold_new((struct retainee){ &x, 3 }, a, &h[0]) &&
                retain_hold_new((struct retainee){ &y, 4 }, a, &h[1]), "two holds");
    retain_hold_drop(NULL, &owed);
    TEST_ASSERT(owed == NULL, "no claim, nothing owed");
    retain_hold_drop(retain_hold_get(h[0]), &owed);
    TEST_ASSERT(owed == NULL && kept(a) == 7u, "another piece still has it");
    retain_hold_drop(h[0], &owed);
    retain_object_gone(&x);
    TEST_ASSERT(owed == h[0] && kept(a) == 7u, "the last is owed and paid for");
    retain_hold_drop(h[1], &other);
    retain_settle_owed(other);
    TEST_EXPECT_EQ(kept(a), 3ull, "another removal settles its own and not this");
    TEST_ASSERT(retain_hold_new((struct retainee){ &x, 9 }, a, &h[1]), "another object there");
    retain_hold_drop(h[1], &owed);
    TEST_EXPECT_EQ(kept(a), 12ull, "two are owed");
    retain_settle_owed(owed);
    TEST_EXPECT_EQ(kept(a), 0ull, "and settled together");
    retain_settle_owed(NULL);
    retain_object_gone(&x);
    retain_object_gone(&y);
    account_unref(a);
    TEST_ASSERT(test_retained_same(&was), "no record or account is left and every pair closed");
}

void test_retain_a_hold_refused_leaves_nothing(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account two levels deep");
    struct test_retained with = test_retained_now();
    static const char *const at[] = { "retain_hold", "retain_unit", "retain_member" };
    struct retain_unit *obj = NULL;
    unsigned asked = 0, refused = 0, clean = 0;
    for (unsigned i = 0; i < 3; i++) {
        struct retain_hold *h = NULL;
        kmem_cache_test_refuse(at[i], 0);
        bool ok = retain_hold_new((struct retainee){ &obj, 2 }, a, &h);
        if (kmem_cache_test_refused()) asked++;
        if (!ok && !h && !obj) refused++;
        retain_hold_put(h);
        if (test_retained_same(&with) && kept(a) == 0u) clean++;
    }
    account_unref(a);
    TEST_EXPECT_EQ(asked, 3u, "each allocation was the one refused");
    TEST_EXPECT_EQ(refused, 3u, "and refused the whole");
    TEST_EXPECT_EQ(clean, 3u, "with nothing charged or left behind");
    TEST_ASSERT(test_retained_same(&was), "all given back");
}

// Two siblings claim one object and let it go, each on a CPU of its own, and the parent has room
// for that object once. Whoever comes first pays for both, so neither is ever refused, and the
// parent is charged once whoever goes last. Every PAIR_MEETth time each waits for the other. In
// PAIR_GOES goes: a join waits 2 s, and an emulated guest needs 1.8 for the turns of them all.
#define PAIR       2u
#define PAIR_GOES  4u
#define PAIR_TURNS 5000u
#define PAIR_MEET  64u
#define PAIR_PAGES 20ull
#define PAIR_WAIT_NS 2000000000ull
static struct MemoryAccount *g_pair_up, *g_pair_a[PAIR];
static struct retain_unit *g_pair_obj;
static volatile u32 g_pair_at[PAIR];
static volatile bool g_pair_exited[PAIR];
static u32 g_pair_met[PAIR];
static const char *g_pair_error[PAIR];
static bool g_pair_went;

static const char *pair_turn(u32 id, u32 turn) {
    struct MemoryAccount *a = g_pair_a[id];
    if (!take(&g_pair_obj, PAIR_PAGES, a)) return "what the parent has room for is never refused";
    const char *error = NULL;
    __atomic_store_n(&g_pair_at[id], turn, __ATOMIC_SEQ_CST);
    if (turn % PAIR_MEET == 0u) {
        u64 since = timer_now_ns();
        if (__atomic_load_n(&g_pair_at[1u - id], __ATOMIC_SEQ_CST) >= turn) g_pair_met[id]++;
        while (__atomic_load_n(&g_pair_at[1u - id], __ATOMIC_SEQ_CST) < turn && !error)
            if (timer_now_ns() - since > PAIR_WAIT_NS) error = "the other claims it at the same time";
    }
    if (!error && (kept(a) != PAIR_PAGES || kept(g_pair_up) != PAIR_PAGES))
        error = "each pays for the object, and their parent once";
    drop(&g_pair_obj, a);
    if (!error && kept(a) != 0ull) error = "and nothing for what it has let go";
    return error;
}

static void pair_run(void *arg) {
    u32 id = (u32)(uintptr_t)arg;
    for (u32 turn = 1; turn <= PAIR_TURNS && !g_pair_error[id]; turn++)
        g_pair_error[id] = pair_turn(id, turn);
    // One that failed keeps the other waiting for nothing.
    __atomic_store_n(&g_pair_at[id], ~0u, __ATOMIC_SEQ_CST);
    test_kthread_park_terminal(&g_pair_exited[id]);
}

static void pair_go(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *p = account_child(account_root());
    TEST_ASSERT(p != NULL, "a parent");
    TEST_ASSERT(room(p, PAIR_PAGES), "with room for one object");
    g_pair_up  = p;
    g_pair_obj = NULL;
    struct Thread *t[PAIR];
    for (u32 i = 0; i < PAIR; i++) {
        g_pair_a[i] = account_child(p);
        TEST_ASSERT(g_pair_a[i] != NULL, "a child");
        g_pair_at[i] = g_pair_met[i] = 0u;
        g_pair_exited[i] = false;
        g_pair_error[i] = NULL;
        t[i] = test_kthread_create_with_arg(pair_run, (void *)(uintptr_t)i);
        TEST_ASSERT(t[i] != NULL, "with a thread");
    }
    unsigned me = smp_cpu_idx_self(), ncpu = smp_cpu_count();
    for (u32 i = 0; i < PAIR; i++) {
        unsigned peer = (me + 1u + i) % ncpu;
        ready_on(peer, t[i]);
        (void)gic_send_ipi(peer, IPI_RESCHED);
    }
    bool joined = true;
    for (u32 i = 0; i < PAIR; i++)
        if (!test_kthread_join_free(t[i], &g_pair_exited[i])) joined = false;
    if (!joined) return;                // the test has failed, and a sibling may still use the accounts
    for (u32 i = 0; i < PAIR; i++) TEST_ASSERT(!g_pair_error[i], g_pair_error[i]);
    TEST_ASSERT(g_pair_met[0] + g_pair_met[1] >= PAIR_TURNS / PAIR_MEET, "each time one found the other there");
    TEST_EXPECT_EQ(kept(p), 0ull, "and nobody pays in the end");
    retain_object_gone(&g_pair_obj);
    account_unref(g_pair_a[0]);
    account_unref(g_pair_a[1]);
    account_unref(p);
    TEST_ASSERT(test_retained_same(&was), "no record or account is left and every pair closed");
    g_pair_went = true;
}
void test_retain_siblings_pay_once_above(void) {
    if (smp_cpu_online_count() < PAIR + 1u) {
        uart_puts("    retain.siblings_pay_once_above: NOT RUN, fewer than three CPUs\n");
        return;
    }
    for (u32 go = 0; go < PAIR_GOES; go++) {
        g_pair_went = false;
        pair_go();
        if (!g_pair_went) return;
    }
}

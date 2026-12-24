// The retention claim, docs/SHARED-MEMORY-ACCOUNTING.md section 16: what an account pays for
// an object it can keep alive. The objects here are a pointer to a unit and nothing else; the
// holders have tests of their own, each beside its owner.

#include "test.h"

#include "../../mm/slub.h"

#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/retain.h>
#include <thylacine/types.h>

static u64 kept(const struct MemoryAccount *a) { return account_used(a, CLASS_RETAIN); }

// What a holder does to take a claim, and to give it up with nothing between.
static unsigned take(struct retain_unit **obj, u64 pages, struct MemoryAccount *a) {
    struct retain_spares s;
    if (!retain_prepare(&s, a)) return ~0u;
    unsigned over = retain_take((struct retainee){ obj, pages }, a, &s);
    retain_spares_free(&s);
    return over;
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

    TEST_EXPECT_EQ(take(&obj, 20, a), 0u, "a first claim");
    TEST_EXPECT_EQ(kept(a), 20ull, "costs the whole object");
    TEST_EXPECT_EQ(take(&obj, 20, a), 0u, "a second");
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

// Until section 16's step (e) a limit is told and not enforced.
void test_retain_past_a_limit_is_counted_and_granted(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *p = account_child(account_root());
    TEST_ASSERT(p != NULL, "a parent");
    struct MemoryAccount *a = account_child(p);
    TEST_ASSERT(a != NULL, "its child");
    u64 limit[ACCOUNT_CLASSES];
    for (unsigned c = 0; c < ACCOUNT_CLASSES; c++) limit[c] = ACCOUNT_LIMIT_NONE;
    limit[CLASS_RETAIN] = 10u * PAGE_SIZE;
    TEST_EXPECT_EQ(account_set_limits(p, limit), 0, "ten pages for the parent");
    struct retain_unit *x = NULL, *y = NULL;
    u64 over0 = retain_over_limit();

    TEST_EXPECT_EQ(take(&x, 10, a), 0u, "control: ten pages are within ten");
    TEST_EXPECT_EQ(retain_over_limit(), over0, "and count as nothing");
    TEST_EXPECT_EQ(take(&y, 1, a), 1u, "one more is past the parent's limit alone");
    TEST_EXPECT_EQ(retain_over_limit() - over0, 1ull, "which is counted");
    TEST_EXPECT_EQ(kept(p), 11ull, "and granted");
    TEST_EXPECT_EQ(take(&x, 10, a), 0u, "an alias adds nothing, so nothing is past");
    TEST_EXPECT_EQ(retain_over_limit() - over0, 1ull, "nor counted");

    drop(&x, a);
    drop(&x, a);
    drop(&y, a);
    retain_object_gone(&x);
    retain_object_gone(&y);
    account_unref(a);
    account_unref(p);
    TEST_ASSERT(test_retained_same(&was), "no record or account is left and every pair closed");
}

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
    TEST_EXPECT_EQ(take(&obj, 7, a), 0u, "one holds an object");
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

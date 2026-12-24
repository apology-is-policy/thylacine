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

// Private memory can grow once nobody else holds it, while the last claim on it is still
// being settled. Everyone charged for it is charged for what it is now.
void test_retain_a_grown_object_is_charged_at_its_size(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *p = account_child(account_root());
    TEST_ASSERT(p != NULL, "a parent");
    struct MemoryAccount *a = account_child(p), *b = account_child(p);
    TEST_ASSERT(a != NULL && b != NULL, "two children");
    struct retain_unit *obj = NULL;
    take(&obj, 4, a);
    struct retain_claim late = name(&obj, a);

    take(&obj, 6, b);
    TEST_EXPECT_EQ(kept(b), 6ull, "the new claim is for six pages");
    TEST_EXPECT_EQ(kept(a), 6ull, "so is the one still to be settled");
    TEST_EXPECT_EQ(kept(p), 6ull, "and the parent's");
    retain_settle(&late);
    TEST_EXPECT_EQ(kept(a), 0ull, "which gives back all it was charged");
    TEST_EXPECT_EQ(kept(p), 6ull, "and leaves the other's");
    drop(&obj, b);
    take(&obj, 2, b);
    TEST_EXPECT_EQ(kept(p), 2ull, "a smaller object with nobody left to charge");
    late = name(&obj, b);
    take(&obj, 1, a);
    TEST_EXPECT_EQ(kept(b), 1ull, "and smaller again with somebody");
    retain_settle(&late);
    TEST_EXPECT_EQ(kept(p), 1ull, "who gives back that much");
    drop(&obj, a);
    TEST_EXPECT_EQ(kept(p), 0ull, "nothing held, nothing paid");
    retain_object_gone(&obj);
    account_unref(a);
    account_unref(b);
    account_unref(p);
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
    was.unpaired += miss;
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

// What an address space keeps for its mappings: the last piece of one goes under the space's
// lock, and the claim is settled after it.
void test_retain_a_list_owes_what_lost_its_last(void) {
    struct test_retained was = test_retained_now();
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    struct retain_unit *x = NULL, *y = NULL;
    struct retain_hold *list = NULL, *h[5] = { NULL };
    // Two maps of x, one of y, and z at x's address after x has gone.
    TEST_ASSERT(retain_hold_new((struct retainee){ &x, 3 }, a, &h[0]) &&
                retain_hold_new((struct retainee){ &x, 3 }, a, &h[1]) &&
                retain_hold_new((struct retainee){ &y, 4 }, a, &h[2]), "three holds");
    for (unsigned i = 0; i < 3; i++) retain_list_file(&list, h[i], i < 2 ? &x : &y);
    TEST_EXPECT_EQ(kept(a), 7ull, "for two objects");

    retain_list_more(list, &x);
    retain_list_less(list, &x, a);
    retain_list_less(list, &x, a);
    retain_settle_owed(retain_list_owed(&list, a));
    TEST_EXPECT_EQ(kept(a), 7ull, "one of three mappings of x is left");
    retain_list_less(list, &y, &y);
    retain_list_less(list, &x, a);
    retain_object_gone(&x);
    TEST_EXPECT_EQ(kept(a), 7ull, "both are owed and paid for");
    struct retain_hold *theirs = retain_list_owed(&list, &y);
    TEST_ASSERT(theirs == h[2] && retain_list_owed(&list, &y) == NULL,
                "whoever removed y's mapping owes that one and no other");
    TEST_EXPECT_EQ(kept(a), 7ull, "and pays until it is settled");
    retain_settle_owed(theirs);
    TEST_EXPECT_EQ(kept(a), 3ull, "x is owed by somebody who may still be freeing it");

    TEST_ASSERT(retain_hold_new((struct retainee){ &x, 9 }, a, &h[3]), "another object there");
    retain_list_file(&list, h[3], &x);
    retain_list_more(list, &x);
    retain_list_less(list, &x, a);
    struct retain_hold *owed = retain_list_owed(&list, a);
    TEST_ASSERT(list == h[3], "the live hold stays");
    retain_settle_owed(owed);
    TEST_EXPECT_EQ(kept(a), 9ull, "and the owed one is settled");
    TEST_ASSERT(retain_list_owed(&list, a) == NULL, "once");
    // An owed hold in front of a live one for the same object is passed over.
    TEST_ASSERT(retain_hold_new((struct retainee){ &x, 9 }, a, &h[4]), "a second map of it");
    retain_list_file(&list, h[4], &x);
    retain_list_less(list, &x, a);
    retain_list_less(list, &x, a);
    retain_settle_owed(retain_list_owed(&list, a));
    TEST_ASSERT(list == NULL, "an empty list");
    TEST_EXPECT_EQ(kept(a), 0ull, "and nothing paid");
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

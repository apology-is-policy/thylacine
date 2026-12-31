// The MM-1 ledger: docs/SHARED-MEMORY-ACCOUNTING.md sections 3, 4, 7 and 14.
//
// The suite runs alone, so a delta read across one operation is that operation's,
// as in test_mm0_holders.c. Those tests still pin the limits of before the accounts, and they
// must stay green until section 10 retires them. What an account's own limit refuses is asked in
// test_retain.c and test_voucher.c.

#include "test.h"

#include "../../arch/arm64/exception.h"
#include "../../mm/phys.h"

#include <thylacine/burrow.h>
#include <thylacine/devproc.h>
#include <thylacine/dma_handle.h>
#include <thylacine/handle.h>
#include <thylacine/image.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/pagemap.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

static u64 alloc_of(const struct MemoryAccount *a) { return account_used(a, CLASS_ALLOC); }
// What the ledger has of the pool's.
static u64 pooled(void) { return alloc_of(account_root()) - account_unpooled(); }
static u64 meta_of(const struct MemoryAccount *a) { return account_used(a, CLASS_META); }

void test_account_rounded_block_charges_its_whole_order(void) {
    struct MemoryAccount *root = account_root();
    struct MemoryAccount *parent = account_child(root);
    TEST_ASSERT(parent != NULL, "a child of the root");
    struct MemoryAccount *leaf = account_child(parent);
    TEST_ASSERT(leaf != NULL, "a child of that");
    u64 root0 = alloc_of(root);
    u32 pool0 = capacity_pool_charged();

    struct page *p = alloc_user_pages_for(leaf, 3, KP_ZERO, false);
    TEST_ASSERT(p != NULL, "an order 3 block");
    TEST_EXPECT_EQ(alloc_of(leaf), 8u, "the sponsor pays for the whole block");
    TEST_EXPECT_EQ(alloc_of(parent), 8u, "so does its parent");
    TEST_EXPECT_EQ(alloc_of(root), root0 + 8u, "and the root");
    TEST_EXPECT_EQ(capacity_pool_charged(), pool0 + 8u, "the pool moves by the same pages");
    TEST_ASSERT(p->flags & PG_SPONSORED, "the head page names its sponsor");
    TEST_ASSERT(p->holder.sponsor == leaf, "and it is the one asked for");

    free_pages(p, 3);
    TEST_EXPECT_EQ(alloc_of(leaf), 0u, "the free refunds the sponsor");
    TEST_EXPECT_EQ(alloc_of(parent), 0u, "and its parent");
    TEST_EXPECT_EQ(alloc_of(root), root0, "and the root");
    TEST_EXPECT_EQ(capacity_pool_charged(), pool0, "and the pool");
    account_unref(leaf);
    account_unref(parent);
}

// Section 4: an orphan stays charged to its ancestors until the last of its backing
// retires. Whichever of the sponsor's owner and its parent's owner lets go first.
void test_account_orphan_stays_charged_until_its_last_page(void) {
    // A base of this test's own, since other work moves the root's references.
    struct MemoryAccount *base = account_child(account_root());
    TEST_ASSERT(base != NULL, "a base");

    struct MemoryAccount *parent = account_child(base);
    TEST_ASSERT(parent != NULL, "a parent");
    struct MemoryAccount *leaf = account_child(parent);
    TEST_ASSERT(leaf != NULL, "a sponsor");
    struct page *p = alloc_user_pages_for(leaf, 1, KP_ZERO, false);
    TEST_ASSERT(p != NULL, "its block");

    // The parent's owner goes first, then the sponsor's: only the block is left.
    account_unref(parent);
    TEST_EXPECT_EQ(alloc_of(parent), 2u, "a parent let go still carries the charge");
    account_unref(leaf);
    TEST_EXPECT_EQ(alloc_of(leaf), 2u, "an orphan keeps its charge");
    TEST_EXPECT_EQ(__atomic_load_n(&leaf->refs, __ATOMIC_RELAXED), 1u, "the block alone holds it");
    TEST_EXPECT_EQ(alloc_of(base), 2u, "the base still sees it");
    TEST_EXPECT_EQ(__atomic_load_n(&base->refs, __ATOMIC_RELAXED), 2u, "and the chain still holds it");

    free_pages(p, 1);
    TEST_EXPECT_EQ(alloc_of(base), 0u, "the last page refunds up the whole chain");
    TEST_EXPECT_EQ(__atomic_load_n(&base->refs, __ATOMIC_RELAXED), 1u, "and the chain let go of it");

    // The other order: the sponsor's owner goes first, the parent's last.
    parent = account_child(base);
    TEST_ASSERT(parent != NULL, "a second parent");
    leaf = account_child(parent);
    TEST_ASSERT(leaf != NULL, "a second sponsor");
    p = alloc_user_pages_for(leaf, 0, KP_ZERO, false);
    TEST_ASSERT(p != NULL, "its page");
    account_unref(leaf);
    TEST_EXPECT_EQ(alloc_of(leaf), 1u, "still charged");
    free_pages(p, 0);
    TEST_EXPECT_EQ(alloc_of(parent), 0u, "refunded through a parent still held");
    TEST_EXPECT_EQ(__atomic_load_n(&parent->refs, __ATOMIC_RELAXED), 1u,
                   "the sponsor died and let go of its parent");
    account_unref(parent);
    TEST_EXPECT_EQ(__atomic_load_n(&base->refs, __ATOMIC_RELAXED), 1u, "back to the start");
    account_unref(base);
}

void test_account_refused_allocation_leaves_the_ledger(void) {
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    // A full pool reclaims idle images before it refuses, which would move this point.
    (void)image_cache_evict_idle_for_test();
    u32 pool0 = capacity_pool_charged();

    struct page *p = alloc_user_pages_for(a, MAX_ORDER + 1u, KP_ZERO, false);
    TEST_ASSERT(p == NULL, "past the largest block");
    TEST_EXPECT_EQ(alloc_of(a), 0u, "nothing charged");
    TEST_EXPECT_EQ(__atomic_load_n(&a->refs, __ATOMIC_RELAXED), 1u, "no reference kept");

    // The pool's refusal, one variable from a block that lands.
    u32 room = capacity_pool_pages() - pool0;
    capacity_pool_park_for_test(room);
    p = alloc_user_pages_for(a, 0, KP_ZERO, false);
    TEST_ASSERT(p == NULL, "a full pool refuses");
    TEST_EXPECT_EQ(alloc_of(a), 0u, "and charges nothing");
    TEST_EXPECT_EQ(__atomic_load_n(&a->refs, __ATOMIC_RELAXED), 1u, "and keeps no reference");
    capacity_pool_unpark_for_test(room);

    p = alloc_user_pages_for(a, 0, KP_ZERO, false);
    TEST_ASSERT(p != NULL, "the control: the same request with room");
    TEST_EXPECT_EQ(alloc_of(a), 1u, "is charged");
    free_pages(p, 0);
    account_unref(a);
}

void test_account_depth_stops_at_sixteen(void) {
    struct MemoryAccount *chain[ACCOUNT_MAX_DEPTH];
    chain[0] = account_root();
    TEST_EXPECT_EQ(chain[0]->depth, 0u, "the root is the first level");
    for (u32 i = 1; i < ACCOUNT_MAX_DEPTH; i++) {
        chain[i] = account_child(chain[i - 1]);
        TEST_ASSERT(chain[i] != NULL, "every level up to the bound");
        TEST_EXPECT_EQ(chain[i]->depth, i, "records how deep it is");
    }
    u32 last_refs = __atomic_load_n(&chain[ACCOUNT_MAX_DEPTH - 1]->refs, __ATOMIC_RELAXED);
    TEST_ASSERT(account_child(chain[ACCOUNT_MAX_DEPTH - 1]) == NULL, "one more is refused");
    TEST_EXPECT_EQ(__atomic_load_n(&chain[ACCOUNT_MAX_DEPTH - 1]->refs, __ATOMIC_RELAXED), last_refs,
                   "and the refusal keeps no reference");
    for (u32 i = ACCOUNT_MAX_DEPTH - 1; i > 0; i--)
        account_unref(chain[i]);
}

void test_account_incarnation_never_repeats(void) {
    TEST_EXPECT_EQ(account_root()->incarnation, 1u, "the root");
    TEST_EXPECT_EQ(account_system_cache()->incarnation, 2u, "the system cache");
    TEST_ASSERT(account_system_cache()->parent == account_root(), "under the root");

    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    u64 first = a->incarnation;
    TEST_ASSERT(first > 2u, "above the static two");
    account_unref(a);
    struct MemoryAccount *b = account_child(account_root());
    TEST_ASSERT(b != NULL, "a second account");
    TEST_ASSERT(b->incarnation > first, "a later account gets a later incarnation, even in a reused slot");
    account_unref(b);
}

// Refunding past zero must not pass as a smaller number.
void test_account_refund_past_zero_is_counted(void) {
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    u64 before = account_unpaired();
    u64 root0 = alloc_of(account_root());
    account_charge(a, CLASS_ALLOC, 2);
    account_refund(a, CLASS_ALLOC, 3);
    u64 counted = account_unpaired() - before, held = alloc_of(a), above = alloc_of(account_root());
    account_refund(a, CLASS_ALLOC, 2);
    u64 after = alloc_of(a);
    account_unref(a);
    account_unpaired_rewind_for_test(before);

    TEST_EXPECT_EQ(counted, 1u, "counted once");
    TEST_EXPECT_EQ(held, 2u, "with the account left as it was");
    TEST_EXPECT_EQ(above, root0 + 2u, "and nothing taken from its parent");
    TEST_EXPECT_EQ(after, 0u, "the right refund still lands");
}

// The grandchild runs under the account its parent adopted, so a default of "the root"
// cannot pass for inheritance.
static struct MemoryAccount *volatile g_fk_account;
static struct MemoryAccount *volatile g_fk_seen;
static volatile u64 g_fk_grew, g_fk_back, g_fk_meta;
static volatile int g_fk_status;

static void fk_grandchild(void *arg) {
    (void)arg;
    struct MemoryAccount *a = current_thread()->proc->account;
    g_fk_seen = a;
    g_fk_meta = meta_of(a);
    u64 before = alloc_of(a);
    struct Burrow *b = burrow_create_anon(4 * PAGE_SIZE, false);
    g_fk_grew = b ? alloc_of(a) - before : ~0ull;
    if (b) burrow_unref(b);
    g_fk_back = alloc_of(a) - before;
    exits("ok");
}

static void fk_child(void *arg) {
    (void)arg;
    test_proc_adopt(current_thread()->proc, g_fk_account);
    int pid = rfork(RFPROC, fk_grandchild, NULL);
    if (pid <= 0) exits("rfork");
    int status = -1;
    if (wait_pid(&status) != pid) exits("wait");
    g_fk_status = status;
    exits("ok");
}

void test_account_fork_keeps_the_account(void) {
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    g_fk_account = a;
    g_fk_seen = NULL;
    g_fk_grew = g_fk_back = g_fk_meta = ~0ull;
    g_fk_status = -1;

    int pid = rfork(RFPROC, fk_child, NULL);
    TEST_ASSERT(pid > 0, "rfork");
    int status = -1;
    TEST_EXPECT_EQ(wait_pid(&status), pid, "wait_pid");
    TEST_EXPECT_EQ(status, 0, "the child exited cleanly");
    TEST_EXPECT_EQ(g_fk_status, 0, "and so did the grandchild");

    TEST_ASSERT(g_fk_seen == a, "a fork inherits the account");
    TEST_EXPECT_EQ(g_fk_grew, 4u, "what the grandchild allocates lands on it");
    TEST_EXPECT_EQ(g_fk_back, 0u, "what it frees comes back");
    TEST_EXPECT_EQ(g_fk_meta, (u64)THREAD_POOL_PAGES, "its thread is charged to it too");

    TEST_EXPECT_EQ(meta_of(a), 0u, "the reaper refunded the thread");
    TEST_EXPECT_EQ(alloc_of(a), 0u, "every page came back with the Procs");
    TEST_EXPECT_EQ(__atomic_load_n(&a->refs, __ATOMIC_RELAXED), 1u, "no Proc still holds it");
    account_unref(a);
}

// Section 7: what was taken, not the logical length, and outside the pool.
void test_account_dma_charges_whole_blocks_outside_the_pool(void) {
    struct MemoryAccount *root = account_root();
    u64 root0 = alloc_of(root);
    u32 pool0 = capacity_pool_charged();
    struct KObj_DMA *k = test_paid_buffer(3 * PAGE_SIZE);
    TEST_ASSERT(k != NULL, "three pages of DMA");
    TEST_EXPECT_EQ(k->blk[0].order, 2u, "rounded up to a block of four");
    TEST_EXPECT_EQ(alloc_of(root), root0 + 4u, "the ledger pays for four");
    TEST_EXPECT_EQ(capacity_pool_charged(), pool0, "and the pool still sees none");
    TEST_ASSERT(k->blk[0].pages->holder.sponsor == root, "the caller's account sponsors it");
    kobj_dma_unref(k);
    TEST_EXPECT_EQ(alloc_of(root), root0, "the free refunds the four");
}

static void never_entry(void *arg) { (void)arg; }

void test_account_thread_charges_meta_to_its_payer(void) {
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "a Proc");
    test_proc_adopt(p, a);
    u64 root0 = meta_of(account_root());
    struct Thread *t = thread_create_with_arg(p, never_entry, NULL);
    TEST_ASSERT(t != NULL, "a thread");
    TEST_EXPECT_EQ(meta_of(a), (u64)THREAD_POOL_PAGES, "its kernel memory is the payer's");
    TEST_EXPECT_EQ(meta_of(account_root()), root0 + THREAD_POOL_PAGES, "and the root's");
    TEST_ASSERT(t->pool_sponsor == a, "the thread keeps who paid");
    thread_free(t);
    TEST_EXPECT_EQ(meta_of(a), 0u, "the free refunds it");

    // kproc's threads are the reserve's and cost nobody.
    struct Thread *k = test_kthread_create_with_arg(never_entry, NULL);
    TEST_ASSERT(k != NULL, "a kernel thread");
    TEST_EXPECT_EQ(meta_of(account_root()), root0, "the root pays nothing for it");
    TEST_ASSERT(k->pool_sponsor == NULL, "and no one is recorded");
    thread_free(k);

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_EXPECT_EQ(__atomic_load_n(&a->refs, __ATOMIC_RELAXED), 1u, "the Proc let go");
    account_unref(a);
}

// A reaper on another CPU returns the pool and the ledger a moment apart, so a reading
// counts only when the pool held still across it.
static bool ledger_settled(u64 *ledger, u32 *pool) {
    for (u32 tries = 0; tries < 1000u; tries++) {
        *pool = capacity_pool_charged();
        *ledger = account_pool_share();
        if (*ledger == *pool && capacity_pool_charged() == *pool) return true;
        sched();
    }
    return false;
}

// A path that charged one side and not the other stays in the difference, as does a block
// freed at the wrong order, since the ledger refunds the block's own and the pool the
// caller's. A charge and return that both happened cancel here, and the next test looks
// at what is left.
void test_account_ledger_reconciles_with_the_pool(void) {
    u64 ledger = 0;
    u32 pool = 0;
    bool settled = ledger_settled(&ledger, &pool);
    TEST_EXPECT_EQ(ledger, (u64)pool, "the ledger's share is the pool, to the page");
    TEST_ASSERT(settled, "and they held still");
    TEST_ASSERT(pool != 0u, "the control: a boot has charged the pool by now");
    TEST_EXPECT_EQ(account_unpaired(), 0u, "and no refund has ever gone past zero");

    struct Burrow *b = burrow_create_anon(4 * PAGE_SIZE, false);
    TEST_ASSERT(b != NULL, "pool pages");
    struct KObj_DMA *k = test_paid_buffer(3 * PAGE_SIZE);
    TEST_ASSERT(k != NULL, "raw pages");
    settled = ledger_settled(&ledger, &pool);
    TEST_EXPECT_EQ(ledger, (u64)pool, "the share follows pool pages and ignores raw ones");
    TEST_ASSERT(settled, "and they held still");
    kobj_dma_unref(k);
    burrow_unref(b);
    settled = ledger_settled(&ledger, &pool);
    TEST_EXPECT_EQ(ledger, (u64)pool, "and still agrees after both have gone");
    TEST_ASSERT(settled, "and they held still");
}

// The suite's last: what all the others have charged, freed and set aside is in both.
void test_account_the_ledger_is_the_pool_at_the_end(void) {
    u64 ledger = 0;
    u32 pool = 0;
    const bool settled = ledger_settled(&ledger, &pool);
    TEST_EXPECT_EQ(ledger, (u64)pool, "a test has left the ledger and the pool apart");
    TEST_ASSERT(settled, "and they held still");
}

// Counters agreeing with each other prove less than counters agreeing with the blocks.
// Section 10's reconciliation: every sponsored block, rounded, is ALLOC and nothing else is;
// every PG_USER block and every thread's pool pages are the pool and nothing else is.
void test_account_blocks_that_exist_are_the_ledger(void) {
    struct Burrow *b = burrow_create_anon(4 * PAGE_SIZE, false);
    struct KObj_DMA *k = test_paid_buffer(3 * PAGE_SIZE);
    u64 alloc = 0, meta = 0, sponsored = 0, pooled = 0, cached = 0;
    u32 charged = 0, spare = 0;
    bool steady = false;
    for (u32 tries = 0; b && k && !steady && tries < 64u; tries++) {
        alloc = alloc_of(account_root());
        meta = meta_of(account_root());
        charged = capacity_pool_charged();
        sponsored = phys_block_pages_for_test(PG_SPONSORED);
        pooled = phys_block_pages_for_test(PG_USER);
        spare = capacity_pool_spare();
        cached = phys_block_pages_for_test(PG_SPARE) + image_cache_idle_pages_for_test();
        steady = alloc == alloc_of(account_root()) && meta == meta_of(account_root()) &&
                 charged == capacity_pool_charged() && spare == capacity_pool_spare();
        if (!steady) sched();
    }
    if (k) kobj_dma_unref(k);
    if (b) burrow_unref(b);
    TEST_ASSERT(b && k, "a rounded pool block and a rounded raw one");
    TEST_ASSERT(steady, "the counters held still across a walk");
    TEST_EXPECT_EQ(sponsored, alloc, "ALLOC is the sponsored blocks, to the page");
    TEST_EXPECT_EQ(pooled + meta, (u64)charged, "the pool is the PG_USER blocks and thread pages");
    TEST_EXPECT_EQ(cached, (u64)spare, "of that a cache's pages are spare, and those of the images that nobody uses");
    TEST_ASSERT(sponsored >= pooled + 4u, "control: a raw block is sponsored and outside the pool");
}

// What free_pages(p, 0) would do to an order-2 block, stopped before the pool and the
// buddy see it.
void test_account_wrong_order_release_is_counted(void) {
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    u64 before = account_unpaired();
    struct page *p = alloc_user_pages_for(a, 2, 0, false);
    TEST_ASSERT(p != NULL, "an order-2 block");
    u64 charged = alloc_of(a);
    account_release_block(p, 0);
    u64 counted = account_unpaired() - before;
    u64 left = alloc_of(a);
    account_unpaired_rewind_for_test(before);
    free_pages(p, 2);
    account_unref(a);
    TEST_EXPECT_EQ(charged, 4u, "the control: four pages charged");
    TEST_EXPECT_EQ(counted, 1u, "the wrong order is counted");
    TEST_EXPECT_EQ(left, 0u, "and what was charged is what comes back");
}

// Growth allocates nodes as a fault does: the map's sponsor pays when it has one, as a file
// map does, and whoever is growing it otherwise.
void test_account_grown_node_has_the_maps_sponsor(void) {
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    spin_lock_t lk = SPIN_LOCK_INIT;
    struct page *pg = alloc_user_pages(0, KP_ZERO, true);
    TEST_ASSERT(pg != NULL, "a page");
    struct pagemap pm;
    TEST_EXPECT_EQ(pagemap_init(&pm, 4), 0, "an inline map");
    pm.node_sponsor = a;
    TEST_EXPECT_EQ(pagemap_install(&pm, &lk, 0, pg, NULL, true, NULL), 0, "a resident page");
    TEST_EXPECT_EQ(pagemap_grow(&pm, &lk, 40, NULL, true), 0, "inline to radix");
    TEST_EXPECT_EQ(pm.nodes, 1u, "one node");
    u64 charged = alloc_of(a);
    bool named = pa_to_page(kva_to_pa(pm.root))->holder.sponsor == a;

    struct page *taken = NULL;
    struct page *fr[PAGEMAP_MAX_DEPTH];
    u32 nf = 0;
    (void)pagemap_take_next(&pm, &lk, 0, 40, NULL, &taken, fr, &nf);
    for (u32 k = 0; k < nf; k++) free_pages(fr[k], 0);
    if (taken) free_pages(taken, 0);
    pagemap_destroy(&pm, NULL, NULL);
    TEST_EXPECT_EQ(alloc_of(a), 0u, "and it comes back with the node");
    account_unref(a);
    TEST_EXPECT_EQ(charged, 1u, "the map's sponsor pays for the node");
    TEST_ASSERT(named, "and the node's head page names it");
}

void test_account_query_reports_bytes_up_the_chain(void) {
    struct MemoryAccount *parent = account_child(account_root());
    struct MemoryAccount *child = parent ? account_child(parent) : NULL;
    struct MemoryAccount *sibling = parent ? account_child(parent) : NULL;
    TEST_ASSERT(parent && child && sibling, "three accounts");

    const u64 pool_pages = capacity_pool_pages();
    const u64 pool = pool_pages << PAGE_SHIFT;
    const u64 five_pages = 5ull << PAGE_SHIFT;

    // Each reading is taken with its charge on and judged after all of them are off, so a
    // red assert leaves the root as it found it.
    struct account_query plain, by_alloc, by_meta, by_retain, by_pool;
    u64 pool_room, spare;
    u32 tries = 0;

    account_charge(child, CLASS_ALLOC, 3);
    account_charge(child, CLASS_META, 2);
    account_query_fill(child, &plain);
    account_refund(child, CLASS_META, 2);
    account_refund(child, CLASS_ALLOC, 3);

    do {
        // With no limit on the way up the pool alone bounds ALLOC. What is parked is in the pool and not on the
        // ledger, and the runner releases it should anything below go wrong.
        test_pool_leave(5);
        spare = capacity_pool_spare();
        account_query_fill(child, &by_alloc);
        (void)capacity_pool_unpark_all_for_test();

        // A sibling's use reaches the child only through their ancestors, so this needs the walk: the
        // root's class comes to five pages short of the pool, which has more room, for the charge
        // never touched it.
        u64 fake = pool_pages - meta_of(account_root()) - 5u;
        account_charge(sibling, CLASS_META, fake);
        account_query_fill(child, &by_meta);
        account_refund(sibling, CLASS_META, fake);
        fake = pool_pages - account_used(account_root(), CLASS_RETAIN) - 5u;
        account_charge(sibling, CLASS_RETAIN, fake);
        account_query_fill(child, &by_retain);
        account_refund(sibling, CLASS_RETAIN, fake);

        // Of ALLOC the ledger is not asked, which can be behind the pool or before it: here it has no more
        // than a page left.
        capacity_pool_park_for_test(16);
        fake = pool_pages - pooled() - 1u;
        account_charge(sibling, CLASS_ALLOC, fake);
        pool_room = (pool_pages - capacity_pool_taken()) << PAGE_SHIFT;
        account_query_fill(child, &by_pool);
        account_refund(sibling, CLASS_ALLOC, fake);
    } while (!test_pool_back() && ++tries < TEST_POOL_TRIES);

    account_unref(sibling);
    account_unref(child);
    account_unref(parent);

    TEST_EXPECT_EQ(plain.h.version, ACCOUNT_VERSION, "the record names its version");
    TEST_EXPECT_EQ(plain.h.size, (u32)sizeof(plain), "and its size");
    TEST_ASSERT(plain.h.incarnation > 2u, "and an account that is neither static one");
    TEST_EXPECT_EQ(plain.c[CLASS_ALLOC].used, 3ull << PAGE_SHIFT, "used crosses in bytes");
    TEST_EXPECT_EQ(plain.c[CLASS_META].used, 2ull << PAGE_SHIFT, "per class");
    TEST_EXPECT_EQ(plain.c[CLASS_RETAIN].used, 0ull, "nothing charges RETAIN yet");
    TEST_EXPECT_EQ(plain.c[CLASS_DEVICE].used, 0ull, "nothing charges DEVICE yet");
    TEST_EXPECT_EQ(plain.c[CLASS_ALLOC].limit, pool, "a RAM class may reach the pool");
    TEST_EXPECT_EQ(plain.c[CLASS_RETAIN].limit, pool, "every RAM class");
    TEST_EXPECT_EQ(plain.c[CLASS_META].limit, pool, "every RAM class");
    TEST_EXPECT_EQ(plain.c[CLASS_DEVICE].limit, ~0ull, "nothing bounds device storage here");
    TEST_EXPECT_EQ(plain.level, (u32)ACCOUNT_NORMAL, "with room, and no limit, the level is NORMAL");
    TEST_ASSERT(plain.generation != 0u, "and a generation is never 0, which a handle starts from");

    TEST_ASSERT(tries < TEST_POOL_TRIES, "premise: a pool that nobody else moves");
    TEST_EXPECT_EQ(by_alloc.headroom, five_pages + (spare << PAGE_SHIFT), "the pool's room bounds every account");
    TEST_EXPECT_EQ(by_alloc.limiting, (u32)CLASS_ALLOC, "and the class it is tight in is named");
    TEST_EXPECT_EQ(by_meta.headroom, five_pages, "the tightest ancestor bounds the child, META's room now");
    TEST_EXPECT_EQ(by_meta.limiting, (u32)CLASS_META, "and META is named");
    TEST_EXPECT_EQ(by_retain.headroom, five_pages, "or what is retained");
    TEST_EXPECT_EQ(by_retain.limiting, (u32)CLASS_RETAIN, "and RETAIN is named");
    TEST_EXPECT_EQ(by_pool.headroom, pool_room, "and what the ledger has of ALLOC does not");
}

static s64 account_call(u64 handle, u64 op, u64 va, u64 size) {
    struct exception_context ctx;
    for (int i = 0; i < 31; i++) ctx.regs[i] = 0;
    ctx.regs[0] = handle;
    ctx.regs[1] = op;
    ctx.regs[2] = va;
    ctx.regs[3] = size;
    ctx.regs[8] = SYS_ACCOUNT;
    TEST_SYSCALL_DISPATCH(&ctx);
    return (s64)ctx.regs[0];
}

// Whoever holds the control of an account is out of reach of those it was set for: a program
// born under it has the holder's principal, and may have all of its capabilities.
void test_account_holder_cannot_be_driven(void) {
    struct Proc *holder = proc_alloc(), *child = proc_alloc();
    struct MemoryAccount *c = NULL, *deep = account_child(account_root());
    const char *error = holder && child && deep ? NULL : "a holder, its child and an account";
    s64 h = -1, none = 0;
    u64 created = 0;
    if (!error) {
        holder->principal_id = child->principal_id = 0xA11CEu;
        holder->state = child->state = PROC_STATE_ALIVE;
        if (!devproc_debug_authorized(child, holder)) error = "control: the same principal, and all it can do";
    }
    // Nothing is made at the last depth, so nothing is held.
    while (!error && deep->depth + 1u < ACCOUNT_MAX_DEPTH) {
        struct MemoryAccount *next = account_child(deep);
        if (!next) { error = "a chain of accounts"; break; }
        account_unref(deep);
        deep = next;
    }
    if (!error) none = sys_account_child_for_proc(holder, deep, &c, &created);
    if (!error && (none != -(s64)T_E_NOSPC || !devproc_debug_authorized(child, holder))) error = "who holds nothing is as before";
    if (!error) h = sys_account_child_for_proc(holder, account_root(), &c, &created);
    if (!error && (h < 0 || created == 0u)) error = "control of an account";
    if (!error && devproc_debug_authorized(child, holder)) error = "whose holder no child drives";
    if (!error) {
        child->caps = CAP_DEBUG | CAP_HOSTOWNER;
        if (devproc_debug_authorized(child, holder)) error = "nor anybody else";
        child->caps = 0;            // a debugger's have to cover the target's
        if (!devproc_debug_authorized(holder, child)) error = "control: the holder debugs its child";
    }
    if (h >= 0) (void)handle_close(holder, (hidx_t)h);
    if (deep) account_unref(deep);
    if (child) { child->state = PROC_STATE_ZOMBIE; proc_free(child); }
    if (holder) { holder->state = PROC_STATE_ZOMBIE; proc_free(holder); }
    TEST_ASSERT(error == NULL, error);
}

// Section 13: each account pays META, here a page on its parent's chain and in the pool, for
// as long as anything holds it.
void test_account_child_costs_its_parent_meta(void) {
    struct MemoryAccount *parent = account_child(account_root());
    TEST_ASSERT(parent != NULL, "a parent");
    u64 root0 = meta_of(account_root());
    u32 pool0 = capacity_pool_charged();

    struct MemoryAccount *c = account_child(parent);
    TEST_ASSERT(c != NULL, "a child");
    TEST_EXPECT_EQ(meta_of(parent), 1u, "the child costs its parent a page");
    TEST_EXPECT_EQ(meta_of(account_root()), root0 + 1u, "and the chain above it");
    TEST_EXPECT_EQ(capacity_pool_charged(), pool0 + 1u, "and the pool that page");
    TEST_EXPECT_EQ(meta_of(c), 0u, "and itself nothing");

    struct MemoryAccount *g = account_child(c);
    TEST_ASSERT(g != NULL, "a grandchild");
    TEST_EXPECT_EQ(meta_of(c), 1u, "its parent pays");
    TEST_EXPECT_EQ(meta_of(parent), 2u, "and the grandparent's total covers it");
    account_unref(g);
    TEST_EXPECT_EQ(meta_of(c), 0u, "its last reference refunds its parent");
    TEST_EXPECT_EQ(meta_of(parent), 1u, "up the chain");
    account_unref(c);
    TEST_EXPECT_EQ(meta_of(parent), 0u, "the child's last reference too");
    TEST_EXPECT_EQ(meta_of(account_root()), root0, "the root is back");
    TEST_EXPECT_EQ(capacity_pool_charged(), pool0, "and so is the pool");

    // The bound on breadth is the pool's, so a full pool refuses and charges nothing.
    (void)image_cache_evict_idle_for_test();
    u32 room = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(room);
    u64 told = parent->refused;
    struct MemoryAccount *refused = account_child_as(parent, false);
    told = parent->refused - told;
    u64 meta_refused = meta_of(parent);
    struct MemoryAccount *exempt = account_child_as(parent, true);
    u64 meta_exempt = meta_of(parent);
    capacity_pool_unpark_for_test(room);
    if (exempt) account_unref(exempt);
    TEST_ASSERT(refused == NULL, "a full pool refuses an ordinary payer");
    TEST_EXPECT_EQ(meta_refused, 0u, "and charges nothing");
    TEST_EXPECT_EQ(told, 1u, "and the payer can poll for it");
    TEST_ASSERT(exempt != NULL, "control: the TCB is counted, never refused");
    TEST_EXPECT_EQ(meta_exempt, 1u, "so it does land");
    TEST_EXPECT_EQ(meta_of(parent), 0u, "and comes back");
    account_unref(parent);
}

static void limits_read(struct MemoryAccount *a, u64 out[ACCOUNT_CLASSES]) {
    struct account_query q;
    account_query_fill(a, &q);
    for (unsigned cls = 0; cls < ACCOUNT_CLASSES; cls++) out[cls] = q.c[cls].limit;
}

static void limits_clear(u64 lim[ACCOUNT_CLASSES]) {
    for (unsigned cls = 0; cls < ACCOUNT_CLASSES; cls++) lim[cls] = ACCOUNT_LIMIT_NONE;
}

// Section 4: vector-atomic, and never above an ancestor.
void test_account_limits_change_whole_or_not_at_all(void) {
    const u64 pool = (u64)capacity_pool_pages() << PAGE_SHIFT;
    const u64 page = PAGE_SIZE;
    struct MemoryAccount *parent = account_child(account_root());
    struct MemoryAccount *child = parent ? account_child(parent) : NULL;
    TEST_ASSERT(parent && child, "two accounts");
    u64 lim[ACCOUNT_CLASSES], got[ACCOUNT_CLASSES];

    limits_read(child, got);
    TEST_EXPECT_EQ(got[CLASS_ALLOC], pool, "an unset RAM class reads as the pool");
    TEST_EXPECT_EQ(got[CLASS_DEVICE], ~0ull, "and an unset device class as none");

    limits_clear(lim);
    lim[CLASS_ALLOC] = 16u * page;
    TEST_EXPECT_EQ(account_set_limits(parent, lim), 0, "a parent's ceiling");

    // A good class beside a bad one: the first in the vector would land if this were two
    // writes, so the bad one is the later class.
    limits_clear(lim);
    lim[CLASS_RETAIN] = 8u * page;
    lim[CLASS_META] = pool + page;
    TEST_EXPECT_EQ(account_set_limits(child, lim), -1, "above the pool, which is the root's ceiling");
    limits_read(child, got);
    TEST_EXPECT_EQ(got[CLASS_RETAIN], pool, "and the good class beside it did not change");
    limits_clear(lim);
    lim[CLASS_RETAIN] = 8u * page;
    lim[CLASS_ALLOC] = 32u * page;
    TEST_EXPECT_EQ(account_set_limits(child, lim), -1, "above the parent's ceiling");
    limits_read(child, got);
    TEST_EXPECT_EQ(got[CLASS_RETAIN], pool, "nor beside this one");
    TEST_EXPECT_EQ(got[CLASS_ALLOC], 16u * page, "nor the bad one, which reads the parent's");

    lim[CLASS_ALLOC] = 16u * page;
    TEST_EXPECT_EQ(account_set_limits(child, lim), 0, "control: at the ceiling is within it");
    limits_read(child, got);
    TEST_EXPECT_EQ(got[CLASS_ALLOC], 16u * page, "the class lands");
    TEST_EXPECT_EQ(got[CLASS_RETAIN], 8u * page, "with the one beside it");
    TEST_EXPECT_EQ(got[CLASS_META], pool, "and an unset one stays the default");

    // Bytes round down to whole pages: a ceiling that rounds up would pass its own check.
    lim[CLASS_ALLOC] = 2u * page + 1u;
    TEST_EXPECT_EQ(account_set_limits(child, lim), 0, "not a whole number of pages");
    limits_read(child, got);
    TEST_EXPECT_EQ(got[CLASS_ALLOC], 2u * page, "rounds down");

    // Lowering an ancestor leaves a descendant above it, and raising that descendant is
    // then refused, at the ceiling that is left.
    limits_clear(lim);
    lim[CLASS_ALLOC] = page;
    TEST_EXPECT_EQ(account_set_limits(parent, lim), 0, "a parent lowered past its child");
    limits_read(child, got);
    TEST_EXPECT_EQ(got[CLASS_ALLOC], 2u * page, "the child keeps its own figure");
    limits_clear(lim);
    lim[CLASS_ALLOC] = 3u * page;
    TEST_EXPECT_EQ(account_set_limits(child, lim), -1, "and cannot be raised past the parent");

    // Every level is asked, not only the nearest: the grandparent's is the tight one here.
    limits_clear(lim);
    TEST_EXPECT_EQ(account_set_limits(parent, lim), 0, "the parent's ceiling comes off");
    struct MemoryAccount *leaf = account_child(child);
    TEST_ASSERT(leaf != NULL, "a third level");
    lim[CLASS_ALLOC] = 3u * page;
    TEST_EXPECT_EQ(account_set_limits(child, lim), 0, "a ceiling one level up");
    limits_clear(lim);
    lim[CLASS_ALLOC] = 2u * page;
    TEST_EXPECT_EQ(account_set_limits(parent, lim), 0, "a tighter one two levels up");
    limits_clear(lim);
    lim[CLASS_ALLOC] = 3u * page;
    TEST_EXPECT_EQ(account_set_limits(leaf, lim), -1, "the leaf answers to the one two up");
    account_unref(leaf);

    // ACCOUNT_LIMIT_NONE takes the account's own ceiling off, whatever is above it.
    limits_clear(lim);
    TEST_EXPECT_EQ(account_set_limits(child, lim), 0, "none is always allowed");
    limits_read(child, got);
    TEST_EXPECT_EQ(got[CLASS_ALLOC], 2u * page, "and it reads the one above it again");
    account_unref(child);
    account_unref(parent);
}

void test_account_limit_bounds_the_room(void) {
    const u64 page = PAGE_SIZE;
    struct MemoryAccount *parent = account_child(account_root());
    struct MemoryAccount *child = parent ? account_child(parent) : NULL;
    struct MemoryAccount *sibling = parent ? account_child(parent) : NULL;
    TEST_ASSERT(parent && child && sibling, "three accounts");
    struct MemoryAccount *open = parent ? account_child(parent) : NULL;
    TEST_ASSERT(open != NULL, "and one with no limit of its own");
    u64 lim[ACCOUNT_CLASSES];
    struct account_query own, kept, above, tighter, over, other;

    // Each reading is taken with its charge on and judged after all of them are off.
    limits_clear(lim);
    lim[CLASS_ALLOC] = 8u * page;
    int rc_child = account_set_limits(child, lim);
    account_charge(child, CLASS_ALLOC, 3);
    account_query_fill(child, &own);

    limits_clear(lim);
    lim[CLASS_ALLOC] = 6u * page;
    int rc_parent = account_set_limits(parent, lim);
    account_query_fill(child, &kept);
    account_query_fill(open, &above);
    account_charge(sibling, CLASS_ALLOC, 2);
    account_query_fill(open, &tighter);

    // Below what is in use: allowed, it takes nothing back, and the room stops at zero.
    limits_clear(lim);
    lim[CLASS_ALLOC] = 2u * page;
    int rc_over = account_set_limits(child, lim);
    account_query_fill(child, &over);

    // Another class is the tight one now.
    limits_clear(lim);
    int rc_off = account_set_limits(parent, lim);
    lim[CLASS_META] = page;
    int rc_meta = account_set_limits(child, lim);
    account_query_fill(child, &other);

    account_refund(sibling, CLASS_ALLOC, 2);
    account_refund(child, CLASS_ALLOC, 3);
    account_unref(open);
    account_unref(sibling);
    account_unref(child);
    account_unref(parent);

    TEST_EXPECT_EQ(rc_child, 0, "the child's ceiling");
    TEST_EXPECT_EQ(rc_parent, 0, "the parent's");
    TEST_EXPECT_EQ(rc_over, 0, "lowering below use is allowed");
    TEST_EXPECT_EQ(rc_off, 0, "off again");
    TEST_EXPECT_EQ(rc_meta, 0, "and META's");
    TEST_EXPECT_EQ(own.headroom, 5u * page, "an account's own ceiling bounds its room");
    TEST_EXPECT_EQ(own.limiting, (u32)CLASS_ALLOC, "and names the class");
    TEST_EXPECT_EQ(kept.headroom, 5u * page, "and it reads no further up than that");
    TEST_EXPECT_EQ(above.headroom, 3u * page, "with none of its own, a parent's ceiling is nearest");
    TEST_EXPECT_EQ(tighter.headroom, page, "and a sibling's use reaches it through the parent");
    TEST_EXPECT_EQ(over.headroom, 0ull, "over its limit the room is none");
    TEST_EXPECT_EQ(over.c[CLASS_ALLOC].used, 3u * page, "and what is in use stays");
    TEST_EXPECT_EQ(other.headroom, page, "META's ceiling is the tightest room");
    TEST_EXPECT_EQ(other.limiting, (u32)CLASS_META, "and is named");
}

static void limits_ram(u64 lim[ACCOUNT_CLASSES], u64 each) {
    limits_clear(lim);
    lim[CLASS_ALLOC] = each;
    lim[CLASS_RETAIN] = each;
    lim[CLASS_META] = each;
}

// A limited account sees neither its neighbours nor the pool. Every reading has a control one
// variable away: the same place in the tree, with no limit of its own.
void test_account_query_stops_at_the_nearest_limit(void) {
    const u64 page = PAGE_SIZE;
    const u64 pool_pages = capacity_pool_pages();
    // Short of the pool, so the account's own room is more than the pool has left, and a
    // reading that took the pool into account would show it.
    const u64 ceiling = (pool_pages << PAGE_SHIFT) - page;
    struct MemoryAccount *parent = account_child(account_root());
    struct MemoryAccount *limited = parent ? account_child(parent) : NULL;
    struct MemoryAccount *open = parent ? account_child(parent) : NULL;
    struct MemoryAccount *sibling = parent ? account_child(parent) : NULL;
    struct MemoryAccount *uncle = account_child(account_root());
    TEST_ASSERT(parent && limited && open && sibling && uncle, "five accounts");
    u64 lim[ACCOUNT_CLASSES];
    struct account_query lim_full, open_full, lim_pool, open_pool, one_class, other_class, at_parent, at_root;
    u64 pool_room, spare;
    int rc_small, rc_high, rc_one, rc_parent;
    u32 tries = 0;

    // Each reading is taken with its charge on and judged after all of them are off.
    account_charge(limited, CLASS_ALLOC, 3);
    do {
        limits_clear(lim);
        rc_parent = account_set_limits(parent, lim);
        limits_ram(lim, 8u * page);
        rc_small = account_set_limits(limited, lim);

        // What is parked is in the pool and not on the ledger, and the runner releases it should a line
        // below go wrong.
        test_pool_leave(1);
        spare = capacity_pool_spare();
        account_query_fill(limited, &lim_full);
        account_query_fill(open, &open_full);
        (void)capacity_pool_unpark_all_for_test();

        limits_ram(lim, ceiling);
        rc_high = account_set_limits(limited, lim);
        const u32 extra = 16u;
        capacity_pool_park_for_test(extra);
        pool_room = (pool_pages - capacity_pool_taken()) << PAGE_SHIFT;
        account_query_fill(limited, &lim_pool);
        account_query_fill(open, &open_pool);

        limits_clear(lim);
        lim[CLASS_ALLOC] = ceiling;
        rc_one = account_set_limits(limited, lim);
        account_query_fill(limited, &one_class);
        capacity_pool_unpark_for_test(extra);

        // Nor on the ledger: the classes left open still read up to the root.
        const u64 fake = pool_pages - meta_of(account_root()) - 1u;
        account_charge(uncle, CLASS_META, fake);
        account_query_fill(limited, &other_class);
        account_refund(uncle, CLASS_META, fake);

        // The nearest limit can be an ancestor's, with the pool nearly gone above it, which does not
        // show below that limit.
        limits_ram(lim, 64u * page);
        if (rc_parent == 0) rc_parent = account_set_limits(parent, lim);
        capacity_pool_park_for_test((u32)pool_pages - capacity_pool_charged() - 1u);
        account_query_fill(open, &at_parent);
        account_query_fill(uncle, &at_root);
    } while (!test_pool_back() && ++tries < TEST_POOL_TRIES);
    u64 parent_alloc = alloc_of(parent);
    u64 parent_meta = meta_of(parent);

    account_refund(limited, CLASS_ALLOC, 3);
    account_unref(uncle);
    account_unref(sibling);
    account_unref(open);
    account_unref(limited);
    account_unref(parent);

    TEST_EXPECT_EQ(rc_small, 0, "a limit in every RAM class");
    TEST_EXPECT_EQ(rc_high, 0, "a higher one");
    TEST_EXPECT_EQ(rc_one, 0, "one class only");
    TEST_EXPECT_EQ(rc_parent, 0, "the parent's");

    TEST_ASSERT(tries < TEST_POOL_TRIES, "premise: a pool that nobody else moves");
    TEST_EXPECT_EQ(lim_full.headroom, 5u * page, "a pool with one page left does not reach it");
    TEST_EXPECT_EQ(lim_full.limiting, (u32)CLASS_ALLOC, "and its own class is named");
    TEST_EXPECT_EQ(open_full.headroom, page + (spare << PAGE_SHIFT), "with no limit of its own, it does");

    TEST_ASSERT(pool_room < ceiling - 3u * page, "the pool is the tighter figure here");
    TEST_EXPECT_EQ(lim_pool.headroom, ceiling - 3u * page, "the pool does not reach it");
    TEST_EXPECT_EQ(open_pool.headroom, pool_room, "with no limit of its own, the pool does");
    TEST_EXPECT_EQ(one_class.headroom, pool_room, "nor does a limit in one class stop the others");
    TEST_EXPECT_EQ(other_class.headroom, page, "a limit in one class stops that class only");
    TEST_EXPECT_EQ(other_class.limiting, (u32)CLASS_META, "and the open class is named");

    u64 most = parent_alloc > parent_meta ? parent_alloc : parent_meta;
    TEST_EXPECT_EQ(at_parent.headroom, (64u - most) * page, "it stops at an ancestor's limit");
    TEST_EXPECT_EQ(at_parent.c[CLASS_ALLOC].limit, 64u * page, "a class with no limit reads the nearest one");
    TEST_EXPECT_EQ(lim_full.c[CLASS_ALLOC].limit, 8u * page, "and its own when it has one");
    TEST_EXPECT_EQ(at_root.headroom, page + (spare << PAGE_SHIFT), "and above that limit it was the pool");
    TEST_EXPECT_EQ(at_root.c[CLASS_ALLOC].limit, pool_pages << PAGE_SHIFT, "with none on the way, the pool");
}

// A control handle holds one reference, has no dup, closes on exec and at the Proc's end.
void test_account_handle_is_the_control(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "a Proc");
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    account_ref(a);     // this test's, so the count can be read once the handle has gone
    hidx_t h = handle_alloc_cloexec(p, KOBJ_ACCOUNT, RIGHT_READ | RIGHT_WRITE, a, true);
    TEST_ASSERT(h >= 0, "a handle takes over the creator's reference");
    TEST_EXPECT_EQ(__atomic_load_n(&a->refs, __ATOMIC_RELAXED), 2u, "the handle and this test");

    struct Handle hh;
    TEST_EXPECT_EQ(handle_get(p, h, &hh), 0, "a lookup");
    TEST_EXPECT_EQ((int)hh.kind, (int)KOBJ_ACCOUNT, "finds the kind");
    TEST_ASSERT(hh.obj == a, "and the account");
    TEST_EXPECT_EQ(__atomic_load_n(&a->refs, __ATOMIC_RELAXED), 3u, "and holds it for the borrow");
    handle_put(&hh);
    TEST_EXPECT_EQ(__atomic_load_n(&a->refs, __ATOMIC_RELAXED), 2u, "the put gives that back");

    TEST_EXPECT_EQ((int)handle_dup(p, h, RIGHT_READ), -1, "the kind has no dup");
    TEST_EXPECT_EQ(handle_dup_posix_checked(p, h, 0, false), -T_E_ACCES, "nor a lowest-free one");
    TEST_EXPECT_EQ(handle_dup_to_checked(p, h, 40, false), -T_E_ACCES, "nor one onto a chosen slot");
    hidx_t other = handle_alloc(p, KOBJ_PROCESS, RIGHT_READ, NULL);
    TEST_ASSERT(other >= 0, "a transferable kind beside it");
    TEST_EXPECT_EQ(handle_dup_to_checked(p, other, 40, false), 40, "control: that kind dups onto the slot");
    TEST_ASSERT(handle_dup_posix_checked(p, other, 0, false) >= 0, "control: and to the lowest free");
    TEST_EXPECT_EQ(__atomic_load_n(&a->refs, __ATOMIC_RELAXED), 2u, "and a refused one holds nothing");

    TEST_EXPECT_EQ(handle_get_cloexec(p, h), 1, "made close-on-exec");
    TEST_EXPECT_EQ(handle_close_on_exec(p), 1, "so an exec closes it");
    TEST_EXPECT_EQ(handle_get(p, h, &hh), -1, "it is gone");
    TEST_EXPECT_EQ(__atomic_load_n(&a->refs, __ATOMIC_RELAXED), 1u, "and let go of the account");

    // Userspace clearing the flag keeps nothing past an exec.
    account_ref(a);
    h = handle_alloc_cloexec(p, KOBJ_ACCOUNT, RIGHT_READ | RIGHT_WRITE, a, false);
    TEST_ASSERT(h >= 0, "a handle with the flag clear");
    TEST_EXPECT_EQ(handle_get_cloexec(p, h), 0, "reads clear");
    TEST_EXPECT_EQ(handle_close_on_exec(p), 1, "an exec closes it anyway");
    TEST_EXPECT_EQ(handle_get(p, h, &hh), -1, "it is gone too");
    TEST_EXPECT_EQ(__atomic_load_n(&a->refs, __ATOMIC_RELAXED), 1u, "and let go of the account too");

    // The end of the Proc: the last handle it holds lets go the same way.
    account_ref(a);
    h = handle_alloc_cloexec(p, KOBJ_ACCOUNT, RIGHT_READ | RIGHT_WRITE, a, false);
    TEST_ASSERT(h >= 0, "a second handle");
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_EXPECT_EQ(__atomic_load_n(&a->refs, __ATOMIC_RELAXED), 1u, "a Proc's end closes it");
    account_unref(a);
}

// Section 13: a fork's table copy does not take the kind, so control cannot leave the Proc
// that holds it. handle_table_copy_into is that copy; an entry-shape rfork makes none.
void test_account_fork_does_not_copy_the_handle(void) {
    struct Proc *parent = proc_alloc();
    struct Proc *child = proc_alloc();
    struct MemoryAccount *a = account_child(account_root());
    hidx_t acct = -1, control = -1;
    int copied = -1, got_account = -99, got_control = -99;
    if (parent && child && a) {
        acct = handle_alloc_cloexec(parent, KOBJ_ACCOUNT, RIGHT_READ | RIGHT_WRITE, a, false);
        // A transferable kind in the same table, so a copy that copies nothing cannot pass.
        control = handle_alloc(parent, KOBJ_PROCESS, RIGHT_READ, NULL);
        copied = handle_table_copy_into(child, parent);
        struct Handle hh;
        got_control = handle_get(child, control, &hh);
        if (got_control == 0) handle_put(&hh);
        got_account = handle_get(child, acct, &hh);
        if (got_account == 0) handle_put(&hh);
    }
    if (child) { child->state = PROC_STATE_ZOMBIE; proc_free(child); }
    if (parent) { parent->state = PROC_STATE_ZOMBIE; proc_free(parent); }
    if (a && acct < 0) account_unref(a);
    TEST_ASSERT(parent && child && a, "the fixture");
    TEST_ASSERT(acct >= 0 && control >= 0, "both handles");
    TEST_EXPECT_EQ(copied, 1, "one slot copied");
    TEST_EXPECT_EQ(got_control, 0, "control: a transferable handle is copied");
    TEST_EXPECT_EQ(got_account, -1, "an account's is not");
}

// What needs a record in user memory is capacity-probe's, from EL0. A test thread has none,
// and that is the control here: a kernel address passes every gate before the range check,
// so each refusal below is one variable away from reaching it.
void test_account_syscall_refuses_by_name(void) {
    struct account_query rec;
    const u64 va = (u64)&rec;
    const u64 size = sizeof(rec);
    const u64 self = (u64)(s64)ACCOUNT_SELF;
    u64 op;

    TEST_EXPECT_EQ(account_call(self, ACCOUNT_QUERY, va, size), (s64)-T_E_FAULT,
                   "control: a well-formed call stops at the range check");
    TEST_EXPECT_EQ(account_call(self, ACCOUNT_QUERY, 0, size), (s64)-T_E_FAULT,
                   "a null record is no record");
    TEST_EXPECT_EQ(account_call(self, 0, va, size), (s64)-T_E_INVAL, "zero is no operation");
    TEST_EXPECT_EQ(account_call(self, ALLOCATE_FUNDED + 1u, va, size), (s64)-T_E_INVAL,
                   "nor is one past the last");
    for (op = VOUCHER_CREATE; op <= ALLOCATE_FUNDED; op++) {
        u64 own = op == ALLOCATE_FUNDED ? sizeof(struct account_fund_rec) : sizeof(struct account_voucher_rec);
        TEST_EXPECT_EQ(account_call(self, op, va, own), (s64)-T_E_FAULT, "a voucher's record is read");
        TEST_EXPECT_EQ(account_call(self, op, va, size), (s64)-T_E_INVAL, "when it has its own size");
    }
    TEST_EXPECT_EQ(account_call(3, ALLOCATE_FUNDED, va, sizeof(struct account_fund_rec)), (s64)-T_E_INVAL,
                   "a server allocates for itself only: who pays is the voucher's");
    TEST_EXPECT_EQ(account_call(self, ACCOUNT_CHILD, va, sizeof(struct account_child_rec)),
                   (s64)-T_E_FAULT, "control: a child's record stops at the range check too");
    TEST_EXPECT_EQ(account_call(self, ACCOUNT_CHILD, va, size), (s64)-T_E_INVAL,
                   "each operation has its own record size");
    TEST_EXPECT_EQ(account_call(self, ACCOUNT_SET_LIMITS, va, sizeof(struct account_limits_rec)),
                   (s64)-T_E_ACCES, "nobody adjusts their own account");
    TEST_EXPECT_EQ(account_call(self, ACCOUNT_SET_LIMITS, va, size), (s64)-T_E_INVAL,
                   "and the record's shape comes before that");
    TEST_EXPECT_EQ(account_call(3, ACCOUNT_QUERY, va, size), (s64)-T_E_BADF,
                   "a number naming no account is no handle");
    TEST_EXPECT_EQ(account_call(0xffffffffull, ACCOUNT_QUERY, va, size), (s64)-T_E_BADF,
                   "the self selector is sign-extended, compared at full width");
    TEST_EXPECT_EQ(account_call(self, ACCOUNT_QUERY, va, size - 1u), (s64)-T_E_INVAL,
                   "a short record");
    TEST_EXPECT_EQ(account_call(self, ACCOUNT_QUERY, va, size + 1u), (s64)-T_E_INVAL,
                   "a long record");
}

// Section 15's fid count, read as the query reports it.
static u64 fids_of(struct MemoryAccount *a) {
    struct account_query2 q;
    account_query2_fill(a, &q);
    return q.fids.used;
}

static void fill_sentinel(struct account_query2 *q) {
    for (unsigned i = 0; i < sizeof(*q); i++) ((u8 *)q)[i] = 0xa5u;
}

// Vote M97: version 2 is version 1's record, then the fid triple. The record starts as a
// sentinel, so a field the fill never wrote cannot pass for zero.
void test_account_query_v2_reports_the_fid_triple(void) {
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    struct account_query2 q;
    struct account_query v1;
    fill_sentinel(&q);
    account_query2_fill(a, &q);
    account_query_fill(a, &v1);
    account_unref(a);

    TEST_EXPECT_EQ(q.q.h.version, ACCOUNT_QUERY_VERSION2, "a version-2 reply names version 2");
    TEST_EXPECT_EQ(q.q.h.size, 192u, "and its 192 bytes");
    TEST_EXPECT_EQ(q.fids.used, 0ull, "a fresh account holds no fid slots");
    TEST_EXPECT_EQ(q.fids.reserved, 0ull, "the fid triple reserves nothing");
    TEST_EXPECT_EQ(q.fids.limit, ACCOUNT_LIMIT_NONE, "and has no ceiling while the count refuses nothing");
    TEST_EXPECT_EQ(q.q.h.flags, 0u, "the header's flags are zero in version 2 too");
    TEST_EXPECT_EQ(q.q.h.pad, 0u, "and so is its pad");
    TEST_EXPECT_EQ(q.q.h.incarnation, v1.h.incarnation, "the first 168 bytes are version 1's record of the same account");
    TEST_EXPECT_EQ(q.q.c[CLASS_ALLOC].limit, v1.c[CLASS_ALLOC].limit, "with version 1's class figures");
    TEST_EXPECT_EQ(q.q.c[CLASS_DEVICE].limit, v1.c[CLASS_DEVICE].limit, "in every class");
    TEST_EXPECT_EQ(q.q.level, v1.level, "and version 1's level");
}

// Section 15: a slot is charged to its account and every ancestor, so a parent's figure is
// its subtree's sum. A refund past zero, and an account dying with slots still counted, are
// broken pairings, counted as the page classes' are.
void test_account_fid_count_is_the_subtree_sum(void) {
    struct MemoryAccount *top = account_child(account_root());
    struct MemoryAccount *mid = top ? account_child(top) : NULL;
    struct MemoryAccount *leaf = mid ? account_child(mid) : NULL;
    struct MemoryAccount *sibling = mid ? account_child(mid) : NULL;
    struct MemoryAccount *doomed = top ? account_child(top) : NULL;
    TEST_ASSERT(top && mid && leaf && sibling && doomed, "five accounts");
    const u64 before = account_unpaired();

    account_fid_charge(leaf);
    u64 leaf_on = fids_of(leaf), mid_on = fids_of(mid), top_on = fids_of(top);
    u64 sibling_on = fids_of(sibling);
    account_fid_refund(leaf);
    u64 leaf_off = fids_of(leaf), mid_off = fids_of(mid), top_off = fids_of(top);
    u64 paired = account_unpaired() - before;

    // The sibling's slot holds the ancestors above zero, so a refund that went on up past
    // the empty leaf would show there.
    account_fid_charge(sibling);
    u64 mark = account_unpaired();
    account_fid_refund(leaf);
    u64 past_zero = account_unpaired() - mark;
    u64 mid_kept = fids_of(mid), top_kept = fids_of(top);
    account_fid_refund(sibling);

    // The dead account's slot stays in its parent's sum until a refund there takes it back.
    account_fid_charge(doomed);
    mark = account_unpaired();
    account_unref(doomed);
    u64 died = account_unpaired() - mark;
    u64 top_died = fids_of(top);
    account_fid_refund(top);
    u64 top_back = fids_of(top);

    account_unref(sibling);
    account_unref(leaf);
    account_unref(mid);
    account_unref(top);
    account_unpaired_rewind_for_test(before);

    TEST_EXPECT_EQ(leaf_on, 1ull, "a slot is counted in the account that holds it");
    TEST_EXPECT_EQ(mid_on, 1ull, "and in its parent, whose figure is the subtree's sum");
    TEST_EXPECT_EQ(top_on, 1ull, "and in every ancestor above that");
    TEST_EXPECT_EQ(sibling_on, 0ull, "but not in a sibling");
    TEST_EXPECT_EQ(leaf_off, 0ull, "the refund takes it off the account");
    TEST_EXPECT_EQ(mid_off, 0ull, "and off its parent");
    TEST_EXPECT_EQ(top_off, 0ull, "and off every ancestor");
    TEST_EXPECT_EQ(paired, 0ull, "a paired charge and refund count nothing unpaired");
    TEST_EXPECT_EQ(past_zero, 1ull, "a fid refund past zero is counted");
    TEST_EXPECT_EQ(mid_kept, 1ull, "and takes nothing from the parent");
    TEST_EXPECT_EQ(top_kept, 1ull, "or from any ancestor");
    TEST_EXPECT_EQ(died, 1ull, "an account dying with a fid slot counted is counted");
    TEST_EXPECT_EQ(top_died, 1ull, "and its parent keeps the slot");
    TEST_EXPECT_EQ(top_back, 0ull, "until a refund of the parent's own");
}

// A caller that knows only version 1 gets the 168 bytes it knew and nothing past them. The
// account holds a slot, so a fill that reached the triple would write a figure there.
void test_account_query_v1_writes_no_byte_past_168(void) {
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    account_fid_charge(a);
    struct account_query2 v1, v2;
    fill_sentinel(&v1);
    fill_sentinel(&v2);
    account_query_fill(a, &v1.q);
    account_query2_fill(a, &v2);
    account_fid_refund(a);
    account_unref(a);

    unsigned v1_past = 0, v2_past = 0;
    for (unsigned i = sizeof(struct account_query); i < sizeof(struct account_query2); i++) {
        if (((const u8 *)&v1)[i] != 0xa5u) v1_past++;
        if (((const u8 *)&v2)[i] != 0xa5u) v2_past++;
    }
    TEST_EXPECT_EQ(v1.q.h.version, ACCOUNT_VERSION, "a version-1 reply names version 1");
    TEST_EXPECT_EQ(v1.q.h.size, 168u, "and its 168 bytes");
    TEST_EXPECT_EQ(v1_past, 0u, "and writes no byte past them");
    TEST_EXPECT_EQ(v2_past, 24u, "control: a version-2 fill writes every byte of the fid triple");
    TEST_EXPECT_EQ(v2.fids.used, 1ull, "control: and the slot shows there");
}

// Version 3 has the room of each class: under its nearest limit, wherever on the way up that is,
// and for a RAM class that meets none in the pool. The tightest class alone, which `headroom`
// gives, says nothing of the others.
// What an account with no limit on its way up may have of a RAM class: what the pool has that is not taken, and
// but for ALLOC no more than the pool less what the class holds.
static u64 unlimited_room(unsigned cls) {
    const u64 pool = capacity_pool_pages(), unused = pool - capacity_pool_taken();
    const u64 used = cls == CLASS_ALLOC ? 0u : account_used(account_root(), cls), left = pool > used ? pool - used : 0u;
    return (left < unused ? left : unused) << PAGE_SHIFT;
}

void test_account_query_v3_has_the_room_of_each_class(void) {
    struct MemoryAccount *up = account_child(account_root()), *a = up ? account_child(up) : NULL;
    TEST_ASSERT(a != NULL, "an account below another");
    struct account_query3 bare, q;
    u64 alloc, meta, retain, left;
    u32 tries = 0;
    do {
        test_pool_leave(~0u);       // all of it
        account_query3_fill(a, &bare);
        alloc = unlimited_room(CLASS_ALLOC);
        meta = unlimited_room(CLASS_META);
        retain = unlimited_room(CLASS_RETAIN);
    } while (!test_pool_back() && ++tries < TEST_POOL_TRIES);
    u64 all = alloc < meta ? alloc : meta;
    if (retain < all) all = retain;
    u64 of_up[ACCOUNT_CLASSES] = { 9u << PAGE_SHIFT, ~0ull, ~0ull, ~0ull };
    u64 of_a[ACCOUNT_CLASSES]  = { ~0ull, ~0ull, 7u << PAGE_SHIFT, 3u << PAGE_SHIFT };
    bool set = account_set_limits(up, of_up) == 0 && account_set_limits(a, of_a) == 0;
    account_charge(a, CLASS_ALLOC, 2);
    account_charge(up, CLASS_ALLOC, 1);         // a neighbour's, under the same limit
    if (tries < TEST_POOL_TRIES) tries = 0;
    do {
        for (unsigned i = 0; i < sizeof(q); i++) ((u8 *)&q)[i] = 0xa5u;
        test_pool_leave(~0u);
        account_query3_fill(a, &q);
        left = unlimited_room(CLASS_RETAIN);
    } while (!test_pool_back() && ++tries < TEST_POOL_TRIES);
    account_refund(up, CLASS_ALLOC, 1);
    account_refund(a, CLASS_ALLOC, 2);
    account_unref(a);
    account_unref(up);

    TEST_ASSERT(tries < TEST_POOL_TRIES, "premise: a pool that nobody else moves");
    TEST_ASSERT(bare.room[CLASS_ALLOC] == alloc && bare.room[CLASS_META] == meta && bare.room[CLASS_RETAIN] == retain,
                "with no limit on the way up every RAM class has what the pool has");
    TEST_ASSERT(bare.room[CLASS_DEVICE] > all, "and device memory, which is not the pool's, more");
    TEST_EXPECT_EQ(bare.q.q.headroom, all, "headroom too");
    TEST_ASSERT(set, "limits on both");
    TEST_ASSERT(q.q.q.h.version == ACCOUNT_QUERY_VERSION3 && q.q.q.h.size == 224u, "version 3 is 224 bytes");
    TEST_EXPECT_EQ(q.q.fids.limit, ACCOUNT_LIMIT_NONE, "with version 2's record in front");
    TEST_EXPECT_EQ(q.room[CLASS_ALLOC], 6ull << PAGE_SHIFT, "what an ancestor's limit leaves, after a neighbour too");
    TEST_EXPECT_EQ(q.room[CLASS_META], 7ull << PAGE_SHIFT, "what the account's own does");
    TEST_EXPECT_EQ(q.room[CLASS_DEVICE], 3ull << PAGE_SHIFT, "in every class");
    TEST_EXPECT_EQ(q.room[CLASS_RETAIN], left, "and with no limit what the pool has");
    TEST_EXPECT_EQ(q.q.q.headroom, 3ull << PAGE_SHIFT, "headroom is one of them");
    TEST_EXPECT_EQ(q.q.q.limiting, (u32)CLASS_DEVICE, "the class that is named");
}

// A driver's DMA is on the ledger and out of the kernel's reserve. Nobody is refused for it where no limit is
// set, so nobody's room is less by it either.
void test_account_room_is_not_less_by_what_no_pool_pays(void) {
    struct MemoryAccount *a = account_child(account_root()), *driver = a ? account_child(account_root()) : NULL;
    TEST_ASSERT(driver != NULL, "a program's account and a driver's");
    struct account_query3 before, with, paid;
    u64 spare;
    u32 tries = 0;
    do {
        test_pool_leave(5);
        spare = capacity_pool_spare();
        account_query3_fill(a, &paid);
        (void)capacity_pool_unpark_all_for_test();
        account_query3_fill(a, &before);
        const u64 most = capacity_pool_pages() - pooled() - 5u;     // all but five pages of what the ledger has room for
        account_charge(driver, CLASS_ALLOC, most);
        account_unpool_for_test((s64)most);
        account_query3_fill(a, &with);
        account_unpool_for_test(-(s64)most);
        account_refund(driver, CLASS_ALLOC, most);
    } while (!test_pool_back() && ++tries < TEST_POOL_TRIES);
    account_unref(driver);
    account_unref(a);

    TEST_ASSERT(tries < TEST_POOL_TRIES, "premise: a pool that nobody else moves");
    TEST_ASSERT(before.room[CLASS_ALLOC] > 5ull << PAGE_SHIFT, "there is more than five pages");
    TEST_EXPECT_EQ(with.room[CLASS_ALLOC], before.room[CLASS_ALLOC], "the room is what it was");
    TEST_EXPECT_EQ(with.q.q.headroom, before.q.q.headroom, "and the headroom");
    TEST_EXPECT_EQ(paid.room[CLASS_ALLOC], (5ull + spare) << PAGE_SHIFT, "control: pages of the pool's do lessen it");
}

// Nor by the pages that a cache would give back, in a pool with little left.
void test_account_room_is_not_less_by_what_a_cache_holds(void) {
    enum { N = 48 };
    static struct page *got[N];
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "a program's account");
    struct account_query3 before, with, paid;
    bool all;
    u64 spare;
    u32 tries = 0;
    do {
        all = true;
        test_pool_leave(2u * N);        // of what is charged, so these pages are had whatever is spare already
        spare = capacity_pool_spare();
        account_query3_fill(a, &before);
        for (u32 i = 0; i < N; i++) all = (got[i] = alloc_user_cache_page(account_system_cache())) != NULL && all;
        account_query3_fill(a, &with);
        for (u32 i = 0; i < N; i++) if (got[i]) free_pages(got[i], 0);
        for (u32 i = 0; i < N; i++) all = (got[i] = alloc_user_pages_for(a, 0, 0, false)) != NULL && all;
        account_query3_fill(a, &paid);
        for (u32 i = 0; i < N; i++) if (got[i]) free_pages(got[i], 0);
    } while (!test_pool_back() && ++tries < TEST_POOL_TRIES);
    account_unref(a);

    TEST_ASSERT(tries < TEST_POOL_TRIES, "premise: a pool that nobody else moves");
    TEST_ASSERT(all && before.room[CLASS_ALLOC] == (2ull * N + spare) << PAGE_SHIFT, "premise: every page, and the pool is what is short");
    TEST_EXPECT_EQ(with.room[CLASS_ALLOC], before.room[CLASS_ALLOC], "the room is what it was");
    TEST_EXPECT_EQ(with.q.q.headroom, before.q.q.headroom, "and the headroom");
    TEST_EXPECT_EQ(paid.room[CLASS_ALLOC] + ((u64)N << PAGE_SHIFT), before.room[CLASS_ALLOC], "control: a program's own do lessen it");
}

static struct account_rec_hdr rec_hdr(u32 version, u32 size) {
    struct account_rec_hdr h = { .version = version, .size = size, .flags = 0u, .pad = 0u,
                                 .incarnation = 0u };
    return h;
}

// Section 13's header rule with two query versions: each version has its own size, and only
// the query has a second. The header check is the predicate below, which a test thread
// reaches directly: its record is no user memory, so the call stops at the range check, and
// what the call shows here is the size gate in front of it.
void test_account_query_version_pairs_with_size(void) {
    struct account_rec_hdr v1_168 = rec_hdr(ACCOUNT_VERSION, 168u);
    struct account_rec_hdr v2_192 = rec_hdr(ACCOUNT_QUERY_VERSION2, 192u);
    struct account_rec_hdr v2_168 = rec_hdr(ACCOUNT_QUERY_VERSION2, 168u);
    struct account_rec_hdr v1_192 = rec_hdr(ACCOUNT_VERSION, 192u);
    struct account_rec_hdr v1_32 = rec_hdr(ACCOUNT_VERSION, 32u);
    struct account_rec_hdr v2_32 = rec_hdr(ACCOUNT_QUERY_VERSION2, 32u);
    struct account_rec_hdr v0_176 = rec_hdr(0u, 176u);
    struct account_rec_hdr v2_flagged = rec_hdr(ACCOUNT_QUERY_VERSION2, 192u);
    v2_flagged.flags = 1u;

    TEST_ASSERT(account_rec_hdr_ok(ACCOUNT_QUERY, 168u, &v1_168), "control: version 1 in 168 bytes is a query");
    TEST_ASSERT(account_rec_hdr_ok(ACCOUNT_QUERY, 192u, &v2_192), "control: version 2 in 192 bytes is a query");
    TEST_ASSERT(!account_rec_hdr_ok(ACCOUNT_QUERY, 168u, &v2_168), "version 2 in a 168-byte record is EINVAL");
    TEST_ASSERT(!account_rec_hdr_ok(ACCOUNT_QUERY, 192u, &v1_192), "version 1 in a 192-byte record is EINVAL");
    TEST_ASSERT(!account_rec_hdr_ok(ACCOUNT_QUERY, 192u, &v2_168), "a header's size must be the record's");
    TEST_ASSERT(!account_rec_hdr_ok(ACCOUNT_QUERY, 192u, &v2_flagged), "version 2's flags are zero too");
    TEST_ASSERT(!account_rec_hdr_ok(ACCOUNT_QUERY, 176u, &v0_176), "a size with no version is not matched by version 0");
    TEST_ASSERT(account_rec_hdr_ok(ACCOUNT_CHILD, 32u, &v1_32), "control: a child's record is version 1");
    TEST_ASSERT(!account_rec_hdr_ok(ACCOUNT_CHILD, 32u, &v2_32), "and only the query has a version 2");
    struct account_rec_hdr v3_224 = rec_hdr(ACCOUNT_QUERY_VERSION3, 224u), v2_224 = rec_hdr(ACCOUNT_QUERY_VERSION2, 224u);
    struct account_rec_hdr v1_24 = rec_hdr(ACCOUNT_VERSION, 24u);
    TEST_ASSERT(account_rec_hdr_ok(ACCOUNT_QUERY, 224u, &v3_224), "version 3 in 224 bytes is a query");
    TEST_ASSERT(!account_rec_hdr_ok(ACCOUNT_QUERY, 224u, &v2_224), "and version 2 is not");
    TEST_ASSERT(account_rec_hdr_ok(ACCOUNT_WATCH, 24u, &v1_24), "a watch's record is the header");
    TEST_ASSERT(!account_rec_hdr_ok(ACCOUNT_WATCH, 32u, &v1_32), "and no more");

    struct account_query2 rec;
    const u64 va = (u64)&rec;
    const u64 self = (u64)(s64)ACCOUNT_SELF;
    TEST_EXPECT_EQ(account_call(self, ACCOUNT_QUERY, va, sizeof(rec)), (s64)-T_E_FAULT,
                   "control: a 192-byte query passes the size gate and stops at the range check");
    TEST_EXPECT_EQ(account_call(self, ACCOUNT_QUERY, va, sizeof(rec) - 1u), (s64)-T_E_INVAL,
                   "one byte short of version 2 is EINVAL at the size gate");
    TEST_EXPECT_EQ(account_call(self, ACCOUNT_QUERY, va, sizeof(rec) + 1u), (s64)-T_E_INVAL,
                   "and one byte past it");
    TEST_EXPECT_EQ(account_call(self, ACCOUNT_QUERY, va, 176u), (s64)-T_E_INVAL,
                   "a size between the two versions is EINVAL");
    TEST_EXPECT_EQ(account_call(self, ACCOUNT_CHILD, va, sizeof(rec)), (s64)-T_E_INVAL,
                   "a child's record has no 192-byte version");
    TEST_EXPECT_EQ(account_call(self, ACCOUNT_SET_LIMITS, va, sizeof(rec)), (s64)-T_E_INVAL,
                   "nor a limits record, and the size gate comes before the self refusal");
}

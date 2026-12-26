// Vouchers, MM-2c (docs/SHARED-MEMORY-ACCOUNTING.md sections 5 and 13): the core, over a list
// that no connection owns. The two ends are test_devsrv_conn.c's, the object that is bought
// with one test_dma_handle.c's.
#include "test.h"

#include <thylacine/errno.h>
#include <thylacine/image.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/types.h>
#include <thylacine/voucher.h>

#include "../../mm/phys.h"
#include "../../mm/slub.h"

#define PROGRAMS (VOUCHERS_PER_LIST / VOUCHERS_PER_MAKER)
#define MAKER f.m[0], VOUCHER_EXEMPT        // a program, with no bound of its own
#define OTHER f.m[PROGRAMS], VOUCHER_EXEMPT
#define USED(a) account_used((a), CLASS_ALLOC)
#define HELD(a) account_reserved_for_test((a), CLASS_ALLOC)
#define VC(c, msg) do { if (!(c)) { error = msg; goto done; } } while (0)

struct vt {
    struct MemoryAccount *up, *a;       // a parent and the account that pays
    struct voucher_list   l;
    struct voucher_maker *m[PROGRAMS + 1u];
    u64                   live, makers, accounts, unpaired;
    u32                   pool;
};
static bool vt_begin(struct vt *f) {
    *f = (struct vt){ .live = voucher_live_for_test(), .makers = voucher_makers_live_for_test(), .unpaired = account_unpaired(),
                      .accounts = account_used(account_root(), CLASS_META), .pool = capacity_pool_charged() };
    f->up = account_child(account_root());
    f->a  = f->up ? account_child(f->up) : NULL;
    bool ok = f->a != NULL;
    for (u32 i = 0; i <= PROGRAMS; i++) ok = (f->m[i] = voucher_maker_new()) != NULL && ok;
    return ok;
}
// Whatever a test left in the list ends as with its connection.
static const char *vt_end(struct vt *f, const char *error) {
    voucher_list_close(&f->l);
    if (!error && f->a && (USED(f->a) || HELD(f->a) || HELD(f->up))) error = "nothing stays set aside";
    for (u32 i = 0; i <= PROGRAMS; i++) {
        if (!error && f->m[i] && voucher_maker_pages_for_test(f->m[i])) error = "nor by any program";
        if (f->m[i]) voucher_maker_unref(f->m[i]);
    }
    if (!error && voucher_makers_live_for_test() != f->makers) error = "no program is kept";
    if (f->a) account_unref(f->a);
    if (f->up) account_unref(f->up);
    if (!error && voucher_live_for_test() != f->live) error = "no voucher is left";
    if (!error && account_unpaired() != f->unpaired) error = "nor a page given back twice";
    if (!error && account_used(account_root(), CLASS_META) != f->accounts) error = "nor an account";
    if (!error && capacity_pool_charged() != f->pool) error = "nor a page out of the pool";
    return error;
}
static bool vt_limit(struct MemoryAccount *a, u64 pages) {
    u64 lim[ACCOUNT_CLASSES];
    for (unsigned cls = 0; cls < ACCOUNT_CLASSES; cls++) lim[cls] = ACCOUNT_LIMIT_NONE;
    lim[CLASS_ALLOC] = pages << PAGE_SHIFT;
    return account_set_limits(a, lim) == 0;
}

// Set aside on every level, seen by the query, out of everybody's room, and back at the close.
void test_voucher_sets_pages_aside(void) {
    struct vt f;
    const char *error = NULL;
    struct account_query q;
    u64 id = 0, two = 0;
    VC(vt_begin(&f), "two accounts");
    VC(voucher_make(&f.l, f.a, MAKER, CLASS_ALLOC, 6, &id) == 0 && id != 0u, "a voucher for six pages");
    VC(HELD(f.a) == 6u && HELD(f.up) == 6u && USED(f.a) == 0u, "set aside on both levels, and not used");
    account_query_fill(f.a, &q);
    VC(q.c[CLASS_ALLOC].reserved == 6u * PAGE_SIZE && q.c[CLASS_ALLOC].used == 0u, "the query says so");
    VC(vt_limit(f.up, 8), "the parent may have eight");
    account_query_fill(f.a, &q);
    VC(q.headroom == 2u * PAGE_SIZE, "of which two are left");
    VC(voucher_make(&f.l, f.a, MAKER, CLASS_ALLOC, 3, &two) == -T_E_NOMEM, "three more are refused");
    VC(HELD(f.a) == 6u && HELD(f.up) == 6u && f.l.n == 1u && voucher_live_for_test() == f.live + 1u,
       "and leave nothing on either level");
    VC(voucher_make(&f.l, f.a, MAKER, CLASS_ALLOC, ~0ull, &two) == -T_E_NOMEM, "nor all there are");
    VC(voucher_make(&f.l, f.a, MAKER, CLASS_ALLOC, 2, &two) == 0 && two != id, "two fit, under a number of their own");
    VC(voucher_close(&f.l, id, f.up) == -T_E_STALE && voucher_close(&f.l, id + 1u, f.a) == -T_E_STALE,
       "neither another account nor another number closes it");
    VC(voucher_close(&f.l, id, f.a) == 0 && HELD(f.a) == 2u && HELD(f.up) == 2u, "closed, its pages are free");
    VC(voucher_close(&f.l, id, f.a) == -T_E_STALE, "once");
done:
    error = vt_end(&f, error);
    TEST_ASSERT(error == NULL, error);
}

// Drawn, spent on a block, and the rest back in the voucher; the block's end frees its price.
void test_voucher_pays_for_a_block(void) {
    struct vt f;
    const char *error = NULL;
    struct funding fund = { 0 }, more = { 0 };
    struct page *block = NULL;
    u64 id = 0, left = 0;
    VC(vt_begin(&f), "two accounts");
    VC(voucher_make(&f.l, f.a, MAKER, CLASS_ALLOC, 8, &id) == 0, "a voucher for eight pages");
    VC(voucher_draw(&f.l, id + 1u, CLASS_ALLOC, 1, &fund, &left) == -T_E_STALE && left == 0u,
       "a number that names nothing");
    VC(voucher_draw(&f.l, id, CLASS_DEVICE, 1, &fund, &left) == -T_E_STALE && !fund.account, "nor another class");
    VC(voucher_draw(&f.l, id, CLASS_ALLOC, 9, &fund, &left) == -T_E_NOMEM && left == 8u && !fund.account,
       "nine are too many, and it says what there is");
    VC(voucher_draw(&f.l, id, CLASS_ALLOC, 6, &fund, &left) == 0 && fund.pages == 6u, "six are drawn");
    VC(voucher_draw(&f.l, id, CLASS_ALLOC, 3, &more, &left) == -T_E_NOMEM && left == 2u, "and nobody else's meanwhile");
    VC(HELD(f.a) == 8u && USED(f.a) == 0u, "still set aside");
    block = alloc_pages(2, KP_ZERO);
    VC(block, "four pages");
    funding_spend(&fund, block);
    VC(HELD(f.a) == 4u && USED(f.a) == 4u && HELD(f.up) == 4u && USED(f.up) == 4u, "the block is used now");
    funding_end(&fund, &f.l);
    VC(HELD(f.a) == 4u && !fund.account, "what was not spent is still set aside");
    VC(voucher_draw(&f.l, id, CLASS_ALLOC, 5, &more, &left) == -T_E_NOMEM && left == 4u, "in the voucher");
    VC(voucher_close(&f.l, id, f.a) == 0 && HELD(f.a) == 0u && USED(f.a) == 4u, "which can end before the block");
    free_pages(block, 2);
    block = NULL;
    VC(USED(f.a) == 0u && USED(f.up) == 0u, "whose end is not charged to anybody any more");
done:
    funding_end(&fund, &f.l);
    if (block) free_pages(block, 2);
    error = vt_end(&f, error);
    TEST_ASSERT(error == NULL, error);
}

// What is drawn is the call's: however the voucher ends meanwhile, the pages come back once.
void test_voucher_ends_under_a_draw(void) {
    struct vt f;
    const char *error = NULL;
    struct funding fund = { 0 };
    u64 left = 0;
    VC(vt_begin(&f), "two accounts");
    for (unsigned how = 0; how < 3; how++) {
        u64 id = 0;
        VC(voucher_make(&f.l, f.a, MAKER, CLASS_ALLOC, 5, &id) == 0, "a voucher for five pages");
        VC(voucher_draw(&f.l, id, CLASS_ALLOC, 3, &fund, &left) == 0, "three drawn");
        struct voucher *gone = NULL;
        if (how == 0) VC(voucher_close(&f.l, id, f.a) == 0, "closed");
        if (how == 1) voucher_take_maker(&f.l, f.m[0], &gone);
        if (how == 2) voucher_list_close(&f.l);
        vouchers_end(gone);
        VC(HELD(f.a) == 3u && f.l.n == 0u, "what was left is free, what was drawn is not");
        funding_end(&fund, &f.l);
        VC(HELD(f.a) == 0u && HELD(f.up) == 0u, "until the call ends");
    }
    u64 id = 0;
    VC(voucher_make(&f.l, f.a, MAKER, CLASS_ALLOC, 1, &id) == -T_E_PIPE && HELD(f.a) == 0u,
       "none is made where the connection has gone");
done:
    funding_end(&fund, &f.l);
    error = vt_end(&f, error);
    TEST_ASSERT(error == NULL, error);
}

// Eight to a program, 64 to a connection, and a program's end takes its own and no more.
void test_voucher_bounds(void) {
    struct vt f;
    const char *error = NULL;
    u64 id = 0;
    VC(vt_begin(&f), "two accounts");
    for (u32 i = 0; i < VOUCHERS_PER_MAKER; i++)
        VC(voucher_make(&f.l, f.a, MAKER, CLASS_ALLOC, 1, &id) == 0, "as many as a program may have");
    VC(voucher_make(&f.l, f.a, MAKER, CLASS_ALLOC, 1, &id) == -T_E_NOSPC, "and no more");
    VC(HELD(f.a) == VOUCHERS_PER_MAKER, "for which nothing is set aside");
    for (u32 i = VOUCHERS_PER_MAKER; i < VOUCHERS_PER_LIST; i++)
        VC(voucher_make(&f.l, f.a, f.m[i / VOUCHERS_PER_MAKER], VOUCHER_EXEMPT, CLASS_ALLOC, 1, &id) == 0,
           "other programs have theirs");
    VC(voucher_make(&f.l, f.a, OTHER, CLASS_ALLOC, 1, &id) == -T_E_NOSPC, "until the connection is full");
    struct voucher *gone = NULL;
    voucher_take_maker(&f.l, f.m[0], &gone);
    VC(f.l.n == VOUCHERS_PER_LIST - VOUCHERS_PER_MAKER && HELD(f.a) == VOUCHERS_PER_LIST,
       "a program's end takes its own off");
    vouchers_end(gone);
    VC(HELD(f.a) == VOUCHERS_PER_LIST - VOUCHERS_PER_MAKER, "and gives back what they held");
    VC(voucher_make(&f.l, f.a, OTHER, CLASS_ALLOC, 1, &id) == 0, "then there is room");
    kmem_cache_test_refuse("voucher", 0);
    int no = voucher_make(&f.l, f.a, MAKER, CLASS_ALLOC, 1, &id);
    VC(kmem_cache_test_refused() && no == -T_E_NOMEM, "a voucher there is no memory for is not made");
done:
    error = vt_end(&f, error);
    TEST_ASSERT(error == NULL, error);
}

// What one program can keep from everybody else by asking: its own bound, over every
// connection, for what is left in its vouchers and what is drawn from them.
void test_voucher_program_has_a_bound(void) {
    struct vt f;
    const char *error = NULL;
    struct funding fund = { 0 };
    struct voucher_list two = { 0 };
    struct page *block = NULL;
    u64 id = 0, far = 0, no = 0, left = 0;
    VC(vt_begin(&f), "two accounts and their programs");
    struct voucher_maker *m = f.m[0];
    VC(voucher_make(&f.l, f.a, m, 8, CLASS_ALLOC, 9, &no) == -T_E_NOMEM && !voucher_maker_pages_for_test(m),
       "nine pages are over eight");
    VC(voucher_make(&f.l, f.a, m, 8, CLASS_ALLOC, 6, &id) == 0, "six are not");
    VC(voucher_make(&two, f.a, m, 8, CLASS_ALLOC, 3, &no) == -T_E_NOMEM && two.n == 0u,
       "three more are, on another connection too");
    VC(HELD(f.a) == 6u && voucher_maker_pages_for_test(m) == 6u, "which leaves nothing");
    VC(voucher_make(&two, f.a, m, 8, CLASS_ALLOC, 2, &far) == 0, "two may");
    VC(voucher_make(&f.l, f.a, f.m[1], 8, CLASS_ALLOC, 8, &no) == 0 && voucher_close(&f.l, no, f.a) == 0,
       "another program has a bound of its own");

    VC(voucher_draw(&f.l, id, CLASS_ALLOC, 5, &fund, &left) == 0, "five drawn");
    VC(voucher_make(&f.l, f.a, m, 8, CLASS_ALLOC, 1, &no) == -T_E_NOMEM, "are still its own");
    block = alloc_pages(2, KP_ZERO);
    VC(block, "four pages");
    funding_spend(&fund, block);
    VC(voucher_maker_pages_for_test(m) == 4u, "until they are spent");
    VC(voucher_make(&f.l, f.a, m, 8, CLASS_ALLOC, 4, &no) == 0 && voucher_close(&f.l, no, f.a) == 0,
       "then it may have as many again");
    VC(voucher_close(&f.l, id, f.a) == 0 && voucher_maker_pages_for_test(m) == 3u,
       "a close gives back what was left");
    funding_end(&fund, &f.l);
    VC(voucher_maker_pages_for_test(m) == 2u, "and the draw's end the rest");
    VC(voucher_make(&f.l, f.a, m, 1, CLASS_ALLOC, 1, &no) == -T_E_NOMEM, "nothing past a bound that was lowered");

    // The program may go while a server still draws from what it set aside.
    VC(voucher_draw(&two, far, CLASS_ALLOC, 2, &fund, &left) == 0, "two drawn");
    struct voucher *gone = NULL;
    voucher_take_maker(&two, m, &gone);
    vouchers_end(gone);
    voucher_maker_unref(m);
    f.m[0] = NULL;
    VC(voucher_makers_live_for_test() == f.makers + PROGRAMS + 1u, "the draw keeps it");
    funding_end(&fund, &two);
    VC(voucher_makers_live_for_test() == f.makers + PROGRAMS, "and no longer");
done:
    funding_end(&fund, &f.l);
    if (block) free_pages(block, 2);
    voucher_list_close(&two);
    error = vt_end(&f, error);
    TEST_ASSERT(error == NULL, error);
}

// The pages are the pool's from the moment they are set aside until the block that takes them
// is freed, so what a client has a server allocate cannot come out of the TCB's reserve. The
// pool says what it has left; the ledger's figure has device memory in it that never was there.
void test_voucher_comes_out_of_the_pool(void) {
    struct vt f;
    const char *error = NULL;
    struct funding fund = { 0 };
    struct page *block = NULL;
    u64 id = 0, no = 0, left = 0;
    const u32 pool = capacity_pool_pages();
    u32 parked = 0, beside = 0;
    VC(vt_begin(&f), "two accounts and their programs");
    struct voucher_maker *m = f.m[0];
    const u32 before = capacity_pool_charged();
    VC(voucher_make(&f.l, f.a, m, pool, CLASS_ALLOC, 6, &id) == 0 && capacity_pool_charged() == before + 6u,
       "six pages leave the pool as they are set aside");
    VC(voucher_draw(&f.l, id, CLASS_ALLOC, 5, &fund, &left) == 0, "five drawn");
    block = alloc_pages(2, KP_ZERO);
    VC(block && !(block->flags & PG_USER), "a block that did not come out of it");
    funding_spend(&fund, block);
    VC((block->flags & PG_USER) && capacity_pool_charged() == before + 6u, "takes the place of four, and is the pool's");
    funding_end(&fund, &f.l);
    VC(voucher_close(&f.l, id, f.a) == 0 && capacity_pool_charged() == before + 4u, "the others go back at the close");
    free_pages(block, 2);
    block = NULL;
    VC(capacity_pool_charged() == before, "and the block's when it is freed");

    (void)image_cache_evict_idle_for_test();
    parked = pool - capacity_pool_charged() - 3u;
    capacity_pool_park_for_test(parked);
    VC(voucher_make(&f.l, f.a, m, pool, CLASS_ALLOC, 4, &no) == -T_E_NOMEM && HELD(f.a) == 0u && HELD(f.up) == 0u &&
       !voucher_maker_pages_for_test(m) && capacity_pool_charged() == pool - 3u, "with three left four are refused whole");
    beside = pool;
    account_charge(account_root(), CLASS_ALLOC, beside);
    VC(voucher_make(&f.l, f.a, m, pool, CLASS_ALLOC, 3, &id) == 0, "three are not, however much there is beside the pool");
    VC(voucher_make(&f.l, f.a, m, pool, CLASS_ALLOC, 1, &no) == -T_E_NOMEM, "and then none");
    VC(voucher_make(&f.l, f.a, OTHER, CLASS_ALLOC, 2, &no) == 0 && capacity_pool_charged() == pool + 2u,
       "but out of the reserve, for whom it is kept");
    VC(voucher_make(&f.l, f.a, OTHER, CLASS_ALLOC, (1ull << 32) + 1u, &no) == -T_E_NOMEM, "and not more than there is");
done:
    if (beside) account_refund(account_root(), CLASS_ALLOC, beside);
    if (parked) capacity_pool_unpark_for_test(parked);
    funding_end(&fund, &f.l);
    if (block) free_pages(block, 2);
    error = vt_end(&f, error);
    TEST_ASSERT(error == NULL, error);
}

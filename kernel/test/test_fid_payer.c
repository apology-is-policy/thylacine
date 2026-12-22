// The fid payer record (ARCH 21.12 part 5; SHARED-MEMORY-ACCOUNTING section 15):
// one per Proc, the share's count and the account's fid count.
#include "test.h"

#include <thylacine/errno.h>
#include <thylacine/fid_payer.h>
#include <thylacine/memaccount.h>
#include <thylacine/proc.h>

static void adopt(struct Proc *p, struct MemoryAccount *a) {
    account_ref(a);
    account_unref(p->account);
    p->account = a;
}

static u32 refs_of(const u32 *refs) { return __atomic_load_n(refs, __ATOMIC_RELAXED); }
static u64 fids_of(struct MemoryAccount *a) { return __atomic_load_n(&a->fids, __ATOMIC_RELAXED); }

// One record per Proc, made at its first need, naming the Proc's incarnation and
// account and holding the Proc's reference; the Proc's free releases it.
void test_fid_payer_made_once_per_proc(void) {
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    struct Proc *p = proc_alloc();
    if (!p) account_unref(a);
    TEST_ASSERT(p != NULL, "a Proc");
    adopt(p, a);
    struct FidPayer *fp = proc_fid_payer(p);
    struct FidPayer *again = proc_fid_payer(p);
    bool named = fp && fp->stripes == p->stripes && fp->account == a &&
                 refs_of(&fp->refs) == 1u;
    u32 held = refs_of(&a->refs);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    u32 released = refs_of(&a->refs);
    account_unref(a);

    TEST_ASSERT(fp != NULL, "the record is made");
    TEST_ASSERT(again == fp, "once per Proc");
    TEST_ASSERT(named, "naming the Proc's incarnation and account, with the Proc's reference");
    TEST_EXPECT_EQ(held, 3u, "it holds the account, beside the Proc and the test");
    TEST_EXPECT_EQ(released, 1u, "the Proc's free released the record and its account");
}

// The share's count refuses at PROC_FID_SHARE, changing nothing; a charge that is
// not counted against the share is counted in the account (vote M96); every
// uncharge gives back what its charge took, its reference included.
void test_fid_payer_share_refuses_at_the_share(void) {
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL, "an account");
    struct Proc *p = proc_alloc();
    if (!p) account_unref(a);
    TEST_ASSERT(p != NULL, "a Proc");
    adopt(p, a);
    struct FidPayer *fp = proc_fid_payer(p);
    u64 unpaired0 = fid_payer_unpaired();
    u32 charged = 0;
    for (u32 i = 0; fp && i < PROC_FID_SHARE; i++)
        if (fid_payer_charge(fp, true) == 0) charged++;
    bool at = fp && fid_payer_at_share(fp, true) && !fid_payer_at_share(fp, false);
    int over = fp ? fid_payer_charge(fp, true) : 0;
    u32 count_over = fp ? refs_of(&fp->count) : 0;
    u64 fids_over = fids_of(a);
    u32 refs_over = fp ? refs_of(&fp->refs) : 0;
    int uncounted = fp ? fid_payer_charge(fp, false) : -1;
    u32 count_unc = fp ? refs_of(&fp->count) : 0;
    u64 fids_unc = fids_of(a);
    if (fp && uncounted == 0) fid_payer_uncharge(fp, false);
    for (u32 i = 0; fp && i < charged; i++) fid_payer_uncharge(fp, true);
    u32 count_end = fp ? refs_of(&fp->count) : 1;
    u64 fids_end = fids_of(a);
    u32 refs_end = fp ? refs_of(&fp->refs) : 0;
    u64 unpaired = fid_payer_unpaired() - unpaired0;
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    account_unref(a);

    TEST_ASSERT(fp != NULL, "the record is made");
    TEST_EXPECT_EQ(charged, PROC_FID_SHARE, "the share's slots are charged");
    TEST_ASSERT(at, "at the share a counted walk is refused and an uncounted one is not");
    TEST_EXPECT_EQ((u64)(s64)over, (u64)(s64)-T_E_MFILE, "a charge past the share is EMFILE");
    TEST_EXPECT_EQ(count_over, PROC_FID_SHARE, "the refusal left the share's count");
    TEST_EXPECT_EQ(fids_over, (u64)PROC_FID_SHARE, "and the account's");
    TEST_EXPECT_EQ(refs_over, 1u + PROC_FID_SHARE, "and took no reference");
    TEST_EXPECT_EQ((u64)(s64)uncounted, 0ull, "a charge not counted against the share is taken");
    TEST_EXPECT_EQ(count_unc, PROC_FID_SHARE, "outside the share's count");
    TEST_EXPECT_EQ(fids_unc, (u64)PROC_FID_SHARE + 1u, "inside the account's (vote M96)");
    TEST_EXPECT_EQ(count_end, 0u, "every uncharge gave its share back");
    TEST_EXPECT_EQ(fids_end, 0ull, "and its account count");
    TEST_EXPECT_EQ(refs_end, 1u, "and its reference");
    TEST_EXPECT_EQ(unpaired, 0ull, "with no broken pairing");
}

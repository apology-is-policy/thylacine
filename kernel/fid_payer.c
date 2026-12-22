// ARCH 21.12 part 5: the per-Proc fid share and the account's fid count.
#include <thylacine/fid_payer.h>
#include <thylacine/memaccount.h>
#include <thylacine/errno.h>
#include <thylacine/extinction.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include "../mm/slub.h"

static u64 g_fid_payer_unpaired;

u64 fid_payer_unpaired(void) {
    return __atomic_load_n(&g_fid_payer_unpaired, __ATOMIC_RELAXED);
}

// Only the Proc's own threads walk for it, and proc_free runs after they are
// gone, so a lost race here is only between two of its threads.
struct FidPayer *proc_fid_payer(struct Proc *p) {
    struct FidPayer *fp = __atomic_load_n(&p->fid_payer, __ATOMIC_ACQUIRE);
    if (fp) return fp;
    struct FidPayer *made = kmalloc(sizeof(*made), KP_ZERO);
    if (!made) return NULL;
    made->refs    = 1u;   // the Proc's
    made->stripes = p->stripes;
    made->account = p->account;
    account_ref(made->account);
    struct FidPayer *expect = NULL;
    if (__atomic_compare_exchange_n(&p->fid_payer, &expect, made, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return made;
    fid_payer_unref(made);
    return expect;
}

void fid_payer_ref(struct FidPayer *fp) {
    if (__atomic_fetch_add(&fp->refs, 1u, __ATOMIC_RELAXED) == 0u)
        extinction("fid_payer_ref of a dead record");
}

void fid_payer_unref(struct FidPayer *fp) {
    if (!fp) return;
    u32 was = __atomic_fetch_sub(&fp->refs, 1u, __ATOMIC_ACQ_REL);
    if (was == 0u) extinction("fid_payer_unref of a dead record");
    if (was != 1u) return;
    account_unref(fp->account);
    kfree(fp);
}

bool fid_payer_at_share(const struct FidPayer *fp, bool share) {
    return share && __atomic_load_n(&fp->count, __ATOMIC_RELAXED) >= PROC_FID_SHARE;
}

int fid_payer_charge(struct FidPayer *fp, bool share) {
    if (share) {
        u32 cur = __atomic_load_n(&fp->count, __ATOMIC_RELAXED);
        do {
            if (cur >= PROC_FID_SHARE) return -T_E_MFILE;
        } while (!__atomic_compare_exchange_n(&fp->count, &cur, cur + 1u, true,
                                              __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    }
    account_fid_charge(fp->account);
    fid_payer_ref(fp);
    return 0;
}

void fid_payer_uncharge(struct FidPayer *fp, bool share) {
    if (share) {
        u32 cur = __atomic_load_n(&fp->count, __ATOMIC_RELAXED);
        do {
            if (cur == 0u) {
                __atomic_fetch_add(&g_fid_payer_unpaired, 1u, __ATOMIC_RELAXED);
                break;
            }
        } while (!__atomic_compare_exchange_n(&fp->count, &cur, cur - 1u, true,
                                              __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    }
    account_fid_refund(fp->account);
    fid_payer_unref(fp);
}

void fid_payer_uncharge_slot(void *payer, bool share) {
    fid_payer_uncharge(payer, share);
}

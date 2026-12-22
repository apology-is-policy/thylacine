// The binder's record for 9P fid slots, ARCH 21.12 part 5: the share a Proc's
// walks count against, and the memory account every slot it binds is counted in
// (SHARED-MEMORY-ACCOUNTING section 15).
#ifndef THYLACINE_FID_PAYER_H
#define THYLACINE_FID_PAYER_H

#include <thylacine/types.h>

// A Proc's walks hold at most this many fid slots over every 9P session.
#define PROC_FID_SHARE 1024u

struct MemoryAccount;
struct Proc;

// Named by the Proc's incarnation, never a Proc pointer: the Proc holds one
// reference until it is freed and each charged slot holds one, so a fid that
// outlives its binder is uncharged from the record it was charged to. Once the
// Proc is gone nothing charges the share again; it lapses as the slots end.
struct FidPayer {
    u32 refs;
    u32 count;                      // slots counted against the share
    u64 stripes;                    // the Proc's incarnation
    struct MemoryAccount *account;  // holds a reference
};

// The Proc's record, made at its first walk; NULL when no memory can be had.
struct FidPayer *proc_fid_payer(struct Proc *p);
void fid_payer_ref(struct FidPayer *fp);
// The last reference frees the record and drops its account. The slab's and
// the pool's locks are leaves, so a 9P client may drop it under its spinlock.
void fid_payer_unref(struct FidPayer *fp);
// A walk counted against the share and refused EMFILE before the table is read.
bool fid_payer_at_share(const struct FidPayer *fp, bool share);
// One slot. When `share`, a CAS that refuses at PROC_FID_SHARE with -T_E_MFILE
// and re-decides on a lost race, so the count never passes it (I-32); the
// account always (vote M96: an exempt payer is counted, never refused); and a
// reference the slot holds. Nothing changes on a refusal.
int fid_payer_charge(struct FidPayer *fp, bool share);
// Undo one charge, the slot's reference with it.
void fid_payer_uncharge(struct FidPayer *fp, bool share);
// fid_payer_uncharge in the shape of the session's hook.
void fid_payer_uncharge_slot(void *payer, bool share);
// Uncharges that found the share's count already zero: a broken pairing.
u64 fid_payer_unpaired(void);

#endif

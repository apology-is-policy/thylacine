// Retention claims, docs/SHARED-MEMORY-ACCOUNTING.md section 16: who can keep a shared
// object's memory alive, counted once per account however many ways it holds the object.
//
// A claim is taken before its reference is reachable and settled after that reference is
// gone. The last reference frees the object, so nothing here points into one: the unit is
// an allocation of its own and lives until its last claim is settled.
//
// Nothing refuses yet. A claim past a limit is counted and granted.
#ifndef THYLACINE_RETAIN_H
#define THYLACINE_RETAIN_H

#include <thylacine/types.h>

struct MemoryAccount;
struct retain_member;
struct retain_unit;

// Records set aside before any lock, so that taking a claim allocates nothing.
struct retain_spares {
    struct retain_unit   *unit;
    struct retain_member *members;
};

// A claim named for settling. It keeps the unit, not the object.
struct retain_claim {
    struct retain_unit   *unit;
    struct MemoryAccount *account;
};

void retain_init(void);             // after account_init

// Enough spares for one claim by `a`; false, with nothing set aside, for want of memory.
bool retain_prepare(struct retain_spares *s, const struct MemoryAccount *a);
void retain_spares_free(struct retain_spares *s);

// `slot` is the object's pointer to its unit, NULL until its first claim and then only
// touched here. The caller holds a reference to the object, and no Burrow, VMA, handle-table
// or driver lock. `pages` is what the object keeps alive, never 0 and never another number
// for the same object. Returns how many accounts on the chain it put past their limit.
unsigned retain_take(struct retain_unit **slot, u64 pages, struct MemoryAccount *a,
                     struct retain_spares *s);

// The three steps of letting go: name the claim while the object is still held, drop the
// reference, settle. The claim keeps `a` alive until then.
struct retain_claim retain_name(struct retain_unit **slot, struct MemoryAccount *a);
void retain_settle(struct retain_claim *c);

// The object is being freed. Claims named before may still be settled afterwards.
void retain_object_gone(struct retain_unit **slot);

u64 retain_over_limit(void);        // claims a limit would have refused, since boot

#ifdef KERNEL_TESTS
void retain_live_for_test(u64 *units, u64 *members);
#endif

#endif // THYLACINE_RETAIN_H

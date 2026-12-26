// Retention claims, docs/SHARED-MEMORY-ACCOUNTING.md section 16: who can keep a shared
// object's memory alive, counted once per account however many ways it holds the object.
//
// A claim is taken before its reference is reachable and settled after that reference is
// gone. The last reference frees the object, so nothing here points into one: the unit is
// an allocation of its own and lives until its last claim is settled.
//
// A claim that an account on the chain has no room for is refused before anything changes. What
// an account pays for already it may hold in more ways, whatever its limit has come to.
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

// What an object keeps alive, and where the pointer to its unit is. No pages when it keeps
// none that anybody pays for: a device window, or shared file backing.
struct retainee {
    struct retain_unit **slot;
    u64                  pages;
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

// The slot is NULL until the object's first claim and then only touched here. The caller
// holds a reference to the object, and no Burrow, VMA, handle-table or driver lock. The
// size of an object with a claim is fixed. False, with nothing taken, past a limit.
bool retain_take(struct retainee r, struct MemoryAccount *a, struct retain_spares *s);
// The two together: false for want of memory or of room. True, with nothing taken, for an
// object with no pages.
bool retain(struct retainee r, struct MemoryAccount *a);
// Whether a claim of `a`'s would find room now, to say why one was refused.
bool retain_fits(struct retainee r, struct MemoryAccount *a);

// Somebody has claimed it, now or before.
static inline bool retain_claimed(struct retainee r) {
    return r.pages && __atomic_load_n(r.slot, __ATOMIC_ACQUIRE) != NULL;
}

// The three steps of letting go: name the claim while the object is still held, drop the
// reference, settle. The claim keeps `a` alive until then. Naming takes no lock. Settling
// takes the tree lock, so the caller holds none of those above.
struct retain_claim retain_name(struct retainee r, struct MemoryAccount *a);
void retain_settle(struct retain_claim *c);
// A claim named and then kept after all.
void retain_unname(struct retain_claim *c);
// A claim of `a`'s own on what c names, for a caller that has somebody else's claim named and
// may not hold the object: it can be let go at any moment, and the unit cannot. c names the
// new claim afterwards; false, with nothing named, for want of memory or of room.
bool retain_from(struct retain_claim *c, struct MemoryAccount *a);

// The object is being freed, under any lock. Claims named before may still be settled.
void retain_object_gone(struct retain_unit **slot);

// One claim that several references share: a registered buffer and the operations still
// using it, or the pieces of one mapping. NULL stands for no claim, and get and put take it.
struct retain_hold;
// False, with nothing taken, for want of memory or of room. *out is NULL for an object with no
// pages.
bool retain_hold_new(struct retainee r, struct MemoryAccount *a, struct retain_hold **out);
struct retain_hold *retain_hold_get(struct retain_hold *h);     // under any lock
// One reference fewer, after the reference to the object it stood for. The last settles.
void retain_hold_put(struct retain_hold *h);
// The same under any lock: the last one goes on *owed, to be settled with the lock dropped and
// the object let go. That gives the CPU away as it goes, so its caller holds no lock at all.
void retain_hold_drop(struct retain_hold *h, struct retain_hold **owed);
void retain_settle_owed(struct retain_hold *owed);

#ifdef KERNEL_TESTS
u64  retain_refused_for_test(void);         // claims refused past a limit, since boot
void retain_live_for_test(u64 *units, u64 *members, u64 *holds);
// List entries that this thread's claims and settles have looked at since the last call with true.
u64  retain_walked_for_test(bool begin);
// `read` is called at every refund this thread makes, under the account tree lock, until the
// next call, which answers the highest reading.
#define RETAIN_NO_REFUND (~0ull)
u64  retain_watch_for_test(u64 (*read)(void));
#endif

#endif // THYLACINE_RETAIN_H

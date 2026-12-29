// The durable memory account, docs/SHARED-MEMORY-ACCOUNTING.md sections 3, 4, 14 and 16.
//
// A limit that somebody set refuses what would go past it: a program's own allocation
// (account_admit), what is set aside for a voucher (account_reserve) and a claim on memory
// that others allocated (retain.h). A chain on which nobody set one is charged by atomics
// and with no lock. An address space's page budget and the capacity pool decide beside it.
#ifndef THYLACINE_MEMACCOUNT_H
#define THYLACINE_MEMACCOUNT_H

#include <thylacine/account.h>
#include <thylacine/pressure.h>
#include <thylacine/spinlock.h>
#include <thylacine/types.h>
#include <thylacine/visibility.h>

// Section 6's bound on one transaction: a root and fifteen generations below it.
#define ACCOUNT_MAX_DEPTH 16u

struct page;
struct poll_waiter;

// What one handle has been told: the generation last read through it, and when.
struct account_reader {
    u64 seen, seen_at;
};

// `incarnation`, `parent` and `depth` are immutable once the account is reachable, so a charge can
// walk the ancestors with no lock. The walk is bounded by ACCOUNT_MAX_DEPTH.
struct MemoryAccount {
    u64 incarnation;                // never repeats; a recycled slot gets a new one
    struct MemoryAccount *parent;   // holds a reference; NULL only at the root
    u32 refs;
    u32 depth;                      // the root's is 0
    u64 used[ACCOUNT_CLASSES];      // pages, this account's and every descendant's
    u64 reserved[ACCOUNT_CLASSES];  // pages set aside for a voucher; under the tree lock
    u64 limit[ACCOUNT_CLASSES];     // bytes, ACCOUNT_LIMIT_NONE if unset; under the tree lock
    // The classes that have a limit here or are about to get one, a bit each: what makes
    // account_admit take the tree lock. Written under it, and `withdrawn` counts the bits that went.
    u32 bounded, withdrawn;
    // 9P fid slots charged to this account and every descendant: slots, not pages, so
    // outside the pool and the classes (section 15).
    u64 fids;
    struct pressure pressure[ACCOUNT_CLASSES];  // how near each limit is (section 18)
    // What a query calls the generation (section 18): how many looks at this account have found
    // something changed, 0 before the first. A look compares the counters it adds up, and whose
    // they are, with what the last one left here. `refused`, this account's own refused requests, is
    // one of them and is counted with no lock; the other three are under the tree lock.
    u64 refused, generation, heard, reads;
    struct account_reader control;  // of the control handle, of which there is one
};

// A program's watch on its own account (section 18), the object of a KOBJ_ACCOUNT_WATCH. It holds a
// reference to the account and costs it what a child does.
struct account_watch {
    struct MemoryAccount *account;
    u32 refs;
    struct account_reader read;
};

// The boot account, from which every other descends. Static, so a sponsor is never
// NULL however early an allocation runs, and it is never freed.
struct MemoryAccount *account_root(void);
// Section 3's bounded system cache account: shared file backing, which belongs to no
// one who happened to fault it first.
struct MemoryAccount *account_system_cache(void);
// The current thread's Proc's account, or the root before there is a thread. A kernel thread
// that works for a program names that program's account instead (alloc_user_pages_for).
struct MemoryAccount *account_current(void);
// The same, but `behind`, or the root for NULL, where a thread of the kernel's asks: it works for
// somebody else, whom its caller has to name.
struct MemoryAccount *account_current_or(struct MemoryAccount *behind);

void account_init(void);            // after slub_init, before the first child

// A new account under `parent`, with one reference for the caller, which a KOBJ_ACCOUNT
// handle takes over. It costs `parent` one page of CLASS_META and the pool that page, until
// its last reference goes. NULL when the tree is already ACCOUNT_MAX_DEPTH deep or the pool
// or memory is short.
struct MemoryAccount *account_child(struct MemoryAccount *parent);

// A watch on `a` with one reference for the caller, which the handle takes over, or NULL.
struct account_watch *account_watch_new(struct MemoryAccount *a);
void account_watch_ref(struct account_watch *w);
void account_watch_unref(struct account_watch *w);

void account_ref(struct MemoryAccount *a);
void account_unref(struct MemoryAccount *a);
// Whether `a` is `top` or somewhere below it. The caller holds a reference to both, so neither
// chain can change and no lock is taken.
bool account_within(const struct MemoryAccount *a, const struct MemoryAccount *top);

// Section 4's limit change: the whole vector or nothing, and -1 when a class would exceed
// the ceiling of any ancestor. Lowering below what is in use is allowed: what is there stays,
// and only what would add to it is refused (retain.h, voucher.h). Rounded down to pages. A class's
// first limit waits a moment for the charges that are being made without the tree lock. Those take
// no lock but can be interrupted, so the caller holds neither that lock nor one that an interrupt
// handler takes.
int account_set_limits(struct MemoryAccount *a, const u64 limit[ACCOUNT_CLASSES]);

// Adds to or takes from `a` and each ancestor. A parent's total covers its child's, so a
// refund past zero is a broken pairing: it is counted and goes no further up, and cannot
// pass as a smaller number. account_unpaired also counts an account dying while charged
// and a block freed at another order than it has.
void account_charge(struct MemoryAccount *a, unsigned cls, u64 pages);
void account_refund(struct MemoryAccount *a, unsigned cls, u64 pages);
// The charge of a program's own allocation: account_charge, unless a limit set on `a` or above
// it has no room for `pages` beside what is used and set aside there. Then false, with nothing
// charged at any level. The caller asks the pool afterwards, if it does at all, and gives the
// charge back when the pool or the allocator refuses. May be called under as->lock.
bool account_admit(struct MemoryAccount *a, unsigned cls, u64 pages);
// The same for a caller that can do without: a refusal is told to nobody.
bool account_admit_quiet(struct MemoryAccount *a, unsigned cls, u64 pages);
// Whether the first would admit it now. Nothing is charged; a limit's refusal is told like the
// first's. For a caller with something slow to do before it charges.
bool account_has_room(struct MemoryAccount *a, unsigned cls, u64 pages);
// The same for a caller that may hold any spinlock, below which no limit can be asked: false,
// with nothing charged, where one is set or announced, on `a` or above it. Takes no lock.
bool account_admit_unlimited(struct MemoryAccount *a, unsigned cls, u64 pages);
// Whether that would be its answer now.
bool account_limited(const struct MemoryAccount *a, unsigned cls);
// The pool or the allocator has refused what `a` asked for, although its limits had room: its own
// generation rises, and no other account's. NULL is nobody. A limit's refusal is told where it is
// made. May be called under as->lock, as a wakeup may.
void account_refused(struct MemoryAccount *a);
// One fid slot on or off `a` and each ancestor, paired the same way. The count refuses
// nothing, so an exempt payer's slot is charged like any other.
void account_fid_charge(struct MemoryAccount *a);
void account_fid_refund(struct MemoryAccount *a);
// Section 6's tree lock, for retain.c, whose records it also guards. A leaf: nothing inside
// allocates, frees, sleeps or takes another lock. It is never taken under a Burrow, handle-table
// or driver lock, and under an address space's only by account_admit and its quiet form. The unlock delivers what
// was to be told of a level meanwhile (pressure.h).
irq_state_t account_tree_lock(void);
void account_tree_unlock(irq_state_t irq);
// One level of a retention claim (retain.c), under the tree lock, which every claim is made
// under: whether a limit set on `a` has room for `pages` more, and the charge.
bool account_retain_fits(const struct MemoryAccount *a, u64 pages);
void account_retain_charge(struct MemoryAccount *a, u64 pages);
void account_retain_refund(struct MemoryAccount *a, u64 pages);
// `by`, which is `a` or above it, has no room for a claim of `a`'s.
void account_retain_refused(struct MemoryAccount *a, struct MemoryAccount *by);
// Section 5's reservation: `pages` of `cls` that nobody has allocated yet, on `a` and each
// ancestor in one hold of the tree lock, which these take, and for CLASS_ALLOC out of the
// capacity pool, whose room `exempt` (proc_resource_exempt) does not need. False, with nothing
// set aside, when a limit or the pool has no room. Giving back is paired as account_refund is.
// The limits are asked first, so while a full pool reclaims for one request another under the
// same limit can be refused, for room that the first may not take in the end.
bool account_reserve(struct MemoryAccount *a, unsigned cls, u64 pages, bool exempt);
void account_unreserve(struct MemoryAccount *a, unsigned cls, u64 pages);
// Section 13's query, in bytes. A charge can land between two figures, so this informs and
// decides nothing: section 4's admission rechecks live state. Takes the tree lock, so the
// limits it reports are one vector, and judges the levels it reads.
void account_query_fill(struct MemoryAccount *a, struct account_query *q);
// Version 2: the same record followed by the fid slots.
void account_query2_fill(struct MemoryAccount *a, struct account_query2 *q);
// Version 3: version 2's record and the room of each class.
void account_query3_fill(struct MemoryAccount *a, struct account_query3 *q);
// poll(2) on the control handle or a watch: POLLIN while the generation is not the one last read
// through that handle, and that read is PRESSURE_WALK_GAP_NS old. A poll that is too early for it
// ends by itself then.
short account_poll(struct MemoryAccount *a, const struct account_reader *r, short events,
                   struct poll_waiter *pw);
void account_seen(struct account_reader *r, u64 generation);
// The version `op`'s record of `size` bytes carries, or 0 when `op` has no record that size.
u32 account_record_version(u64 op, u64 size);
// Section 13's header rule: that version, that size, and flags and pad zero.
bool account_rec_hdr_ok(u64 op, u64 rec_size, const struct account_rec_hdr *h);
u64 account_unpaired(void);
void account_count_unpaired(void);
// What of the ledger the capacity pool should also read: the two share a unit and
// differ only by the sponsored blocks outside the pool and by the pool's pages that are
// set aside and on no account, which this counts too. So it equals
// capacity_pool_charged except while a block is landing or leaving.
u64 account_pool_share(void);

// The ledger's one way on and off a buddy block, keyed on its head page like PG_USER. The
// whole block, 1 << order pages of CLASS_ALLOC, is on `a` already (account_admit). It holds a
// reference for as long as it lives, and free_pages hands both back. So an account outlives
// every Proc that used it until its last page has really returned, which is section 4's orphan
// rule.
void account_sponsor_admitted(struct page *head, struct MemoryAccount *a);
// The same for a raw block that `a` has reserved: its pages go from reserved to used in one
// hold of the tree lock, so that no query and no admission counts them twice or not at all.
// The pool has counted them since they were set aside, so the block is the pool's from here on.
void account_sponsor_reserved(struct page *head, struct MemoryAccount *a);
// A sponsored block from outside the pool is the pool's from here on, whose charge the caller has
// taken for it. Under the tree lock, and the caller keeps the block from being freed.
void account_block_pooled_locked(struct page *head);
void account_release_block(struct page *head, unsigned order);

#ifdef KERNEL_TESTS
// account_child with the payer's exemption named, since the suite's own Proc is exempt.
struct MemoryAccount *account_child_as(struct MemoryAccount *parent, bool exempt);
// Tests that break the pairing on purpose put the count back before the runner reads it.
void account_unpaired_rewind_for_test(u64 count);
// How often a kernel thread has asked for the current account since the last take. The runner
// takes it after every test, and any at all fails that test.
u32 account_unnamed_take_for_test(void);
u64 account_used(const struct MemoryAccount *a, unsigned cls);
// Pages on the ledger that no pool pays for, a driver's DMA; and as if there were so many more.
u64 account_unpooled(void);
void account_unpool_for_test(s64 pages);
u64 account_reserved_for_test(const struct MemoryAccount *a, unsigned cls);
// Calls `fn` once, in the next account_admit on `a` that sees no limit, before it charges.
void account_admit_hook_for_test(struct MemoryAccount *a, void (*fn)(struct MemoryAccount *a));
u32 account_limit_waits_for_test(void);     // waits for charges on their way, since boot
bool account_announced_for_test(const struct MemoryAccount *a, unsigned cls);
#endif

#endif // THYLACINE_MEMACCOUNT_H

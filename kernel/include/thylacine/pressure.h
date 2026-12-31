// Memory pressure as a level that a program can poll for, docs/SHARED-MEMORY-ACCOUNTING.md
// sections 8 and 18: how a limit's level is judged, and how whoever waits for a change of it is
// told. account.c has one `struct pressure` for each class of each account, mm/phys.c one for
// the pool.
//
// A level is judged under the account tree's lock and nowhere else. A charge or a refund takes no
// lock for it: it compares what is now counted with two thresholds that the last judgement left,
// and one that crosses a threshold takes it down and has the teller called. The teller, a kernel
// thread, wakes whoever polls, and each of them judges its own chain and puts the thresholds up
// again. So a level nobody looks at costs a charge one load and tells nobody twice, and no charge
// or refund ever walks a list of waiters.
#ifndef THYLACINE_PRESSURE_H
#define THYLACINE_PRESSURE_H

#include <thylacine/types.h>

struct poll_waiter;

struct pressure {
    u32 level;      // ACCOUNT_NORMAL, _WARNING, _CRITICAL; under the tree lock
    u32 pad;
    u64 gen;        // how often the level has changed, or its limit refused, come or gone
    u64 rise;       // tell when what is counted reaches this; 0 while there is nothing to tell
    u64 fall;       // tell when what is counted falls below this; 0 likewise
};

// Section 8's fractions of a limit, in pages. WARNING is entered with less than an eighth free
// and CRITICAL with less than a thirty-second, and each is left only once a sixty-fourth more
// than that is free. A limit of zero is NORMAL until something is counted against it.
u32 pressure_level(u64 limit, u64 taken, u32 was);
// The pages that would have to go for `taken` to be back at NORMAL from any level.
u64 pressure_excess(u64 limit, u64 taken);

// Where a cache gives back some of what is counted when asked, the count is two in one word: all of
// it in the low half, and in the high one the spare ones among them, which are in nobody's way. So
// whoever judges by the two has both as they are at one moment.
static inline u64 pressure_less_spare(u64 word) {
    const u32 all = (u32)word, spare = (u32)(word >> 32);
    return all > spare ? all - spare : 0u;
}

// Judges `p` afresh, under the tree lock, for the pages that `*count` says and `reserved` set aside,
// and puts the thresholds up. It reads the count once more after that: a charge that landed in
// between has either met the new thresholds or is seen there. `with_spare`: `*count` is such a word.
void pressure_judge(struct pressure *p, u64 limit, u64 reserved, const u64 *count, bool with_spare);
// No limit any more: NORMAL, and nothing to tell. Under the tree lock.
void pressure_clear(struct pressure *p);

// Something has changed that a poll asks about, and whoever polls is to be told: after the change
// can be read, and with pressure_deliver to follow. Takes no lock, and neither does the bump, which
// is a change of `p`'s and its telling.
void pressure_tell(void);
void pressure_bump(struct pressure *p);

void pressure_cross(u64 *threshold, u64 seen);
// After a charge or a refund that left `used` pages counted, which its own step has to say: what is
// read before that has not what others did meanwhile. Both the count and these loads are
// sequentially consistent, as the judgement's stores and its second look are.
static inline void pressure_rose(struct pressure *p, u64 used) {
    u64 at = __atomic_load_n(&p->rise, __ATOMIC_SEQ_CST);
    if (at != 0u && used >= at) pressure_cross(&p->rise, at);
}
static inline void pressure_fell(struct pressure *p, u64 used) {
    u64 at = __atomic_load_n(&p->fall, __ATOMIC_SEQ_CST);
    if (used < at) pressure_cross(&p->fall, at);
}
static inline void pressure_moved(struct pressure *p, u64 used) {
    pressure_rose(p, used);
    pressure_fell(p, used);
}

// Calls the teller if something is to be told. It is a wakeup, so any lock may be held but a run
// queue's and the tree lock, which stays a leaf: whoever bumps or crosses under that one calls
// this after dropping it (account_tree_unlock does).
void pressure_deliver(void);

// Registers `pw` with everybody who is told. Before the sample, as every poll does.
void pressure_watch(struct poll_waiter *pw);

// The teller. At most one walk of the waiters in PRESSURE_WALK_GAP_NS, whatever flaps, and a poll
// on an account finds something at most once in that time after a read (account_poll).
#define PRESSURE_WALK_GAP_NS 10000000ull
void pressure_teller_main(void);

#ifdef KERNEL_TESTS
u64 pressure_walks_for_test(void);     // of the waiters, by the teller
u64 pressure_told_for_test(void);      // a level changed, a threshold crossed or a request refused
bool pressure_teller_rests_for_test(void);  // asleep with nothing to tell, and not between two walks
// Calls `fn` once, in the next judgement of `p`, between its look at the count and the thresholds.
// The tree lock is held there, so `fn` may count and compare and nothing else. NULL takes it back.
void pressure_judge_hook_for_test(struct pressure *p, void (*fn)(void));
#endif

#endif // THYLACINE_PRESSURE_H

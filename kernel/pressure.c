// How a level of memory pressure is judged and told: see <thylacine/pressure.h>.
#include <thylacine/pressure.h>

#include <thylacine/account.h>
#include <thylacine/poll.h>
#include <thylacine/rendez.h>
#include <thylacine/thread.h>

#include "../arch/arm64/timer.h"

// Something is to be told, and the teller has been called for it. The teller takes both down
// before it walks, so whatever is told after that is another walk's.
#define DUE_TOLD   1u
#define DUE_CALLED 2u
static u32 g_due;
static struct Rendez g_teller = { SPIN_LOCK_INIT, NULL };
static struct Rendez g_gap = { SPIN_LOCK_INIT, NULL };
static struct poll_waiter_list g_watchers = POLL_WAITER_LIST_INIT;
#ifdef KERNEL_TESTS
static u64 g_walks, g_told;
#define TOLD() __atomic_fetch_add(&g_told, 1u, __ATOMIC_SEQ_CST)
#else
#define TOLD() ((void)0)
#endif

// Pages of `limit` that have to be free for a level to be left.
static u64 share_up(u64 limit, u64 of64) { return (limit * of64 + 63u) / 64u; }
#define LEAVE_WARNING  9u   // 1/8 and 1/64
#define LEAVE_CRITICAL 3u   // 1/32 and 1/64

u32 pressure_level(u64 limit, u64 taken, u32 was) {
    if (limit == 0u) return taken ? ACCOUNT_CRITICAL : ACCOUNT_NORMAL;
    u64 room = limit > taken ? limit - taken : 0u;
    if (room * 32u < limit) return ACCOUNT_CRITICAL;
    if (was == ACCOUNT_CRITICAL && room < share_up(limit, LEAVE_CRITICAL)) return ACCOUNT_CRITICAL;
    if (room * 8u < limit) return ACCOUNT_WARNING;
    if (was != ACCOUNT_NORMAL && room < share_up(limit, LEAVE_WARNING)) return ACCOUNT_WARNING;
    return ACCOUNT_NORMAL;
}

u64 pressure_excess(u64 limit, u64 taken) {
    u64 calm = limit - share_up(limit, LEAVE_WARNING);
    return taken > calm ? taken - calm : 0u;
}

// The least `taken` at which `level` would rise, and the least at which it would not fall; 0 for
// a level that cannot.
static u64 rises_at(u64 limit, u32 level) {
    if (level == ACCOUNT_CRITICAL) return 0u;
    if (limit == 0u) return 1u;
    return limit - (limit - 1u) / (level == ACCOUNT_NORMAL ? 8u : 32u);
}
static u64 falls_below(u64 limit, u32 level) {
    if (level == ACCOUNT_NORMAL) return 0u;
    return limit - share_up(limit, level == ACCOUNT_WARNING ? LEAVE_WARNING : LEAVE_CRITICAL) + 1u;
}

void pressure_tell(void) {
    __atomic_fetch_or(&g_due, DUE_TOLD, __ATOMIC_SEQ_CST);
    TOLD();
}

void pressure_bump(struct pressure *p) {
    __atomic_fetch_add(&p->gen, 1u, __ATOMIC_SEQ_CST);
    pressure_tell();
}

#ifdef KERNEL_TESTS
static struct pressure *g_judge_hook_p;     // under the tree lock, as every judgement
static void (*g_judge_hook)(void);
void pressure_judge_hook_for_test(struct pressure *p, void (*fn)(void)) {
    g_judge_hook_p = fn ? p : NULL;
    g_judge_hook = fn;
}
static void judge_test_window(const struct pressure *p) {
    if (p != g_judge_hook_p) return;
    g_judge_hook_p = NULL;
    g_judge_hook();
}
#else
static inline void judge_test_window(const struct pressure *p) { (void)p; }
#endif

// The thresholds are of what is counted, and the reservations, which move only under the tree
// lock, are taken off them here. Whoever changes a reservation judges again.
u64 pressure_counted(const u64 *count, const u64 *spare) {
    if (!spare) return __atomic_load_n(count, __ATOMIC_SEQ_CST);
    // Both as they were at one moment, for a reader that is held up between the two loads. While
    // others keep moving them it does with what it has: they look after it.
    u64 all, off, was = __atomic_load_n(spare, __ATOMIC_SEQ_CST);
    for (u32 turn = 0; ; turn++, was = off) {
        all = __atomic_load_n(count, __ATOMIC_SEQ_CST);
        off = __atomic_load_n(spare, __ATOMIC_SEQ_CST);
        if (off == was || turn == 7u) break;
    }
    return all > off ? all - off : 0u;
}

void pressure_judge(struct pressure *p, u64 limit, u64 reserved, const u64 *count, const u64 *spare) {
    u64 used = pressure_counted(count, spare);
    judge_test_window(p);
    u32 level = pressure_level(limit, used + reserved, p->level);
    if (level != p->level) {
        p->level = level;
        pressure_bump(p);
    }
    u64 rise = rises_at(limit, level), fall = falls_below(limit, level);
    __atomic_store_n(&p->rise, rise > reserved ? rise - reserved : 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&p->fall, fall > reserved ? fall - reserved : 0u, __ATOMIC_SEQ_CST);
    pressure_moved(p, pressure_counted(count, spare));
}

void pressure_clear(struct pressure *p) {
    p->level = ACCOUNT_NORMAL;
    __atomic_store_n(&p->rise, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&p->fall, 0u, __ATOMIC_SEQ_CST);
}

// One of those who cross a threshold takes it down and tells. When it has gone or changed since
// it was read, somebody else has told, or a judgement made since then has counted this charge.
void pressure_cross(u64 *threshold, u64 seen) {
    if (__atomic_compare_exchange_n(threshold, &seen, 0u, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        pressure_tell();
}

void pressure_deliver(void) {
    if (!(__atomic_load_n(&g_due, __ATOMIC_SEQ_CST) & DUE_TOLD)) return;
    if (!(__atomic_fetch_or(&g_due, DUE_CALLED, __ATOMIC_SEQ_CST) & DUE_CALLED)) wakeup(&g_teller);
}

void pressure_watch(struct poll_waiter *pw) { poll_waiter_list_register(&g_watchers, pw); }

static int due(void *arg) {
    (void)arg;
    return __atomic_load_n(&g_due, __ATOMIC_ACQUIRE) != 0u;
}
static int never(void *arg) {
    (void)arg;
    return 0;
}

void pressure_teller_main(void) {
    for (;;) {
        if (sleep(&g_teller, due, NULL) == SLEEP_INTR) continue;
        (void)__atomic_exchange_n(&g_due, 0u, __ATOMIC_SEQ_CST);
        poll_waiter_list_wake(&g_watchers);
#ifdef KERNEL_TESTS
        __atomic_fetch_add(&g_walks, 1u, __ATOMIC_RELEASE);
#endif
        (void)tsleep(&g_gap, never, NULL, timer_now_ns() + PRESSURE_WALK_GAP_NS);
    }
}

#ifdef KERNEL_TESTS
u64 pressure_walks_for_test(void) { return __atomic_load_n(&g_walks, __ATOMIC_ACQUIRE); }
u64 pressure_told_for_test(void) { return __atomic_load_n(&g_told, __ATOMIC_SEQ_CST); }
bool pressure_teller_rests_for_test(void) {
    irq_state_t s = spin_lock_irqsave(&g_teller.lock);
    bool rests = g_teller.waiter != NULL && __atomic_load_n(&g_due, __ATOMIC_SEQ_CST) == 0u;
    spin_unlock_irqrestore(&g_teller.lock, s);
    return rests;
}
#endif

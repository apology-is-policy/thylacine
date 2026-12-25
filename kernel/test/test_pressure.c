// Memory pressure, MM-3 (docs/SHARED-MEMORY-ACCOUNTING.md sections 8 and 18): where a level
// changes, what a poll on an account's control handle says, and that nobody who waits for a change
// misses one.
#include "test.h"

#include <thylacine/handle.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/poll.h>
#include <thylacine/pressure.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

#include "../../arch/arm64/gic.h"
#include "../../arch/arm64/timer.h"
#include "../../arch/arm64/uart.h"
#include "../../mm/phys.h"

#define PC(c, msg) do { if (!(c)) { error = msg; goto done; } } while (0)

// With a limit of 64 pages: 57 counted leave less than an eighth free and 63 less than a
// thirty-second; 55 leave an eighth and a sixty-fourth, and 61 a thirty-second and a sixty-fourth.
#define LIM 64u
#define TO_WARNING    57u
#define TO_CRITICAL   63u
#define FROM_WARNING  55u
#define FROM_CRITICAL 61u

// An account, two below it, and what the machine counted before them.
struct press {
    struct MemoryAccount *up, *a, *b;
    u64 unpaired;
    u32 pool;
};
static bool press_begin(struct press *o) {
    *o = (struct press){ .unpaired = account_unpaired(), .pool = capacity_pool_charged() };
    o->up = account_child(account_root());
    o->a  = o->up ? account_child(o->up) : NULL;
    o->b  = o->a ? account_child(o->up) : NULL;
    return o->b != NULL;
}
static const char *press_end(struct press *o, const char *error) {
    for (unsigned cls = 0; cls < ACCOUNT_CLASSES; cls++) {
        if (error || !o->b || cls == CLASS_META) continue;
        if (account_used(o->a, cls) || account_used(o->b, cls) || account_used(o->up, cls))
            error = "a charge is left on an account";
    }
    if (o->b) account_unref(o->b);
    if (o->a) account_unref(o->a);
    if (o->up) account_unref(o->up);
    if (!error && account_unpaired() != o->unpaired) error = "a refund had no charge";
    if (!error && capacity_pool_charged() != o->pool) error = "a page is left on the pool";
    return error;
}
static bool limit(struct MemoryAccount *a, unsigned cls, u64 pages) {
    u64 lim[ACCOUNT_CLASSES];
    for (unsigned c = 0; c < ACCOUNT_CLASSES; c++) lim[c] = ACCOUNT_LIMIT_NONE;
    if (pages != ACCOUNT_LIMIT_NONE) lim[cls] = pages << PAGE_SHIFT;
    return account_set_limits(a, lim) == 0;
}
static struct account_query ask(struct MemoryAccount *a) {
    struct account_query q;
    account_query_fill(a, &q);
    return q;
}
static u64 gen(struct MemoryAccount *a) { return ask(a).generation; }

// The thresholds that a judgement leaves are exactly where the level it left would change, for
// every limit, use, reservation and level it can have.
void test_pressure_thresholds_are_where_the_level_changes(void) {
    static const u64 limits[] = { 0, 1, 2, 3, 4, 7, 8, 9, 31, 32, 33, 63, 64, 65, 100, 129 };
    for (u32 i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
        u64 lim = limits[i];
        for (u32 was = ACCOUNT_NORMAL; was <= ACCOUNT_CRITICAL; was++) {
            for (u64 reserved = 0; reserved <= lim; reserved += 1u + lim / 5u) {
                for (u64 used = 0; used + reserved <= lim + 3u; used++) {
                    struct pressure p = { .level = was };
                    pressure_judge(&p, lim, reserved, used);
                    TEST_EXPECT_EQ(p.level, pressure_level(lim, used + reserved, was), "judged by the rule");
                    TEST_EXPECT_EQ(p.gen, (u64)(p.level != was), "and counted when it changed");
                    for (u64 to = 0; to + reserved <= lim + 3u; to++) {
                        bool past = (p.rise && to >= p.rise) || to < p.fall;
                        bool change = pressure_level(lim, to + reserved, p.level) != p.level;
                        TEST_ASSERT(past == change, "a threshold is where the level changes");
                    }
                }
            }
        }
    }
    TEST_EXPECT_EQ(pressure_level(~0ull >> PAGE_SHIFT, 5, ACCOUNT_NORMAL), (u32)ACCOUNT_NORMAL,
                   "the largest limit there is does not wrap");
    TEST_EXPECT_EQ(pressure_level(~0ull >> PAGE_SHIFT, ~0ull >> PAGE_SHIFT, ACCOUNT_NORMAL),
                   (u32)ACCOUNT_CRITICAL, "nor when it is full");
}

void test_pressure_a_level_is_left_later_than_it_is_entered(void) {
    static const struct { u64 to; u32 level; } walk[] = {
        { TO_WARNING - 1u, ACCOUNT_NORMAL },     { TO_WARNING, ACCOUNT_WARNING },
        { FROM_WARNING + 1u, ACCOUNT_WARNING },  { FROM_WARNING, ACCOUNT_NORMAL },
        { TO_CRITICAL - 1u, ACCOUNT_WARNING },   { TO_CRITICAL, ACCOUNT_CRITICAL },
        { FROM_CRITICAL + 1u, ACCOUNT_CRITICAL }, { FROM_CRITICAL, ACCOUNT_WARNING },
        { LIM, ACCOUNT_CRITICAL },               { 0, ACCOUNT_NORMAL },
    };
    static const unsigned classes[] = { CLASS_ALLOC, CLASS_RETAIN, CLASS_DEVICE };
    struct press o;
    const char *error = NULL;
    u64 at = 0;
    unsigned cls = CLASS_ALLOC;
    PC(press_begin(&o), "three accounts");
    for (u32 k = 0; k < 3u; k++) {
        cls = classes[k];
        PC(limit(o.up, cls, LIM), "a limit");
        u32 level = ACCOUNT_NORMAL;
        u64 seen = gen(o.a);
        for (u32 i = 0; i < sizeof(walk) / sizeof(walk[0]); i++) {
            if (walk[i].to > at) account_charge(o.a, cls, walk[i].to - at);
            else                 account_refund(o.a, cls, at - walk[i].to);
            at = walk[i].to;
            struct account_query q = ask(o.a), sib = ask(o.b);
            PC(q.level == walk[i].level, "the level that this much gives");
            PC(sib.level == q.level && sib.generation == q.generation, "and a sibling under the limit reads it");
            PC((q.generation != seen) == (q.level != level), "the generation rises with a change alone");
            PC(q.generation >= seen, "and never falls");
            if (q.level != ACCOUNT_NORMAL) {
                PC(q.limiting == cls, "the class is named");
                PC(q.headroom == (LIM - at) << PAGE_SHIFT, "with its room");
                PC(q.reclaim_target == (at - FROM_WARNING) << PAGE_SHIFT, "and what has to go");
            } else {
                PC(q.reclaim_target == 0u, "nothing has to go");
            }
            level = q.level;
            seen = q.generation;
        }
        PC(limit(o.up, cls, ACCOUNT_LIMIT_NONE), "the limit goes");
    }
done:
    if (at) account_refund(o.a, cls, at);
    error = press_end(&o, error);
    TEST_ASSERT(error == NULL, error);
}

// One page back and forth over a threshold is one change, and one that nobody judges is told once.
void test_pressure_flapping_over_a_threshold_tells_once(void) {
    struct press o;
    const char *error = NULL;
    u64 at = 0;
    PC(press_begin(&o), "three accounts");
    PC(limit(o.up, CLASS_ALLOC, LIM), "a limit");
    account_charge(o.a, CLASS_ALLOC, at = TO_WARNING - 1u);
    u64 seen = gen(o.a);
    for (u32 i = 0; i < 10000u; i++) {
        account_charge(o.a, CLASS_ALLOC, 1);
        (void)ask(o.a);
        account_refund(o.a, CLASS_ALLOC, 1);
        (void)ask(o.a);
    }
    PC(gen(o.a) == seen + 1u, "judged each time, the level has changed once");
    account_refund(o.a, CLASS_ALLOC, at);
    at = 0;
    PC(ask(o.a).level == ACCOUNT_NORMAL, "back at NORMAL");
    u64 told = pressure_told_for_test();
    for (u32 i = 0; i < 10000u; i++) {
        account_charge(o.a, CLASS_ALLOC, LIM);
        account_refund(o.a, CLASS_ALLOC, LIM);
    }
    told = pressure_told_for_test() - told;
    PC(told == 1u, "judged by nobody, it is told once");
done:
    if (at) account_refund(o.a, CLASS_ALLOC, at);
    error = press_end(&o, error);
    TEST_ASSERT(error == NULL, error);
}

// Who hears of a refusal: whoever reads the limit that refused, and always the one that asked.
void test_pressure_a_refusal_is_heard_where_it_was_made(void) {
    struct press o;
    const char *error = NULL;
    struct page *got = NULL;
    u32 parked = 0;
    u64 beside = 0;
    PC(press_begin(&o), "three accounts");
    PC(limit(o.up, CLASS_ALLOC, LIM), "a limit above both");
    u64 a = gen(o.a), b = gen(o.b), root = gen(account_root());
    PC(!account_admit(o.a, CLASS_ALLOC, LIM + 1u), "too much");
    PC(gen(o.a) == a + 1u && gen(o.b) == b + 1u, "both hear of the limit they share");
    PC(!account_reserve(o.b, CLASS_ALLOC, LIM + 1u, true), "too much to set aside");
    PC(gen(o.a) == a + 2u && gen(o.b) == b + 2u, "and of that");
    PC(limit(o.a, CLASS_ALLOC, 4), "a limit on one of them");
    a = gen(o.a);
    PC(!account_admit(o.a, CLASS_ALLOC, 5), "past its own");
    PC(gen(o.a) == a + 1u && gen(o.b) == b + 2u, "which is its own affair");
    PC(ask(o.a).level == ACCOUNT_NORMAL, "a refusal is no level");
    PC(gen(account_root()) == root, "and nobody else's");

    // The limit above has two pages left, and the asker's own, which is all it reads, has them all.
    PC(limit(o.a, CLASS_ALLOC, LIM), "a limit of its own as high as the one above");
    account_charge(o.b, CLASS_ALLOC, beside = LIM - 2u);
    a = gen(o.a), b = gen(o.b);
    PC(ask(o.a).headroom == LIM << PAGE_SHIFT, "it reads its own room alone");
    PC(!account_admit(o.a, CLASS_ALLOC, 3), "but the one above has less");
    PC(gen(o.a) == a + 1u, "the one that asked hears of a refusal that it cannot read of");
    PC(gen(o.b) == b + 1u, "and its sibling, which reads that limit, does");
    account_refund(o.b, CLASS_ALLOC, beside);
    beside = 0;
    PC(limit(o.a, CLASS_ALLOC, ACCOUNT_LIMIT_NONE) && limit(o.up, CLASS_ALLOC, ACCOUNT_LIMIT_NONE), "no limits");

    parked = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(parked);
    capacity_reclaim_fn was = capacity_swap_reclaim_for_test(NULL);
    a = gen(o.a), b = gen(o.b);
    u32 level = ask(o.b).level;
    got = alloc_user_pages_for(o.a, 0, 0, false);
    u64 a2 = gen(o.a), b2 = gen(o.b);
    (void)capacity_swap_reclaim_for_test(was);
    capacity_pool_unpark_for_test(parked);
    PC(level == ACCOUNT_CRITICAL, "a full pool is CRITICAL for whoever has no limit");
    PC(got == NULL, "and it refuses");
    PC(a2 == a + 1u, "the one that asked hears of it");
    PC(b2 == b, "and its sibling does not");
    PC(ask(o.b).level == ACCOUNT_NORMAL, "the pool has room again");
done:
    if (got) free_pages(got, 0);
    if (beside) account_refund(o.b, CLASS_ALLOC, beside);
    error = press_end(&o, error);
    TEST_ASSERT(error == NULL, error);
}

// A limit that comes or goes changes how far up an account reads. No generation comes back.
void test_pressure_no_generation_comes_back(void) {
    struct press o;
    const char *error = NULL;
    PC(press_begin(&o), "three accounts");
    // The root has nothing above it but the pool, whose level has changed twice here.
    u32 parked = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(parked);
    u64 full = gen(account_root());
    capacity_pool_unpark_for_test(parked);
    u64 before = gen(account_root());
    bool set = limit(account_root(), CLASS_ALLOC, 1ull << 40);
    u64 hidden = gen(account_root());
    bool unset = limit(account_root(), CLASS_ALLOC, ACCOUNT_LIMIT_NONE);
    PC(set && unset, "a limit on the root comes and goes");
    PC(before > full && hidden > before && gen(account_root()) > hidden, "it rises there too");

    struct MemoryAccount *const at[] = { o.a, o.up };
    u64 seen = gen(o.a);
    u32 x = 12345u;
    bool on[2] = { false, false };
    for (u32 i = 0; i < 400u; i++) {
        x = x * 1103515245u + 12345u;
        u32 which = (x >> 16) & 1u;
        // One below the other: the lower limit is the smaller, so neither is refused for the other.
        PC(limit(at[which], CLASS_ALLOC, on[which] ? ACCOUNT_LIMIT_NONE : 8u << which), "a limit comes or goes");
        on[which] = !on[which];
        u64 now = gen(o.a);
        PC(which == 1u && on[0] ? now == seen : now > seen, "it rises when what the account reads has changed");
        seen = now;
        for (u32 k = (x >> 20) & 3u; k; k--) {
            account_refused(at[k & 1u], CLASS_ALLOC);
            now = gen(o.a);
            PC(now == seen + 1u || ((k & 1u) && on[0] && now == seen), "and with each refusal it can read of");
            seen = now;
        }
    }
done:
    error = press_end(&o, error);
    TEST_ASSERT(error == NULL, error);
}

// ---- poll ------------------------------------------------------------------------------------

static struct Proc *g_pp;
static hidx_t g_ph;
static volatile s64 g_presult;
static volatile s16 g_prevents;
static struct test_dying g_pslot;

static void poll_for_ever(void *arg) {
    (void)arg;
    struct pollfd q[1] = { { .fd = g_ph, .events = POLLIN } };
    s64 r = sys_poll_for_proc(g_pp, q, 1, -1);
    g_prevents = q[0].revents;
    __atomic_store_n(&g_presult, r, __ATOMIC_RELEASE);
}

void test_pressure_poll_says_what_is_unread(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "a Proc");
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(a != NULL && limit(a, CLASS_ALLOC, LIM), "an account with a limit");
    account_ref(a);
    hidx_t h = handle_alloc_cloexec(p, KOBJ_ACCOUNT, RIGHT_READ | RIGHT_WRITE, a, true);
    TEST_ASSERT(h >= 0, "its handle");

    struct pollfd q[1] = { { .fd = h, .events = POLLIN } };
    TEST_EXPECT_EQ(sys_poll_for_proc(p, q, 1, 0), 1L, "nothing has been read yet");
    TEST_EXPECT_EQ((s64)q[0].revents, (s64)POLLIN, "so there is something to read");
    account_seen(a, gen(a));
    TEST_EXPECT_EQ(sys_poll_for_proc(p, q, 1, 0), 0L, "once read, there is not");
    account_charge(a, CLASS_ALLOC, TO_WARNING);
    s64 up = sys_poll_for_proc(p, q, 1, 0), still = sys_poll_for_proc(p, q, 1, 0);
    q[0].events = POLLOUT;
    s64 unasked = sys_poll_for_proc(p, q, 1, 0);
    q[0].events = POLLIN;
    account_seen(a, gen(a));
    s64 read = sys_poll_for_proc(p, q, 1, 0);
    account_refund(a, CLASS_ALLOC, TO_WARNING);
    s64 down = sys_poll_for_proc(p, q, 1, 0);
    TEST_EXPECT_EQ(up, 1L, "a level that rose is ready");
    TEST_EXPECT_EQ(still, 1L, "and stays so until it is read");
    TEST_EXPECT_EQ(unasked, 0L, "whoever did not ask is not told");
    TEST_EXPECT_EQ(read, 0L, "then it is not");
    TEST_EXPECT_EQ(down, 1L, "and one that fell is ready again");
    account_unref(a);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// What ends a poll that has no end. Each is done once the poller is asleep, and undone after.
enum { BY_CHARGE, BY_REFUND, BY_RESERVE, BY_REFUSAL, BY_LIMIT, BY_POOL, BY_POOL_BACK, CAUSES };
static bool cause(struct MemoryAccount *a, u32 which, u32 pool_room, bool undo) {
    switch (which) {
    case BY_CHARGE:
        if (undo) account_refund(a, CLASS_ALLOC, 1);
        else      account_charge(a, CLASS_ALLOC, 1);
        return true;
    case BY_REFUND:
        if (undo) account_charge(a, CLASS_ALLOC, 1);
        else      account_refund(a, CLASS_ALLOC, 1);
        return true;
    case BY_RESERVE:
        if (undo) account_unreserve(a, CLASS_DEVICE, 1);
        return undo || account_reserve(a, CLASS_DEVICE, 1, true);
    case BY_REFUSAL:
        return undo || !account_admit(a, CLASS_ALLOC, LIM);
    case BY_LIMIT:
        return undo || limit(a, CLASS_ALLOC, LIM / 2u);
    case BY_POOL:
        if (undo) capacity_pool_unpark_for_test(pool_room);
        else      capacity_pool_park_for_test(pool_room);
        return true;
    default:
        if (undo) capacity_pool_park_for_test(pool_room);
        else      capacity_pool_unpark_for_test(pool_room);
        return true;
    }
}

void test_pressure_a_change_ends_a_poll_that_has_no_end(void) {
    const char *error = NULL;
    struct Proc *p = proc_alloc();
    struct MemoryAccount *a = account_child(account_root());
    TEST_ASSERT(p != NULL && a != NULL, "a Proc and an account");
    account_ref(a);
    g_pp = p;
    g_ph = handle_alloc_cloexec(p, KOBJ_ACCOUNT, RIGHT_READ | RIGHT_WRITE, a, true);
    TEST_ASSERT(g_ph >= 0, "its handle");
    for (u32 which = 0; which < CAUSES && !error; which++) {
        unsigned cls = which == BY_RESERVE ? CLASS_DEVICE : CLASS_ALLOC;
        bool pool = which == BY_POOL || which == BY_POOL_BACK;
        u64 held = pool ? 0u : which == BY_REFUND ? FROM_WARNING + 1u : TO_WARNING - 1u;
        // All but a little, which the poller's own thread may need.
        u32 room = capacity_pool_pages() - capacity_pool_charged() - 256u;
        TEST_ASSERT(limit(a, cls, pool ? ACCOUNT_LIMIT_NONE : LIM), "the limit, or none");
        if (which == BY_REFUND) {       // up to WARNING, and back to where one page less leaves it
            account_charge(a, cls, 1);
            account_charge(a, cls, held);
            (void)ask(a);
            account_refund(a, cls, 1);
        } else {
            account_charge(a, cls, held);
        }
        if (which == BY_POOL_BACK) capacity_pool_park_for_test(room);
        account_seen(a, gen(a));
        g_prevents = 0;
        __atomic_store_n(&g_presult, -999, __ATOMIC_RELEASE);
        if (!test_dying_start(&g_pslot, poll_for_ever, NULL, /*dead_now=*/false)) error = "start the poller";
        TEST_YIELD_UNTIL_SOFT(test_dying_parked(&g_pslot));
        if (!error && !test_dying_parked(&g_pslot)) error = "the poller sleeps: nothing is unread";
        bool did = cause(a, which, room, false);
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_presult, __ATOMIC_ACQUIRE) != -999);
        s64 rc = __atomic_load_n(&g_presult, __ATOMIC_ACQUIRE);
        (void)cause(a, which, room, true);
        if (which == BY_POOL_BACK) capacity_pool_unpark_for_test(room);
        account_refund(a, cls, held);
        if (!error && !did) error = "the cause";
        if (!error && (rc != 1 || g_prevents != POLLIN)) {
            static const char *const missed[CAUSES] = {
                "a charge past a threshold ends the poll", "a refund past one ends it",
                "setting pages aside ends it", "a refusal ends it", "a lower limit ends it",
                "a full pool ends it", "and a pool with room again ends it",
            };
            error = missed[which];
        }
        if (rc != -999) {
            TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_pslot));
            test_dying_reap(&g_pslot);
        } else {
            TEST_ASSERT(false, error);      // the sweep's, with the fixture it may still read
        }
    }
    account_unref(a);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(error == NULL, error);
}

// Something that never settles costs those who watch a bounded number of looks.
void test_pressure_the_teller_walks_at_most_so_often(void) {
    struct press o;
    const char *error = NULL;
    PC(press_begin(&o), "three accounts");
    PC(limit(o.a, CLASS_ALLOC, LIM), "a limit");
    u64 walks = pressure_walks_for_test(), t0 = timer_now_ns(), n = 0;
    while (timer_now_ns() - t0 < 10u * PRESSURE_WALK_GAP_NS) {
        (void)account_admit(o.a, CLASS_ALLOC, LIM + 1u);
        n++;
        sched();
    }
    u64 took = timer_now_ns() - t0;
    walks = pressure_walks_for_test() - walks;
    PC(n > 100u, "it was told far more often than that");
    PC(walks >= 2u, "it walks");
    PC(walks <= took / PRESSURE_WALK_GAP_NS + 2u, "and not each time");
done:
    error = press_end(&o, error);
    TEST_ASSERT(error == NULL, error);
}

// A charge and a judgement at once, with no threshold up: either the judgement has counted the
// charge, or somebody tells. Two CPUs meet once a round.
#define MEETINGS 20000u
#define MEET_WAIT_NS 2000000000ull
static struct MemoryAccount *volatile g_meet_a;
static volatile u32 g_meet_go, g_meet_done;
static volatile bool g_meet_exited, g_meet_end;

static void meeter(void *arg) {
    (void)arg;
    u32 round = 0;
    while (!__atomic_load_n(&g_meet_end, __ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(&g_meet_go, __ATOMIC_ACQUIRE) == round) continue;
        round++;
        for (volatile u32 w = 0; w < (round * 7u) % 67u; w++) { }
        account_charge(g_meet_a, CLASS_ALLOC, 1);
        __atomic_store_n(&g_meet_done, round, __ATOMIC_RELEASE);
    }
    test_kthread_park_terminal(&g_meet_exited);
}

void test_pressure_a_charge_beside_a_judgement_is_not_missed(void) {
    if (smp_cpu_online_count() < 2u) {
        uart_puts("    pressure.a_charge_beside_a_judgement_is_not_missed: NOT RUN, one CPU\n");
        return;
    }
    struct press o;
    const char *error = NULL;
    struct Thread *t = NULL;
    u32 missed = 0, seen = 0, told = 0, round = 0;
    PC(press_begin(&o), "three accounts");
    PC(limit(o.a, CLASS_ALLOC, LIM), "a limit");
    account_charge(o.a, CLASS_ALLOC, TO_WARNING - 1u);
    g_meet_a = o.a;
    g_meet_go = g_meet_done = 0;
    g_meet_end = g_meet_exited = false;
    t = test_kthread_create_with_arg(meeter, NULL);
    if (!t) error = "the other thread";
    if (t) {
        unsigned peer = (smp_cpu_idx_self() + 1u) % smp_cpu_count();
        ready_on(peer, t);
        (void)gic_send_ipi(peer, IPI_RESCHED);
    }
    while (t && !error && round < MEETINGS) {
        // NORMAL with nothing up, as after a crossing that nobody has judged since.
        irq_state_t s = account_tree_lock();
        pressure_clear(&o.a->pressure[CLASS_ALLOC]);
        account_tree_unlock(s);
        u64 before = pressure_told_for_test();
        __atomic_store_n(&g_meet_go, ++round, __ATOMIC_RELEASE);
        for (volatile u32 w = 0; w < (round * 5u) % 61u; w++) { }
        u32 level = ask(o.a).level;
        u64 since = timer_now_ns();
        while (__atomic_load_n(&g_meet_done, __ATOMIC_ACQUIRE) != round)
            if (timer_now_ns() - since > MEET_WAIT_NS) { error = "the charge is made"; break; }
        if (error) break;
        // A judgement that changes the level tells as well, so a level of NORMAL is the question.
        if (level != ACCOUNT_NORMAL) seen++;
        else if (pressure_told_for_test() != before) told++;
        else missed++;
        account_refund(o.a, CLASS_ALLOC, 1);
    }
    __atomic_store_n(&g_meet_end, true, __ATOMIC_RELEASE);
    if (t && !test_kthread_join_free(t, &g_meet_exited)) TEST_ASSERT(false, "the other thread ends");
    u64 left = account_used(o.a, CLASS_ALLOC);
    account_refund(o.a, CLASS_ALLOC, left);
    if (!error && missed) error = "a charge past a threshold is counted by the judgement or told";
    if (!error && (!seen || !told)) error = "the two met in both orders";
done:
    error = press_end(&o, error);
    TEST_ASSERT(error == NULL, error);
}

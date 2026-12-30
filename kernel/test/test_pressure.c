// Memory pressure, MM-3 (docs/SHARED-MEMORY-ACCOUNTING.md sections 8 and 18): where a level
// changes, what a poll on an account's control handle says, and that nobody who waits for a change
// misses one.
#include "test.h"

#include <thylacine/handle.h>
#include <thylacine/image.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>
#include <thylacine/poll.h>
#include <thylacine/pressure.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

#include "../../arch/arm64/exception.h"
#include "../../arch/arm64/timer.h"
#include "../../arch/arm64/uaccess.h"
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
                    pressure_judge(&p, lim, reserved, &used, false);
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
    pressure_deliver();     // what a judgement told is owed to the teller, also of a record of ours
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
        u64 seen = gen(o.a), sibs = gen(o.b);
        for (u32 i = 0; i < sizeof(walk) / sizeof(walk[0]); i++) {
            if (walk[i].to > at) account_charge(o.a, cls, walk[i].to - at);
            else                 account_refund(o.a, cls, at - walk[i].to);
            at = walk[i].to;
            struct account_query q = ask(o.a), sib = ask(o.b);
            PC(q.level == walk[i].level, "the level that this much gives");
            PC(q.generation == seen + (q.level != level), "the generation rises by one with a change alone");
            PC(sib.level == q.level && sib.generation == sibs + (q.level != level), "and a sibling's under the limit");
            if (q.level != ACCOUNT_NORMAL) {
                PC(q.limiting == cls, "the class is named");
                PC(q.headroom == (LIM - at) << PAGE_SHIFT, "with its room");
                PC(q.reclaim_target == (at - FROM_WARNING) << PAGE_SHIFT, "and what has to go");
            } else {
                PC(q.reclaim_target == 0u, "nothing has to go");
            }
            level = q.level;
            seen = q.generation;
            sibs = sib.generation;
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

// Who hears of a refusal: whoever reads the limit that refused, and always the one that asked. The
// pool's is the asker's alone: neither a sibling's nor anybody's below it.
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
    capacity_reclaim_only_for_test(NULL);
    a = gen(o.a), b = gen(o.b);
    u64 up = gen(o.up);
    u32 level = ask(o.b).level;
    got = alloc_user_pages_for(o.a, 0, 0, false);
    u64 a2 = gen(o.a), b2 = gen(o.b);
    bool aside = account_reserve(o.b, CLASS_ALLOC, 1, false);
    u64 b3 = gen(o.b);
    struct page *above = alloc_user_pages_for(o.up, 0, 0, false);
    u64 up2 = gen(o.up), a3 = gen(o.a), b4 = gen(o.b);
    capacity_reclaim_restore_for_test();
    capacity_pool_unpark_for_test(parked);
    if (above) free_pages(above, 0);
    if (aside) account_unreserve(o.b, CLASS_ALLOC, 1);
    PC(level == ACCOUNT_CRITICAL, "a full pool is CRITICAL for whoever has no limit");
    PC(got == NULL, "and it refuses");
    PC(a2 == a + 1u, "the one that asked hears of it");
    PC(b2 == b, "and its sibling does not");
    PC(!aside && b3 == b + 1u, "nor can a page be set aside, which is told as well");
    PC(!above && up2 == up + 1u, "the one above both hears of its own");
    PC(a3 == a2 && b4 == b3, "and nobody below it does");
    PC(ask(o.b).level == ACCOUNT_NORMAL, "the pool has room again");
done:
    if (got) free_pages(got, 0);
    if (beside) account_refund(o.b, CLASS_ALLOC, beside);
    error = press_end(&o, error);
    TEST_ASSERT(error == NULL, error);
}

// A limit that comes or goes changes how far up an account reads. No generation comes back, and none
// is more than the looks that were made. In these 400 steps the counters that are read add up to the
// same several times while they are other ones.
void test_pressure_no_generation_comes_back(void) {
    struct press o;
    const char *error = NULL;
    PC(press_begin(&o), "three accounts");
    // The root has nothing above it but the pool, whose level has changed twice here.
    u32 parked = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(parked);
    u64 full = gen(account_root()), again = gen(account_root());
    capacity_pool_unpark_for_test(parked);
    u64 before = gen(account_root());
    bool set = limit(account_root(), CLASS_ALLOC, 1ull << 40);
    u64 hidden = gen(account_root());
    bool unset = limit(account_root(), CLASS_ALLOC, ACCOUNT_LIMIT_NONE);
    PC(set && unset, "a limit on the root comes and goes");
    PC(again == full, "a look counts what it has itself judged, and the next finds nothing");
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
        PC(now == seen + !(which == 1u && on[0]), "it rises by one when what the account reads has changed");
        seen = now;
        for (u32 k = (x >> 20) & 3u; k; k--) {
            account_refused(at[k & 1u]);
            now = gen(o.a);
            PC(now == seen + !(k & 1u), "and with each refusal of its own");
            seen = now;
        }
    }
done:
    error = press_end(&o, error);
    TEST_ASSERT(error == NULL, error);
}

// Taking a threshold down is for the one who crossed that one: by then a judgement may have put
// another up, for which the count that crossed the old one says nothing.
void test_pressure_a_threshold_put_up_since_stays_up(void) {
    struct pressure p = { .rise = TO_CRITICAL };
    u64 told = pressure_told_for_test();
    pressure_cross(&p.rise, TO_WARNING);
    TEST_EXPECT_EQ(p.rise, (u64)TO_CRITICAL, "the new threshold stands");
    TEST_EXPECT_EQ(pressure_told_for_test(), told, "and nothing is told");
    pressure_cross(&p.rise, TO_CRITICAL);
    TEST_EXPECT_EQ(p.rise, 0ull, "control: the one that was crossed goes");
    TEST_EXPECT_EQ(pressure_told_for_test(), told + 1u, "and is told");
    pressure_deliver();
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

#define POLL_MS TEST_FAR_MS   // far more than any of these polls takes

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
    u64 at = timer_now_ns();
    account_seen(&a->control, gen(a));
    TEST_EXPECT_EQ(sys_poll_for_proc(p, q, 1, 0), 0L, "once read, there is not");
    account_charge(a, CLASS_ALLOC, TO_WARNING);
    s64 up = sys_poll_for_proc(p, q, 1, POLL_MS);
    const u64 took = timer_now_ns() - at;
    s64 still = sys_poll_for_proc(p, q, 1, 0);
    q[0].events = POLLOUT;
    s64 unasked = sys_poll_for_proc(p, q, 1, 0);
    q[0].events = POLLIN;
    account_seen(&a->control, gen(a));
    s64 read = sys_poll_for_proc(p, q, 1, 0);
    account_refund(a, CLASS_ALLOC, TO_WARNING);
    s64 down = took < TEST_YIELD_BUDGET_NS ? sys_poll_for_proc(p, q, 1, POLL_MS) : 0;
    TEST_EXPECT_EQ(up, 1L, "a level that rose is ready");
    TEST_ASSERT(took >= PRESSURE_WALK_GAP_NS, "once the last read is old enough");
    TEST_ASSERT(took < TEST_YIELD_BUDGET_NS, "and not when the poll ends");
    TEST_EXPECT_EQ(still, 1L, "and stays so until it is read");
    TEST_EXPECT_EQ(unasked, 0L, "whoever did not ask is not told");
    TEST_EXPECT_EQ(read, 0L, "then it is not");
    TEST_EXPECT_EQ(down, 1L, "and one that fell is ready again");
    account_unref(a);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// A program that is refused without end does not keep the one that watches it from sleeping: each
// turn of poll and read takes as long as the teller rests. Nor does it sleep past that: without the
// time that the poll names, a turn would last until the poll's own end.
#define REST_TURNS 5u
void test_pressure_a_watcher_rests_between_two_reads(void) {
    struct Proc *p = proc_alloc();
    struct MemoryAccount *a = p ? account_child(account_root()) : NULL;
    TEST_ASSERT(a != NULL, "a Proc and an account");
    account_ref(a);
    hidx_t h = handle_alloc_cloexec(p, KOBJ_ACCOUNT, RIGHT_READ | RIGHT_WRITE, a, true);
    TEST_ASSERT(h >= 0, "its handle");
    struct pollfd q[1] = { { .fd = h, .events = POLLIN } };
    u32 heard = 0;
    bool slept_past = false;
    u64 t0 = timer_now_ns(), at = t0;
    account_seen(&a->control, gen(a));
    for (u32 i = 0; i < REST_TURNS && !slept_past; i++) {
        account_refused(a);
        if (sys_poll_for_proc(p, q, 1, POLL_MS) == 1) heard++;
        account_seen(&a->control, gen(a));
        u64 now = timer_now_ns();
        slept_past = now - at >= TEST_YIELD_BUDGET_NS;
        at = now;
    }
    TEST_ASSERT(!slept_past, "it does not sleep until its poll ends");
    TEST_EXPECT_EQ(heard, REST_TURNS, "it hears of each refusal");
    TEST_ASSERT(at - t0 >= REST_TURNS * PRESSURE_WALK_GAP_NS, "and sleeps between any two");
    account_unref(a);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// The question that userspace asks is what reads: through the handle, in either version of the
// record, and not by the program itself, which would hide a change from the one that set its limit.
static struct {
    struct Proc *p;
    struct MemoryAccount *a;
    hidx_t h;
    u64 va;
    s64 rc[3], new, by_self, by_handle, by_handle2;
} g_qh;
static s64 query_call(s64 handle, u64 incarnation, u64 size) {
    struct account_rec_hdr h = { .version = account_record_version(ACCOUNT_QUERY, size), .size = (u32)size,
                                 .incarnation = incarnation };
    if (uaccess_copy_out(g_qh.va, &h, sizeof(h)) != 0) return 1;
    struct exception_context ctx;
    for (int i = 0; i < 31; i++) ctx.regs[i] = 0;
    ctx.regs[0] = (u64)handle;
    ctx.regs[1] = ACCOUNT_QUERY;
    ctx.regs[2] = g_qh.va;
    ctx.regs[3] = size;
    ctx.regs[8] = SYS_ACCOUNT;
    TEST_SYSCALL_DISPATCH(&ctx);
    return (s64)ctx.regs[0];
}
static s64 unread_now(void) {
    struct pollfd q[1] = { { .fd = g_qh.h, .events = POLLIN } };
    u64 t0 = timer_now_ns();
    while (timer_now_ns() - t0 <= PRESSURE_WALK_GAP_NS) sched();        // no read is too fresh
    return sys_poll_for_proc(g_qh.p, q, 1, 0);
}
static long query_legs(void *arg) {
    (void)arg;
    g_qh.new = unread_now();
    g_qh.rc[0] = query_call(ACCOUNT_SELF, 0, sizeof(struct account_query));
    g_qh.by_self = unread_now();
    g_qh.rc[1] = query_call(g_qh.h, g_qh.a->incarnation, sizeof(struct account_query));
    g_qh.by_handle = unread_now();
    account_refused(g_qh.a);
    g_qh.new += unread_now();
    g_qh.rc[2] = query_call(g_qh.h, g_qh.a->incarnation, sizeof(struct account_query2));
    g_qh.by_handle2 = unread_now();
    return 0;
}
void test_pressure_a_query_through_the_handle_is_a_read(void) {
    for (size_t i = 0; i < sizeof(g_qh); i++) ((u8 *)&g_qh)[i] = 0;
    struct Proc *p = g_qh.p = test_caught_proc(/*linux_pheno=*/false);
    bool made = p && test_proc_own_account(p);
    if (made) {
        account_ref(g_qh.a = p->account);
        g_qh.h = handle_alloc_cloexec(p, KOBJ_ACCOUNT, RIGHT_READ | RIGHT_WRITE, g_qh.a, true);
        g_qh.va = g_qh.h >= 0 ? test_user_pages(p, PAGE_SIZE) : 0;
    }
    struct test_caught_leg leg = test_caught_run(g_qh.va ? p : NULL, query_legs, NULL, NULL, NULL, false);
    test_caught_proc_free(p, &leg);
    TEST_ASSERT(made && g_qh.va && leg.joined, "a Proc with its own account's handle, and a thread of it");
    for (u32 i = 0; i < 3u; i++) TEST_EXPECT_EQ(g_qh.rc[i], 0ll, "each question is answered");
    TEST_EXPECT_EQ(g_qh.new, 2ll, "a handle that is new is ready, and one that was read and then has news");
    TEST_EXPECT_EQ(g_qh.by_self, 1ll, "a program's question about itself reads nothing of the holder's");
    TEST_EXPECT_EQ(g_qh.by_handle, 0ll, "the holder's does");
    TEST_EXPECT_EQ(g_qh.by_handle2, 0ll, "in the longer record too");
}

// A program's watch on its own account, made and used through the call. The Proc also holds the
// control here, as login would, so all three readers of one account are at hand.
static struct {
    s64 w[2], made_at, again, cost;
    s64 news[6];
    s64 q0, stale, refused[4], limited;
    u32 sealed;
    u64 incarnation, room;
    s16 woke;
} g_w;
static s64 watch_call(s64 handle, u64 op, u64 incarnation, u64 size) {
    struct account_rec_hdr h = { .version = account_record_version(op, size), .size = (u32)size,
                                 .incarnation = incarnation };
    if (uaccess_copy_out(g_qh.va, &h, sizeof(h)) != 0) return 1;
    struct exception_context ctx;
    for (int i = 0; i < 31; i++) ctx.regs[i] = 0;
    ctx.regs[0] = (u64)handle;
    ctx.regs[1] = op;
    ctx.regs[2] = g_qh.va;
    ctx.regs[3] = size;
    ctx.regs[8] = SYS_ACCOUNT;
    TEST_SYSCALL_DISPATCH(&ctx);
    return (s64)ctx.regs[0];
}
static s64 new_watch(void) { return watch_call(ACCOUNT_SELF, ACCOUNT_WATCH, 0, sizeof(struct account_watch_rec)); }
// Who has something to read: the control 1, the first watch 2, the second 4.
static s64 who_has_news(void) {
    struct pollfd q[3] = { { .fd = g_qh.h, .events = POLLIN }, { .fd = (s32)g_w.w[0], .events = POLLIN },
                           { .fd = (s32)g_w.w[1], .events = POLLIN } };
    u64 t0 = timer_now_ns();
    while (timer_now_ns() - t0 <= PRESSURE_WALK_GAP_NS) sched();        // no read is too fresh
    (void)sys_poll_for_proc(g_qh.p, q, 3, 0);
    return (q[0].revents == POLLIN) | (q[1].revents == POLLIN) << 1 | (q[2].revents == POLLIN) << 2;
}
static long watch_legs(void *arg) {
    (void)arg;
    struct MemoryAccount *a = g_qh.a;
    const u64 meta = account_used(a, CLASS_META), size = sizeof(struct account_query3);
    g_w.w[0] = new_watch();
    struct account_watch_rec r = { { 0 } };
    if (uaccess_copy_in(&r, g_qh.va, sizeof(r)) != 0) return -1;
    g_w.incarnation = r.h.incarnation;
    g_w.w[1] = new_watch();
    g_w.cost = (s64)(account_used(a, CLASS_META) - meta);
    g_w.sealed = __atomic_load_n(&g_qh.p->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_NOTRACE;

    g_w.news[0] = who_has_news();
    g_w.q0 = watch_call(g_w.w[0], ACCOUNT_QUERY, a->incarnation, size);
    struct account_query3 q;
    if (uaccess_copy_in(&q, g_qh.va, sizeof(q)) != 0) return -1;
    g_w.room = q.room[CLASS_ALLOC];
    g_w.news[1] = who_has_news();
    (void)watch_call(g_qh.h, ACCOUNT_QUERY, a->incarnation, size);
    g_w.news[2] = who_has_news();
    (void)watch_call(g_w.w[1], ACCOUNT_QUERY, a->incarnation, size);
    g_w.news[3] = who_has_news();
    account_refused(a);
    g_w.news[4] = who_has_news();

    g_w.stale      = watch_call(g_w.w[0], ACCOUNT_QUERY, 0, size);
    g_w.refused[0] = watch_call(g_w.w[0], ACCOUNT_SET_LIMITS, a->incarnation, sizeof(struct account_limits_rec));
    g_w.refused[1] = watch_call(g_w.w[0], ACCOUNT_CHILD, a->incarnation, sizeof(struct account_child_rec));
    g_w.refused[2] = watch_call(g_w.w[0], VOUCHER_CREATE, a->incarnation, sizeof(struct account_voucher_rec));
    g_w.refused[3] = watch_call(g_qh.h, ACCOUNT_WATCH, a->incarnation, sizeof(struct account_watch_rec));

    (void)handle_close(g_qh.p, (hidx_t)g_w.w[1]);
    g_w.again = (s64)(account_used(a, CLASS_META) - meta);
    u64 most[ACCOUNT_CLASSES] = { ~0ull, ~0ull, account_used(a, CLASS_META) << PAGE_SHIFT, ~0ull };
    if (account_set_limits(a, most) != 0) return -1;
    g_w.limited = new_watch();
    return 0;
}
void test_pressure_a_program_watches_its_own_account(void) {
    for (size_t i = 0; i < sizeof(g_qh); i++) ((u8 *)&g_qh)[i] = 0;
    for (size_t i = 0; i < sizeof(g_w); i++) ((u8 *)&g_w)[i] = 0;
    struct test_retained was = test_retained_now();
    struct Proc *p = g_qh.p = test_caught_proc(/*linux_pheno=*/false);
    bool made = p && test_proc_own_account(p);
    u64 incarnation = 0;
    if (made) {
        account_ref(g_qh.a = p->account);
        incarnation = g_qh.a->incarnation;
        g_qh.h = handle_alloc_cloexec(p, KOBJ_ACCOUNT, RIGHT_READ | RIGHT_WRITE, g_qh.a, true);
        g_qh.va = g_qh.h >= 0 ? test_user_pages(p, PAGE_SIZE) : 0;
    }
    struct test_caught_leg leg = test_caught_run(g_qh.va ? p : NULL, watch_legs, NULL, NULL, NULL, false);
    test_caught_proc_free(p, &leg);
    TEST_ASSERT(made && g_qh.va && leg.joined, "a Proc with an account of its own, and a thread of it");
    TEST_ASSERT(g_w.w[0] >= 0 && g_w.w[1] >= 0 && g_w.w[0] != g_w.w[1], "a program may watch its account, twice too");
    TEST_EXPECT_EQ(g_w.incarnation, incarnation, "and is told which it is");
    TEST_EXPECT_EQ(g_w.cost, 2ll, "for a page of META each");
    TEST_EXPECT_EQ(g_w.sealed, 0u, "and can be debugged as before");
    TEST_EXPECT_EQ(g_w.news[0], 7ll, "nobody has read yet");
    TEST_EXPECT_EQ(g_w.q0, 0ll, "a watch is asked as a handle is");
    TEST_ASSERT(g_w.room != 0u, "and answers with the room of a class");
    TEST_EXPECT_EQ(g_w.news[1], 5ll, "who has read is quiet, and nobody else is");
    TEST_EXPECT_EQ(g_w.news[2], 4ll, "the holder of the control reads for itself");
    TEST_EXPECT_EQ(g_w.news[3], 0ll, "then all have read");
    TEST_EXPECT_EQ(g_w.news[4], 7ll, "and all hear what comes next");
    TEST_EXPECT_EQ(g_w.stale, -(s64)T_E_INVAL, "a query through a handle names the account");
    for (u32 i = 0; i < 3u; i++)
        TEST_EXPECT_EQ(g_w.refused[i], -(s64)T_E_ACCES, "a watch sets no limit, makes no child and no voucher");
    TEST_EXPECT_EQ(g_w.refused[3], -(s64)T_E_INVAL, "and is on the asker's own account only");
    TEST_EXPECT_EQ(g_w.again, 1ll, "its close gives the page back");
    TEST_EXPECT_EQ(g_w.limited, -(s64)T_E_NOMEM, "past a limit there is none");
    TEST_ASSERT(test_retained_same(&was), "and the account goes with its Proc");
}

// What ends a poll that has no end. Each is done once the poller is asleep and the teller too: what
// this did before is told by then, and wakes nobody in the cause's place. Undone after.
enum { BY_CHARGE, BY_REFUND, BY_RESERVE, BY_REFUSAL, BY_POOL_REFUSAL, BY_LIMIT, BY_FIRST_LIMIT, BY_POOL, BY_POOL_BACK,
       BY_UNPAIRED, CAUSES };
static bool cause(struct MemoryAccount *a, u32 which, u32 pool_room, bool undo) {
    static u64 above;
    switch (which) {
    case BY_UNPAIRED:                   // the account above has nothing left to give back
        if (undo) {
            account_charge(a->parent, CLASS_ALLOC, above - 1u);
            account_charge(a, CLASS_ALLOC, 1);
        } else {
            above = account_used(a->parent, CLASS_ALLOC);
            account_refund(a->parent, CLASS_ALLOC, above);
            account_refund(a, CLASS_ALLOC, 1);
        }
        return true;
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
    case BY_POOL_REFUSAL:               // as the pool and the allocator tell of theirs
        if (!undo) account_refused(a);
        return true;
    case BY_LIMIT:
        return undo || limit(a, CLASS_ALLOC, LIM / 2u);
    case BY_FIRST_LIMIT:                // with nothing used, so no level changes
        return undo || limit(a, CLASS_ALLOC, LIM);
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
    struct MemoryAccount *up = account_child(account_root());
    struct MemoryAccount *a = up ? account_child(up) : NULL;
    account_unref(up);                  // `a` keeps it
    TEST_ASSERT(p != NULL && a != NULL, "a Proc and an account");
    const u64 unpaired = account_unpaired();
    account_ref(a);
    g_pp = p;
    g_ph = handle_alloc_cloexec(p, KOBJ_ACCOUNT, RIGHT_READ | RIGHT_WRITE, a, true);
    TEST_ASSERT(g_ph >= 0, "its handle");
    for (u32 which = 0; which < CAUSES && !error; which++) {
        unsigned cls = which == BY_RESERVE ? CLASS_DEVICE : CLASS_ALLOC;
        bool open = which == BY_FIRST_LIMIT || which == BY_POOL || which == BY_POOL_BACK;
        const bool falls = which == BY_REFUND || which == BY_UNPAIRED;
        u64 held = open ? 0u : falls ? FROM_WARNING + 1u : TO_WARNING - 1u;
        // All but a little, which the poller's own thread may need.
        u32 room = capacity_pool_pages() - capacity_pool_charged() - 256u;
        TEST_ASSERT(limit(a, cls, open ? ACCOUNT_LIMIT_NONE : LIM), "the limit, or none");
        if (falls) {                    // up to WARNING, and back to where one page less leaves it
            account_charge(a, cls, 1);
            account_charge(a, cls, held);
            (void)ask(a);
            account_refund(a, cls, 1);
        } else {
            account_charge(a, cls, held);
        }
        if (which == BY_POOL_BACK) capacity_pool_park_for_test(room);
        account_seen(&a->control, gen(a));
        g_prevents = 0;
        __atomic_store_n(&g_presult, -999, __ATOMIC_RELEASE);
        if (!test_dying_start(&g_pslot, poll_for_ever, NULL, /*dead_now=*/false)) error = "start the poller";
        TEST_YIELD_UNTIL_SOFT(test_dying_parked(&g_pslot) && pressure_teller_rests_for_test());
        if (!error && !test_dying_parked(&g_pslot)) error = "the poller sleeps: nothing is unread";
        if (!error && !pressure_teller_rests_for_test()) error = "and the teller: nothing is to be told";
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
                "setting pages aside ends it", "a refusal ends it", "one of the pool's ends it",
                "a lower limit ends it",
                "a limit that comes ends it",
                "a full pool ends it", "and a pool with room again ends it",
                "a refund that stops halfway ends it",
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
    const u64 past_zero = account_unpaired() - unpaired;
    account_unpaired_rewind_for_test(unpaired);
    account_unref(a);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
    TEST_ASSERT(error == NULL, error);
    TEST_EXPECT_EQ(past_zero, 1ull, "one refund went past zero, on purpose");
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

// A page that is counted while a judgement is being made, after its look at the count and before
// its thresholds are up: none is there to meet, and the level that is judged has not seen it.
static struct MemoryAccount *g_beside;
static bool g_beside_leaves;
static void a_page_beside(void) {
    for (struct MemoryAccount *a = g_beside; a; a = a->parent) {
        struct pressure *p = &a->pressure[CLASS_ALLOC];
        if (g_beside_leaves) pressure_fell(p, __atomic_sub_fetch(&a->used[CLASS_ALLOC], 1u, __ATOMIC_SEQ_CST));
        else                 pressure_rose(p, __atomic_add_fetch(&a->used[CLASS_ALLOC], 1u, __ATOMIC_SEQ_CST));
    }
}
static u32 judged_beside(struct MemoryAccount *a, bool leaves) {
    irq_state_t s = account_tree_lock();
    g_beside = a;
    g_beside_leaves = leaves;
    pressure_judge_hook_for_test(&a->pressure[CLASS_ALLOC], a_page_beside);
    account_tree_unlock(s);
    return ask(a).level;
}

// `once` counts the pool to the page. When somebody else has moved it meanwhile that says nothing, and it is done again.
static const char *with_the_pool_alone(const char *(*once)(void)) {
    const char *error;
    u32 tries = 0;
    do {
        test_pool_leave(~0u);       // all of it: `once` parks what it wants
        error = once();
    } while (!test_pool_back() && ++tries < TEST_POOL_TRIES);
    return error || tries < TEST_POOL_TRIES ? error : "premise: a pool that nobody else moves";
}

// A page that a cache gives back when asked is charged and in nobody's way: with 48 of them more, or
// fewer, half as many pages short of a WARNING, no level, room or threshold moves.
static const char *a_cache_holds_48(void) {
    enum { N = 48 };
    static struct page *got[N];
    struct press o;
    const char *error = NULL;
    for (u32 i = 0; i < N; i++) got[i] = NULL;
    u32 parked = 0;
    PC(press_begin(&o), "three accounts");
    (void)ask(o.a);     // the level that an earlier test left, which a room this small would keep
    const u32 pool = capacity_pool_pages(), spare = capacity_pool_spare();
    parked = pool - (pool - 1u) / 8u - N / 2u - capacity_pool_taken();      // a WARNING, less 24
    capacity_pool_park_for_test(parked);
    const struct account_query q = ask(o.a);
    const u64 told = pressure_told_for_test();
    const u32 charged = capacity_pool_charged();
    bool all = true;
    for (u32 i = 0; i < N; i++) all = (got[i] = alloc_user_cache_page(account_system_cache())) != NULL && all;
    const u32 more = capacity_pool_charged() - charged, held = capacity_pool_spare() - spare;
    const struct account_query with = ask(o.a);
    for (u32 i = 0; i < N; i++) { if (got[i]) free_pages(got[i], 0); got[i] = NULL; }
    const struct account_query after = ask(o.a);
    const u64 heard = pressure_told_for_test() - told;
    const u32 left = capacity_pool_spare() - spare;
    for (u32 i = 0; i < N; i++) got[i] = alloc_user_pages_for(o.a, 0, 0, false);
    const u32 level = ask(o.a).level;
    PC(q.level == ACCOUNT_NORMAL, "premise: some pages short of a WARNING");
    PC(all && more == N && held == N, "a cache has 48 pages, charged and spare");
    PC(with.level == ACCOUNT_NORMAL && with.generation == q.generation, "the level is what it was");
    PC(with.headroom == q.headroom && after.headroom == q.headroom, "and so is what a program may still have");
    PC(heard == 0u && left == 0u, "nobody was told, and with the pages the count has gone");
    PC(level == ACCOUNT_WARNING, "control: as many pages of a program's are a WARNING");
done:
    for (u32 i = 0; i < N; i++) if (got[i]) free_pages(got[i], 0);
    if (parked) capacity_pool_unpark_for_test(parked);
    return press_end(&o, error);
}
void test_pressure_what_a_cache_holds_is_not_taken(void) {
    const char *const error = with_the_pool_alone(a_cache_holds_48);
    TEST_ASSERT(error == NULL, error);
}

// A cache's page comes and goes in both counts of the pool. One page short of a threshold nobody hears
// of it, and a program's page is heard of though a cache has some.
static const char *a_cache_has_two(void) {
    struct press o;
    const char *error = NULL;
    struct page *cache[2] = { NULL, NULL }, *own = NULL;
    u32 parked = 0;
    (void)image_cache_evict_idle_for_test();
    PC(press_begin(&o), "three accounts");
    (void)ask(o.a);     // the level that an earlier test left, which a room this small would keep
    const u32 pool = capacity_pool_pages(), spare = capacity_pool_spare();
    parked = pool - (pool - 1u) / 8u - 1u - capacity_pool_taken();
    capacity_pool_park_for_test(parked);
    const u32 calm = ask(o.a).level;
    u64 told = pressure_told_for_test();
    for (u32 i = 0; i < 2; i++) cache[i] = alloc_user_cache_page(account_system_cache());
    const u64 came = pressure_told_for_test() - told;
    own = alloc_user_pages_for(o.a, 0, 0, false);
    const u64 rose = pressure_told_for_test() - told;
    const struct account_query high = ask(o.a);
    const u32 excess = (u32)pressure_excess(pool, capacity_pool_taken());
    const bool more = excess > 1u && excess <= parked;
    if (more) { capacity_pool_unpark_for_test(excess - 1u); parked -= excess - 1u; }
    const u32 still = ask(o.a).level;       // and one page above leaving it
    told = pressure_told_for_test();
    if (cache[0]) free_pages(cache[0], 0);
    cache[0] = NULL;
    const u64 went = pressure_told_for_test() - told;
    if (own) free_pages(own, 0);
    own = NULL;
    const u64 fell = pressure_told_for_test() - told;
    const u32 left = ask(o.a).level, rest = pool - capacity_pool_charged();
    capacity_pool_park_for_test(rest);
    parked += rest;
    const u32 before = capacity_pool_spare();
    struct page *none = alloc_user_cache_page(account_system_cache());
    const u32 refused = capacity_pool_spare() - before;
    if (none) free_pages(none, 0);
    PC(calm == ACCOUNT_NORMAL && cache[1] != NULL && before == spare + 1u, "premise: one page short of a WARNING, and a cache");
    PC(came == 0u, "its pages come and nobody is told");
    PC(rose == 1u && high.level == ACCOUNT_WARNING, "control: a program's page is told");
    PC(high.reclaim_target == (u64)excess << PAGE_SHIFT, "what has to go is counted without the cache's");
    PC(more && still == ACCOUNT_WARNING, "premise: one page above leaving it");
    PC(went == 0u, "a cache's page goes and nobody is told");
    PC(fell == 1u && left == ACCOUNT_NORMAL, "a program's goes, and is told while a cache has one");
    PC(none == NULL && refused == 0u, "a page that the pool refuses is not spare");
done:
    for (u32 i = 0; i < 2; i++) if (cache[i]) free_pages(cache[i], 0);
    if (own) free_pages(own, 0);
    if (parked) capacity_pool_unpark_for_test(parked);
    return press_end(&o, error);
}
void test_pressure_a_caches_page_tells_nobody(void) {
    const char *const error = with_the_pool_alone(a_cache_has_two);
    TEST_ASSERT(error == NULL, error);
}

// The pages of an image become spare when its last user goes and are taken again when one comes,
// with nothing allocated or freed. Whoever waits for a level hears of either.
static const char *an_images_users_go_and_come(void) {
    struct press o;
    const char *error = NULL;
    u32 parked = 0;
    PC(press_begin(&o), "three accounts");
    parked = capacity_pool_pages() - capacity_pool_taken();
    capacity_pool_park_for_test(parked);
    const u32 full = ask(o.a).level;
    u64 told = pressure_told_for_test();
    capacity_spare_moved(0, parked);
    const bool heard = pressure_told_for_test() > told;
    const struct account_query idle = ask(o.a);
    told = pressure_told_for_test();
    capacity_spare_moved(parked, 0);
    const bool again = pressure_told_for_test() > told;
    const u32 used = ask(o.a).level;
    PC(full == ACCOUNT_CRITICAL, "premise: a full pool");
    PC(heard && idle.level == ACCOUNT_NORMAL, "its pages become spare: told, and the level is left");
    PC(idle.headroom == (u64)parked << PAGE_SHIFT, "all of them may be had");
    PC(again && used == ACCOUNT_CRITICAL, "they are taken again: told, and it is back");
done:
    if (parked) capacity_pool_unpark_for_test(parked);
    return press_end(&o, error);
}
void test_pressure_pages_that_become_spare_are_told(void) {
    const char *const error = with_the_pool_alone(an_images_users_go_and_come);
    TEST_ASSERT(error == NULL, error);
}

void test_pressure_a_charge_beside_a_judgement_is_not_missed(void) {
    struct press o;
    const char *error = NULL;
    PC(press_begin(&o), "three accounts");
    PC(limit(o.a, CLASS_ALLOC, LIM), "a limit");
    const struct pressure *p = &o.a->pressure[CLASS_ALLOC];
    // Over the threshold and back under it: told once, judged by nobody, so nothing is up.
    account_charge(o.a, CLASS_ALLOC, TO_WARNING);
    account_refund(o.a, CLASS_ALLOC, 1);
    PC(p->rise == 0u && p->level == ACCOUNT_NORMAL, "premise: no threshold to meet");
    u64 told = pressure_told_for_test();
    PC(judged_beside(o.a, false) == ACCOUNT_NORMAL && account_used(o.a, CLASS_ALLOC) == TO_WARNING,
       "premise: the judgement has not counted the page");
    PC(p->rise == 0u && pressure_told_for_test() > told, "a charge that it missed is told");
    PC(ask(o.a).level == ACCOUNT_WARNING, "to whoever looks next");
    // The same downwards.
    account_refund(o.a, CLASS_ALLOC, TO_WARNING - FROM_WARNING);
    account_charge(o.a, CLASS_ALLOC, 1);
    PC(p->fall == 0u && p->level == ACCOUNT_WARNING, "premise: nor one on the way down");
    told = pressure_told_for_test();
    PC(judged_beside(o.a, true) == ACCOUNT_WARNING && account_used(o.a, CLASS_ALLOC) == FROM_WARNING,
       "premise: nor the page that left");
    PC(p->fall == 0u && pressure_told_for_test() > told, "a refund that it missed is told");
    PC(ask(o.a).level == ACCOUNT_NORMAL, "to whoever looks next");
done:
    pressure_judge_hook_for_test(NULL, NULL);
    if (o.a) account_refund(o.a, CLASS_ALLOC, account_used(o.a, CLASS_ALLOC));
    error = press_end(&o, error);
    TEST_ASSERT(error == NULL, error);
}

// A judgement of the pool goes by both counts of one moment. A cache's page that comes, or goes, behind its read of
// the word is in neither of them; read one after the other they would be a page apart, and at a threshold that is
// another level. The word is this test's own, so nobody else moves it.
static u64 g_both;
static void a_caches_page_comes(void) { (void)__atomic_fetch_add(&g_both, 1ull << 32 | 1u, __ATOMIC_SEQ_CST); }
static void a_caches_page_goes(void)  { (void)__atomic_fetch_sub(&g_both, 1ull << 32 | 1u, __ATOMIC_SEQ_CST); }
static u32 judged_as(u32 taken, u32 level, void (*beside)(void)) {
    static struct pressure p;
    pressure_clear(&p);
    p.level = level;
    g_both = 9ull << 32 | (taken + 9u);
    irq_state_t s = account_tree_lock();
    pressure_judge_hook_for_test(&p, beside);
    pressure_judge(&p, LIM, 0u, &g_both, true);
    pressure_judge_hook_for_test(NULL, NULL);
    account_tree_unlock(s);
    return p.level;
}
void test_pressure_a_judgement_is_of_one_moment(void) {
    void (*const beside[2])(void) = { a_caches_page_comes, a_caches_page_goes };
    TEST_EXPECT_EQ(judged_as(TO_WARNING, ACCOUNT_NORMAL, NULL), (u32)ACCOUNT_WARNING, "control: a page more is a WARNING");
    TEST_EXPECT_EQ(judged_as(FROM_WARNING, ACCOUNT_WARNING, NULL), (u32)ACCOUNT_NORMAL, "control: and a page fewer the end of one");
    for (u32 i = 0; i < 2u; i++) {
        TEST_EXPECT_EQ(judged_as(TO_WARNING - 1u, ACCOUNT_NORMAL, beside[i]), (u32)ACCOUNT_NORMAL, "a page too many was counted");
        TEST_ASSERT(g_both == ((u64)(i ? 8u : 10u) << 32 | (TO_WARNING - 1u + (i ? 8u : 10u))), "premise: the page moved beside it");
        TEST_EXPECT_EQ(judged_as(FROM_WARNING + 1u, ACCOUNT_WARNING, beside[i]), (u32)ACCOUNT_WARNING, "a page too few was counted");
    }
}

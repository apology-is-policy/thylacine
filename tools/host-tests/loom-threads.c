// A Loom ring under real threads. The functions at ACTUAL_LOOM are cut out of kernel/loom.c and
// kernel/poll.c, so what runs here is the kernel's own drain, wait, fan-in, chain, re-arm and SQPOLL
// code. Stand-ins: the 9P client (a lock, a reader role, requests out, frames in), loom_submit_one
// (what an op pins, and its submit), sleep and wakeup (a sleeper looks again only when it is woken,
// so a missing wake is a stall), memory (malloc, so the sanitizer sees a use after free), and a
// program whose threads share one ring.
//
// What it can show: a sleeper left over something it could take, an op ended twice or never, an
// overfilled CQ, a lock held across a call that may sleep, a use after free, a data race.
// What it cannot: ARM ordering weaker than the host's, anything of the real 9P client, and whether
// LINK and DRAIN keep their order (loom-ops.c asks that, of one driver).
#define _DEFAULT_SOURCE                 // usleep, which glibc hides from -std=c11
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define THYLACINE_SPINLOCK_H
#include <thylacine/types.h>
typedef struct { int v; } spin_lock_t;
typedef u64 irq_state_t;
#define SPIN_LOCK_INIT ((spin_lock_t){0})

static void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void die(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    fputs("FAIL ", stderr);
    vfprintf(stderr, fmt, a);
    fputc('\n', stderr);
    va_end(a);
    _exit(1);
}

static _Thread_local u32 rng;
static u32 rnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

// Spinlocks. A release sometimes gives the CPU away: that is where the interleavings come from.
static _Thread_local int locks_held;
static inline void spin_lock_init(spin_lock_t *l) { l->v = 0; }
static inline void spin_lock(spin_lock_t *l) {
    for (int n = 0; __atomic_exchange_n(&l->v, 1, __ATOMIC_ACQUIRE); n++)
        if (n > 20) sched_yield();
    locks_held++;
}
static inline bool spin_trylock(spin_lock_t *l) {
    if (__atomic_exchange_n(&l->v, 1, __ATOMIC_ACQUIRE)) return false;
    locks_held++;
    return true;
}
static inline void spin_unlock(spin_lock_t *l) {
    locks_held--;
    __atomic_store_n(&l->v, 0, __ATOMIC_RELEASE);
    u32 r = rnd() % 256;
    if (r == 0) usleep(20 + rnd() % 80);
    else if (r < 24) sched_yield();
}
static inline irq_state_t spin_lock_irqsave(spin_lock_t *l) {
    if (l) spin_lock(l);
    return 0;
}
static inline void spin_unlock_irqrestore(spin_lock_t *l, irq_state_t s) {
    (void)s;
    spin_unlock(l);
}

#define sleep  kernel_sleep
#define tsleep kernel_tsleep
#define wakeup kernel_wakeup
#include <thylacine/errno.h>
#include <thylacine/loom.h>
#include <thylacine/page.h>
#include <thylacine/poll.h>
#include <thylacine/rendez.h>
#undef KERNEL_TESTS
#define extinction(m) die("extinction: %s", m)

static void unlocked(const char *what) {
    if (locks_held) die("%s with %d lock(s) held", what, locks_held);
}

struct Spoor { int refs; };
struct Burrow { int refs; };
static struct Spoor g_spoor;
static struct Burrow g_buffer, g_ring_mem;
struct retain_hold { int refs; };       // what the registered buffer costs its owner
static struct retain_hold g_hold;
static void spoor_ref(struct Spoor *s) { __atomic_fetch_add(&s->refs, 1, __ATOMIC_RELAXED); }
static void spoor_clunk(struct Spoor *s) {
    unlocked("a clunk");
    __atomic_fetch_sub(&s->refs, 1, __ATOMIC_RELAXED);
}
static void burrow_unref(struct Burrow *b) {
    unlocked("a Burrow's reference dropped");
    __atomic_fetch_sub(&b->refs, 1, __ATOMIC_RELAXED);
}
static void loom_drop_pin_settling(struct Loom *l, struct Burrow *b, struct retain_hold *hold) {
    (void)l;
    burrow_unref(b);
    if (hold != (b == &g_buffer ? &g_hold : NULL)) die("a Burrow's reference dropped without its claim");
    if (hold) __atomic_fetch_sub(&hold->refs, 1, __ATOMIC_RELAXED);
}

// ---- threads, sleep and wakeup
struct Thread {
    bool woken;
    struct Proc *proc;                       // none: nothing here is stopped or dies
    pthread_t pt;
    u32 defer_depth;
    struct poll_defer_chain lock_owed;
    bool death_held;
};
static _Thread_local struct Thread t_self;
static struct Thread *current_thread(void) { return &t_self; }

static u64 now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec;
}
#define timer_now_ns now

static u64 g_progress, n_sleeps, n_kicks;
static void count(u64 *c) { __atomic_fetch_add(c, 1, __ATOMIC_RELAXED); }
static void progress(void) { count(&g_progress); }

// Who sleeps in an ENTER, and up to which SQ position it offered slots that it still owes.
#define MAX_USERS 3
#define KTHREAD   MAX_USERS
// And the cq_head it can have seen: the one of a moment before its last look.
static _Thread_local u32 t_owed, t_offer, t_me, t_head;
static struct {
    spin_lock_t lock;
    bool asleep[MAX_USERS + 1], owes[MAX_USERS + 1];
    u32 offer[MAX_USERS + 1], head[MAX_USERS + 1];
} g_sleepers;
static void note_asleep(bool on) {
    spin_lock(&g_sleepers.lock);
    g_sleepers.asleep[t_me] = on;
    g_sleepers.owes[t_me] = on && t_owed;
    g_sleepers.offer[t_me] = t_offer;
    g_sleepers.head[t_me] = t_head;
    spin_unlock(&g_sleepers.lock);
}

int tsleep(struct Rendez *r, int (*cond)(void *), void *arg, u64 deadline) {
    struct Thread *me = &t_self;
    bool noted = false, late = false;
    unlocked("a sleep");
    while (!late) {
        spin_lock(&r->lock);
        if (cond(arg)) {
            r->waiter = NULL;
            spin_unlock(&r->lock);
            break;
        }
        if (r->waiter && r->waiter != me) die("two sleepers on one Rendez");
        me->woken = false;
        r->waiter = me;
        spin_unlock(&r->lock);
        if (!noted) {
            noted = true;
            count(&n_sleeps);
            note_asleep(true);
        }
        // Only a wakeup ends the wait: a stand-in that looked at cond by itself would hide a missing one.
        for (u32 n = 0; !__atomic_load_n(&me->woken, __ATOMIC_ACQUIRE); n++) {
            if (now() >= deadline) {
                late = true;
                break;
            }
            if (n < 8) sched_yield();
            else usleep(30);
        }
    }
    if (late) {
        spin_lock(&r->lock);
        r->waiter = NULL;
        spin_unlock(&r->lock);
    }
    if (noted) note_asleep(false);
    t_owed = 0;
    return 0;
}
int sleep(struct Rendez *r, int (*cond)(void *), void *arg) { return tsleep(r, cond, arg, ~0ull); }
static void note_kick(const struct Rendez *r);
int wakeup(struct Rendez *r) {
    note_kick(r);
    spin_lock(&r->lock);
    struct Thread *t = r->waiter;
    r->waiter = NULL;
    if (t) __atomic_store_n(&t->woken, true, __ATOMIC_RELEASE);
    spin_unlock(&r->lock);
    return t != NULL;
}
static bool irqs_masked(void) { return false; }
static bool thread_die_pending(const struct Thread *t) { (void)t; return false; }
int proc_stop_sleeper_park(struct Thread *t) { (void)t; return 0; }
static bool sched_yield_hint(void) {
    sched_yield();
    return true;
}
// The only switch the cut functions make themselves is the SQPOLL kthread's last.
static void sched(void) {
    if (t_self.pt) pthread_exit(NULL);
    sched_yield();
}
static void thread_kthread_retire(void) {}
static void thread_free(struct Thread *t) {
    pthread_join(t->pt, NULL);
    free(t);
}

// ---- memory, and what the cut functions name but this fixture never reaches
static struct page *alloc_user_pages(unsigned order, unsigned flags, bool exempt) {
    void *p = NULL;
    (void)flags;
    (void)exempt;
    if (posix_memalign(&p, PAGE_SIZE, (size_t)PAGE_SIZE << order)) return NULL;
    memset(p, 0, (size_t)PAGE_SIZE << order);
    return p;
}
#define page_to_pa(p)    (p)
#define pa_to_kva(p)     ((void *)(p))
#define kva_to_pa(p)     (p)
#define pa_to_page(p)    (p)
#define free_pages(p, o) free(p)
#define kfree            free
#define chain_order(n)   0
static u64 g_loom_destroyed;
static u32 g_loom_sqpoll_exit_hold;
u32 g_loom_fanin_test_cap;
static void loom_no_op_point(struct Loom *l) { (void)l; }
static void loom_look_point(struct Loom *l) { (void)l; }
static void loom_look_step(void) { }
static void loom_fanin_test_stall_point(void);    // on an SQPOLL ring: just before a look
bool loom_is_private(const struct Loom *l) {
    (void)l;
    return false;
}
static void loom_private_enqueue(struct Loom *l) { die("a private ring %p", (void *)l); }
static void loom_private_executor_loop(struct Loom *l) { die("a private ring %p", (void *)l); }
void loom_private_close_changed(struct Loom *l) { die("a private ring %p", (void *)l); }
static struct Proc *loom_owner_live(const struct Loom *l) {
    (void)l;
    return NULL;
}
#define proc_sqpoll_uncharge(p) die("a charge of no Proc")
#define fid_payer_unref(p)      ((void)(p))

// ---- the 9P client: its lock (a deferring one), the reader role, requests out, frames in
struct p9_dispatch_result { int unused; };
struct p9_rpc { int unused; };
typedef int p9_session_build_fn;
struct p9_client;
struct loom_chain_op;
struct loom_async_op {
    struct p9_rpc rpc;          // first: a reply's rpc is its op
    struct Loom *loom;
    struct p9_client *client;
    p9_session_build_fn build;
    struct Spoor *pinned, *pinned2;
    struct Burrow *pinned_buf;
    struct retain_hold *buf_hold;
    u64 user_data;
    u32 shots, shot_limit;
    bool multishot, rearm, terminal, closes_owed;
    struct loom_chain_op *chain;
    struct loom_async_op *next;
    u8 pad[150];
};
enum p9_hook_place { P9_HOOK_NONE = 0, P9_HOOK_ROLE = 1, P9_HOOK_READY = 2 };
struct p9_reader_hook {
    struct poll_waiter pw;
    u8 place;
};
#define P9_PUMP_PROGRESS 1
#define P9_TAG_LIMIT     64
// While a close handed to a closer is not sent yet, a server's "no room" is no answer: the
// submitter hears "again" instead. The double never says "again" itself.
struct p9_attached { int unused; };
struct dev9p_priv { struct p9_attached *attached_owner; };
static struct dev9p_priv *dev9p_priv_of(struct Spoor *s) {
    static struct dev9p_priv priv;
    return s ? &priv : NULL;
}
static u64 p9_attached_closes_owed(struct p9_attached *a) {
    (void)a;
    return rnd() % 2;
}
static s32 loom_payload_result(struct loom_async_op *op, int status, struct p9_dispatch_result *dr) {
    (void)dr;
    if (status == -T_E_NOSPC && op->closes_owed) die("no room was said while a close was owed");
    if (status == -T_E_AGAIN && !op->closes_owed) die("again was said while no close was owed");
    return status;
}
static int p9_client_submit_async(struct p9_client *c, struct p9_rpc *r, p9_session_build_fn b, void *ctx);
static void p9_client_abandon_async(struct p9_client *c, struct p9_rpc *r);
static int p9_client_reader_pump_ready(struct p9_client *c);
static int p9_client_reader_hook(struct p9_client *c, struct p9_reader_hook *h);
static void p9_client_reader_unhook(struct p9_client *c, struct p9_reader_hook *h);
static void loom_submit_one(struct Loom *l, const struct loom_sqe *sqe, struct loom_chain_op *chain,
                            struct loom_async_op **free_op);

/* ACTUAL_LOOM */

#define CLIENTS    2
#define MAX_FRAMES 64
struct p9_client {
    spin_lock_t lock;
    bool role;
    struct p9_rpc *wire[MAX_FRAMES], *in[MAX_FRAMES];
    u32 nwire, nin;
    struct poll_waiter_list ready, role_free;
};
static struct p9_client g_clients[CLIENTS];
static u64 n_replies, n_pumped, n_direct, n_refused, n_kept;

static void client_lock(struct p9_client *c) {
    spin_lock(&c->lock);
    poll_defer_enter();
}
static void client_unlock(struct p9_client *c) {
    spin_unlock(&c->lock);
    poll_defer_exit();
}
static struct p9_rpc *take(struct p9_rpc **q, u32 *n, u32 k) {
    struct p9_rpc *r = q[k];
    q[k] = q[--*n];
    return r;
}
static void drop(struct p9_rpc **q, u32 *n, const struct p9_rpc *r) {
    for (u32 i = 0; i < *n; i++)
        if (q[i] == r) {
            take(q, n, i);
            return;
        }
}
static void complete(struct p9_rpc *r, int status) {
    struct loom_async_op *op = (struct loom_async_op *)r;
    if (op->terminal || op->rearm) die("a reply to op %llu, which is at rest", (unsigned long long)op->user_data);
    loom_async_complete(r, status, NULL);
    count(&n_replies);
    progress();
}
static int some_status(void) { return rnd() % 8 ? 0 : rnd() % 2 ? -T_E_IO : -T_E_NOSPC; }

static int p9_client_submit_async(struct p9_client *c, struct p9_rpc *r, p9_session_build_fn b, void *ctx) {
    (void)b;
    (void)ctx;
    unlocked("a submit");
    client_lock(c);
    if (rnd() % 32 == 0) {
        count(&n_refused);
        complete(r, -T_E_IO);
        client_unlock(c);
        return -T_E_IO;
    }
    if (c->nwire == MAX_FRAMES) die("the wire is full");
    c->wire[c->nwire++] = r;
    client_unlock(c);
    return 0;
}
static void p9_client_abandon_async(struct p9_client *c, struct p9_rpc *r) {
    client_lock(c);
    drop(c->wire, &c->nwire, r);
    drop(c->in, &c->nin, r);
    client_unlock(c);
}
static int p9_client_reader_pump_ready(struct p9_client *c) {
    int rc = 2;
    client_lock(c);
    if (!c->role) {
        rc = 0;
        if (c->nin) {
            c->role = true;
            complete(take(c->in, &c->nin, 0), some_status());
            c->role = false;
            rc = P9_PUMP_PROGRESS;
            count(&n_pumped);
        }
    }
    client_unlock(c);
    if (rc == P9_PUMP_PROGRESS) poll_waiter_list_wake(&c->role_free);
    return rc;
}
static int p9_client_reader_hook(struct p9_client *c, struct p9_reader_hook *h) {
    int rc = 1;
    h->pw.ready = false;
    client_lock(c);
    if (c->role) {
        h->place = P9_HOOK_ROLE;
        poll_waiter_list_register(&c->role_free, &h->pw);
    } else if (c->nin) {
        rc = 0;
    } else {
        h->place = P9_HOOK_READY;
        poll_waiter_list_register(&c->ready, &h->pw);
    }
    client_unlock(c);
    return rc;
}
static void p9_client_reader_unhook(struct p9_client *c, struct p9_reader_hook *h) {
    (void)c;
    if (h->place != P9_HOOK_NONE) poll_waiter_list_unregister(&h->pw);
    h->place = P9_HOOK_NONE;
}

// Whether a held op could go now, its gates as loom_admit_chain has them; `lock` held.
static bool chain_can_go(struct Loom *l, bool op) {
    struct chain_prior before = {false, false};
    struct loom_chain_op *prev = NULL;
    for (struct loom_chain_op *e = l->chain; e; prev = e, e = e->chain_next) {
        chain_pass(&before, prev);
        if (e->state != LOOM_CHAIN_HELD) continue;
        if (e->broken || (prev && prev->link && chain_entry_failed(prev))) return true;
        if (prev && prev->link && prev->state != LOOM_CHAIN_DONE_OK) continue;
        if (loom_chain_drain_admits(l, e, &before)) return op;
    }
    return false;
}

// Whether a driver could take something now: an SQE there is room for, a stream's next shot, or an
// op held for its order whose turn has come.
// With only_sleepers the question is about threads already asleep in an ENTER: an SQE counts only
// when one of them offered its slot and still owes it, for nobody has to notice an SQE that was
// published after it slept.
static bool takeable(struct Loom *l, bool only_sleepers) {
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)(l->ring_kva + l->hdr_off);
    spin_lock(&l->lock);
    bool room = loom_cq_reserved(l) < l->cq_entries;
    bool op = l->op_free != NULL;
    for (struct loom_async_op *o = l->inflight_ops; o && !op; o = o->next) op = o->terminal;
    bool sqe = __atomic_load_n(&h->sq_tail, __ATOMIC_ACQUIRE) != l->sq_head;
    if (only_sleepers) {
        bool any = false;
        sqe = false;
        spin_lock(&g_sleepers.lock);
        for (u32 i = 0; i <= MAX_USERS; i++) {
            if (!g_sleepers.asleep[i]) continue;
            any = true;
            if (g_sleepers.owes[i] && (s32)(g_sleepers.offer[i] - l->sq_head) > 0) sqe = true;
        }
        spin_unlock(&g_sleepers.lock);
        room = room && any;
    }
    bool yes = room && ((sqe && l->chain_free && op) || l->rearm_pending != 0 || chain_can_go(l, op));
    spin_unlock(&l->lock);
    return yes;
}

static bool withheld(struct p9_rpc *r);
static bool g_stop;
static void *server(void *arg) {
    u32 me = (u32)(uintptr_t)arg;
    struct p9_client *c = &g_clients[me];
    rng = 0x9e3779b9u * (me + 77);
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        client_lock(c);
        if (c->nwire + c->nin == 0) {
            client_unlock(c);
            if (rnd() % 4) sched_yield();
            else usleep(20);
            continue;
        }
        if (!c->role && rnd() % 2) {        // some other Proc's thread reads this client
            struct p9_rpc *r = NULL;
            c->role = true;
            client_unlock(c);
            if (rnd() % 8 == 0) usleep(30);
            client_lock(c);
            if (c->nin) {
                if (!withheld(c->in[0])) r = take(c->in, &c->nin, 0);
            } else if (c->nwire) {
                u32 k = rnd() % c->nwire;
                if (!withheld(c->wire[k])) r = take(c->wire, &c->nwire, k);
            }
            if (r) complete(r, some_status());
            count(r ? &n_direct : &n_kept);
            c->role = false;
            client_unlock(c);
            poll_waiter_list_wake(&c->role_free);
            if (!r) usleep(20);
            continue;
        }
        if (c->nwire) {
            u32 k = rnd() % c->nwire;
            if (withheld(c->wire[k])) {
                count(&n_kept);
                client_unlock(c);
                usleep(20);
                continue;
            }
            c->in[c->nin++] = take(c->wire, &c->nwire, k);
            client_unlock(c);
            poll_waiter_list_wake(&c->ready);
        } else {
            client_unlock(c);
            poll_waiter_list_wake(&c->ready);
            sched_yield();
        }
    }
    return NULL;
}

// ---- the program: two or three threads on one ring
#define MAX_OPS   64
#define SQ_ARRAY  64
#define SQES      4096
#define CQES      32768
#define RING_SIZE 65536
enum { OP_NOP, OP_FAIL, OP_ASYNC, OP_STREAM };
// What a ring's program is like: small rings and many LINKs and DRAINs; long, and every op with a
// round trip of its own before its submit; or neither. Solo: one thread, which goes by what a wait
// promises. Any: each ring draws one. Held: the one state in which nothing but a held op asks for the
// poll thread's kick. Three ops on two slots: a plain one, and when that is taken a linked one with
// its successor. The linked one is done first, and its successor has only the room against it: the
// completion and the plain op fill that. Then the others, who alone read, make room while user 0, who
// alone enters, is between its ENTER's first kick and its look.
enum shape { SHAPE_ANY, SHAPE_LINKED, SHAPE_STATS, SHAPE_PLAIN, SHAPE_SOLO, SHAPE_HELD };
static enum shape g_shape;
static u32 g_polled_percent, g_users, g_seed;
static u64 g_min_rings, g_deadline;

// One ring's life. Set up by user 0 between two barriers. `user` guards what the program itself
// keeps of the ring, `handle` its handle table: open is the handle, and an ENTER holds a reference.
static struct {
    struct Loom *l;
    u8 *mem;
    enum shape shape;
    u32 sq, cq, want, link_percent;
    bool polled, by_flag, one_waiter, others_read;
    spin_lock_t handle, user;
    bool open;
    u32 users, published, sq_tail, cq_head, ended;
    u32 posted[MAX_OPS], more[MAX_OPS], limit[MAX_OPS];
} R;
// The server answers nothing of a ring while a driver of it could still take something, so a
// driver asleep over that is a stall and not a delay. One limit is allowed for: room made under a
// sleeper, after its last look, is seen at the next ENTER (LOOM.md 8.2), and where the others only
// reap none has to come. So there the server waits only while user 0 is about to enter, or somebody
// sleeps whose last look had all the room there is.
static bool withheld(struct p9_rpc *r) {
    struct Loom *l = ((struct loom_async_op *)r)->loom;
    // Held: nothing until all is taken, and the plain op, which keeps its slot, only when the linked
    // one's completion has been read.
    if (R.shape == SHAPE_HELD && (__atomic_load_n(&R.published, __ATOMIC_ACQUIRE) < R.want ||
                                  (((struct loom_async_op *)r)->user_data == 0 &&
                                   __atomic_load_n(&((struct loom_ring_hdr *)R.mem)->cq_head, __ATOMIC_ACQUIRE) == 0)))
        return true;
    if (!takeable(l, false)) return false;
    if (!R.polled || !R.one_waiter) return true;
    u32 head = __atomic_load_n(&((struct loom_ring_hdr *)R.mem)->cq_head, __ATOMIC_SEQ_CST);
    spin_lock(&g_sleepers.lock);
    bool told = !g_sleepers.asleep[0];
    for (u32 i = 0; i < MAX_USERS; i++) told = told || (g_sleepers.asleep[i] && g_sleepers.head[i] == head);
    spin_unlock(&g_sleepers.lock);
    return told;
}
static _Thread_local bool t_looks;
// SHAPE_HELD: the poll thread has slept on over the full CQ before the others read, so it hears of
// the room from this ENTER's look or from nobody.
static void let_others_read(void) {
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)R.mem;
    struct Rendez *park = &R.l->sqpoll_park;
    for (u32 n = 0;; n++) {
        spin_lock(&park->lock);
        bool parked = park->waiter != NULL;
        spin_unlock(&park->lock);
        if (parked) break;
        if (n < 50) sched_yield();
        else usleep(20);
    }
    __atomic_store_n(&R.others_read, true, __ATOMIC_RELEASE);
    for (u32 n = 0; __atomic_load_n(&h->cq_head, __ATOMIC_ACQUIRE) != __atomic_load_n(&h->cq_tail, __ATOMIC_ACQUIRE); n++) {
        if (n < 50) sched_yield();
        else usleep(20);
    }
    __atomic_store_n(&R.others_read, false, __ATOMIC_RELEASE);
}
static void loom_fanin_test_stall_point(void) {
    if (R.shape == SHAPE_HELD && t_me == 0) let_others_read();
    t_head = __atomic_load_n(&((struct loom_ring_hdr *)R.mem)->cq_head, __ATOMIC_SEQ_CST);
    t_looks = true;
}
// An ENTER's kick of the poll thread from its wait, not the one it begins with.
static void note_kick(const struct Rendez *r) {
    if (t_looks && t_me != KTHREAD && R.l && r == &R.l->sqpoll_park) count(&n_kicks);
}
static u64 n_rings, n_polled, n_one_waiter, n_links, n_ops, n_streams, n_more, n_stats, n_stats_held;
static u64 n_solo_waits, n_solo_polls, n_solo_slept, n_bad_slots;

// A directory op asks its parent's mode first: a round trip with nothing but the op's reservation
// to show for it. This server answers it late, never while a sibling sleeps over what it could take.
static void parent_stat(struct Loom *l) {
    bool held = false;
    unlocked("an RPC");
    count(&n_stats);
    if (rnd() % 2) usleep(rnd() % 200);
    while (takeable(l, true)) {
        held = true;
        usleep(20);
    }
    if (held) count(&n_stats_held);
}

static void loom_submit_one(struct Loom *l, const struct loom_sqe *sqe, struct loom_chain_op *chain,
                            struct loom_async_op **free_op) {
    u64 id = sqe->user_data;
    u8 kind = sqe->opcode;
    if (!*free_op) die("no op in hand for %llu", (unsigned long long)id);
    if (chain && kind == OP_STREAM) kind = OP_ASYNC;
    if (kind < OP_ASYNC) {
        loom_chain_done(l, chain, kind == OP_NOP);
        loom_complete_inline(l, id, kind == OP_NOP ? 0 : -T_E_IO);
        return;
    }
    if (kind == OP_ASYNC && (id % 4 == 1 || R.shape == SHAPE_STATS) && !l->sqpoll) parent_stat(l);
    struct loom_async_op *op = loom_op_adopt(free_op);
    op->loom = l;
    op->client = &g_clients[id % CLIENTS];
    op->pinned = &g_spoor;
    spoor_ref(&g_spoor);
    if (id % 3 == 0) {
        op->pinned2 = &g_spoor;
        spoor_ref(&g_spoor);
    }
    if (id % 5 == 0) {
        op->pinned_buf = &g_buffer;
        op->buf_hold = &g_hold;
        __atomic_fetch_add(&g_buffer.refs, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_hold.refs, 1, __ATOMIC_RELAXED);
    }
    op->user_data = id;
    op->chain = chain;
    op->multishot = kind == OP_STREAM;
    op->shot_limit = kind == OP_STREAM ? (u32)sqe->offset : 1;
    spin_lock(&l->lock);
    op->next = l->inflight_ops;
    l->inflight_ops = op;
    l->async_inflight++;
    loom_drive_moved_locked(l);
    spin_unlock(&l->lock);
    p9_client_submit_async(op->client, &op->rpc, 0, op);
}

static void *kthread(void *arg) {
    struct Loom *l = arg;
    rng = (u32)n_rings * 7919u + 13u;
    t_me = KTHREAD;
    t_owed = 0;
    t_self = (struct Thread){0};
    t_self.pt = pthread_self();
    loom_sqpoll_main(l);
    return NULL;
}

static void new_ring(void) {
    static const enum shape draw[5] = {SHAPE_LINKED, SHAPE_STATS, SHAPE_PLAIN, SHAPE_PLAIN, SHAPE_SOLO};
    enum shape shape = g_shape == SHAPE_ANY ? draw[rnd() % 5] : g_shape;
    u32 sq = 1u << rnd() % (shape == SHAPE_LINKED ? 2 : 4), cq = sq * (1u + rnd() % 2);
    if (shape == SHAPE_HELD) sq = cq = 2;
    struct Loom *l = calloc(1, sizeof *l);
    u8 *mem = calloc(1, RING_SIZE);
    struct loom_chain_op *pool = calloc(cq, sizeof *pool);
    if (!l || !mem || !pool) die("no memory for a ring");
    l->magic = LOOM_MAGIC;
    l->refcount = 1;
    l->sq_entries = sq;
    l->cq_entries = cq;
    l->ring_kva = mem;
    l->ring = &g_ring_mem;
    g_ring_mem.refs = 1;
    l->sq_array_off = SQ_ARRAY;
    l->sqe_off = SQES;
    l->cqe_off = CQES;
    poll_waiter_list_init(&l->cq_waiters);
    poll_deferred_init(&l->cq_owed, &l->cq_waiters, NULL, l);
    for (u32 i = 0; i + 1 < cq; i++) pool[i].chain_next = &pool[i + 1];
    l->chain_pool = l->chain_free = pool;
    with_ops(l, false);

    memset(&R, 0, sizeof R);
    R.l = l;
    R.mem = mem;
    R.shape = shape;
    R.sq = sq;
    R.cq = cq;
    R.open = true;
    R.users = shape == SHAPE_SOLO ? 1 : g_users == 2 ? 2 : 2 + rnd() % 2;
    R.want = shape == SHAPE_STATS ? MAX_OPS : shape == SHAPE_HELD ? 3 : 1 + rnd() % (rnd() % 4 ? 12 : MAX_OPS);
    R.link_percent = shape == SHAPE_LINKED ? 50 : rnd() % 3 ? 0 : rnd() % 30;
    R.by_flag = rnd() % 2;
    R.one_waiter = shape == SHAPE_HELD || (shape != SHAPE_SOLO && rnd() % 2);
    R.polled = rnd() % 100 < g_polled_percent;
    __atomic_store_n(&g_loom_fanin_test_cap, rnd() % 4 ? 0u : 1u, __ATOMIC_RELAXED);
    if (R.polled) {
        struct Thread *t = calloc(1, sizeof *t);
        pthread_t pt;
        l->sqpoll = t;
        if (!t || pthread_create(&pt, NULL, kthread, l)) die("no kthread");
        t->pt = pt;
        n_polled++;
        n_one_waiter += R.one_waiter;
    }
}

static struct loom_ring_hdr *header(void) { return (struct loom_ring_hdr *)R.mem; }

static bool reap(void) {
    struct loom_ring_hdr *h = header();
    const struct loom_cqe *cqes = (const struct loom_cqe *)(R.mem + CQES);
    bool any = false;
    while (R.cq_head != __atomic_load_n(&h->cq_tail, __ATOMIC_ACQUIRE) && rnd() % 16) {
        struct loom_cqe e = cqes[R.cq_head % R.cq];
        if (e.user_data >= R.published) die("a completion of no op: %llu", (unsigned long long)e.user_data);
        u32 id = (u32)e.user_data;
        if (R.posted[id]) die("op %u: a completion after its last", id);
        if (e.flags & LOOM_CQE_MORE) {
            R.more[id]++;
            n_more++;
        } else {
            R.posted[id]++;
            R.ended++;
        }
        __atomic_store_n(&h->cq_head, ++R.cq_head, __ATOMIC_SEQ_CST);
        any = true;
        progress();
    }
    return any;
}

static void publish(void) {
    struct loom_ring_hdr *h = header();
    struct loom_sqe *sqes = (struct loom_sqe *)(R.mem + SQES);
    u32 *array = (u32 *)(R.mem + SQ_ARRAY);
    for (u32 k = 1 + rnd() % R.sq; k && R.published < R.want; k--) {
        if (R.sq_tail - __atomic_load_n(&h->sq_head, __ATOMIC_ACQUIRE) >= R.sq) break;
        if (R.shape == SHAPE_SOLO && rnd() % 6 == 0) {      // a slot that names no entry: dropped, and nothing completes
            __atomic_store_n(&array[R.sq_tail % R.sq], R.sq + rnd() % 9, __ATOMIC_RELEASE);
            __atomic_store_n(&h->sq_tail, ++R.sq_tail, __ATOMIC_SEQ_CST);
            n_bad_slots++;
            progress();
            continue;
        }
        struct loom_sqe e = {0};
        u32 r = rnd() % 100, slot = R.sq_tail % R.sq, id = R.published;
        e.user_data = id;
        e.opcode = r < 65 ? OP_ASYNC : r < 85 ? OP_STREAM : r < 90 ? OP_FAIL : OP_NOP;
        R.limit[id] = 1;
        if (e.opcode == OP_STREAM) {
            R.limit[id] = 1 + rnd() % 4;
            e.offset = R.limit[id];
            n_streams++;
        }
        if (rnd() % 100 < R.link_percent) {
            e.flags |= rnd() % 2 ? LOOM_SQE_LINK : LOOM_SQE_DRAIN;
            n_links++;
        }
        sqes[slot] = e;
        __atomic_store_n(&array[slot], slot, __ATOMIC_RELEASE);
        R.published++;
        __atomic_store_n(&h->sq_tail, ++R.sq_tail, __ATOMIC_SEQ_CST);
        progress();
    }
}

static void publish_held(void) {
    struct loom_ring_hdr *h = header();
    struct loom_sqe *sqes = (struct loom_sqe *)(R.mem + SQES);
    u32 *array = (u32 *)(R.mem + SQ_ARRAY);
    if (R.published == R.want || R.sq_tail != __atomic_load_n(&h->sq_head, __ATOMIC_ACQUIRE)) return;
    // The linked one and its successor under one tail: taken apart, the successor would find no slot.
    u32 end = R.published ? R.want : 1;
    for (u32 id = R.published; id < end; id++) {
        u32 slot = id % R.sq;
        sqes[slot] = (struct loom_sqe){.opcode = OP_ASYNC, .user_data = id, .flags = id == 1 ? LOOM_SQE_LINK : 0};
        n_links += id == 1;
        R.limit[id] = 1;
        __atomic_store_n(&array[slot], slot, __ATOMIC_RELEASE);
    }
    R.sq_tail = end;
    __atomic_store_n(&h->sq_tail, end, __ATOMIC_SEQ_CST);
    __atomic_store_n(&R.published, end, __ATOMIC_RELEASE);
    progress();
}

static void barrier(void) {
    static u32 arrived, turn;
    u32 t = __atomic_load_n(&turn, __ATOMIC_ACQUIRE);
    if (__atomic_add_fetch(&arrived, 1, __ATOMIC_ACQ_REL) == g_users) {
        __atomic_store_n(&arrived, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&turn, t + 1, __ATOMIC_RELEASE);
        return;
    }
    for (u32 n = 0; __atomic_load_n(&turn, __ATOMIC_ACQUIRE) == t; n++) {
        if (n > 1000) usleep(20);
        else if (n > 50) sched_yield();
    }
}

static void use_ring(void) {
    struct Loom *l = R.l;
    struct loom_ring_hdr *h = header();
    u32 idle = 0;
    for (;;) {
        spin_lock(&R.user);
        bool held = R.shape == SHAPE_HELD;
        bool reaped = (!held || (t_me != 0 && __atomic_load_n(&R.others_read, __ATOMIC_ACQUIRE))) && reap();
        // one_waiter: user 0 alone publishes and enters, the others reap and make no call, so
        // nothing they do tells the kernel of the room they make. User 0's ENTER has to see it.
        bool only_reaps = R.polled && R.one_waiter && t_me != 0;
        if (!only_reaps && held) publish_held();
        else if (!only_reaps && rnd() % 4) publish();
        bool done = R.ended == R.want;
        u32 offered = R.sq_tail, n = offered - __atomic_load_n(&h->sq_head, __ATOMIC_ACQUIRE);
        spin_unlock(&R.user);
        if (done) return;
        if (R.polled) {
            // A program on a polled ring goes by the kthread's flag; by_flag: by that alone while
            // the SQ holds something, so a flag that lies leaves the ring deaf.
            bool parked = __atomic_load_n(&h->flags, __ATOMIC_SEQ_CST) & LOOM_RING_SQ_NEED_WAKEUP;
            if (only_reaps || (!parked && ((n && R.by_flag) || rnd() % 3))) {
                sched_yield();
                continue;
            }
        } else if (!reaped && !n && rnd() % 3 == 0 && idle++ < 40) {
            sched_yield();                  // a program that polls its CQ
            continue;
        }
        idle = 0;
        spin_lock(&R.handle);
        bool open = R.open;
        if (open) loom_ref(l);
        spin_unlock(&R.handle);
        if (!open) return;
        t_offer = offered;
        t_looks = false;
        // Held: a wait only when all is published.
        u32 least = held ? offered == R.want : rnd() % 5 ? 1 : rnd() % (R.cq + 3);
        int rc = loom_enter(l, n, least, rnd() % 6 ? 0 : LOOM_ENTER_NONBLOCK);
        if (rc < 0) die("an ENTER returned %d", rc);
        if (rc) progress();
        loom_unref(l);
    }
}

// The ring's only thread. While an op of its is not done, an ENTER that waits for one completion
// comes back with one, and a poll of the ring ends when there is one. On a polled ring it enters
// when the flag asks for it, and otherwise as it likes.
static void use_ring_alone(void) {
    struct Loom *l = R.l;
    struct loom_ring_hdr *h = header();
    for (;;) {
        reap();
        if (rnd() % 4) publish();
        if (R.ended == R.want) return;
        bool live = R.published != R.ended;
        u32 n = R.sq_tail - __atomic_load_n(&h->sq_head, __ATOMIC_ACQUIRE);
        bool parked = __atomic_load_n(&h->flags, __ATOMIC_SEQ_CST) & LOOM_RING_SQ_NEED_WAKEUP;
        if (R.polled && live && !(n && parked) && rnd() % 2) {
            struct Rendez r;
            struct poll_waiter pw;
            rendez_init(&r);
            poll_waiter_init(&pw, &r);
            n_solo_polls++;
            if (!loom_poll(l, POLLIN, &pw)) {
                n_solo_slept++;
                sleep(&r, loom_cqw_cond, &pw);
            }
            poll_waiter_list_unregister(&pw);
            continue;
        }
        t_offer = R.sq_tail;
        t_looks = false;
        int rc = loom_enter(l, n, 1, 0);
        if (rc < 0) die("an ENTER returned %d", rc);
        if (rc) progress();
        n_solo_waits += live;
        if (live && __atomic_load_n(&h->cq_tail, __ATOMIC_ACQUIRE) == R.cq_head)
            die("%s ring: an ENTER that waits for one completion came back without, %u ops of %u to come",
                R.polled ? "polled" : "plain", R.published - R.ended, R.published);
    }
}

static void close_ring(void) {
    spin_lock(&R.handle);
    bool mine = R.open;
    R.open = false;
    spin_unlock(&R.handle);
    if (mine) loom_unref(R.l);
}

static void check_ring(void) {
    for (u32 i = 0; i < R.want; i++) {
        if (R.posted[i] != 1) die("op %u ended %u times", i, R.posted[i]);
        if (R.more[i] >= R.limit[i]) die("op %u: %u shots before its last, limit %u", i, R.more[i], R.limit[i]);
    }
    if (header()->overflow) die("the CQ was overfilled");
    if (g_spoor.refs || g_buffer.refs || g_hold.refs || g_ring_mem.refs)
        die("references left: file %d, buffer %d, claim %d, ring %d", g_spoor.refs, g_buffer.refs, g_hold.refs, g_ring_mem.refs);
    free(R.mem);
    n_rings++;
    n_ops += R.want;
}

static void *user(void *arg) {
    static bool over;
    t_me = (u32)(uintptr_t)arg;
    rng = (0x1234567u * (t_me + 1)) ^ (g_seed * 2654435761u);
    if (!rng) rng = 1;
    for (;;) {
        barrier();
        if (t_me == 0) {
            over = now() > g_deadline && n_rings >= g_min_rings;
            if (!over) new_ring();
        }
        barrier();
        if (over) return NULL;
        if (t_me < R.users) {
            if (R.shape == SHAPE_SOLO) use_ring_alone();
            else use_ring();
            close_ring();
        }
        barrier();
        if (t_me == 0) check_ring();
    }
}

// The watchdog counts its own turns without progress, not time: on a busy machine its turns are as
// rare as everybody else's.
#define WATCH_TURN_US 20000
static u32 g_patience;
static void lock_or_die(spin_lock_t *l, const char *whose) {
    for (u32 n = 0; !spin_trylock(l); n++) {        // a driver that spins takes it again and again
        if (n == 1000) die("stall, with %s lock held", whose);
        usleep(100);
    }
}
static void report_stall(void) {
    lock_or_die(&R.user, "the program's own");
    lock_or_die(&R.l->lock, "the ring's");
    lock_or_die(&g_sleepers.lock, "the sleepers'");
    struct Loom *l = R.l;
    struct loom_ring_hdr *h = header();
    u32 owing = 0;
    for (u32 i = 0; i <= MAX_USERS; i++) owing += g_sleepers.asleep[i] && g_sleepers.owes[i];
    die("stall: %s ring, SQ %u CQ %u; SQ holds %u, in flight %u, reserved %u, re-arms %u, chain %u, "
        "flags %x, ended %u of %u, a free op %d, asleep over slots they owe %u",
        R.polled ? "polled" : "plain", l->sq_entries, l->cq_entries,
        __atomic_load_n(&h->sq_tail, __ATOMIC_ACQUIRE) - l->sq_head, l->async_inflight, loom_cq_reserved(l),
        l->rearm_pending, l->chain_len, __atomic_load_n(&h->flags, __ATOMIC_ACQUIRE), R.ended, R.want,
        l->op_free != NULL, owing);
}
static void *watchdog(void *arg) {
    u64 last = 0;
    u32 turns = 0;
    (void)arg;
    rng = 1;
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        usleep(WATCH_TURN_US);
        u64 p = __atomic_load_n(&g_progress, __ATOMIC_RELAXED);
        if (p != last) turns = 0;
        else if (++turns > g_patience) report_stall();
        last = p;
    }
    return NULL;
}

static pthread_t start(void *(*fn)(void *), uintptr_t arg) {
    pthread_t t;
    if (pthread_create(&t, NULL, fn, (void *)arg)) die("no thread");
    return t;
}
int main(int argc, char **argv) {
    if (argc != 8) die("usage: SECONDS RINGS SEED USERS POLLED%% SHAPE PATIENCE");
    g_deadline = now() + strtoull(argv[1], NULL, 10) * 1000000000ull;
    g_min_rings = strtoull(argv[2], NULL, 10);
    g_seed = (u32)strtoul(argv[3], NULL, 10);
    g_users = (u32)strtoul(argv[4], NULL, 10);
    g_polled_percent = (u32)strtoul(argv[5], NULL, 10);
    g_shape = (enum shape)strtoul(argv[6], NULL, 10);
    g_patience = (u32)strtoul(argv[7], NULL, 10);
    if (g_users < 2 || g_users > MAX_USERS) die("%u users", g_users);
    rng = 1;
    pthread_t servers[CLIENTS], users[MAX_USERS], dog;
    for (u32 i = 0; i < CLIENTS; i++) {
        poll_waiter_list_init(&g_clients[i].ready);
        poll_waiter_list_init(&g_clients[i].role_free);
        servers[i] = start(server, i);
    }
    for (u32 i = 0; i < g_users; i++) users[i] = start(user, i);
    dog = start(watchdog, 0);
    for (u32 i = 0; i < g_users; i++) pthread_join(users[i], NULL);
    __atomic_store_n(&g_stop, true, __ATOMIC_RELEASE);
    for (u32 i = 0; i < CLIENTS; i++) pthread_join(servers[i], NULL);
    pthread_join(dog, NULL);
    printf("{\"solo_waits\": %llu, \"solo_polls\": %llu, \"solo_slept\": %llu, \"bad_slots\": %llu, ",
           (unsigned long long)n_solo_waits, (unsigned long long)n_solo_polls, (unsigned long long)n_solo_slept,
           (unsigned long long)n_bad_slots);
    printf("\"one_waiter\": %llu, \"links\": %llu, \"kicks\": %llu, ", (unsigned long long)n_one_waiter,
           (unsigned long long)n_links, (unsigned long long)n_kicks);
    printf("\"rings\": %llu, \"polled\": %llu, \"ops\": %llu, \"streams\": %llu, \"more\": %llu, "
           "\"replies\": %llu, \"pumped\": %llu, \"by_another_reader\": %llu, \"refused\": %llu, "
           "\"withheld\": %llu, \"sleeps\": %llu, \"stats\": %llu, \"stats_held\": %llu}\n",
           (unsigned long long)n_rings, (unsigned long long)n_polled, (unsigned long long)n_ops,
           (unsigned long long)n_streams, (unsigned long long)n_more, (unsigned long long)n_replies,
           (unsigned long long)n_pumped, (unsigned long long)n_direct, (unsigned long long)n_refused,
           (unsigned long long)n_kept, (unsigned long long)n_sleeps, (unsigned long long)n_stats,
           (unsigned long long)n_stats_held);
    return 0;
}

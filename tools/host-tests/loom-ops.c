// One driver of a Loom ring, against the order rules. The functions at ACTUAL_LOOM are cut out of
// kernel/loom.c: the op pool, the drain, the LINK/DRAIN chain, the re-arm, the reap. A random
// program publishes SQEs and reaps completions, a random server answers, and after every step the
// ring's own books are counted: every op and every chain entry is on exactly one list.
//
// The rules an op is held to (docs/LOOM.md 8.6), with no exception for how or when its SQE was
// taken: it starts once; after a LINK only when the op before ended well, and it is cancelled
// exactly when that one failed; never past an undone DRAIN, and a DRAIN never past an undone op; it
// ends once, with fewer shots before that than its limit.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define THYLACINE_SPINLOCK_H
#include <thylacine/types.h>
typedef struct { int held; } spin_lock_t;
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
    exit(1);
}
static inline void spin_lock_init(spin_lock_t *l) { l->held = 0; }
static inline void spin_lock(spin_lock_t *l) {
    if (l->held) die("a lock taken twice");
    l->held = 1;
}
static inline void spin_unlock(spin_lock_t *l) {
    if (!l->held) die("a free lock released");
    l->held = 0;
}
#include <thylacine/errno.h>
#include <thylacine/loom.h>
#include <thylacine/page.h>
#undef KERNEL_TESTS

static u32 rng;
static u32 rnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

static struct Loom g_ring;
static void unlocked(const char *what) {
    if (g_ring.lock.held) die("%s under the ring's lock", what);
}
struct Spoor { int refs; };
struct Burrow { int refs; };
static struct Spoor g_spoor;
// Two registered buffers, and what each costs its owner: a pin and its claim end together.
struct retain_hold { int refs; };
static struct Burrow g_buffer[2];
static struct retain_hold g_hold[2];
static void spoor_clunk(struct Spoor *s) {
    unlocked("a clunk");
    s->refs--;
}
static void loom_drop_pin_settling(struct Loom *l, struct Burrow *b, struct retain_hold *hold) {
    (void)l;
    unlocked("a buffer's pin dropped");
    if (hold != &g_hold[b - g_buffer]) die("a buffer's pin dropped without its own claim");
    b->refs--;
    hold->refs--;
}
void poll_wake_deferred(struct poll_deferred *d) { (void)d; }
static void loom_drive_moved_locked(struct Loom *l) { l->drive_gen++; }
void loom_unref(struct Loom *l) { die("the ring's reference %p dropped", (void *)l); }
static struct page *alloc_user_pages(unsigned order, unsigned flags, bool exempt) {
    void *p = aligned_alloc(PAGE_SIZE, (size_t)PAGE_SIZE << order);
    (void)flags;
    if (exempt) die("a user's ring took pages past the pool's bound");
    if (p) memset(p, 0, (size_t)PAGE_SIZE << order);
    return p;
}
#define page_to_pa(p) (p)
#define pa_to_kva(p)  ((void *)(p))

struct p9_rpc { int unused; };
struct p9_client { int unused; };
typedef int p9_session_build_fn;
struct loom_chain_op;
struct loom_async_op {
    struct p9_rpc rpc;          // first: a reply's rpc is its op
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
static int p9_client_submit_async(struct p9_client *c, struct p9_rpc *r, p9_session_build_fn b, void *ctx);
struct p9_attached { int unused; };
struct dev9p_priv { struct p9_attached *attached_owner; };
static struct dev9p_priv *dev9p_priv_of(struct Spoor *s) {
    (void)s;
    return NULL;
}
static u64 p9_attached_closes_owed(struct p9_attached *a) {
    (void)a;
    return 0;
}
static void loom_submit_one(struct Loom *l, const struct loom_sqe *sqe, struct loom_chain_op *chain,
                            struct loom_async_op **free_op);
static void loom_no_op_point(struct Loom *l);
static void loom_look_point(struct Loom *l);
static u64 n_steps, n_events, n_sibling_drove;
static void loom_look_step(void) { n_steps++; }
// The cut code's own completions pass here on their way to the ring: a cancel is checked at once.
static int checked_post(struct Loom *l, u64 id, s32 result, u32 flags);

/* ACTUAL_LOOM */

// ---- what became of each op
#define MAX_OPS   1000
#define SQ_ARRAY  64
#define SQES      4096
#define CQES      32768
#define RING_SIZE 65536
enum { OP_NOP, OP_FAIL, OP_ASYNC, OP_STREAM };
static struct op {
    bool link, drain, started, done, ok;
    u32 ended, more, limit;
} g_ops[MAX_OPS];
static u32 g_published;
static struct loom_async_op *g_out[MAX_OPS];     // submitted, not answered
static u32 n_out;
static u64 n_ops, n_streams, n_no_op, n_no_op_chain, n_sibling, n_cancelled;

static void started(u32 id) {
    if (g_ops[id].started) die("op %u started twice", id);
    g_ops[id].started = true;
    if (id && g_ops[id - 1].link && !(g_ops[id - 1].done && g_ops[id - 1].ok))
        die("op %u started, though the op it is linked to had not ended well", id);
    for (u32 j = 0; j < id; j++) {
        if (g_ops[j].done) continue;
        if (g_ops[j].drain) die("op %u started past the DRAIN of op %u", id, j);
        if (g_ops[id].drain) die("op %u, a DRAIN, started before op %u was done", id, j);
    }
}
static void ended(u32 id, bool ok) {
    g_ops[id].done = true;
    g_ops[id].ok = ok;
}
static int checked_post(struct Loom *l, u64 id, s32 result, u32 flags) {
    int rc = loom_post_cqe(l, id, result, flags);
    if (rc || result != -T_E_CANCELED) return rc;
    if (g_ops[id].started) die("op %llu cancelled after its start", (unsigned long long)id);
    if (!(id && g_ops[id - 1].link && g_ops[id - 1].done && !g_ops[id - 1].ok))
        die("op %llu cancelled, though nothing it is linked to had failed", (unsigned long long)id);
    ended((u32)id, false);
    n_cancelled++;
    return rc;
}

static int p9_client_submit_async(struct p9_client *c, struct p9_rpc *r, p9_session_build_fn b, void *ctx) {
    (void)c;
    (void)b;
    (void)ctx;
    unlocked("a submit");
    g_out[n_out++] = (struct loom_async_op *)r;
    return 0;
}
static void loom_submit_one(struct Loom *l, const struct loom_sqe *sqe, struct loom_chain_op *chain,
                            struct loom_async_op **free_op) {
    u32 id = (u32)sqe->user_data;
    u8 kind = sqe->opcode;
    if (!*free_op) die("no op in hand for %u", id);
    started(id);
    if (chain && kind == OP_STREAM) kind = OP_FAIL;
    if (kind < OP_ASYNC) {
        bool ok = kind == OP_NOP;
        ended(id, ok);
        loom_chain_done(l, chain, ok);
        loom_complete_inline(l, id, ok ? 0 : -T_E_IO);
        return;
    }
    struct loom_async_op *op = loom_op_adopt(free_op);
    op->pinned = &g_spoor;
    g_spoor.refs++;
    if (id % 3 == 0) {
        op->pinned2 = &g_spoor;
        g_spoor.refs++;
    }
    if (id % 5 == 0) {
        op->pinned_buf = &g_buffer[id % 2];
        op->buf_hold = &g_hold[id % 2];
        op->pinned_buf->refs++;
        op->buf_hold->refs++;
    }
    op->user_data = id;
    op->chain = chain;
    op->multishot = kind == OP_STREAM;
    op->shot_limit = kind == OP_STREAM ? (u32)sqe->offset : 1;
    spin_lock(&l->lock);
    op->next = l->inflight_ops;
    l->inflight_ops = op;
    l->async_inflight++;
    spin_unlock(&l->lock);
    p9_client_submit_async(NULL, &op->rpc, 0, op);
}
// Between a refused take and the reap that follows it, a sibling may reap first.
static void loom_no_op_point(struct Loom *l) {
    unlocked("the point between two takes");
    n_events++;
    if (rnd() % 2) {
        n_sibling++;
        (void)loom_reap_terminal(l);
    }
}

static void answer(struct Loom *l, u32 k) {
    struct loom_async_op *op = g_out[k];
    u32 id = (u32)op->user_data;
    bool ok = rnd() % 6 != 0;
    bool last = !op->multishot || !ok || op->shots + 1 >= op->shot_limit;
    g_out[k] = g_out[--n_out];
    if (op->terminal || op->rearm) die("a reply to op %u, which is at rest", id);
    if (loom_post_cqe(l, id, ok ? 0 : -T_E_IO, last ? 0 : LOOM_CQE_MORE)) die("no room for the reply to op %u", id);
    spin_lock(&l->lock);
    l->async_inflight--;
    if (last) {
        op->terminal = true;
        if (op->chain) op->chain->state = ok ? LOOM_CHAIN_DONE_OK : LOOM_CHAIN_DONE_FAIL;
        ended(id, ok);
    } else {
        op->shots++;
        op->rearm = true;
        l->rearm_pending++;
    }
    spin_unlock(&l->lock);
}

// What a walk of the chain must not leave, said without the walk's own words: with room and an op
// free, an entry that may start, or one whose predecessor failed.
static void nothing_left(struct Loom *l) {
    if (loom_cq_reserved(l) >= l->cq_entries || !l->op_free) return;
    const struct loom_chain_op *prev = NULL;
    for (const struct loom_chain_op *e = l->chain; e; prev = e, e = e->chain_next) {
        if (e->state != LOOM_CHAIN_HELD) continue;
        bool wait = false;
        for (const struct loom_chain_op *b = l->chain; b != e; b = b->chain_next)
            if (b->state != LOOM_CHAIN_DONE_OK && b->state != LOOM_CHAIN_DONE_FAIL &&
                b->state != LOOM_CHAIN_CANCELLED && (b->drain || e->drain)) wait = true;
        if (e->drain && (l->async_inflight || l->rearm_pending || l->admitting)) wait = true;
        bool linked = prev && prev->link;
        bool failed = linked && (prev->state == LOOM_CHAIN_DONE_FAIL || prev->state == LOOM_CHAIN_CANCELLED);
        if (e->broken || failed) die("op %u is left, though it is to be cancelled", (u32)e->sqe.user_data);
        if (!wait && (!linked || prev->state == LOOM_CHAIN_DONE_OK))
            die("op %u is left, though it may start", (u32)e->sqe.user_data);
    }
}

// The walk, held to its cost: twice the chain, and twice more for each thing that a sibling did.
static void admit(struct Loom *l) {
    u64 steps = n_steps, events = n_events;
    loom_admit_chain(l);
    if (n_steps - steps > (2 + 2 * (n_events - events)) * l->cq_entries)
        die("a chain of at most %u took %llu steps", l->cq_entries, (unsigned long long)(n_steps - steps));
    nothing_left(l);
}

// Before each look of the walk: a reply may come, or a sibling's whole call.
static void loom_look_point(struct Loom *l) {
    static bool inside;
    unlocked("the point before a look");
    if (inside || rnd() % 4) return;
    inside = true;
    if (n_out && rnd() % 2) {
        n_events++;
        answer(l, rnd() % n_out);
    } else {
        n_events += 2;
        n_sibling_drove++;
        u32 budget = rnd() % 2 ? l->sq_entries : 0;
        (void)loom_drain_sq(l, &budget);
        admit(l);
    }
    inside = false;
}

// Every chain entry is free or held, every op free or in flight, and the ring's counts say so.
static void count_books(struct Loom *l) {
    static bool seen[64];
    u32 n = l->cq_entries, entries = 0, held = 0, ops = 0;
    struct loom_chain_op *last = NULL;
    memset(seen, 0, sizeof seen);
    for (struct loom_chain_op *e = l->chain_free; e; e = e->chain_next, entries++) {
        u32 k = (u32)(e - l->chain_pool);
        if (k >= n || seen[k]) die("chain entry %u is twice on a list", k);
        seen[k] = true;
    }
    for (struct loom_chain_op *e = l->chain; e; last = e, e = e->chain_next, entries++, held++) {
        u32 k = (u32)(e - l->chain_pool);
        if (k >= n || seen[k]) die("chain entry %u is twice on a list", k);
        seen[k] = true;
    }
    if (entries != n) die("%u chain entries of %u", entries, n);
    if (held != l->chain_len || last != l->chain_tail) die("the chain's length or tail is wrong: %u held", held);
    for (struct loom_async_op *o = l->op_free; o && ops <= n; o = o->next) ops++;
    for (struct loom_async_op *o = l->inflight_ops; o && ops <= n; o = o->next) ops++;
    if (ops != n) die("%u ops of %u", ops, n);
    if (l->admitting) die("%u reservations left by a driver at rest", l->admitting);
}

static void one_ring(void) {
    struct Loom *l = &g_ring;
    u32 sq = 1u << (rnd() % 6), cq = sq * (1u + rnd() % 2);
    u32 tail = 0, head = 0, finished = 0, want = 200 + rnd() % 800;
    u32 async = rnd() % 60, stream = rnd() % 50, link = rnd() % 60, drain = rnd() % 20;
    u8 *mem = calloc(1, RING_SIZE);
    if (!mem) die("no memory for a ring");
    memset(l, 0, sizeof *l);
    l->magic = LOOM_MAGIC;
    l->sq_entries = sq;
    l->cq_entries = cq;
    l->ring_kva = mem;
    l->sq_array_off = SQ_ARRAY;
    l->sqe_off = SQES;
    l->cqe_off = CQES;
    with_ops(with_chain(l, false), false);
    struct loom_op_page *pages = l->op_pages;
    struct loom_ring_hdr *h = (struct loom_ring_hdr *)mem;
    struct loom_sqe *sqes = (struct loom_sqe *)(mem + SQES);
    const struct loom_cqe *cqes = (const struct loom_cqe *)(mem + CQES);
    u32 *array = (u32 *)(mem + SQ_ARRAY);
    memset(g_ops, 0, sizeof g_ops);
    g_published = n_out = 0;

    for (u32 steps = 0; finished < want; steps++) {
        u32 what = rnd() % 10;
        if (steps > 400000) die("stuck: %u of %u ended", finished, want);
        if (what < 3) {
            for (u32 k = 1 + rnd() % sq; k && g_published < want && tail - h->sq_head < sq; k--) {
                struct op *o = &g_ops[g_published];
                struct loom_sqe s = {0};
                u32 r = rnd() % 100;
                s.user_data = g_published;
                s.opcode = r < async ? OP_ASYNC : r < async + 8 ? OP_FAIL : OP_NOP;
                if (rnd() % 100 < link) s.flags |= LOOM_SQE_LINK;
                if (rnd() % 100 < drain) s.flags |= LOOM_SQE_DRAIN;
                if (g_published == want - 1) s.flags = 0;
                o->limit = 1;
                if (!s.flags && rnd() % 100 < stream) {
                    s.opcode = OP_STREAM;
                    s.offset = o->limit = 1 + rnd() % 5;
                    n_streams++;
                }
                o->link = s.flags & LOOM_SQE_LINK;
                o->drain = s.flags & LOOM_SQE_DRAIN;
                sqes[tail % sq] = s;
                array[tail % sq] = tail % sq;
                tail++;
                g_published++;
            }
            h->sq_tail = tail;
        } else if (what < 5) {
            u32 budget = sq;
            if (!l->op_free) n_no_op++;
            if (!l->op_free && l->chain) n_no_op_chain++;
            (void)loom_drain_sq(l, &budget);
            count_books(l);
            if (budget && l->sq_head != tail && l->op_free && l->chain_free && loom_cq_reserved(l) < cq)
                die("the drain left SQE %u, with room for it", l->sq_head);
            admit(l);
            count_books(l);
            if (rnd() % 2) (void)loom_reap_terminal(l);
            count_books(l);
        } else if (what == 5) {
            loom_rearm_pending(l);
            admit(l);
            count_books(l);
        } else if (what < 8) {
            if (n_out) answer(l, rnd() % n_out);
        } else {
            for (u32 k = rnd() % (cq + 1); k && head != l->cq_tail; k--, head++) {
                struct loom_cqe e = cqes[head % cq];
                u32 id = (u32)e.user_data;
                if (e.user_data >= g_published) die("a completion of no op");
                if (g_ops[id].ended) die("op %u: a completion after its last", id);
                if (e.flags & LOOM_CQE_MORE) {
                    g_ops[id].more++;
                } else {
                    g_ops[id].ended++;
                    finished++;
                }
            }
            h->cq_head = head;
        }
    }
    (void)loom_reap_terminal(l);
    count_books(l);
    if (h->overflow) die("the CQ was overfilled");
    if (l->inflight_ops || l->async_inflight || l->rearm_pending) die("ops left on a ring at rest");
    for (u32 i = 0; i < 2; i++)
        if (g_spoor.refs || g_buffer[i].refs || g_hold[i].refs)
            die("references left: file %d, buffer %d, claim %d", g_spoor.refs, g_buffer[i].refs, g_hold[i].refs);
    for (u32 i = 0; i < want; i++)
        if (g_ops[i].more >= g_ops[i].limit) die("op %u: %u shots before its last, limit %u", i, g_ops[i].more, g_ops[i].limit);
    n_ops += want;
    while (pages) {
        struct loom_op_page *next = pages->next;
        free(pages);
        pages = next;
    }
    free(l->chain_pool);
    free(mem);
}

int main(int argc, char **argv) {
    if (argc != 3) die("usage: SEED RINGS");
    rng = (u32)strtoul(argv[1], NULL, 10) * 2654435761u;
    if (!rng) rng = 1;
    for (u32 n = (u32)strtoul(argv[2], NULL, 10); n; n--) one_ring();
    printf("{\"ops\": %llu, \"streams\": %llu, \"cancelled\": %llu, \"no_free_op\": %llu, "
           "\"no_free_op_and_a_chain\": %llu, \"sibling_reaped\": %llu, \"sibling_drove\": %llu}\n",
           (unsigned long long)n_ops, (unsigned long long)n_streams, (unsigned long long)n_cancelled,
           (unsigned long long)n_no_op, (unsigned long long)n_no_op_chain, (unsigned long long)n_sibling,
           (unsigned long long)n_sibling_drove);
    return 0;
}

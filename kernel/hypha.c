// The hypha: see hypha.h for what it promises, docs/BROWSER-IPC-DESIGN.md
// section 4 for why, and specs/hypha.tla for the wake discipline.
//
// One lock covers both directions. Every wait goes through a poll hook on the
// list of the END the thread waits through, whether it waits to read, to write
// or in poll, and every change wakes the whole list of the other end:
//
//   a write     fills the queue the other end reads        -> its readers
//   a read      frees room in the queue the other end fills -> its writers
//   a close     ends both                                   -> everybody there
//
// Only a close walks an end's OWN list as well: another thread may be asleep in a
// call on the descriptor that is closing (hypha_buggy_shut_no_wake.cfg). Waking
// one writer instead of all would be wrong here even though each message has one
// reader: the writers wait for different amounts of room
// (hypha_buggy_wake_one_writer.cfg).
//
// What is offered on a hypha waits in its box, under a lock of its own
// (kernel/mycelium.c); a message only carries the number.

#include <thylacine/dev.h>
#include <thylacine/errno.h>
#include <thylacine/extinction.h>
#include <thylacine/hypha.h>
#include <thylacine/mycelium.h>
#include <thylacine/notes.h>
#include <thylacine/poll.h>
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

#include "../mm/phys.h"
#include "../mm/slub.h"

// Each message sits in the ring behind its length.
#define HYPHA_HDR  ((u32)sizeof(u32))

// One direction, named by the end that reads it.
struct hypha_queue {
    u8  *buf;       // hypha.cap bytes, until the end that reads them closes;
                    // only what was written is ever read out
    u32  tail;      // next byte to read
    u32  used;      // headers and payload in the ring
    u32  left;      // of the first message once its header was taken; else 0
};

struct hypha {
    u32                      magic;
    int                      ref;           // one per open end
    spin_lock_t              lock;          // everything below but the lists
    u32                      cap;           // a power of two
    u32                      msg_max;
    bool                     closed[2];
    struct hypha_queue       in[2];         // in[i] is what end i reads
    struct poll_waiter_list  waiters[2];    // threads waiting through end i
    struct offer_box         offers;        // files offered to end i
    struct retain_unit      *retain[2];     // the claims on in[i]'s memory (retain.h)
};

struct hypha_end {
    u32            magic;
    u32            side;                    // 0 or 1
    struct hypha  *h;
};

static struct kmem_cache *g_end_cache;
static bool               g_hypha_initialized;
static u64                g_hypha_allocated;
static u64                g_hypha_freed;
static u64                g_hypha_next_id = 1;

// An emptied queue always takes the largest message, header included, so a
// writer that waits for room never waits for ever while the reader reads.
_Static_assert(HYPHA_QUEUE_MIN / 2 + HYPHA_HDR <= HYPHA_QUEUE_MIN, "the largest message fits");
_Static_assert(HYPHA_MSG_MAX < SYS_RW_MAX, "a longer write's first step is too long to be a message");
_Static_assert((HYPHA_QUEUE_MIN & (HYPHA_QUEUE_MIN - 1)) == 0 &&
               (HYPHA_QUEUE_MAX & (HYPHA_QUEUE_MAX - 1)) == 0, "ring sizes are powers of two");

// =============================================================================
// The ring. All of it under h->lock.
// =============================================================================

// Eight bytes at a time: a message is copied under the lock. The ring's offsets
// have any alignment, so the wide type says so.
typedef u64 __attribute__((aligned(1), may_alias)) u64_unaligned;
static void bytes_copy(u8 *dst, const u8 *src, u32 n) {
    u32 i = 0;
    for (; n - i >= 8u; i += 8u)
        *(u64_unaligned *)(dst + i) = *(const u64_unaligned *)(src + i);
    for (; i < n; i++) dst[i] = src[i];
}

static u32 upto(u32 n, u32 most) {
    return n < most ? n : most;
}

static void ring_copy_in(struct hypha *h, struct hypha_queue *q, const void *src, u32 n) {
    u32 at = (q->tail + q->used) & (h->cap - 1);
    u32 first = upto(n, h->cap - at);
    bytes_copy(q->buf + at, src, first);
    bytes_copy(q->buf, (const u8 *)src + first, n - first);
    q->used += n;
}

static void ring_peek(const struct hypha *h, const struct hypha_queue *q, void *dst, u32 n) {
    u32 first = upto(n, h->cap - q->tail);
    bytes_copy(dst, q->buf + q->tail, first);
    bytes_copy((u8 *)dst + first, q->buf, n - first);
}

static void ring_copy_out(struct hypha *h, struct hypha_queue *q, void *dst, u32 n) {
    ring_peek(h, q, dst, n);
    q->tail = (q->tail + n) & (h->cap - 1);
    q->used -= n;
}

static bool queue_readable(const struct hypha_queue *q) {
    return q->used > 0;
}

static bool queue_fits(const struct hypha *h, const struct hypha_queue *q, u32 msg) {
    return h->cap - q->used >= msg + HYPHA_HDR;
}

// What is left of the first message, 0 when there is none. Takes nothing: a
// stat that took the header would free room and owe the writers a wake.
static u32 queue_first(const struct hypha *h, const struct hypha_queue *q) {
    if (q->left || !q->used) return q->left;
    u32 len;
    ring_peek(h, q, &len, HYPHA_HDR);
    return len;
}

static void queue_put(struct hypha *h, struct hypha_queue *q, const void *msg, u32 n) {
    ring_copy_in(h, q, &n, HYPHA_HDR);
    ring_copy_in(h, q, msg, n);
}

static u32 queue_take(struct hypha *h, struct hypha_queue *q, void *buf, u32 n) {
    if (!q->left) ring_copy_out(h, q, &q->left, HYPHA_HDR);
    n = upto(n, q->left);
    ring_copy_out(h, q, buf, n);
    q->left -= n;
    return n;
}

// =============================================================================
// Lifetime.
// =============================================================================

static struct hypha_end *end_of(struct Spoor *c) {
    if (!c || !c->aux) return NULL;
    struct hypha_end *e = c->aux;
    if (e->magic != HYPHA_END_MAGIC || !e->h || e->h->magic != HYPHA_MAGIC)
        extinction("hypha: corrupted end (use-after-free?)");
    return e;
}

// A queue is user memory: its pages come out of the pool, never out of the reserve
// that the system's own processes live on (mm/phys.h).
static unsigned queue_order(u32 cap) {
    return (unsigned)__builtin_ctz(cap / (u32)PAGE_SIZE);
}

static u8 *queue_memory(u32 cap, bool exempt) {
    struct page *p = alloc_user_pages(queue_order(cap), 0, exempt);
    return p ? pa_to_kva(page_to_pa(p)) : NULL;
}

static void queue_memory_free(u8 *buf, u32 cap) {
    if (buf) free_pages(pa_to_page(kva_to_pa(buf)), queue_order(cap));
}

static void hypha_free(struct hypha *h) {
    h->magic = 0;
    queue_memory_free(h->in[0].buf, h->cap);
    queue_memory_free(h->in[1].buf, h->cap);
    retain_object_gone(&h->retain[0]);
    retain_object_gone(&h->retain[1]);
    kfree(h);
}

// Closes an end; doing it again changes nothing. What the other end had sent goes with
// the end it was sent to, and the queue's memory with it; what this end had sent stays
// for the other to read. A call still running here holds the Spoor and so the struct,
// never the queue: it looks at closed[] again before it touches one.
//
// What the other end had offered goes first: whoever then sees the close is not still
// paying for it.
static void end_shut(struct hypha_end *e) {
    struct hypha *h = e->h;
    u32 me = e->side;

    mycelium_release(offer_box_shut(&h->offers, me));
    spin_lock(&h->lock);
    u8 *buf = h->in[me].buf;
    h->closed[me]  = true;
    h->in[me].buf  = NULL;
    h->in[me].used = 0;
    h->in[me].left = 0;
    spin_unlock(&h->lock);
    queue_memory_free(buf, h->cap);
    poll_waiter_list_wake(&h->waiters[!me]);
    poll_waiter_list_wake(&h->waiters[me]);
}

static int devhypha_fd_close(struct Spoor *c, bool heard) {
    (void)heard;
    struct hypha_end *e = end_of(c);
    if (e) end_shut(e);
    return 0;
}

static int devhypha_close(struct Spoor *c) {
    struct hypha_end *e = end_of(c);
    if (!e) return 0;
    struct hypha *h = e->h;
    end_shut(e);

    c->aux = NULL;
    e->magic = 0;
    kmem_cache_free(g_end_cache, e);
    int pre = __atomic_fetch_sub(&h->ref, 1, __ATOMIC_ACQ_REL);
    if (pre <= 0) extinction("hypha: refcount underflow");
    if (pre == 1) {
        hypha_free(h);
        __atomic_fetch_add(&g_hypha_freed, 1u, __ATOMIC_RELAXED);
    }
    return 0;
}

#ifdef KERNEL_TESTS
static u32 g_hypha_fail_nth;    // 1: the next allocation fails; 0: none does

u32 hypha_fail_alloc_for_test(u32 nth) {
    return __atomic_exchange_n(&g_hypha_fail_nth, nth, __ATOMIC_RELAXED);
}

static bool alloc_refused(void) {
    u32 n = __atomic_load_n(&g_hypha_fail_nth, __ATOMIC_RELAXED);
    while (n && !__atomic_compare_exchange_n(&g_hypha_fail_nth, &n, n - 1, false,
                                             __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
    return n == 1;
}

u64 hypha_total_allocated(void) {
    return __atomic_load_n(&g_hypha_allocated, __ATOMIC_RELAXED);
}

u64 hypha_total_freed(void) {
    return __atomic_load_n(&g_hypha_freed, __ATOMIC_RELAXED);
}

u32 hypha_hooks_for_test(struct Spoor *end) {
    struct hypha_end *e = end_of(end);
    return e ? poll_waiter_list_count_for_test(&e->h->waiters[e->side]) : 0u;
}
#else
static bool alloc_refused(void) { return false; }
#endif

int hypha_queue_pages(u64 queue_bytes, u32 *pages) {
    if (queue_bytes == 0) queue_bytes = HYPHA_QUEUE_DEFAULT;
    if (queue_bytes < HYPHA_QUEUE_MIN || queue_bytes > HYPHA_QUEUE_MAX) return -T_E_INVAL;
    u32 cap = HYPHA_QUEUE_MIN;
    while (cap < queue_bytes) cap <<= 1;
    *pages = cap / (u32)PAGE_SIZE;
    return 0;
}

int hypha_create(u64 queue_bytes, bool exempt, struct Spoor **out_a, struct Spoor **out_b) {
    if (!g_hypha_initialized) extinction("hypha_create before hypha_init");
    *out_a = NULL;
    *out_b = NULL;
    u32 pages;
    int rc = hypha_queue_pages(queue_bytes, &pages);
    if (rc < 0) return rc;
    u32 cap = pages * (u32)PAGE_SIZE;

    struct hypha *h = alloc_refused() ? NULL : kmalloc(sizeof(*h), KP_ZERO);
    if (!h) return -T_E_NOMEM;
    h->magic = HYPHA_MAGIC;
    h->ref = 2;
    h->cap = cap;
    h->msg_max = upto(cap / 2, HYPHA_MSG_MAX);
    spin_lock_init(&h->lock);

    struct hypha_end *e[2] = { NULL, NULL };
    struct Spoor     *c[2] = { NULL, NULL };
    bool ok = true;
    for (u32 i = 0; i < 2; i++) {
        poll_waiter_list_init(&h->waiters[i]);
        h->in[i].buf = alloc_refused() ? NULL : queue_memory(cap, exempt);
        e[i] = alloc_refused() ? NULL : kmem_cache_alloc(g_end_cache, KP_ZERO);
        c[i] = alloc_refused() ? NULL : spoor_alloc(&devhypha);
        ok = ok && h->in[i].buf && e[i] && c[i];
    }
    if (!ok) {
        // No Spoor has its aux yet, so its clunk closes nothing.
        for (u32 i = 0; i < 2; i++) {
            if (c[i]) spoor_clunk(c[i]);
            if (e[i]) kmem_cache_free(g_end_cache, e[i]);
        }
        hypha_free(h);
        return -T_E_NOMEM;
    }

    // Two ends are two files: each has its own identity in fstat.
    u64 id = __atomic_fetch_add(&g_hypha_next_id, 1u, __ATOMIC_RELAXED);
    for (u32 i = 0; i < 2; i++) {
        e[i]->magic = HYPHA_END_MAGIC;
        e[i]->side = i;
        e[i]->h = h;
        c[i]->aux = e[i];
        c[i]->mode = 2;             // ORDWR
        c[i]->qid.type = 0;
        c[i]->qid.path = id * 2 + i;
    }
    __atomic_fetch_add(&g_hypha_allocated, 1u, __ATOMIC_RELAXED);
    *out_a = c[0];
    *out_b = c[1];
    return 0;
}

// An end pays for the queue it reads from, whole pages by its size.
_Static_assert(HYPHA_QUEUE_MIN % PAGE_SIZE == 0, "a queue is whole pages");
static struct retainee devhypha_held(struct Spoor *c) {
    struct hypha_end *e = end_of(c);
    if (!e) return (struct retainee){ 0 };
    return (struct retainee){ &e->h->retain[e->side], e->h->cap / (u32)PAGE_SIZE };
}

static u32 devhypha_offer_kind(struct Spoor *c, u64 *size) {
    struct hypha_end *e = end_of(c);
    *size = e ? e->h->cap : 0;
    return e ? SYS_OFFER_HYPHA : 0;
}

static struct offer_box *devhypha_offers(struct Spoor *c, u32 *side) {
    struct hypha_end *e = end_of(c);
    if (!e) return NULL;
    *side = e->side;
    return &e->h->offers;
}

// =============================================================================
// Messages.
// =============================================================================

// Ends a wait that did not end in a wake: the caller returns this.
static long wait_verdict(int rc) {
    return rc == SLEEP_NOTEINTR ? -T_E_INTR : -1;
}

static long end_receive(struct Spoor *c, void *buf, long n, bool wait) {
    struct hypha_end *e = end_of(c);
    if (!e)            return -1;
    if (n < 0 || !buf) return -T_E_INVAL;
    if (n == 0)        return 0;
    struct hypha *h = e->h;
    u32 me = e->side;
    u32 want = n > (long)h->msg_max ? h->msg_max : (u32)n;

    for (;;) {
        spin_lock(&h->lock);
        if (h->closed[me]) {
            spin_unlock(&h->lock);
            return -T_E_BADF;
        }
        if (queue_readable(&h->in[me])) {
            u32 got = queue_take(h, &h->in[me], buf, want);
            spin_unlock(&h->lock);
            // Room was freed even when part of the message stays, and a small
            // message may fit in it (hypha_buggy_short_read_no_wake.cfg).
            poll_waiter_list_wake(&h->waiters[!me]);
            return got;
        }
        if (h->closed[!me]) {
            spin_unlock(&h->lock);
            return 0;
        }
        if (!wait) {
            spin_unlock(&h->lock);
            return -T_E_AGAIN;
        }
        int rc = poll_block_locked(&h->waiters[me], &h->lock);
        if (rc != SLEEP_OK) return wait_verdict(rc);
    }
}

static long end_send(struct Spoor *c, const void *buf, long n, bool wait) {
    struct hypha_end *e = end_of(c);
    if (!e)            return -1;
    if (n < 0 || !buf) return -T_E_INVAL;
    if (n == 0)        return 0;
    struct hypha *h = e->h;
    u32 me = e->side;
    if (n > (long)h->msg_max) return -T_E_MSGSIZE;

    for (;;) {
        spin_lock(&h->lock);
        if (h->closed[me]) {
            spin_unlock(&h->lock);
            return -T_E_BADF;
        }
        if (h->closed[!me]) {
            spin_unlock(&h->lock);
            struct Thread *t = current_thread();
            if (t && t->proc) notes_post_pipe(t->proc);
            return -T_E_PIPE;
        }
        if (queue_fits(h, &h->in[!me], (u32)n)) {
            queue_put(h, &h->in[!me], buf, (u32)n);
            spin_unlock(&h->lock);
            poll_waiter_list_wake(&h->waiters[!me]);
            return n;
        }
        if (!wait) {
            spin_unlock(&h->lock);
            return -T_E_AGAIN;
        }
        int rc = poll_block_locked(&h->waiters[me], &h->lock);
        if (rc != SLEEP_OK) return wait_verdict(rc);
    }
}

static long devhypha_read(struct Spoor *c, void *buf, long n, s64 off) {
    (void)off;
    return end_receive(c, buf, n, /*wait=*/true);
}
static long devhypha_read_now(struct Spoor *c, void *buf, long n, s64 off) {
    (void)off;
    return end_receive(c, buf, n, /*wait=*/false);
}
static long devhypha_write(struct Spoor *c, const void *buf, long n, s64 off) {
    (void)off;
    return end_send(c, buf, n, /*wait=*/true);
}
static long devhypha_write_now(struct Spoor *c, const void *buf, long n, s64 off) {
    (void)off;
    return end_send(c, buf, n, /*wait=*/false);
}

// Writable means that the largest message would fit, so a program that asks first never
// waits, or that the other end is closed, which its send then says. Readable means that a
// read answers at once, with a message or with the end.
static short devhypha_poll(struct Spoor *c, short events, struct poll_waiter *pw) {
    struct hypha_end *e = end_of(c);
    if (!e) return POLLERR;
    struct hypha *h = e->h;
    u32 me = e->side;
    short revents = 0;

    spin_lock(&h->lock);
    if (h->closed[me]) {
        spin_unlock(&h->lock);
        return POLLNVAL;
    }
    if (queue_readable(&h->in[me]))                  revents |= POLLIN;
    if (h->closed[!me])                              revents |= POLLIN | POLLOUT | POLLHUP;
    else if (queue_fits(h, &h->in[!me], h->msg_max)) revents |= POLLOUT;
    if (pw) poll_waiter_list_register(&h->waiters[me], pw);
    spin_unlock(&h->lock);
    return (short)(revents & (events | POLL_OUTPUT_ONLY));
}

// The size is what is left of the first message, so a reader can size its
// buffer; the block size is the largest message.
static int devhypha_stat_native(struct Spoor *c, struct t_stat *out) {
    struct hypha_end *e = end_of(c);
    if (!e || !out) return -1;
    for (size_t i = 0; i < sizeof(*out); i++) ((u8 *)out)[i] = 0;
    spin_lock(&e->h->lock);
    out->size = queue_first(e->h, &e->h->in[e->side]);
    spin_unlock(&e->h->lock);
    out->mode     = T_S_IFSOCK | 0600u;
    out->nlink    = 1;
    out->qid_path = c->qid.path;
    out->devno    = c->devno;
    out->blksize  = e->h->msg_max;
    out->uid      = PRINCIPAL_SYSTEM;
    out->gid      = GID_SYSTEM;
    return 0;
}

// =============================================================================
// The Dev. A hypha has no name, so nothing attaches, walks, opens or creates.
// =============================================================================

static void devhypha_nothing(void) { }
static struct Spoor *devhypha_attach(const char *spec) { (void)spec; return NULL; }
static struct Walkqid *devhypha_walk(struct Spoor *c, struct Spoor *nc,
                                     const char **name, int nname) {
    (void)c; (void)nc; (void)name; (void)nname;
    return NULL;
}
static int devhypha_stat(struct Spoor *c, u8 *dp, int n) {
    (void)c; (void)dp; (void)n;
    return -1;
}
static struct Spoor *devhypha_open(struct Spoor *c, int omode) {
    (void)c; (void)omode;
    return NULL;
}
static struct Spoor *devhypha_create(struct Spoor *c, const char *name, int omode,
                                     u32 perm, u32 gid) {
    (void)c; (void)name; (void)omode; (void)perm; (void)gid;
    return NULL;
}
static struct Block *devhypha_bread(struct Spoor *c, long n, s64 off) {
    (void)c; (void)n; (void)off;
    return NULL;
}
static long devhypha_bwrite(struct Spoor *c, struct Block *bp, s64 off) {
    (void)c; (void)bp; (void)off;
    return -1;
}
static void devhypha_remove(struct Spoor *c) { (void)c; }
static int devhypha_wstat(struct Spoor *c, u8 *dp, int n) {
    (void)c; (void)dp; (void)n;
    return -1;
}
static struct Spoor *devhypha_power(struct Spoor *c, int on) {
    (void)c; (void)on;
    return NULL;
}

struct Dev devhypha = {
    .dc             = DEVHYPHA_DC,
    .name           = "hypha",
    .whole_messages = HYPHA_MSG_MAX,
    .reset          = devhypha_nothing,
    .init           = devhypha_nothing,
    .shutdown       = devhypha_nothing,
    .attach         = devhypha_attach,
    .walk           = devhypha_walk,
    .stat           = devhypha_stat,
    .stat_native    = devhypha_stat_native,
    .open           = devhypha_open,
    .create         = devhypha_create,
    .close          = devhypha_close,
    .fd_close       = devhypha_fd_close,
    .held           = devhypha_held,
    .offer_kind     = devhypha_offer_kind,
    .offers         = devhypha_offers,
    .read           = devhypha_read,
    .read_now       = devhypha_read_now,
    .bread          = devhypha_bread,
    .write          = devhypha_write,
    .write_now      = devhypha_write_now,
    .bwrite         = devhypha_bwrite,
    .poll           = devhypha_poll,
    .remove         = devhypha_remove,
    .wstat          = devhypha_wstat,
    .power          = devhypha_power,
};

void hypha_init(void) {
    if (g_hypha_initialized) return;
    g_end_cache = kmem_cache_create("hypha_end", sizeof(struct hypha_end), 8, 0);
    if (!g_end_cache) extinction("kmem_cache_create(hypha_end) returned NULL");
    dev_register(&devhypha);
    g_hypha_initialized = true;
}

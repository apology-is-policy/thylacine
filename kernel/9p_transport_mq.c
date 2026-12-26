// 9P multi-queue loopback transport (Loom-6c test scaffold). See the header for
// the rationale: a byte-stream FIFO that holds N replies in flight, so the Loom
// elected-reader path can be driven multi-in-flight (the coverage gap the Loom
// audits carried since #841).

#include <thylacine/9p_transport_mq.h>
#include <thylacine/9p_wire.h>
#include <thylacine/extinction.h>
#include <thylacine/types.h>

_Static_assert(P9_MQ_LOOPBACK_MAGIC == 0x4D514C30u, "mq loopback magic drift");

int p9_mq_loopback_init(struct p9_mq_loopback *mq,
                        p9_loopback_responder responder, void *user_ctx) {
    if (!mq || !responder) return -1;
    mq->magic          = P9_MQ_LOOPBACK_MAGIC;
    mq->responder      = responder;
    mq->user_ctx       = user_ctx;
    spin_lock_init(&mq->lock);
    mq->closed         = false;
    mq->head           = 0;
    mq->tail           = 0;
    mq->sends          = 0;
    mq->recvs          = 0;
    poll_waiter_list_init(&mq->ready_list);
    poll_deferred_init(&mq->ready_owed, &mq->ready_list, NULL, NULL);
    poll_waiter_list_init(&mq->room_list);
    mq->eagain_budget  = 0;
    mq->asked          = false;
    mq->refusals       = 0;
    mq->scribble_buf   = NULL;
    mq->scribble_len   = 0;
    mq->scribble_arm   = 0;
    __atomic_store_n(&mq->starved, false, __ATOMIC_RELEASE);
    return 0;
}

// Under the lock: a test whose wait for its closer ran out destroys the
// loopback while a send or recv of that closer may be inside it, and a reset
// of head/tail between a recv's sample and its copy would read past the ring.
void p9_mq_loopback_destroy(struct p9_mq_loopback *mq) {
    if (!mq || mq->magic != P9_MQ_LOOPBACK_MAGIC) return;
    spin_lock(&mq->lock);
    mq->magic  = 0;
    mq->head   = 0;
    mq->tail   = 0;
    mq->closed = true;
    spin_unlock(&mq->lock);
    poll_waiter_list_wake(&mq->ready_list);
    poll_waiter_list_wake(&mq->room_list);
    poll_deferred_await(&mq->ready_owed);
}

void p9_mq_loopback_make_room(struct p9_mq_loopback *mq) {
    p9_mq_loopback_set_eagain_budget(mq, 0);
    poll_waiter_list_wake(&mq->room_list);
}

// send: synthesize the reply (into scratch, under the lock -- the responder is
// non-sleeping test code) and APPEND it to the FIFO. Returns `len` (the whole
// request was consumed) like p9_loopback; -1 on a closed transport, a responder
// refusal, or a ring overflow (a well-sized test never overflows: frames are
// tiny and the ring resets to 0 on full drain).
static int mq_send(void *ctx, const u8 *buf, size_t len) {
    struct p9_mq_loopback *mq = (struct p9_mq_loopback *)ctx;
    if (!mq || mq->magic != P9_MQ_LOOPBACK_MAGIC) return -1;
    spin_lock(&mq->lock);
    if (mq->closed) { spin_unlock(&mq->lock); return -1; }
    if (mq->eagain_budget > 0) {            // #349: transiently-full-but-ALIVE ring
        mq->eagain_budget--;                // reject the frame, for a sender that did
                                            // not ask first; do NOT synthesize a
        spin_unlock(&mq->lock);             // reply (a real full ring drops nothing
        return P9_TRANSPORT_EAGAIN;         // on the floor -- the sender retries)
    }
    int n = mq->responder(mq->user_ctx, buf, len, mq->scratch, sizeof(mq->scratch));
    if (n < 0 || (size_t)n > sizeof(mq->scratch)) { spin_unlock(&mq->lock); return -1; }
    if ((size_t)mq->tail + (size_t)n > P9_MQ_RING_CAP) {   // would overflow the ring
        spin_unlock(&mq->lock);
        return -1;
    }
    for (int i = 0; i < n; i++) mq->ring[mq->tail + (u32)i] = mq->scratch[i];
    mq->tail += (u32)n;
    mq->sends++;
    spin_unlock(&mq->lock);
    if (n > 0) poll_wake_deferred(&mq->ready_owed);
    return (int)len;
}

// recv: drain up to `cap` bytes from the FIFO front (a contiguous run -- the ring
// is linear, [head,tail) is always contiguous; the client's frame assembler
// loops). On a fully-drained ring reset head/tail to 0 so submit/drain cycles
// never run off the end. Empty: 0 (EOF), matching p9_loopback; a readiness-
// gated pump never reads an empty FIFO (mq_recv_ready), so a test that
// completes exactly N never over-pumps into a spurious death.
static int mq_recv(void *ctx, u8 *buf, size_t cap) {
    struct p9_mq_loopback *mq = (struct p9_mq_loopback *)ctx;
    if (!mq || mq->magic != P9_MQ_LOOPBACK_MAGIC) return -1;
    spin_lock(&mq->lock);
    if (mq->closed) { spin_unlock(&mq->lock); return -1; }
    // #375 clobber knob: this recv runs inside the client's pump/park window
    // (c->lock dropped), where a peer may legally rebuild the shared out_buf.
    // Model that peer write here, deterministically.
    if (mq->scribble_arm > 0 && mq->scribble_buf && mq->scribble_len > 0) {
        mq->scribble_arm--;
        for (u32 i = 0; i < mq->scribble_len; i++) mq->scribble_buf[i] = 0x5A;
    }
    u32 avail = mq->tail - mq->head;
    if (avail == 0) {
        spin_unlock(&mq->lock);
        return 0;                       // EOF
    }
    u32 to_copy = (avail < cap) ? avail : (u32)cap;
    for (u32 i = 0; i < to_copy; i++) buf[i] = mq->ring[mq->head + i];
    mq->head += to_copy;
    if (mq->head == mq->tail) { mq->head = 0; mq->tail = 0; }   // drained -> reset
    if (mq->asked && mq->eagain_budget > 0) mq->eagain_budget--;
    mq->asked = false;
    mq->recvs++;
    spin_unlock(&mq->lock);
    return (int)to_copy;
}

// An empty FIFO is nothing yet here, where mq_recv reads it as EOF.
static int mq_recv_now(void *ctx, u8 *buf, size_t cap) {
    struct p9_mq_loopback *mq = (struct p9_mq_loopback *)ctx;
    if (!mq || mq->magic != P9_MQ_LOOPBACK_MAGIC) return -1;
    spin_lock(&mq->lock);
    bool empty = !mq->closed && mq->tail == mq->head;
    spin_unlock(&mq->lock);
    // Only the role holder consumes, so a FIFO seen non-empty stays so.
    if (empty) return P9_TRANSPORT_EAGAIN;
    return mq_recv(ctx, buf, cap);
}

static int mq_close(void *ctx) {
    struct p9_mq_loopback *mq = (struct p9_mq_loopback *)ctx;
    if (!mq || mq->magic != P9_MQ_LOOPBACK_MAGIC) return -1;
    spin_lock(&mq->lock);
    mq->closed = true;
    spin_unlock(&mq->lock);
    poll_wake_deferred(&mq->ready_owed);
    return 0;
}

// The hook goes on with the sample, under mq->lock, which every append and the
// close hold while they change what the sample reads.
static bool mq_recv_ready(void *ctx, struct poll_waiter *pw) {
    struct p9_mq_loopback *mq = (struct p9_mq_loopback *)ctx;
    if (!mq || mq->magic != P9_MQ_LOOPBACK_MAGIC) return true;
    spin_lock(&mq->lock);
    if (pw) poll_waiter_list_register(&mq->ready_list, pw);
    bool ready = mq->closed || mq->tail != mq->head;
    spin_unlock(&mq->lock);
    return ready;
}

// Full while the budget lasts, whatever is needed.
static bool mq_send_ready(void *ctx, size_t need, struct poll_waiter *pw) {
    (void)need;
    struct p9_mq_loopback *mq = (struct p9_mq_loopback *)ctx;
    if (!mq || mq->magic != P9_MQ_LOOPBACK_MAGIC) return true;
    spin_lock(&mq->lock);
    if (pw) poll_waiter_list_register(&mq->room_list, pw);
    bool full = !mq->closed && mq->eagain_budget > 0;
    if (full) { mq->asked = true; mq->refusals++; }
    spin_unlock(&mq->lock);
    return !full;
}

static bool mq_server_starved(void *ctx) {
    struct p9_mq_loopback *mq = (struct p9_mq_loopback *)ctx;
    return mq && mq->magic == P9_MQ_LOOPBACK_MAGIC &&
           __atomic_load_n(&mq->starved, __ATOMIC_ACQUIRE);
}

static bool mq_gone(void *ctx) {
    struct p9_mq_loopback *mq = (struct p9_mq_loopback *)ctx;
    if (!mq || mq->magic != P9_MQ_LOOPBACK_MAGIC) return true;
    spin_lock(&mq->lock);
    bool closed = mq->closed;
    spin_unlock(&mq->lock);
    return closed;
}

void p9_mq_loopback_set_eagain_budget(struct p9_mq_loopback *mq, u32 n) {
    if (!mq || mq->magic != P9_MQ_LOOPBACK_MAGIC) return;
    spin_lock(&mq->lock);
    mq->eagain_budget = n;
    spin_unlock(&mq->lock);
}

// No value can stand for a loopback that is not live: every budget, all ones
// included, is one a test arms.
u32 p9_mq_loopback_eagain_budget(struct p9_mq_loopback *mq) {
    ASSERT_OR_DIE(mq && mq->magic == P9_MQ_LOOPBACK_MAGIC,
                  "9p mq: a budget read of a loopback that is not live");
    spin_lock(&mq->lock);
    u32 n = mq->eagain_budget;
    spin_unlock(&mq->lock);
    return n;
}

void p9_mq_loopback_arm_scribble(struct p9_mq_loopback *mq, u8 *buf, u32 len,
                                 u32 n) {
    if (!mq || mq->magic != P9_MQ_LOOPBACK_MAGIC) return;
    spin_lock(&mq->lock);
    mq->scribble_buf = buf;
    mq->scribble_len = len;
    mq->scribble_arm = n;
    spin_unlock(&mq->lock);
}

u32 p9_mq_loopback_scribble_armed(struct p9_mq_loopback *mq) {
    ASSERT_OR_DIE(mq && mq->magic == P9_MQ_LOOPBACK_MAGIC,
                  "9p mq: a scribble read of a loopback that is not live");
    spin_lock(&mq->lock);
    u32 n = mq->scribble_arm;
    spin_unlock(&mq->lock);
    return n;
}

struct p9_transport_ops p9_mq_loopback_ops_for(struct p9_mq_loopback *mq) {
    struct p9_transport_ops ops;
    ops.send              = mq_send;
    ops.recv              = mq_recv;
    ops.close             = mq_close;
    ops.recv_ready        = mq_recv_ready;
    ops.recv_now          = mq_recv_now;
    ops.send_ready        = mq_send_ready;
    ops.hangup            = NULL;
    ops.gone              = mq_gone;
    ops.deadline          = NULL;
    ops.server_starved    = mq_server_starved;
    ops.ctx               = mq;
    return ops;
}

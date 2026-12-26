// 9P transport loopback backend — P5-transport, test scaffold.

#include <thylacine/9p_transport_loopback.h>
#include <thylacine/9p_transport.h>
#include <thylacine/9p_wire.h>
#include <thylacine/types.h>

_Static_assert(P9_LOOPBACK_MAGIC == 0x4C424B30u, "loopback magic drift");

int p9_loopback_init(struct p9_loopback *lb,
                      u8 *response_buf, size_t response_cap,
                      p9_loopback_responder responder, void *user_ctx) {
    if (!lb) return -1;
    if (!responder) return -1;
    if (!response_buf) return -1;
    if (response_cap < P9_HDR_LEN) return -1;
    lb->magic        = P9_LOOPBACK_MAGIC;
    lb->responder    = responder;
    lb->user_ctx     = user_ctx;
    lb->response     = response_buf;
    lb->response_cap = response_cap;
    lb->response_len = 0;
    lb->response_pos = 0;
    lb->chunk_size     = 0;
    lb->sends           = 0;
    lb->recvs           = 0;
    lb->dropped_rclunks = 0;
    lb->hangups         = 0;
    lb->closed          = false;
    lb->eof             = false;
    poll_waiter_list_init(&lb->ready_list);
    poll_deferred_init(&lb->ready_owed, &lb->ready_list, NULL, NULL);
    return 0;
}

void p9_loopback_destroy(struct p9_loopback *lb) {
    if (!lb) return;
    if (lb->magic != P9_LOOPBACK_MAGIC) return;
    lb->magic        = 0;
    lb->responder    = NULL;
    lb->user_ctx     = NULL;
    lb->response_len = 0;
    lb->response_pos = 0;
    lb->closed       = true;
    poll_waiter_list_wake(&lb->ready_list);   // a closed recv fails at once
    poll_deferred_await(&lb->ready_owed);
}

void p9_loopback_set_chunk_size(struct p9_loopback *lb, size_t chunk_size) {
    if (!lb) return;
    if (lb->magic != P9_LOOPBACK_MAGIC) return;
    lb->chunk_size = chunk_size;
}

void p9_loopback_force_eof(struct p9_loopback *lb) {
    if (!lb) return;
    if (lb->magic != P9_LOOPBACK_MAGIC) return;
    // Drop any staged reply so the next recv sees an empty ring and returns 0
    // (a clean EOF = peer gone). NOT closed -> recv returns 0, not -1.
    lb->response_len = 0;
    lb->response_pos = 0;
    lb->eof          = true;
    poll_wake_deferred(&lb->ready_owed);
}

// =============================================================================
// Backend vtable thunks.
//
// send: calls the responder to synthesize a response, stages it.
// recv: drains the staged response in chunks per chunk_size.
// close: marks closed; subsequent send/recv return -1.
// =============================================================================

static int loopback_send(void *ctx, const u8 *buf, size_t len) {
    struct p9_loopback *lb = (struct p9_loopback *)ctx;
    if (!lb) return -1;
    if (lb->magic != P9_LOOPBACK_MAGIC) return -1;
    if (lb->closed) return -1;
    // Refuse if the loopback still has unread response bytes — the
    // test made a send without consuming the prior response, which
    // would lose data. (Real backends don't have this problem; this is
    // a test-side discipline check.)
    //
    // ONE modeled exception (#50): a whole, untouched staged RCLUNK is
    // DISCARDED and the send proceeds. p9_client_clunk_async is
    // fire-and-forget BY DESIGN — its ownerless Rclunk is drained by a later
    // op's reader on a real transport (the demux's #210 orphan-clunk arm) —
    // and the dirfid already-parked collision issues one mid-sequence (park
    // the first dir fid RPC-free, async-clunk the second). A single-slot
    // transport that refuses the next send over it models a transport
    // failure that cannot happen on a real backend, killing the client for
    // a legitimate pattern. Only a COMPLETE (pos == 0) Rclunk qualifies:
    // a partially-drained frame of any type is still the discipline bug
    // this guard exists to catch. Counted so a test can assert on it.
    if (lb->response_pos < lb->response_len) {
        if (lb->response_pos == 0 && lb->response_len >= 5 &&
            lb->response[4] == 121 /* P9_RCLUNK */) {
            lb->dropped_rclunks++;
            lb->response_len = 0;
        } else {
            return -1;
        }
    }
    // Call the responder to produce the response.
    int n = lb->responder(lb->user_ctx, buf, len,
                           lb->response, lb->response_cap);
    if (n < 0) return -1;
    if ((size_t)n > lb->response_cap) return -1;
    lb->response_len = (size_t)n;
    lb->response_pos = 0;
    lb->sends++;
    if (n > 0) poll_wake_deferred(&lb->ready_owed);
    return (int)len;
}

static int loopback_recv(void *ctx, u8 *buf, size_t cap) {
    struct p9_loopback *lb = (struct p9_loopback *)ctx;
    if (!lb) return -1;
    if (lb->magic != P9_LOOPBACK_MAGIC) return -1;
    if (lb->closed) return -1;
    size_t available = lb->response_len - lb->response_pos;
    if (available == 0) return 0;       // EOF (the responder produced nothing)
    size_t to_copy = (available < cap) ? available : cap;
    if (lb->chunk_size > 0 && to_copy > lb->chunk_size) {
        to_copy = lb->chunk_size;
    }
    for (size_t i = 0; i < to_copy; i++) {
        buf[i] = lb->response[lb->response_pos + i];
    }
    lb->response_pos += to_copy;
    lb->recvs++;
    return (int)to_copy;
}

// The stage drained and the stream not ended: nothing waits yet.
static int loopback_recv_now(void *ctx, u8 *buf, size_t cap) {
    struct p9_loopback *lb = (struct p9_loopback *)ctx;
    if (!lb || lb->magic != P9_LOOPBACK_MAGIC || lb->closed) return -1;
    if (lb->response_pos >= lb->response_len)
        return lb->eof ? 0 : P9_TRANSPORT_EAGAIN;
    return loopback_recv(ctx, buf, cap);
}

static int loopback_close(void *ctx) {
    struct p9_loopback *lb = (struct p9_loopback *)ctx;
    if (!lb) return -1;
    if (lb->magic != P9_LOOPBACK_MAGIC) return -1;
    lb->closed = true;
    poll_wake_deferred(&lb->ready_owed);   // closed reads as ready
    return 0;
}

// Hook first, then sample: a send stages its reply and then walks the list,
// so a reply staged after the sample finds the hook, and one staged before it
// is seen (the list lock orders the two).
static bool loopback_recv_ready(void *ctx, struct poll_waiter *pw) {
    struct p9_loopback *lb = (struct p9_loopback *)ctx;
    if (!lb || lb->magic != P9_LOOPBACK_MAGIC) return true;
    if (pw) poll_waiter_list_register(&lb->ready_list, pw);
    return lb->closed || lb->eof || lb->response_pos < lb->response_len;
}

static void loopback_hangup(void *ctx) {
    struct p9_loopback *lb = (struct p9_loopback *)ctx;
    if (lb && lb->magic == P9_LOOPBACK_MAGIC) lb->hangups++;
}

// One request at a time, answered in the send: there is always room.
static bool loopback_send_ready(void *ctx, size_t need, struct poll_waiter *pw) {
    (void)ctx; (void)need; (void)pw;
    return true;
}

static bool loopback_gone(void *ctx) {
    struct p9_loopback *lb = (struct p9_loopback *)ctx;
    return !lb || lb->magic != P9_LOOPBACK_MAGIC || lb->closed;
}

struct p9_transport_ops p9_loopback_ops_for(struct p9_loopback *lb) {
    struct p9_transport_ops ops;
    ops.send              = loopback_send;
    ops.recv              = loopback_recv;
    ops.close             = loopback_close;
    ops.recv_ready        = loopback_recv_ready;
    ops.recv_now          = loopback_recv_now;
    ops.send_ready        = loopback_send_ready;
    ops.hangup            = loopback_hangup;
    ops.gone              = loopback_gone;
    ops.deadline          = NULL;
    ops.server_starved    = NULL;
    ops.ctx               = lb;
    return ops;
}

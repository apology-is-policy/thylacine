// 9P Spoor-pair transport adapter (P5-spoor-transport).
//
// Plumbing: routes `struct p9_transport_ops` send / recv / close calls
// to `Spoor->dev->write` / `Spoor->dev->read` / spoor_clunk on the
// adapter's tx / rx Spoor pair. See header for layering + lifecycle.
//
// No state mutation beyond what tx_spoor's / rx_spoor's Devs do
// internally. The adapter holds pointers; the Devs own buffers, cursors,
// and any backing-state semantics.

#include <thylacine/9p_spoor_transport.h>
#include <thylacine/dev.h>
#include <thylacine/errno.h>
#include <thylacine/pipe.h>
#include <thylacine/poll.h>
#include <thylacine/spoor.h>
#include <thylacine/types.h>

// =============================================================================
// Vtable implementations.
// =============================================================================

static int spoor_transport_send(void *ctx, const u8 *buf, size_t len) {
    struct p9_spoor_transport *st = (struct p9_spoor_transport *)ctx;
    if (!st)                                   return -1;
    if (st->magic != P9_SPOOR_TRANSPORT_MAGIC) return -1;
    if (!st->tx_spoor || !st->tx_spoor->dev)   return -1;
    if (!st->tx_spoor->dev->write)             return -1;
    if (!buf && len > 0)                       return -1;

    // Loop on short writes — byte-pipe backends may accept partial
    // writes (matches the loopback discipline). Returns total bytes
    // written on success, 0 on closed pipe, -1 on error.
    //
    // Offset = 0 throughout: 9P framing is stream-style; the byte pipe
    // doesn't have a meaningful seek position. Devs that use offset
    // (e.g., a future block-style backend) will accept 0 + track their
    // own cursor.
    size_t total = 0;
    while (total < len) {
        long n = st->tx_spoor->dev->write(st->tx_spoor,
                                          buf + total,
                                          (long)(len - total),
                                          0);
        // CNBFRAME (the tx pipe, set at init): a full pipe returns
        // P9_TRANSPORT_EAGAIN ATOMICALLY (nothing written), so do_send's #349
        // sent==0 flow control propagates it and client_send_flow drops c->lock
        // in client_pump_or_park_locked and retries -- never blocking under the
        // held lock (the round-B F1 lock-across-sleep extinction). Must precede
        // the `n < 0` arm: P9_TRANSPORT_EAGAIN == -11 would otherwise map to -1.
        if (n == P9_TRANSPORT_EAGAIN) return P9_TRANSPORT_EAGAIN;
        if (n == -(long)T_E_PIPE) return P9_TRANSPORT_HUNGUP;
        if (n < 0) return -1;
        if (n == 0) {
            // Pipe closed mid-write. Surface 0 if nothing was written;
            // otherwise the partial-write count communicates progress
            // to the transport core (which then sinks to ERROR).
            return (int)total;
        }
        total += (size_t)n;
    }
    return (int)total;
}

static int spoor_transport_recv(void *ctx, u8 *buf, size_t cap) {
    struct p9_spoor_transport *st = (struct p9_spoor_transport *)ctx;
    if (!st)                                   return -1;
    if (st->magic != P9_SPOOR_TRANSPORT_MAGIC) return -1;
    if (!st->rx_spoor || !st->rx_spoor->dev)   return -1;
    if (!st->rx_spoor->dev->read)              return -1;
    if (!buf || cap == 0)                      return -1;

    // Single read. Transport core handles partial-read aggregation by
    // calling us repeatedly until a complete frame is in hand.
    long n = st->rx_spoor->dev->read(st->rx_spoor,
                                     buf,
                                     (long)cap,
                                     0);
    if (n < 0) return -1;
    return (int)n;     // 0 means EOF (transport core surfaces error)
}

static int spoor_transport_close(void *ctx) {
    struct p9_spoor_transport *st = (struct p9_spoor_transport *)ctx;
    if (!st)                                   return -1;
    if (st->magic != P9_SPOOR_TRANSPORT_MAGIC) return -1;

    if (st->owns_spoors) {
        // Clunk both Spoors. Order: tx first, then rx (only if distinct
        // from tx). spoor_clunk handles dev->close → spoor_unref;
        // refcount drop frees the Spoor at ref 0.
        struct Spoor *tx = st->tx_spoor;
        struct Spoor *rx = st->rx_spoor;
        st->tx_spoor = NULL;
        st->rx_spoor = NULL;
        if (tx) spoor_clunk(tx);
        if (rx && rx != tx) spoor_clunk(rx);
    }
    // Magic stays valid post-close — destroy clobbers it. close is
    // idempotent under owns=false (no state to clear); under owns=true
    // a second close is a no-op (tx/rx are NULL).
    return 0;
}

// The rx Spoor's own poll: POLLIN, or the HUP/ERR of a closed writer (whose
// recv returns EOF at once). EL0 attaches pipes only (sys_attach_9p_ends_are_
// pipes), whose poll registers the hook with its sample under the ring lock.
// A Dev with no poll cannot say, so it reads as ready and the pump blocks in
// its recv as an unconditional reader does.
static bool spoor_transport_recv_ready(void *ctx, struct poll_waiter *pw) {
    struct p9_spoor_transport *st = (struct p9_spoor_transport *)ctx;
    if (!st || st->magic != P9_SPOOR_TRANSPORT_MAGIC) return true;
    struct Spoor *rx = st->rx_spoor;
    if (!rx || !rx->dev || !rx->dev->poll) return true;
    short rev = rx->dev->poll(rx, POLLIN, pw);
    return (rev & (POLLIN | POLLHUP | POLLERR)) != 0;
}

// Room in the tx pipe for the whole frame, sampled with the hook filed under the
// ring lock. A tx that is not a pipe (a kernel-internal caller's non-blocking
// mock) cannot say: no hook, and the sender waits for a reply.
static bool spoor_transport_send_ready(void *ctx, size_t need,
                                       struct poll_waiter *pw) {
    struct p9_spoor_transport *st = (struct p9_spoor_transport *)ctx;
    if (!st || st->magic != P9_SPOOR_TRANSPORT_MAGIC) return true;
    struct Spoor *tx = st->tx_spoor;
    if (!tx || !tx->dev) return true;
    if (tx->dev != &devpipe) return false;
    return pipe_frame_fits(tx, (long)need, pw);
}

// A pipe -- the only rx EL0 can attach, an end it may also hold -- reads
// without sleeping. Any other Dev's read may sleep and nothing can ask it not
// to (its poll may be absent, or coarser than its read), so recv_now refuses
// it rather than break the op's promise; such a transport is kernel-internal
// and reads with recv.
static int spoor_transport_recv_now(void *ctx, u8 *buf, size_t cap) {
    struct p9_spoor_transport *st = (struct p9_spoor_transport *)ctx;
    if (!st)                                   return -1;
    if (st->magic != P9_SPOOR_TRANSPORT_MAGIC) return -1;
    if (!st->rx_spoor || !st->rx_spoor->dev)   return -1;
    if (!st->rx_spoor->dev->read)              return -1;
    if (!buf || cap == 0)                      return -1;
    struct Spoor *rx = st->rx_spoor;
    if (rx->dev != &devpipe) return -1;
    long n = pipe_read_now(rx, buf, (long)cap);
    if (n == -(long)T_E_AGAIN) return P9_TRANSPORT_EAGAIN;
    if (n < 0) return -1;
    return (int)n;
}

// The server's reader drains what the client sent and then reads EOF. Only a
// pipe can be hung up without closing it; any other tx (the tests' mock) is
// left alone, and its server learns of the death at the close.
static void spoor_transport_hangup(void *ctx) {
    struct p9_spoor_transport *st = (struct p9_spoor_transport *)ctx;
    if (!st)                                   return;
    if (st->magic != P9_SPOOR_TRANSPORT_MAGIC) return;
    if (st->tx_spoor) (void)pipe_hangup_write(st->tx_spoor);
}

// Nobody left to read what is sent, or to answer it: what the server wrote before it closed
// its end answers ops already sent. Anything but a pair of pipes cannot say.
static bool spoor_transport_gone(void *ctx) {
    struct p9_spoor_transport *st = (struct p9_spoor_transport *)ctx;
    if (!st || st->magic != P9_SPOOR_TRANSPORT_MAGIC) return true;
    struct Spoor *tx = st->tx_spoor, *rx = st->rx_spoor;
    if (!tx || tx->dev != &devpipe || !rx || rx->dev != &devpipe) return true;
    return (devpipe.poll(tx, 0, NULL) & POLLERR) != 0 ||
           (devpipe.poll(rx, 0, NULL) & POLLHUP) != 0;
}

// =============================================================================
// Public API.
// =============================================================================

int p9_spoor_transport_init(struct p9_spoor_transport *st,
                            struct Spoor *tx, struct Spoor *rx,
                            bool owns_spoors) {
    if (!st || !tx || !rx) return -1;
    st->magic       = P9_SPOOR_TRANSPORT_MAGIC;
    st->tx_spoor    = tx;
    st->rx_spoor    = rx;
    st->owns_spoors = owns_spoors;
    // The tx end is written by the 9P client under c->lock; make it frame-
    // atomic non-blocking (CNBFRAME) so a pipe backend yields P9_TRANSPORT_EAGAIN
    // instead of sleeping under the held lock (the round-B F1 #360 lock-across-
    // sleep extinction). Only tx: the rx recv runs with c->lock DROPPED (#841).
    // NB: CNBFRAME is honored only by devpipe; a caller of THIS init must supply
    // a NON-BLOCKING tx (a pipe, or the test's linear-buffer mock). The EL0
    // attack surface -- SYS_ATTACH_9P -- enforces pipe-only at the handler (the
    // follow-up round's F1); kernel-internal callers are trusted to pass a
    // non-blocking tx, which is why this stays Dev-generic (the transport tests
    // drive it over a non-blocking mock).
    tx->flag |= CNBFRAME;
    return 0;
}

void p9_spoor_transport_destroy(struct p9_spoor_transport *st) {
    if (!st) return;
    if (st->magic != P9_SPOOR_TRANSPORT_MAGIC) return;
    // Clobber magic FIRST so a concurrent observer fast-fails.
    st->magic       = 0;
    st->tx_spoor    = NULL;
    st->rx_spoor    = NULL;
    st->owns_spoors = false;
}

struct p9_transport_ops p9_spoor_transport_ops(struct p9_spoor_transport *st) {
    struct p9_transport_ops ops;
    ops.send  = spoor_transport_send;
    ops.recv  = spoor_transport_recv;
    ops.close = spoor_transport_close;
    ops.recv_ready        = spoor_transport_recv_ready;
    ops.recv_now          = spoor_transport_recv_now;
    ops.send_ready        = spoor_transport_send_ready;
    ops.hangup            = spoor_transport_hangup;
    ops.gone              = spoor_transport_gone;
    ops.deadline          = NULL;
    ops.server_starved    = NULL;
    ops.ctx               = (void *)st;
    return ops;
}

#ifdef KERNEL_TESTS
bool p9_spoor_transport_is_open(const struct p9_spoor_transport *st) {
    if (!st)                                   return false;
    if (st->magic != P9_SPOOR_TRANSPORT_MAGIC) return false;
    return st->tx_spoor != NULL;
}
#endif // KERNEL_TESTS

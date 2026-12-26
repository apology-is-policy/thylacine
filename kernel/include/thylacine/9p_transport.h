// 9P2000.L transport layer (P5-transport).
//
// Sits below the session state machine (`kernel/9p_session.{c,h}`) and
// above the actual byte pipe. The session produces framed Tmsg bytes;
// the transport delivers them to a server (and conversely, the
// transport receives Rmsg bytes and the session dispatches them).
//
// Layering:
//
//   p9_client (caller of session + transport; not in this chunk)
//      │
//   p9_session  (state machine + tag pool + fid table + dispatcher)
//      │
//   p9_transport  (this layer: frame-aware byte pipe)
//      │
//   p9_transport_ops  (vtable; backends provide concrete byte-pipe impls)
//      │
//   {loopback, Spoor-over-Unix-socket, future stratumd-backed Spoor, ...}
//
// Responsibilities of this layer:
//
//   1. Frame discipline. Outbound: caller hands in a complete framed
//      Tmsg (the session module produces this); the transport calls
//      ops->send once with the full frame. Inbound: the transport
//      receives bytes from ops->recv, aggregating partial reads until
//      a complete frame is assembled (signaled by peeking the
//      header.size field after the first 7 bytes are in hand).
//
//   2. Receive-buffer ownership. The caller provides a fixed-size
//      buffer at init time (sized to the session's negotiated msize).
//      The transport never allocates; it fills the caller buffer.
//
//   3. State machine: INIT → OPEN → CLOSED (+ ERROR sink).
//
//   4. Session composition. `p9_transport_exchange` composes a session
//      Tmsg-send + transport.send + transport.recv + session.dispatch
//      into one call. Tests + future client wrapper use it.
//
// Spec posture:
//
//   No new TLA+ spec at v1.0. The transport adds three properties:
//     - FramingIntegrity: bytes arrive in complete-message units (the
//       partial-read aggregation makes this structural).
//     - RequestResponseOrdering: the loopback enforces strict 1:1 pair
//       (every send produces exactly one response); future async
//       backends will use the session's tag-indexed dispatch to remain
//       correct under out-of-order arrival.
//     - NoMessageLoss: every send is matched by a recv (liveness
//       property; depends on the responsive-server assumption).
//
//   The session's invariants (I-10 tag uniqueness, I-11 fid stability,
//   FlowControl, OutOfOrderCorrectness) compose unchanged through the
//   transport.
//
// Concurrency: the transport is NOT thread-safe internally. Callers
// must serialize. At v1.0 the kernel 9P client serializes per-Proc via
// the Proc lock (matching the session's per-session-serialized model).

#ifndef THYLACINE_9P_TRANSPORT_H
#define THYLACINE_9P_TRANSPORT_H

#include <thylacine/9p_wire.h>
#include <thylacine/types.h>

struct p9_session;
struct p9_dispatch_result;
struct poll_waiter;

// =============================================================================
// State machine.
// =============================================================================

enum p9_transport_state {
    P9_TRANS_INIT   = 0,   // before first I/O
    P9_TRANS_OPEN   = 1,   // active
    P9_TRANS_CLOSED = 2,   // explicit close; no further I/O
    P9_TRANS_ERROR  = 3,   // sink on first I/O failure; no further I/O
    P9_TRANS_PROGRESS = 4, // exclusive nonblocking driver; legacy I/O refused
};

// =============================================================================
// Backend vtable.
//
// Backends provide raw byte read/write semantics (standard read(2) /
// write(2) shape). The transport core composes them into frame-aware
// recv/send.
// =============================================================================

struct p9_transport_ops {
    // Write `len` bytes from `buf`. Returns the number of bytes
    // written (must equal `len` on success — backends loop internally
    // if their underlying pipe accepts shorter writes), 0 on closed
    // pipe, or -1 on error.
    int (*send)(void *ctx, const u8 *buf, size_t len);

    // Read up to `cap` bytes into `buf`. Returns the number of bytes
    // read (1..cap), 0 on EOF, or -1 on error. May return fewer bytes
    // than requested — the transport core loops to aggregate a full
    // frame.
    int (*recv)(void *ctx, u8 *buf, size_t cap);

    // Close the underlying pipe. Returns 0 on success, -1 on error.
    // Called from p9_transport_close; never reaches the backend after
    // the transport has transitioned to CLOSED.
    int (*close)(void *ctx);

    // Whether a recv now would not block: bytes are waiting, or the next
    // recv returns at once with an EOF or an error (a torn or closed
    // backend). With `pw` non-NULL, `pw` goes on the backend's readiness
    // list in the same critical section as the sample, so a byte that
    // arrives after the sample walks the list and finds it (register-then-
    // observe, I-9); every arrival walks the list. The caller unregisters
    // `pw` (poll_waiter_list_unregister) before the backend is freed.
    // MANDATORY. Called under the 9P client's c->lock, so it must not sleep
    // and may take only locks ordered after it (as hangup). LOOM.md 8.6:
    // a waiter with no reply of its own reads only over a ready stream.
    bool (*recv_ready)(void *ctx, struct poll_waiter *pw);

    // Read what is waiting, never sleeping: 1..cap bytes, 0 on EOF, -1 on an
    // error, or P9_TRANSPORT_EAGAIN when nothing is waiting now. MANDATORY.
    // A waiter reading for replies not its own reads with this alone (LOOM.md
    // 8.6), so a server that stops inside a frame, or another reader of the
    // backend that takes the bytes a readiness sample saw, cannot hold it --
    // one kthread reads for every QTPOLL session in the system. Called with
    // the 9P client's c->lock dropped, by the reader role's holder.
    int (*recv_now)(void *ctx, u8 *buf, size_t cap);

    // Whether a send of one whole frame of `need` bytes would not back-pressure
    // now: the frame fits, or the next send fails at once (a torn or closed
    // backend). With `pw` non-NULL, `pw` goes on the backend's room list in the
    // same critical section as the sample, and every drain of the
    // client->server direction walks that list (register-then-observe, I-9),
    // as does whatever makes the next send fail at once; nothing else walks
    // it, so a woken sender's retry finds room unless another took it (vote
    // M66: Plan 9's Queue keeps its writers on their own Rendez).
    // The caller unregisters `pw` before the backend is freed. MANDATORY: a sync
    // op builds its frame only after a yes, and pushes it in the same hold of
    // c->lock (ARCH 21.13), so a no that is not true makes it wait and a yes that
    // is not true ends the session. A backend that never refuses a frame says yes.
    // Called under the 9P client's c->lock, so it must not
    // sleep and may take only locks ordered after it (as recv_ready).
    bool (*send_ready)(void *ctx, size_t need, struct poll_waiter *pw);

    // Hang up the client->server direction of a session that has died
    // (ARCH 21.10, "A death hangs up"): the server reads EOF once it has
    // drained what was sent. NULL-permitted. Called under the 9P client's
    // c->lock, so it must not sleep and may take only locks ordered after
    // it. Idempotent and reference-neutral: recv and close still work.
    void (*hangup)(void *ctx);

    // Whether an op sent now is lost: the backend is torn or closed, or nobody
    // is left to read it or to answer. For a client about to answer from what it
    // holds, without a send that would find out. NULL-permitted: a backend that
    // cannot say reads as gone. Called under the 9P client's c->lock, so it
    // must not sleep and may take only locks ordered after it.
    bool (*gone)(void *ctx);

    // The instant (timer_now_ns) at which the backend's blocking recv gives
    // up, 0 for none. NULL-permitted: no deadline. While the session is not
    // yet OPEN, the Tattach's wait for room ends there too, so a
    // server that answers Tversion before it reads its requests and then goes
    // quiet cannot hold the handshake past the deadline its recv already has
    // (vote M70). Called under the 9P client's c->lock, so it must not sleep
    // or take a lock.
    u64 (*deadline)(void *ctx);

    // Whether bytes stand in the backend that a server has waited in vain to
    // have read: true from the end of its grace over a full backend until the
    // last byte is read or the backend hangs up, also after the server's own
    // write has ended. The reader relies on the false: nothing is left to
    // read, and it lets the session go. NULL-permitted: the backend cannot
    // say. Called under the session registry's lock, so it must not sleep or
    // take a lock.
    bool (*server_starved)(void *ctx);

    // Opaque pointer the backend uses for its state (e.g., a pointer
    // to a `struct p9_loopback`).
    void *ctx;
};

// =============================================================================
// Transport struct. Caller-allocated.
// =============================================================================

#define P9_TRANSPORT_MAGIC  0x50395452u   // "P9TR" little-endian

struct p9_transport {
    u32                      magic;
    enum p9_transport_state  state;
    struct p9_transport_ops  ops;
    u8                      *recv_buf;     // caller-provided
    size_t                   recv_cap;     // bytes
    size_t                   last_recv_len;// length of the most recent recv'd frame
    // Diagnostics.
    u32                      total_sent;
    u32                      total_recvd;
    u32                      total_errors;
};

// =============================================================================
// Lifecycle.
// =============================================================================

// Initialize a transport. `ops` is the backend vtable. `recv_buf` /
// `recv_cap` is the caller-allocated frame buffer (sized to msize).
// Returns 0 on success, -1 on arg violation. Transitions to OPEN.
int  p9_transport_init(struct p9_transport *t,
                        struct p9_transport_ops ops,
                        u8 *recv_buf, size_t recv_cap);

// Tear down: clobbers magic, transitions to CLOSED. Does NOT call the
// backend's close (use p9_transport_close for graceful shutdown).
void p9_transport_destroy(struct p9_transport *t);

// Graceful close: calls ops->close, then transitions to CLOSED.
int  p9_transport_close(struct p9_transport *t);

// =============================================================================
// I/O.
// =============================================================================

// Transient send back-pressure (#349). A backend whose outbound buffer is
// momentarily full but ALIVE returns this from ops.send, and p9_transport_send
// propagates it -- distinct from a genuine break (<0) and from success (0). A sync
// op has asked for room before it built its frame (ARCH 21.13), so it meets this
// only where a stranger writes into the ring; an async submit and a dying op's
// Tflush do not ask, and take the frame back. The SrvConn c2s ring and a pipe
// produce it (a full ring under #841 pipelining). The value
// is outside {0, -1, any byte count} so no backend collides with it.
#define P9_TRANSPORT_EAGAIN  (-11)

// The peer is gone: a send the backend refused because the other end closed (a
// torn /srv connection, a pipe with no reader). Final, as -1 is; it only names
// the reason. The same event reaches the reader as an EOF, and which of the two
// the client meets first is a race, so both must say the same thing (I-29).
#define P9_TRANSPORT_HUNGUP  (-32)

// Send one complete framed Tmsg. `msg` is the bytes the session module
// produced. `len` is the total frame length (including the 7-byte
// header; equals header.size). Returns 0 on success, -1 on error
// (validates frame consistency before calling the backend; transitions
// to ERROR on backend failure), P9_TRANSPORT_HUNGUP when that failure is the
// peer's going, or P9_TRANSPORT_EAGAIN on transient all-or-nothing
// back-pressure (the whole frame did not fit; retryable).
int  p9_transport_send(struct p9_transport *t,
                        const u8 *msg, size_t len);

#ifdef KERNEL_TESTS
// Receive one complete framed Rmsg into t->recv_buf. Returns the
// frame length on success (also stored in t->last_recv_len), -1 on
// error (truncation, frame > recv_cap, backend failure). Transitions
// to ERROR on backend failure.
int  p9_transport_recv(struct p9_transport *t);
#endif // KERNEL_TESTS

// The backend's recv_ready. A CLOSED transport is ready: its next recv fails
// at once. Touches no state machine, so the frame-aware reader that bypasses
// p9_transport_recv's ERROR latch may use it.
bool p9_transport_recv_ready(struct p9_transport *t, struct poll_waiter *pw);

// The backend's send_ready. A CLOSED transport is ready: its next send fails at
// once.
bool p9_transport_send_ready(struct p9_transport *t, size_t need,
                             struct poll_waiter *pw);

// The backend's server_starved, false when it has none.
bool p9_transport_server_starved(const struct p9_transport *t);

// The backend's hangup, unless the transport is CLOSED: a closed backend has
// already let go of what it would hang up. p9_client_close closes under the
// same c->lock the hangup runs under, so the two never overlap.
void p9_transport_hangup(struct p9_transport *t);

// The backend's gone. True as well of one that has no such hook, and of a
// transport that is not OPEN, whose next send is refused here.
bool p9_transport_gone(struct p9_transport *t);

// The backend's deadline, or 0 when it has none or the transport is CLOSED (a
// closed transport's next send fails at once, so nothing waits on it).
u64  p9_transport_deadline(struct p9_transport *t);

#ifdef KERNEL_TESTS
// Convenience: send a request, then receive the response. Equivalent
// to p9_transport_send + p9_transport_recv. Returns the response
// length on success, -1 on error. The response bytes are in
// t->recv_buf[0..return_value).
int  p9_transport_round_trip(struct p9_transport *t,
                              const u8 *request, size_t request_len);
#endif // KERNEL_TESTS

// Compose with session: take a built Tmsg + run send + recv + session
// dispatch in one call. The session must have already produced
// `request_msg` via one of its send_* functions. After the round trip,
// the session's dispatch_rmsg is called on the received bytes; the
// result is surfaced in `out`. Returns 0 on success, -1 on error.
int  p9_transport_exchange(struct p9_transport *t,
                            struct p9_session *s,
                            const u8 *request_msg, size_t request_len,
                            struct p9_dispatch_result *out);

// =============================================================================
// Query helpers.
// =============================================================================

#ifdef KERNEL_TESTS
bool   p9_transport_is_open(const struct p9_transport *t);
size_t p9_transport_last_recv_len(const struct p9_transport *t);
#endif // KERNEL_TESTS

// Private-service progress (ASYNC-SERVICE-LIFECYCLE, AS-1). These callbacks
// MUST NOT sleep. They return a positive partial byte count, EAGAIN (-11) for
// no progress, zero for EOF, or another negative value for a terminal error. A
// send answers P9_TRANSPORT_HUNGUP when the peer is gone.
// abort tears down both directions locally; it does not release storage, wait
// for a peer, or send Tclunk/Tflush. The existing blocking vtable is unchanged.
struct p9_transport_try_ops {
    int (*send)(void *ctx, const u8 *buf, size_t len);
    int (*recv)(void *ctx, u8 *buf, size_t cap);
    void (*abort)(void *ctx);
    void *ctx;
};

// One exclusive driver, serialized with cancellation by the enclosing client
// lock. No internal locks or allocations. Caller owns/pins transport, buffers
// and backend until its actual local retirement. Queued TX bytes are immutable
// kernel storage borrowed through send completion/abort, never a user pointer.
struct p9_transport_progress {
    struct p9_transport *transport;
    struct p9_transport_try_ops ops;
    const u8 *tx;
    size_t tx_len, tx_sent;
    size_t rx_have, rx_goal, frame_limit;
    bool aborted;
    bool bytes_sent;  // sticky: cancellation cannot promise remote rollback
    bool peer_gone;   // a send was refused; what the peer had sent is still to be read
    bool hungup;      // the stream ended between two frames: why the cursor is terminal
};

// On a fresh unused OPEN transport, enter exclusive PROGRESS mode; existing
// blocking send/recv then refuse it. Never bind two progress cursors to one
// transport. Failure leaves it unchanged. frame_limit is the proposed msize.
int p9_transport_progress_init(struct p9_transport_progress *p,
                              struct p9_transport *t,
                              struct p9_transport_try_ops ops,
                              size_t frame_limit);
#ifdef KERNEL_TESTS
// Negotiation may shrink the limit only at a TX/RX frame boundary.
int p9_transport_progress_limit(struct p9_transport_progress *p, size_t limit);
#endif // KERNEL_TESTS
// Queue one complete encoded frame, no I/O. Refuses while another TX is queued.
int p9_transport_progress_queue(struct p9_transport_progress *p,
                               const u8 *msg, size_t len);
// Each call invokes at most ONE backend callback, copying at most frame_limit
// bytes. send: 0 pending, 1 complete, -1 terminal/invalid. recv: 0 pending,
// >=7 complete frame in transport.recv_buf, -1 terminal/invalid, and
// P9_TRANSPORT_HUNGUP, terminal too, when the peer hung up between two frames. A
// complete RX buffer is borrowed until the next recv call. EAGAIN preserves both
// cursors. A send that the peer's going refused is P9_TRANSPORT_HUNGUP and not
// terminal: only the reader knows whether the stream ended cleanly, and what the
// peer sent before it went is the caller's.
int p9_transport_progress_send(struct p9_transport_progress *p);
int p9_transport_progress_recv(struct p9_transport_progress *p);
// Idempotent terminal latch; no future I/O, no freeing of caller storage.
void p9_transport_progress_abort(struct p9_transport_progress *p);

// Resumable native-root handshake over the same session codec/dispatcher.
// Caller has already captured the actual principal and SrvConn peer identity.
// Native roots use empty uname/aname, like devsrv's existing attach path.
// The enclosing client lock serializes init/step/abort; no callback may sleep.
// Session, progress and immutable queued out-buffer survive until retirement.
enum p9_handshake_phase {
    P9_HS_VERSION_SEND, P9_HS_VERSION_RECV,
    P9_HS_ATTACH_SEND, P9_HS_ATTACH_RECV,
    P9_HS_READY, P9_HS_FAILED,
};
struct p9_handshake_progress {
    struct p9_session *session;
    struct p9_transport_progress *progress;
    u8 *out;
    size_t out_cap;
    u32 principal;
    u64 deadline_ns;
    enum p9_handshake_phase phase;
    enum p9_handshake_phase failed_phase;
    int reason;
};
// init queues Tversion but performs no transport I/O. Requires a fresh session
// and progress cursor. Returns 0 or -errno. deadline is absolute; zero means none.
int p9_handshake_progress_init(struct p9_handshake_progress *h,
                              struct p9_session *s,
                              struct p9_transport_progress *p,
                              u8 *out, size_t out_cap,
                              u32 principal, u64 deadline_ns);
// At most one bounded transport copy per visit, then shared session dispatch.
// 0 pending, 1 ready, -errno terminal. Deadline never resets on partial bytes.
int p9_handshake_progress_step(struct p9_handshake_progress *h, u64 now_ns);
// Local terminal teardown without Tclunk/Tflush. Original terminal reason wins.
void p9_handshake_progress_abort(struct p9_handshake_progress *h);

#endif  // THYLACINE_9P_TRANSPORT_H

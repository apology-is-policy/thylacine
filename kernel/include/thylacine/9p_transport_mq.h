// 9P multi-queue loopback transport (Loom-6c test scaffold).
//
// The single-slot `p9_loopback` (9p_transport_loopback.h) refuses a second send
// while a prior response is undrained -- it models a strict synchronous
// request/reply, so it CANNOT hold more than one 9P RPC in flight. That is fine
// for the synchronous p9_client_* API, but it makes multi-in-flight async
// dispatch (the Loom elected-reader path: submit N ops, then demux N replies)
// untestable -- the exact coverage gap the Loom audits carried since #841.
//
// This transport closes that gap. It is a byte-stream FIFO (like a real srvconn
// byte ring, NOT a single slot): every `send` synthesizes a reply (via the same
// responder type as p9_loopback) and APPENDS it to the ring; `recv` drains the
// ring front. So N async submits stage N replies, and the elected reader demuxes
// them frame by frame -- genuine multi-in-flight over a deterministic transport.
//
// Single-producer/single-consumer by construction in the deterministic tests
// (submit-all-then-drain), but every access takes `lock` so a future concurrent
// driver (the Loom-6d native multi-thread harness) can share one transport. recv
// is NON-blocking: an empty ring returns 0 (EOF) exactly like p9_loopback, so a
// deterministic test that submits N and completes N never over-pumps into EOF.

#ifndef THYLACINE_9P_TRANSPORT_MQ_H
#define THYLACINE_9P_TRANSPORT_MQ_H

#include <thylacine/9p_transport.h>
#include <thylacine/9p_transport_loopback.h>   // p9_loopback_responder
#include <thylacine/poll.h>
#include <thylacine/spinlock.h>
#include <thylacine/types.h>

#define P9_MQ_LOOPBACK_MAGIC  0x4D514C30u   // "MQL0" little-endian
#define P9_MQ_RING_CAP        8192u         // byte-ring capacity (>> N small frames)
#define P9_MQ_SCRATCH_CAP     1024u         // per-send reply synthesis scratch

struct p9_mq_loopback {
    u32                    magic;
    p9_loopback_responder  responder;   // synthesizes each reply (reused type)
    void                  *user_ctx;
    spin_lock_t            lock;        // serializes send/recv (future concurrent driver)
    bool                   closed;
    // Linear byte FIFO: send appends at `tail`, recv drains from `head`; both
    // reset to 0 when the ring fully drains (head == tail), so submit/drain cycles
    // never run off the end. A reply that would overflow [tail, CAP) fails the send.
    u8                     ring[P9_MQ_RING_CAP];
    u32                    head;        // next byte to recv
    u32                    tail;        // next free byte
    u8                     scratch[P9_MQ_SCRATCH_CAP];   // per-send synthesis
    u64                    sends;
    u64                    recvs;
    // recv_ready's hooks, walked after every reply appended and at close. An
    // empty FIFO models a real transport's blocking recv: not ready.
    struct poll_waiter_list ready_list;
    // ready_list's walk, owed past the client's lock that send and close run
    // under (poll.h); destroy awaits it.
    struct poll_deferred    ready_owed;
    // Back-pressure knob (#349 regression). A test sets it to K, through
    // p9_mq_loopback_set_eagain_budget, for a transiently-full-but-ALIVE c2s ring:
    // while it is above 0, send_ready says no and a send returns
    // P9_TRANSPORT_EAGAIN and REJECTS the frame -- no reply synthesized -- exactly
    // like a real full ring. It goes down by one with each reply read after a
    // send_ready that said no, and with each send refused, so a sender that asks
    // waits for K replies, and one that does not ask is refused K times.
    // Under `lock`, so a test thread's plain store can be lost: only a responder,
    // which runs under `lock`, stores it directly.
    u32                    eagain_budget;
    bool                   asked;       // send_ready said no since the last reply read
    u64                    refusals;    // how often it said no
    // The room list: p9_mq_loopback_make_room walks it, a server that reads its
    // requests and answers none. Room that a reply read brings is announced by the
    // reader's own progress.
    struct poll_waiter_list room_list;
    // Clobber knob (#375 regression), set through p9_mq_loopback_arm_scribble
    // (mq_recv decrements scribble_arm under `lock`). While armed, the next
    // `scribble_arm` recv calls overwrite scribble_buf[0..scribble_len) with 0x5A
    // BEFORE returning the frame -- modeling a PEER legally rebuilding the SHARED c->out_buf in the
    // exact window where a sender that waits for room has dropped c->lock (its own
    // pump's recv sits inside that window). A frame built before that window and
    // pushed after it (#375) would send the scribble; one built after it (ARCH
    // 21.13) cannot.
    u8                    *scribble_buf;
    u32                    scribble_len;
    u32                    scribble_arm;
    bool                   starved;     // atomic: its server asks for a reader (a test sets it)
};

// Initialize. `responder` is required (same contract as p9_loopback_responder:
// inspect the request, write the reply into the caller-supplied buffer, return
// its length or -1). user_ctx may be NULL.
int  p9_mq_loopback_init(struct p9_mq_loopback *mq,
                         p9_loopback_responder responder, void *user_ctx);
void p9_mq_loopback_destroy(struct p9_mq_loopback *mq);

// Build a transport_ops vtable that delegates to this transport.
struct p9_transport_ops p9_mq_loopback_ops_for(struct p9_mq_loopback *mq);

// The two knobs, under the lock. A read of a loopback that is not live dies:
// every value is one a test may arm, so none can stand for "not live".
void p9_mq_loopback_set_eagain_budget(struct p9_mq_loopback *mq, u32 n);
u32  p9_mq_loopback_eagain_budget(struct p9_mq_loopback *mq);
void p9_mq_loopback_make_room(struct p9_mq_loopback *mq);
void p9_mq_loopback_arm_scribble(struct p9_mq_loopback *mq, u8 *buf, u32 len,
                                 u32 n);
u32  p9_mq_loopback_scribble_armed(struct p9_mq_loopback *mq);

#endif  // THYLACINE_9P_TRANSPORT_MQ_H

// 9P2000.L session state machine (P5-session).
//
// Composes `kernel/9p_wire.{c,h}` (P5-wire codec) into the per-session
// tag pool + fid table + outstanding-request bookkeeping that
// `specs/9p_client.tla` describes. The spec's actions map to this
// module's send/recv functions:
//
//   Spec action                    | Symbol
//   ───────────────────────────────┼──────────────────────────────────────
//   OpenSession                    | p9_session_send_version +
//                                  | p9_session_send_attach
//                                  | (post-Rversion + Rattach dispatch)
//   CloseSession                   | p9_session_close
//   SendIO   (open / create)       | p9_session_send_lopen
//                                  | p9_session_send_lcreate
//   SendIO   (read / write)        | p9_session_send_read
//                                  | p9_session_send_write
//   SendIO   (metadata)            | p9_session_send_getattr
//                                  | p9_session_send_setattr
//                                  | p9_session_send_readdir
//                                  | p9_session_send_statfs
//                                  | p9_session_send_fsync
//   SendIO   (mutation)            | p9_session_send_symlink
//                                  | p9_session_send_mknod
//                                  | p9_session_send_rename
//                                  | p9_session_send_readlink
//                                  | p9_session_send_link
//                                  | p9_session_send_mkdir
//                                  | p9_session_send_renameat
//                                  | p9_session_send_unlinkat
//   SendWalk                       | p9_session_send_walk
//   SendClunk                      | p9_session_send_clunk
//   ReceiveOp                      | p9_session_dispatch_rmsg
//
// Invariants this module upholds (TLC-pinned per `specs/9p_client.tla`):
//
//   I-10  Per-session tag uniqueness — the allocator over the tag table
//         (ARCH 21.11) refuses to return a tag whose entry is currently
//         active.
//
//   I-11  Per-session fid identity stable across open lifetime — a
//         fid's number is its slot, handed out by the walk's reservation
//         only while FREE; SendClunk Send-time-unbinds per spec's client
//         discipline and keeps the slot reserved until the Rclunk.
//
//   OutOfOrderCorrectness — dispatch_rmsg uses tag-indexed lookup
//         (p9_session_entry), not arrival-order, to apply the state
//         mutation. The bookkeeping pairs Send with the correct
//         Receive regardless of Rmsg arrival order.
//
//   FlowControl — alloc_tag returns -1 when the op share is full
//         (P9_OPS_MAX ops in flight) or the table cannot grow. Back-
//         pressure surfaces as send-side refusal, never as silent
//         overflow; the client waits for a tag (ARCH 21.11 part 3).
//
// State machine:
//
//   INIT       — fresh session; only p9_session_send_version accepted.
//                Transitions to VERSIONED on Rversion.
//   VERSIONED  — msize negotiated; only p9_session_send_attach accepted.
//                Transitions to OPEN on Rattach (root_fid bound).
//   OPEN       — full surface available; send_walk/send_clunk OK.
//                Closing requires draining outstanding first; tries to
//                close while in-flight ops exist return -1.
//   CLOSED     — terminal; no further sends. Set by p9_session_close.
//
// Audit posture: spec-bearing. The kernel/9p_*.c surface joins the
// CLAUDE.md trigger list when this chunk lands and composes the wire
// codec. Per `specs/9p_client.tla`, bugs here are exactly the bug
// classes the spec's buggy cfgs surface (tag collision / fid after
// clunk / out-of-order match / unbounded outstanding).
//
// Concurrency: this module is NOT thread-safe internally. Callers
// must serialize externally. The wrapping `struct p9_client`
// (kernel/9p_client.c) provides the v1.0 discipline — a per-client
// spin_lock_t held across every send/dispatch sequence (R15-c F230
// close). Direct callers of p9_session_* below the client layer
// (typically test code) are responsible for their own serialization.
// This matches `stratum/docs/reference/23-9p_client.md`
// §"Concurrency model" — "One client = one connection = one fid namespace."

#ifndef THYLACINE_9P_SESSION_H
#define THYLACINE_9P_SESSION_H

#include <thylacine/9p_wire.h>
#include <thylacine/types.h>

// =============================================================================
// Sizing constants.
// =============================================================================

// The tag table (ARCH 21.11). Tags run 0..P9_TAG_LIMIT-1; NOTAG (0xFFFF)
// is Tversion's. The first P9_TAG_CHUNK entries live in the session; more
// are allocated a chunk at a time when a share is full, and kept until
// p9_session_destroy.
#define P9_TAG_CHUNK                64u
#define P9_TAG_LIMIT                0xFFFFu
#define P9_TAG_CHUNKS               ((P9_TAG_LIMIT + P9_TAG_CHUNK - 1u) / P9_TAG_CHUNK)

// The shares. An op (any T-message but Tflush) takes a tag only while fewer
// than P9_OPS_MAX ops hold one, and than half of the tags the table has; a
// Tflush takes any free tag. Flushes never outnumber ops, so a Tflush always
// finds one, whether or not there is memory for the table to grow (a
// reservation can cap tag_limit lower; the private engine that reserves one
// sends no Tflush). Async ops that may park on the server hold at most
// P9_ASYNC_MAX and a quarter of the table, so the rest of the op share stays
// open to the ops a thread waits on, a poll's snapshot among them.
#define P9_OPS_MAX                  32767u
#define P9_ASYNC_MAX                16384u
#define P9_OPS_PART                 2u
#define P9_ASYNC_PART               4u

// The fid table (ARCH 21.12 parts 3, 4 and 6). A fid's number is its slot's
// index. The table starts at one chunk and grows a chunk at a time, at a
// walk's reservation, up to P9_SESSION_FIDS_MAX: Stratum's STM_9P_MAX_FIDS,
// which tools/check-fid-cap.py compares with Stratum's header at build time.
// The last P9_FID_RESERVE slots are the TCB's (proc_resource_exempt).
#define P9_SESSION_FIDS_MAX         4096u
#define P9_FID_CHUNK                64u
#define P9_FID_CHUNKS               (P9_SESSION_FIDS_MAX / P9_FID_CHUNK)
#define P9_FID_RESERVE              256u

_Static_assert(P9_SESSION_FIDS_MAX % P9_FID_CHUNK == 0,
               "the fid table grows in whole chunks up to its cap");
_Static_assert(P9_FID_RESERVE < P9_SESSION_FIDS_MAX,
               "the reserve leaves slots for Procs that are not exempt");

// Magic for struct lifetime discipline (R9 F148 mirror — see
// `docs/reference/39-hw-handles.md` caveat #2). Clobbered on destroy.
#define P9_SESSION_MAGIC            0x50395345u   // "P9SE" little-endian

// =============================================================================
// State machine.
// =============================================================================

enum p9_session_state {
    P9_SESS_INIT      = 0,   // before Tversion
    P9_SESS_VERSIONED = 1,   // post-Rversion, pre-Rattach
    P9_SESS_OPEN      = 2,   // post-Rattach, full surface available
    P9_SESS_CLOSED    = 3,   // terminal
};

// =============================================================================
// Per-tag outstanding entry. Active iff `kind` is set; cleared at
// dispatch_rmsg time.
// =============================================================================

struct p9_outstanding {
    bool active;
    u8   kind;       // P9_TVERSION / P9_TATTACH / P9_TWALK / P9_TCLUNK /
                     // P9_TLOPEN / P9_TLCREATE / P9_TREAD / P9_TWRITE /
                     // P9_TGETATTR / P9_TSETATTR / P9_TREADDIR /
                     // P9_TSTATFS / P9_TFSYNC / P9_TLOCK / P9_TGETLOCK /
                     // P9_TSYMLINK / P9_TMKNOD / P9_TRENAME /
                     // P9_TREADLINK / P9_TLINK / P9_TMKDIR /
                     // P9_TRENAMEAT / P9_TUNLINKAT
    u32  fid;        // primary target fid; equals root_fid for version/attach
    u32  new_fid;    // walk's destination; equals fid otherwise
    u32  op_id;      // monotonic spec-side identifier (for diagnostics)
    // Tflush bookkeeping (#845). `awaiting_flush` marks an op for which a
    // Tflush is in flight -- its owner gone (#845) or, with owner_waits, still
    // waiting for the first answer (flush(5)): the tag stays active (reserved)
    // but is freed ONLY by the flush's Rflush, never by a late original reply
    // -- 9P forbids reusing oldtag until Rflush, so this is the I-10
    // reuse-race guard. `flush_oldtag` is meaningful only on a TFLUSH entry:
    // the original tag this flush cancels.
    bool awaiting_flush;
    // flush(5): the flushed op's owner still waits, so a reply that beats the
    // Rflush is honoured in full and the op may yet act on its fid: it counts
    // LIVE in any_outstanding_on_fid until that reply is applied, the Rflush
    // lands, or the owner dies. Meaningful only with awaiting_flush.
    bool owner_waits;
    // #53-audit F1: a rolled-back or flush-less abandon (the flush-EAGAIN
    // path via flush_rollback; the flush-BUILD-failure path via
    // mark_abandoned). The owner is gone but NO Tflush is in flight, so --
    // unlike awaiting_flush -- the tag is freed by its late original reply
    // (the pre-#845 ownerless reclaim) OR by session teardown (a
    // deferred-reply server that cancels a parked op without replying, the
    // task-#56 netd tail). Like awaiting_flush it is EXCLUDED from
    // any_outstanding_on_fid: the op is cancelled and will not act on its
    // fid, so it must not refuse the #294 cancel-then-close Tclunk. Its late
    // reply's only reachable fid mutation is a walk-family bind into the
    // slot the walk still holds, whose number is handed to nobody else until
    // that reply or teardown (ARCH 21.12 part 4) -- conflict-free with any
    // post-exclusion fid op (the Rattach arm also binds, but an abandoned
    // attach exists only on a private pre-publish client with no survivor to
    // dispatch it).
    bool abandoned;
    // The request's frame reached the wire: p9_session_mark_sent at every push,
    // a blocking one in its own lock hold, the private engine's and handshake's
    // at the frame's last byte. Until then no reply can answer the tag: the
    // client's demux fails closed on one, whoever sent the frame.
    bool sent;
    // FID-LIFECYCLE section 9: this op holds a fid-table slot -- a Tclunk
    // the slot of the fid its build unbound (until its reply or a take-back),
    // a walk naming a new fid the slot that fid will bind. Counted in
    // p9_session.n_reserved_slots; released by clear_outstanding, or turned
    // into a binding by slot_bind.
    bool holds_slot;
    u16  flush_oldtag;
    // The REQUESTED nwname of a TWALK or TWALKGETATTR. A reply naming more
    // components is a protocol violation: the caller's arrays are sized by this
    // count, not by P9_MAX_WALK. A TWALKGETATTR binds new_fid ONLY on a full
    // walk (nwqid == walk_nwname), as a server binds it: a shorter reply bound
    // nothing there. A TWALK binds the same way.
    u16  walk_nwname;
    // A server that ran this op changed what a client caches. If its owner goes
    // before the answer, nobody invalidates for it (larder_forget_all).
    bool mutates;
    // The tag of the Tflush in flight for this op; meaningful only with
    // awaiting_flush, so a flush is unstaged without a search.
    u16  flush_tag;
    // An async op (p9_session_mark_async): no sync waiter owns it. `parks`: its reply may
    // be long in coming, and it counts against the async share.
    bool async;
    bool parks;
    // A held slot whose frame is not yet on the wire (ARCH 21.12): set by the
    // build's reservation, cleared when the frame is on the wire
    // (p9_session_mark_sent) or the slot is released. Counted in
    // p9_session.n_unsent_slots.
    bool slot_unsent;
    // The held slot's request is for an exempt Proc (proc_resource_exempt):
    // the TCB's. Meaningful only with holds_slot. A walk at the reserve
    // boundary waits only for the others (ARCH 21.12 part 6), counted in
    // p9_session.n_reserved_nonexempt.
    bool slot_exempt;
    // A Tclunk built for a fid queued to the closer, and whether a Proc that is
    // not exempt queued it: a take-back queues the fid again.
    bool clunk_queued;
    bool clunk_queued_ne;
    // The client's registration for the op's reply (its struct p9_rpc), or
    // NULL. Set only on an active entry; cleared with the entry.
    void *owner;
};

// A chunk of the tag table: P9_TAG_CHUNK consecutive tags.
struct p9_tag_chunk {
    struct p9_outstanding e[P9_TAG_CHUNK];
    u32                   n_active;        // active entries in this chunk
    u32                   n_sync;          // entries a sync waiter owns
};

// A chunk of the fid table: the states of P9_FID_CHUNK consecutive fid
// numbers. FREE: no fid, the number may be handed out. RESERVED: an
// outstanding request holds the slot -- a walk for the fid it may bind, a
// Tclunk for the fid its build unbound -- and the number is not handed out
// until that request ends. BOUND: the server holds the fid.
enum p9_fid_state { P9_FID_FREE = 0, P9_FID_RESERVED = 1, P9_FID_BOUND = 2 };

struct p9_fid_chunk {
    u8  state[P9_FID_CHUNK];   // enum p9_fid_state
    u32 n_used;                // slots not FREE
    // Bit i: slot i's charge counts against its payer's share (a walk for a
    // Proc that is not exempt).
    u64 share;
    // The record slot i is charged to (ARCH 21.12 part 5), from the walk's
    // reservation until its Tclunk's build, its refusal, a take-back, or the
    // session's end; NULL when the slot is charged to nobody.
    void *payer[P9_FID_CHUNK];
    // The kernel's hand-overs of a BOUND slot (ARCH 21.12 part 7), cleared at
    // its Tclunk's build: `parked`, a directory fid the 9P Dev keeps for reuse;
    // `queued`, a fid queued to the closer, and `queued_ne` when the close that
    // queued it was for a Proc that is not exempt.
    u64 parked;
    u64 queued;
    u64 queued_ne;
    // A RESERVED slot kept for a walk not built yet (p9_session_hold_slot).
    u64 held;
};

// =============================================================================
// Session struct. Caller-allocated; lifetime managed by the caller.
// =============================================================================

struct p9_session {
    u32                   magic;
    enum p9_session_state state;

    // Connection parameters.
    u32                   root_fid;         // caller-supplied at init
    u32                   msize;            // proposed at init, negotiated at Rversion
    u32                   negotiated_msize; // 0 until Rversion arrives

    // What the two tables below grow by is user memory (p9_session_use_pool), and `payer`
    // who pays for it when a thread of the kernel's makes them grow; NULL is the system.
    // Borrowed from the attach's charge, which outlives the session.
    bool                  pooled;
    struct MemoryAccount *payer;

    // The fid table, indexed by fid number. fids0 is chunk 0 (the root's
    // slot is in it); fid_dir[k] is chunk k for 1 <= k < n_fid_chunks, and
    // fid_dir stays NULL until the first growth. Chunks are kept until
    // destroy. Every slot not FREE lies below n_fid_chunks * P9_FID_CHUNK.
    struct p9_fid_chunk   fids0;
    struct p9_fid_chunk **fid_dir;
    u32                   n_fid_chunks;
    // The slots the table may allocate: P9_SESSION_FIDS_MAX from init, or
    // what p9_session_reserve_fids allocated. Tests lower it to stand in for
    // a chunk allocation that fails.
    u32                   fid_alloc_limit;
    size_t                n_bound_fids;
    // Slots held by outstanding ops (p9_outstanding.holds_slot). A slot is
    // reserved by number, so a take-back or a walk's bind turns it back into
    // a bound one with no search and no capacity check.
    size_t                n_reserved_slots;
    // The reserved slots whose requests are for Procs that are not exempt.
    size_t                n_reserved_nonexempt;
    // The reserved slots whose frames are not on the wire yet: a sender
    // stopped, or back-pressured, between its build and its push. No reply is
    // owed for them until the push, and a take-back frees them with no frame.
    size_t                n_unsent_slots;
    // Slots held for walks not built yet (p9_session_hold_slot): in use, and
    // waited for by nobody, as a hold is owed no reply.
    size_t                n_held_slots;
    // The kernel's hand-overs (ARCH 21.12 part 7): fids the 9P Dev parks, fids
    // queued to the closer, and those of them a Proc that is not exempt queued.
    // park_events counts parks, so a walk can tell one made after its reclaim.
    size_t                n_parked_fids;
    size_t                n_queued_fids;
    size_t                n_queued_nonexempt;
    u64                   park_events;
    // Drops a slot's charge (fid_payer_uncharge_slot), set by the client after
    // p9_session_init. NULL: no slot is charged, and p9_session_charge_slot refuses.
    void                (*fid_uncharge)(void *payer, bool share);

    // The tag table, indexed by tag. An entry is active iff a Tmsg was
    // built under that tag and its Rmsg hasn't been dispatched yet.
    // tags0 is chunk 0, tags_own[k-1] the n_own after it (p9_session_use_pool), and
    // tag_dir[k] chunk k from there on; tag_dir stays NULL until the first one that is
    // allocated.
    struct p9_tag_chunk   tags0;
    struct p9_tag_chunk  *tags_own;
    u32                   n_own;
    struct p9_tag_chunk **tag_dir;
    u32                   n_chunks;
    u32                   n_active;         // active entries: ops + flushes
    u32                   n_flush;          // active Tflush entries
    u32                   n_async;          // active async ops that may park
    // The op share, the async share, and how many tags the table may grow
    // to: P9_OPS_MAX, P9_ASYNC_MAX and P9_TAG_LIMIT from init; a tag
    // reservation caps tag_limit at the end of the chunks the table then
    // holds, never past P9_TAG_LIMIT. Tests set them.
    u32                   ops_max;
    u32                   async_max;
    u32                   tag_limit;

    // Counters (spec's op_seq + sent_ops + completed_ops; the impl
    // keeps cardinalities + a monotonic id).
    u32                   next_op_id;
    u32                   total_sent;
    u32                   total_completed;
};

// =============================================================================
// Lifecycle.
// =============================================================================

// The session's tables grow in the user pool from now on, on the account of whoever
// makes them grow, whose limit binds it (p9_session_tag_lack): for a session with a user at
// either end. Before its first growth;
// one that has grown stays the kernel's. The tag table grows into the `n` chunks at
// `own` first, which the caller has and keeps past p9_session_destroy: so many tags the
// session has whatever memory there is. `payer`: see the field.
void p9_session_use_pool(struct p9_session *s, struct MemoryAccount *payer,
                         struct p9_tag_chunk *own, u32 n);

// Initialize a session. `root_fid` is the fid number Tattach will bind; it
// must lie in the table's first chunk (below P9_FID_CHUNK), so its slot needs
// no growth. `msize` is the client's proposal — Rversion will negotiate down
// if the server's cap is smaller. Returns 0 on success, -1 on arg violation.
int  p9_session_init(struct p9_session *s, u32 root_fid, u32 msize);

// Tear down: clears all state, frees the grown chunks, clobbers magic.
// NULL-safe.
void p9_session_destroy(struct p9_session *s);

// Close the session — requires no outstanding ops. Returns 0 on
// success, -1 if drain not complete. Transitions to CLOSED.
int  p9_session_close(struct p9_session *s);

// =============================================================================
// Send-side API. Each function:
//   - validates state machine + args,
//   - allocates a tag,
//   - calls the corresponding p9_build_T* into the caller's buffer,
//   - inserts the operation into outstanding,
//   - on SendClunk additionally Send-time-unbinds the target fid,
//   - returns total Tmsg byte length on success, -1 on any failure.
// =============================================================================

// Build a Tversion using NOTAG. `version` defaults to "9P2000.L" if
// version == NULL; otherwise caller supplies. Only valid in state INIT.
int p9_session_send_version(struct p9_session *s,
                            u8 *out, size_t cap,
                            const u8 *version, size_t version_len);

// Build a Tattach binding the session's root_fid. Only valid in state
// VERSIONED. afid is hard-coded to P9_NOFID (auth deferred).
int p9_session_send_attach(struct p9_session *s,
                           u8 *out, size_t cap,
                           const u8 *uname, size_t uname_len,
                           const u8 *aname, size_t aname_len,
                           u32 n_uname);

// Build a Twalk that clones / walks `src_fid` into a new fid, whose number
// the walk takes here: the lowest FREE slot, which it reserves, so the Rwalk
// binds it with no capacity check (ARCH 21.12 part 4). The number is stored
// in *new_fid. `exempt` says whether the Proc the walk is for is exempt
// (proc_resource_exempt). Only valid in state OPEN. Preconditions:
//   - src_fid is bound.
//   - nwname <= P9_MAX_WALK.
//   - p9_session_slot_room(s, exempt) is P9_SLOT_FREE: the caller grew the
//     table if it had to (p9_session_fid_room).
// A FREE slot is not bound, not the root, and named by no live op: a live op
// names only bound fids and its own reserved slot.
// `names` is an array of pointers (nwname elements); `name_lens` is
// the matching length array. nwname == 0 is a fid clone.
int p9_session_send_walk(struct p9_session *s,
                         u8 *out, size_t cap,
                         u32 src_fid, bool exempt, u32 *new_fid,
                         u16 nwname,
                         const u8 *const *names,
                         const size_t *name_lens);

// Build a Twalkgetattr (POUNCE, 140): send_walk's preconditions and number
// when new_fid is non-NULL; new_fid == NULL is the walk-QUERY form (P9_NOFID
// on the wire: no destination, no slot, nothing binds at dispatch). Dispatch
// binds the new fid ONLY on a full walk (nwqid == nwname) -- the correct
// partial-walk semantics the multi-name pounce requires.
int p9_session_send_walkgetattr(struct p9_session *s,
                                u8 *out, size_t cap,
                                u32 src_fid, bool exempt, u32 *new_fid,
                                u64 request_mask,
                                u16 nwname,
                                const u8 *const *names,
                                const size_t *name_lens);

// A walk's slot, taken before its Twalk can be built: mkdir names its new
// directory only once the Tmkdir is answered, and must not make it if that walk
// would find no room (ARCH 21.12 part 4). The slot is RESERVED and charged by
// p9_session_charge_slot as a walk's is, but counted apart (n_held_slots): no
// reply is owed for it, and its holder may be stopped while the server makes the
// directory, so a walk at its limit is refused beside it as beside a bound fid.
// Its number, or P9_NOFID when a walk of this class would find no slot now.
// p9_session_send_walk_held builds the walk into it; p9_session_drop_held gives
// it back, 0, or -1 for a slot not held.
u32 p9_session_hold_slot(struct p9_session *s, bool exempt);
int p9_session_drop_held(struct p9_session *s, u32 fid);
int p9_session_send_walk_held(struct p9_session *s,
                              u8 *out, size_t cap,
                              u32 src_fid, bool exempt, u32 held,
                              u16 nwname,
                              const u8 *const *names,
                              const size_t *name_lens);

// Name the payer of the slot a walk just reserved under number `fid`, which
// holds the reference p9_client's charge took: the session drops that charge
// through fid_uncharge when the slot ends without binding, at its Tclunk's
// build, and at the session's end. -1, recording nothing, with no hook, a slot
// not RESERVED, or one already charged.
int p9_session_charge_slot(struct p9_session *s, u32 fid, void *payer, bool share);

// Drop every slot's charge: the session is dead, so its server holds no fid
// and no Tclunk will be built. The slots keep their states.
void p9_session_drop_charges(struct p9_session *s);

// The kernel takes over the clunk of a BOUND fid (ARCH 21.12 part 7), and the
// slot's charge is dropped: PARK, the client's table keeps a directory fid for
// reuse, counted in park_events;
// QUEUE, the closer will send its Tclunk, queued by a close for a Proc that is
// (`exempt`) or is not exempt, which a walk at the cap or the reserve boundary
// waits for as it waits for a staged reservation; KEEP, the image cache keeps
// the file. -1, changing nothing, for the root, a slot not BOUND, one already
// queued, or one parked unless it is now queued.
enum p9_handover { P9_HANDOVER_PARK, P9_HANDOVER_QUEUE, P9_HANDOVER_KEEP };
int  p9_session_fid_handover(struct p9_session *s, u32 fid, enum p9_handover how,
                             bool exempt);
// A parked fid goes back to use. -1 unless it was parked.
int  p9_session_fid_unpark(struct p9_session *s, u32 fid);
// The closer could not send a queued fid's Tclunk. -1 unless it was queued.
int  p9_session_fid_unqueue(struct p9_session *s, u32 fid);
// Charge a BOUND slot that is charged to nobody and neither parked nor queued,
// as p9_session_charge_slot does a reserved one. -1, recording nothing, else.
int  p9_session_charge_bound(struct p9_session *s, u32 fid, void *payer, bool share);
u64    p9_session_park_events(const struct p9_session *s);
// A walk for a Proc that is not exempt finds every slot below the reserve in use
// (ARCH 21.12 part 6).
bool   p9_session_at_reserve(const struct p9_session *s, bool exempt);

// Build a Tclunk on `fid`. Only valid in state OPEN. Preconditions:
//   - fid is bound.
//   - fid is NOT the root fid (root released only at session close).
//   - No other in-flight op targets fid.
// Send-time unbinds fid (the spec's canonical client-discipline shape),
// and keeps its slot reserved until the Rclunk, so a take-back of a
// never-sent Tclunk can always re-bind it, and the number is not handed out
// until the server has let the fid go. `exempt`: whether the Proc the Tclunk
// is for is exempt (ARCH 21.12 part 6).
int p9_session_send_clunk(struct p9_session *s,
                          u8 *out, size_t cap,
                          u32 fid, bool exempt);

// Build a Tflush abandoning the in-flight request bearing `oldtag` (#845).
// Valid in state VERSIONED or OPEN. Preconditions:
//   - oldtag's entry is active and is NOT itself a Tflush.
//   - oldtag is not already awaiting a flush.
// Allocates a fresh tag for the flush -- any free tag, outside the op share
// -- marks it outstanding (kind TFLUSH, remembering oldtag), and RESERVES oldtag (`awaiting_flush`): from here
// oldtag is freed only by this flush's Rflush, never by a late original
// reply -- the 9P "oldtag not reusable until Rflush" rule, which is the
// I-10 reuse-race guard. Returns the Tflush byte length, or -1.
int p9_session_send_flush(struct p9_session *s,
                          u8 *out, size_t cap,
                          u16 oldtag);

// #52: reclaim the tag of an op whose frame never reached the wire (all-or-
// nothing send contract -> the server never saw it -> I-10-safe immediate
// reuse). No-op on an inactive or awaiting_flush tag (fail-soft).
void p9_session_abort_unsent(struct p9_session *s, u16 tag);

// Take back an op whose frame never reached the wire, so that it can be
// resubmitted or handed to the closer: free the tag as abort_unsent does,
// AND re-bind the fid a Tclunk unbound at build, since the server still
// holds it. The session is then exactly as it was before the build. The
// Tclunk's reserved slot makes the re-bind total, even after the caller
// dropped the lock to park (FID-LIFECYCLE section 9). Returns 0 when the
// op was taken back, -1 on a guard (inactive, flushed or abandoned tag) or
// a failed re-bind; the tag is freed on a failed re-bind, never left active.
int p9_session_retract_unsent(struct p9_session *s, u16 tag);

// #53: undo send_flush after its frame hit c2s back-pressure (EAGAIN): free
// the never-sent flush tag + clear the victim's awaiting_flush, restoring
// the pre-#845 ownerless reclaim. No-op unless the (victim, flush-slot)
// pair matches what send_flush staged (fail-soft).
void p9_session_flush_rollback(struct p9_session *s, u16 oldtag);

// flush(5), for an owner that still waits: undo send_flush when its frame
// never reached the wire. Frees the flush tag and clears the victim's
// awaiting_flush, leaving the victim an ordinary in-flight op whose reply
// completes it. Unlike flush_rollback it does not mark the victim abandoned,
// because its owner is still there. Fail-soft like flush_rollback.
void p9_session_flush_retract(struct p9_session *s, u16 oldtag);

// flush(5): record whether the owner of the flushed op under `oldtag` still
// waits for its answer (see owner_waits). The client sets it when it stages a
// living owner's Tflush and clears it when that owner dies in the flush wait,
// handing the op's fid to the closer. Fail-soft: only an active op with a
// flush in flight is marked.
void p9_session_flush_owner_waits(struct p9_session *s, u16 oldtag, bool waits);

// #52/#53 R2-F1: mark an owner-gone op abandoned when NO flush could even be
// staged (pool-full / build failure) -- the flush-less sibling of
// flush_rollback. Fail-soft on inactive / awaiting_flush tags.
void p9_session_mark_abandoned(struct p9_session *s, u16 tag);

// =============================================================================
// IO send-side API (P5-wire-io extension; spec's SendIO action).
//
// Preconditions shared by all four:
//   - state == OPEN
//   - fid is bound
//
// Fid-exclusivity rules:
//   - send_lopen + send_lcreate REQUIRE no other in-flight op on fid
//     (Tlopen mutates server-side fid state from "walked" to "opened";
//     Tlcreate rebinds fid to the new file; concurrent ops are undefined).
//   - send_read + send_write PERMIT concurrent in-flight ops on fid (the
//     wire passes offset explicitly, so the server is stateless wrt
//     position; client-app callers serialize logically).
//
// None of these mutate the client-side fid table — fid_bound stays true
// across all four operations + their R-message dispatch.
// =============================================================================

// Tlopen: open the file currently bound to `fid` with Linux O_* flags.
int p9_session_send_lopen(struct p9_session *s,
                          u8 *out, size_t cap,
                          u32 fid, u32 flags);

// Tlcreate: create `name` in directory `fid` and rebind fid to the new
// file. flags / mode / gid carry the standard Linux semantics.
int p9_session_send_lcreate(struct p9_session *s,
                            u8 *out, size_t cap,
                            u32 fid,
                            const u8 *name, size_t name_len,
                            u32 flags, u32 mode, u32 gid);

// Tread: read `count` bytes at `offset` from `fid`. Concurrent reads on
// the same fid with different offsets are permitted.
int p9_session_send_read(struct p9_session *s,
                         u8 *out, size_t cap,
                         u32 fid, u64 offset, u32 count);

// Twrite: write `count` bytes from `data` at `offset` to `fid`. Concurrent
// writes on the same fid are permitted.
int p9_session_send_write(struct p9_session *s,
                          u8 *out, size_t cap,
                          u32 fid, u64 offset,
                          u32 count, const u8 *data);

// =============================================================================
// Metadata-family send APIs (P5-wire-meta).
//
// Fid-exclusivity rules:
//   - send_getattr / send_statfs / send_readdir / send_fsync: read-shaped
//     (no server-side fid state mutation on the canonical fid identity).
//     Concurrent ops on same fid are permitted at the wire layer; client-
//     app callers serialize logically when needed.
//   - send_setattr: mutates server-side metadata (mode / uid / size /
//     atime / mtime). Requires no other in-flight op on fid (mutation-
//     shaped; concurrent ops are undefined behavior).
//
// None mutate the client-side fid table.
// =============================================================================

// Tgetattr: query attributes for `fid`. `request_mask` is a hint; the
// server's response carries the authoritative valid mask.
int p9_session_send_getattr(struct p9_session *s,
                            u8 *out, size_t cap,
                            u32 fid, u64 request_mask);

// Tsetattr: set attributes for `fid`. `attr->valid` says which fields are
// being set; only those are honored by the server. Fid-exclusive.
int p9_session_send_setattr(struct p9_session *s,
                            u8 *out, size_t cap,
                            u32 fid, const struct p9_setattr *attr);

// Treaddir: read `count` bytes of dirent data from `fid` at `offset`. Same
// concurrency profile as Tread (concurrent permitted; offset explicit).
int p9_session_send_readdir(struct p9_session *s,
                            u8 *out, size_t cap,
                            u32 fid, u64 offset, u32 count);

// Tstatfs: filesystem statistics for `fid`.
int p9_session_send_statfs(struct p9_session *s,
                           u8 *out, size_t cap,
                           u32 fid);

// Tfsync: barrier — block until prior writes on `fid` are durable.
// `datasync` per Linux fdatasync(2): 0 = sync data + metadata, 1 = data only.
int p9_session_send_fsync(struct p9_session *s,
                          u8 *out, size_t cap,
                          u32 fid, u32 datasync);

// Tlock / Tgetlock: a byte-range lock on `fid`, or a test for one (B-3h).
// Read-shaped for the fid table: neither changes what the fid names.
int p9_session_send_lock(struct p9_session *s, u8 *out, size_t cap,
                         u32 fid, u8 type, u32 flags, u64 start, u64 length,
                         const u8 *client, u16 client_len);
int p9_session_send_getlock(struct p9_session *s, u8 *out, size_t cap,
                            u32 fid, u8 type, u64 start, u64 length,
                            const u8 *client, u16 client_len);

// =============================================================================
// Mutation-family send APIs (P5-wire-mutation).
//
// Fid-exclusivity rules:
//   - send_rename mutates the server-side identity of `fid` (the named
//     binding moves). Requires no other in-flight op on fid (mutation-
//     exclusive, mirroring setattr from P5-wire-meta).
//   - send_symlink / send_mknod / send_link / send_mkdir / send_unlinkat /
//     send_renameat operate on dfid (parent dir) as a target slot; the
//     server serializes concurrent ops on the same dfid internally.
//     The client permits concurrent ops at the wire layer.
//   - send_readlink reads the target of a symlink fid; concurrent
//     readlinks permitted (read-shaped).
//
// None mutate the client-side fid table. (Trename mutates server-side
// path binding; the fid stays bound to the same inode at the client
// level. Trenameat doesn't touch any fid.)
// =============================================================================

// Tsymlink: create symlink `name` in directory `fid`, target `symtgt`.
int p9_session_send_symlink(struct p9_session *s,
                            u8 *out, size_t cap,
                            u32 fid,
                            const u8 *name, size_t name_len,
                            const u8 *symtgt, size_t symtgt_len,
                            u32 gid);

// Tmknod: create device-node / fifo / socket `name` in directory `dfid`.
int p9_session_send_mknod(struct p9_session *s,
                          u8 *out, size_t cap,
                          u32 dfid,
                          const u8 *name, size_t name_len,
                          u32 mode, u32 major, u32 minor, u32 gid);

// Trename: rename the file at `fid` to `name` in directory `dfid`.
// Fid-exclusive on `fid` (server-side identity mutation).
int p9_session_send_rename(struct p9_session *s,
                           u8 *out, size_t cap,
                           u32 fid, u32 dfid,
                           const u8 *name, size_t name_len);

// Treadlink: read the symlink target of `fid`.
int p9_session_send_readlink(struct p9_session *s,
                             u8 *out, size_t cap,
                             u32 fid);

// Tlink: hard-link `fid` as `name` in directory `dfid`.
int p9_session_send_link(struct p9_session *s,
                         u8 *out, size_t cap,
                         u32 dfid, u32 fid,
                         const u8 *name, size_t name_len);

// Tmkdir: create directory `name` in directory `dfid`.
int p9_session_send_mkdir(struct p9_session *s,
                          u8 *out, size_t cap,
                          u32 dfid,
                          const u8 *name, size_t name_len,
                          u32 mode, u32 gid);

// Trenameat: pure path-based rename across directories.
int p9_session_send_renameat(struct p9_session *s,
                             u8 *out, size_t cap,
                             u32 olddirfid,
                             const u8 *oldname, size_t oldname_len,
                             u32 newdirfid,
                             const u8 *newname, size_t newname_len);

// Tunlinkat: unlink `name` from directory `dfid`. `flags` may include
// P9_UNLINK_AT_REMOVEDIR for rmdir semantics.
int p9_session_send_unlinkat(struct p9_session *s,
                             u8 *out, size_t cap,
                             u32 dfid,
                             const u8 *name, size_t name_len,
                             u32 flags);

// =============================================================================
// Weft send-side API (Weft-6; NET-THROUGHPUT.md section 6).
// =============================================================================

// Tweft: request the per-flow zero-copy ring for the flow bound to `fid`.
// Read-shaped -- returns the flow's stable share_id + ring geometry; idempotent
// on the netd side, no client-side fid-table mutation -- so concurrent ops on
// the same fid are permitted at the wire layer. Only valid in state OPEN; fid
// must be bound.
int p9_session_send_weft(struct p9_session *s,
                         u8 *out, size_t cap,
                         u32 fid);

// Tweftio (Weft-6b-2): drive `len` payload bytes at ring offset `off` for the
// flow bound to `fid`, in direction `dir` (WEFT_DIR_WRITE / WEFT_DIR_READ).
// The descriptor is already kernel-validated; netd acts on the ring in place +
// replies the moved-byte count. Only valid in state OPEN; fid must be bound.
int p9_session_send_weftio(struct p9_session *s,
                           u8 *out, size_t cap,
                           u32 fid, u32 off, u32 len, u32 dir);

// =============================================================================
// Receive-side API.
// =============================================================================

// Outcome of dispatch_rmsg. The Rmsg may be the normal R-pair (which
// applies a state mutation) OR an Rlerror (which surfaces the server-
// supplied Linux ecode without mutating fid state, except for clunk
// where the Send-time unbind already happened).
//
// Two of these lie on the deepest chains of the kernel stack: the waiting op's own,
// and the one of the reader that takes somebody else's frame below it. So the large
// parts share their room.
struct p9_dispatch_result {
    u8   kind;       // op kind that was completed (echoes the original Tmsg's type)
    u32  fid;        // primary fid of the completed op
    u32  new_fid;    // walk's destination; equals fid for non-walk
    u32  op_id;      // monotonic op-id (for diagnostics)
    bool is_error;   // TRUE iff Rmsg was Rlerror
    u32  ecode;      // valid iff is_error; Linux errno
    // The new fid this dispatch bound (a walk's), or P9_NOFID. An ownerless
    // dispatch -- a flushed or abandoned walk's late reply -- hands it to the
    // closer: the server holds it and nobody else will clunk it.
    u32            bound_new_fid;
    // Whether the walk that bound bound_new_fid was for an exempt Proc.
    bool           bound_exempt;
    u16            nwqid;          // of a walk: how many of body.qids it filled
    // `kind` says which of these a reply has filled; every byte of the others, and
    // of the padding, is 0 or that one's (a ring copies attr and statfs out whole).
    union {
        struct p9_qid    qids[P9_MAX_WALK];   // walk, walkgetattr
        struct p9_attr   attr;                // getattr: the Linux statx-shaped record
        struct p9_statfs statfs;              // statfs
    } body;
    // For attach + version, the parsed result.
    struct p9_qid  attach_qid;
    u32            version_msize;  // valid iff kind == P9_TVERSION
    u16            version_len;
    const u8      *version_ptr;    // aliases the input buffer
    // For lopen + lcreate, the parsed qid + iounit.
    struct p9_qid  open_qid;
    u32            open_iounit;
    // For read, the parsed count + zero-copy data pointer aliasing rmsg.
    u32            read_count;
    const u8      *read_data;      // aliases the input buffer; caller must
                                   // not free rmsg while consuming
    // For write, the parsed accepted count.
    u32            write_count;
    // For readdir, the parsed count + zero-copy data pointer (dirent stream
    // — consumer parses entries via p9_unpack_dirent).
    u32            readdir_count;
    const u8      *readdir_data;
    // For mutation-create ops (Tsymlink / Tmknod / Tmkdir), the qid of
    // the newly-created entry. Kept distinct from `open_qid` (which
    // surfaces Tlopen / Tlcreate's open-side qid) to avoid semantic
    // confusion at the consumer.
    struct p9_qid  created_qid;
    // For Treadlink, the parsed target string (zero-copy pointer into
    // the input rmsg buffer; caller must not free rmsg while consuming).
    const u8      *readlink_target;
    u16            readlink_target_len;
    // For Tweft, the parsed per-flow ring registration token + geometry
    // (Weft-6). Plain scalars -- no alias into rmsg, safe past the call.
    struct p9_weft_geom weft_geom;
    // For Tweftio, the count of payload bytes the consumer moved (Weft-6b-2).
    u32 weftio_count;
    // For Tlock, the server's status (P9_LOCK_*); for Tgetlock, the parsed
    // answer (plain scalars, safe past the call).
    u8                lock_status;
    struct p9_getlock getlock;
    // For Twalkgetattr (POUNCE), the per-component attr elements: nwqid
    // fixed-stride (P9_WGA_BODY_LEN) Rgetattr bodies aliasing the input
    // rmsg (frame validated by p9_parse_rwalkgetattr; the qids land in
    // `body.qids` above). The caller extracts each element via
    // p9_parse_getattr_body while rmsg stays alive (done_reply_buf).
    const u8      *wga_data;
};

// Dispatch one received Rmsg. The Rmsg's tag is looked up in the tag
// table; if the tag is in use and the type matches (or is
// Rlerror), the state mutation is applied and the op is marked
// complete. Returns 0 on success, -1 on malformed / unmatched / wrong
// type.
//
// The caller must keep `rmsg` alive until after this call returns
// (parse_str returns pointers INTO `rmsg`; *out captures them).
int p9_session_dispatch_rmsg(struct p9_session *s,
                             const u8 *rmsg, size_t len,
                             struct p9_dispatch_result *out);

// flush(5): "If a response to the flushed request is received before the
// Rflush, the client must honor the response as if it had not been flushed."
// Dispatch a reply on an awaiting_flush tag whose owner still waits: the
// state mutation is applied and *out filled exactly as dispatch_rmsg does,
// but the tag stays reserved until the flush's Rflush frees it (the I-10
// guard). A duplicate reply after this is absorbed as an ownerless late
// reply and binds nothing. Returns 0, or -1 on malformed / unmatched /
// wrong-type replies and when the tag is not awaiting a flush.
// Does a server running this kind change what a client caches? A Tlopen does when
// it truncates, which the kind cannot say (p9_session_send_lopen).
bool p9_session_kind_mutates(u8 kind);

int p9_session_dispatch_flushed_rmsg(struct p9_session *s,
                                     const u8 *rmsg, size_t len,
                                     struct p9_dispatch_result *out);

// =============================================================================
// Query helpers (read-only; used by tests + audit + caller bookkeeping).
// =============================================================================

bool   p9_session_is_open(const struct p9_session *s);   // state == OPEN
bool   p9_session_fid_bound(const struct p9_session *s, u32 fid);
size_t p9_session_inflight(const struct p9_session *s);  // outstanding count
// What a session on the user pool may take to grow a table: only what is free now (the
// caller holds a lock that others need), what the pool can reclaim, or, for the TCB, the
// reserve. A session of the system's own takes the kernel's heap for each.
enum p9_grow { P9_GROW_SPARE, P9_GROW_RECLAIM, P9_GROW_EXEMPT };
// An op would get a tag now: the op share has room, growing the table if it is
// full. A grown chunk stays, so this may allocate; a failed allocation reads as
// no free tag. The second as the first with P9_GROW_RECLAIM.
bool   p9_session_tag_room(struct p9_session *s, enum p9_grow how);
bool   p9_session_has_free_tag(struct p9_session *s);
// The op share is full for want of memory alone: an op that waits for a tag asks again
// after a while, for nothing tells it that there is memory (ARCH 21.11 part 3).
bool   p9_session_wants_memory(const struct p9_session *s);
// What a table lacks to grow by a chunk where its payer has a limit. A limit is asked under
// the accounts' lock, which is not taken under the client's (SHARED-MEMORY-ACCOUNTING 6), so
// such a table does not grow in the calls around: the caller lets its lock go, has the piece
// made, and gives it. TAG: for the op share, or (`async`) the async one. NONE also where no
// piece would help.
enum p9_lack { P9_LACK_NONE, P9_LACK_TAG_DIR, P9_LACK_TAGS, P9_LACK_FID_DIR, P9_LACK_FIDS };
enum p9_lack p9_session_tag_lack(const struct p9_session *s, bool async);
enum p9_lack p9_session_fid_lack(const struct p9_session *s, bool exempt);
// The piece, on the account of whoever calls, or NULL. No lock held.
void *p9_session_piece_alloc(const struct p9_session *s, enum p9_lack lack, enum p9_grow how);
void  p9_session_piece_free(enum p9_lack lack, void *piece);
// The table takes the piece: false, and it stays the caller's, when the table has ended or
// has grown so far in between that it has no use for it. A chunk is room; a directory is not,
// and a chunk is then lacking.
bool  p9_session_give(struct p9_session *s, enum p9_lack lack, void *piece);
// Whether a walk naming a new fid, for a Proc that is (`exempt`) or is not
// exempt, would get a slot now (ARCH 21.12). FREE: a slot is free below the
// walker's limit (the cap, or the reserve boundary for a Proc that is not
// exempt). GROW: none is free, but the table may grow a chunk below the
// limit. At the limit: OWED, a reply is owed that frees or binds a slot;
// STAGED, a request that would be owed is still off the wire, so no reply is
// until its push (or a take-back frees its slot with no frame); FULL, nothing
// to wait for -- ENFILE. At the reserve boundary only requests of Procs that
// are not exempt are waited for (part 6). NOMEM (p9_session_fid_room only):
// the table could not grow and no reply is owed -- ENOMEM.
enum p9_slot_room { P9_SLOT_FREE, P9_SLOT_GROW, P9_SLOT_OWED, P9_SLOT_STAGED,
                    P9_SLOT_FULL, P9_SLOT_NOMEM };
enum p9_slot_room p9_session_slot_room(const struct p9_session *s, bool exempt);
// As p9_session_slot_room, but GROW is resolved here: the table grows a chunk
// (a non-sleeping allocation, under the client's lock) and the answer is FREE,
// or, the chunk not had, OWED or STAGED while a reply is owed, else NOMEM. The
// reservation that follows under the same lock hold finds the slot.
enum p9_slot_room p9_session_fid_room(struct p9_session *s, bool exempt);
// Allocate the chunks `tags` tags need now and cap the table there, for an owner that
// pays for its memory up front and may not allocate later. Before the session is in
// use, no lock held. 0, or -1 if an allocation failed; destroy frees what it got.
int    p9_session_reserve_tags(struct p9_session *s, u32 tags);
// The fid table's twin of p9_session_reserve_tags: allocate the chunks `fids`
// fid slots need now and cap the table there. A walk past them is refused as
// one whose chunk could not be had (ARCH 21.12 part 3). Before the session is
// in use, no lock held. 0, or -1 if an allocation failed; destroy frees what
// it got.
int    p9_session_reserve_fids(struct p9_session *s, u32 fids);
// A Tflush would get a tag now (any free entry). False only in a reserved table.
bool   p9_session_has_flush_tag(struct p9_session *s);
// An async op would have room in the async share, growing the table as above.
bool   p9_session_async_room(struct p9_session *s, enum p9_grow how);

// =============================================================================
// The tag table, for the client (ARCH 21.11).
// =============================================================================

// The entry for `tag`, or NULL past the table's current size.
struct p9_outstanding *p9_session_entry(struct p9_session *s, u32 tag);

// The active entry at the lowest tag >= *tag, its tag stored back in *tag,
// or NULL. Chunks with nothing active are skipped, so a walk over a grown
// table costs what is in flight.
struct p9_outstanding *p9_session_next_active(struct p9_session *s, u32 *tag);

// As p9_session_next_active, over the entries a sync waiter owns (an owner on
// an entry not marked async). Chunks without one are skipped, so the walk
// costs the sync waiters, not the async ops beside them.
struct p9_outstanding *p9_session_next_sync_owned(struct p9_session *s, u32 *tag);

// The owner registered on an active tag, or NULL.
void *p9_session_owner(struct p9_session *s, u32 tag);

// The frame on an active `tag` reached the wire: from here a reply may answer
// it, and a fid slot it holds is owed that reply. True iff the slot turned owed
// (a slot waiter may now read). A no-op for an inactive or out-of-table tag
// (NOTAG among them). Under the client's lock.
bool p9_session_mark_sent(struct p9_session *s, u16 tag);

// Register `owner` on an active tag; NULL drops it. Returns false and changes
// nothing for an inactive or out-of-table tag, so an owner never outlives its
// tag.
bool  p9_session_set_owner(struct p9_session *s, u32 tag, void *owner);

// The active op under `tag` is async: nobody pumps for its reply. One that `parks`
// counts against the async share; one that the server answers at once, for a thread
// that waits, has its tag from the op share alone. Fail-soft on an inactive,
// already-async or Tflush entry.
void  p9_session_mark_async(struct p9_session *s, u16 tag, bool parks);
#ifdef KERNEL_TESTS
size_t p9_session_n_bound_fids(const struct p9_session *s);
size_t p9_session_n_parked_fids(const struct p9_session *s);
// Fids queued to the closer: all, or only those queued for Procs that are not exempt.
size_t p9_session_n_queued_fids(const struct p9_session *s, bool nonexempt);
size_t p9_session_n_reserved_slots(const struct p9_session *s);
size_t p9_session_n_unsent_slots(const struct p9_session *s);
size_t p9_session_n_reserved_nonexempt(const struct p9_session *s);
size_t p9_session_n_held_slots(const struct p9_session *s);
// The slots the table has allocated (whole chunks).
u32    p9_session_fid_slots(const struct p9_session *s);
// Bind FREE slots, lowest first, growing the table as a walk would, until
// the slots in use reach `used`: a table filled by walks, for a test that is
// not about those walks (no server holds these fids). Returns the slots in use
// after, below `used` when the cap or fid_alloc_limit stopped it.
size_t p9_session_fill_fids_for_test(struct p9_session *s, size_t used);
// Free the bound fid `fid` (not the root) as its Rclunk would: for a table
// filled by p9_session_fill_fids_for_test. 0, or -1 if `fid` is not bound or
// is the root.
int    p9_session_free_fid_for_test(struct p9_session *s, u32 fid);
// Slot `fid`'s payer, and in *share whether its charge counts against the
// payer's share; NULL (share false) for a slot charged to nobody.
void  *p9_session_fid_payer_for_test(const struct p9_session *s, u32 fid, bool *share);
#endif // KERNEL_TESTS

#endif  // THYLACINE_9P_SESSION_H

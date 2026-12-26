// 9P client high-level API (P5-client).
//
// Consolidates the codec (P5-wire/-io/-meta/-mutation), state machine
// (P5-session), and transport (P5-transport) into a single callable
// surface. Each public method composes:
//
//   1. session.send_*  — build the Tmsg into an outbound buffer,
//                        allocate a tag, mark outstanding.
//   2. transport.exchange — write the Tmsg + read the Rmsg + dispatch
//                           through the session.
//   3. result extraction — pull the relevant fields out of the
//                          dispatch_result and surface them to the
//                          caller.
//   4. error mapping — Rlerror's Linux errno → negative return; any
//                      lower-layer failure → -EIO; bad args → -EINVAL.
//
// The caller-visible surface looks like a small filesystem RPC library.
// Callers above this layer (the future mount/Dev/syscall integration)
// no longer need to know about tag allocation, frame framing, or the
// outstanding-request table.
//
// Layering:
//
//   syscall / mount / Dev      ← future caller of this layer
//      │
//   p9_client  (this header)
//      │
//   p9_session  (state machine)   p9_transport  (byte pipe)
//      │                              │
//   p9_wire     (codec)           {loopback, Spoor-over-Unix-socket, ...}
//
// Concurrency: thread-safe at the public p9_client_* API surface. Each
// public op acquires `c->lock` (a spin_lock_t) for the entire duration
// of build + transport-exchange + dispatch + bookkeeping, then releases
// it. Cross-Proc sharing of a single client (typically via inherited
// dev9p Spoors after SYS_SPAWN_WITH_FDS) is correct under SMP. The lock
// also covers the session's fid table, where a walk takes its number. Direct callers
// of `kernel/9p_session.c` p9_session_* functions are responsible for
// their own serialization — those are below the client's locked surface
// and are typically only invoked by test code. R15-c F230 close.
//
// Buffer ownership:
//
//   - Each `struct p9_client` embeds its session + transport inline.
//     Cumulative size ≈ 4 KiB (dominated by the session's fid +
//     outstanding tables).
//   - The transport's recv buffer is caller-provided at init time.
//   - The outbound buffer for each Tmsg is INLINE in the client
//     (`out_buf[P9_CLIENT_OUT_BUF_MAX]`); sized to comfortably hold
//     any Tmsg shape up to one msize-bounded Twrite. The default 32 KiB
//     (Weft-0) holds a full /net SrvConn Twrite frame (SRVCONN_MSIZE);
//     Stratum / corvus sessions use only a prefix.

#ifndef THYLACINE_9P_CLIENT_H
#define THYLACINE_9P_CLIENT_H

#include <thylacine/9p_session.h>
#include <thylacine/fid_payer.h>
#include <thylacine/9p_transport.h>
#include <thylacine/9p_wire.h>
#include <thylacine/larder.h>

// G2 (term-4): the dir-fid cache table (the policy lives in dev9p.c; the
// struct lives here because it is per-session state embedded in p9_client,
// like the Larder). 64 parked fids bounds the server-side fid-table residency;
// round-robin eviction (a consume REMOVES its entry, so entries do not age --
// eviction only fires when 64 distinct dirs are parked between consumes).
#define P9_DIRFID_ENTRIES 64u
struct p9_dirfid_ent {
    u64  qid_path;
    u64  epoch;    // the Larder epoch it was parked at: a forget outdates it
    u32  fid;
    bool valid;
};
struct p9_dirfid_cache {          // every field under the client's lock
    struct p9_dirfid_ent e[P9_DIRFID_ENTRIES];
    u32                  hand;    // round-robin eviction cursor
    // Diagnostics (the T4-G A/B counters; not load-bearing).
    u64 takes;          // bind-form resolves served a parked fid (0-RT walks)
    u64 donates;        // unopened dir fids parked at close (clunks elided)
    u64 dedup_clunks;   // donate found the qid already parked -> incoming clunked
    u64 evict_clunks;   // donate evicted a victim -> victim clunked
    u64 drops;          // reuse-hazard drops (create/rmdir/rename-replace)
    u64 reclaims;       // parked fids clunked for a walk at its limit (ARCH 21.12 part 7)
};
#include <thylacine/poll.h>
#include <thylacine/rendez.h>
#include <thylacine/spinlock.h>
#include <thylacine/types.h>

// INLINE outbound Tmsg buffer capacity -- the DEFAULT msize class. Must
// hold one whole Tmsg frame (<= the session's negotiated msize) for a
// default (32 KiB) session; a session initialized with a LARGER msize
// (CF-3 B: a DMSRVBULK service negotiates SRVCONN_BULK_MSIZE = 128 KiB)
// spills to a heap out_buf sized to that msize at p9_client_init, so the
// frame-build bound always matches the proposal. Static test clients +
// every default session stay on the inline tier (no allocation); the
// heap tier degrades BACK to inline on OOM (writes then clamp shorter --
// a short op, never a failed init; the CF-3 A degrade discipline).
#define P9_CLIENT_OUT_BUF_MAX  (32u * 1024u)

#define P9_CLIENT_MAGIC        0x50394354u   // "P9CT" little-endian

struct p9_rpc;   // forward (the completion callback takes one)

// Pluggable completion front-end (Loom §8.4 / I-29). `on_complete == NULL` is
// the synchronous WAKE_RENDEZ path: the submitter sleeps on `rendez` and the
// reader applies the reply into its result + wakes it. `on_complete != NULL` is
// the asynchronous POST_CQE (Loom) path: there is NO blocked submitter, so the
// engine invokes `on_complete` directly when the op reaches a terminal state.
//   `status` is the MAPPED result code: 0 on success, -errno on error -- an
//            Rlerror reply (the reply WAS demuxed) OR a terminal transport /
//            submit failure both surface here.
//   `dr`     is the parsed dispatch result when a reply was demuxed (it aliases
//            the transport recv buffer + is valid ONLY for the callback's
//            duration -- extract op-specific payloads, e.g. a read count,
//            synchronously). It is NULL on the terminal-failure paths (session
//            dead / submit error), where `status` alone is the result.
// A no-payload op (clunk, fsync, ...) posts `status` verbatim; a payload op
// (read, walk, ...) reads its count from `dr` when status == 0 (Loom-3). The
// callback maps the result to a CQE and posts it (loom_post_cqe).
//
// CONTRACT -- the callback runs UNDER c->lock (it is invoked from
// demux_frame_locked AND from client_mark_dead_locked, both lock-held), so it
// MUST NOT sleep and MUST NOT re-enter the p9_client_* API. Posting a CQE
// (the ring's lock, and under it the wait-list's, for a walk that is owed
// until c->lock is dropped) and kfree are fine; dropping a Loom ref
// (loom_unref may free -> spoor_clunk may sleep) is NOT -- a production async
// op defers that to an outside-the-lock pass (Loom-3, where SYS_LOOM_ENTER's
// quiesce-before-free keeps the op from ever holding the Loom's last ref).
typedef void (*p9_rpc_complete_fn)(struct p9_rpc *rpc, int status,
                                   struct p9_dispatch_result *dr);

// One in-flight steady-state op (ARCH §21.3 "Request" / §21.10). For a SYNC op
// the submitter allocates a p9_rpc on its OWN stack, registers it on its tag's
// session entry (p9_session_set_owner) under c->lock, and blocks on its own `rendez` until the
// elected reader has applied the matching reply into `out` and `into` and sets
// `done`. SINGLE-WAITER: exactly one thread (the submitter) ever sleeps on
// `rendez` -- the struct Rendez single-waiter convention holds because each rpc
// has its own. The flags are mutated only under c->lock, and every mutation is
// followed by wakeup(&rpc->rendez) (the I-9 register-then-observe discipline;
// rpc_wait_cond reads ONLY these flags, never cross-lock client state).
//
// An ASYNC op (Loom, `on_complete != NULL`) is instead embedded in a
// heap-allocated container the caller owns; it has no submitter, never sleeps
// on `rendez`, and leaves `out` and `into` empty (the engine dispatches from the
// transport recv buffer at demux + hands the result to `on_complete`).

// Where the variable part of a sync op's reply goes. The reader puts it there as it
// applies the reply, for the next frame overwrites the transport's buffer; so an op
// that waits holds no memory for its answer. All of it is the submitter's own kernel
// memory, and the submitter drops its registration before it returns.
struct p9_reply_into {
    void *to;    // a read's, readdir's or readlink's bytes; a walk-getattr's struct p9_attr
    u32   cap;   // how many of them there is room for
};

struct p9_rpc {
    u16            tag;        // 9P tag (0..P9_TAG_LIMIT-1)
    bool           done;       // reply read and applied
    bool           dead;       // session torn down under me -> -P9_E_IO
    bool           be_reader;  // a departing reader handed me the reader role
    bool           sending;    // registered, but still getting a frame onto the
                               // wire (the #349 send park, a flush's staging):
                               // the reader-role handoff skips me
    struct Rendez  rendez;     // SYNC: the submitter sleeps here; reader wakes it
    p9_rpc_complete_fn on_complete;  // NULL = sync WAKE_RENDEZ; set = async POST_CQE
    // 8c-3 (#89), sync only, under c->lock: my thread is parked for a stop in
    // client_debug_stop_park, which sets this before it drops the lock and
    // clears it on return. The reader-role handoff skips me. The Proc's stop
    // flags cannot stand in for it: a resume and a re-stop flip them while the
    // thread never runs (DEBUG-FS-DESIGN 5c.6).
    bool           stop_parked;
    // flush(5), sync only; all under c->lock. `noted`: a caught note already
    // interrupted this op and stays pending until the EL0-return tail, so any
    // later wait for it is killable only. `flushing`: its Tflush is on the
    // wire, so a reply that beats the Rflush is honoured with its tag reserved
    // until that Rflush, and an Rflush that comes first sets `flushed`: the
    // server cancelled the op.
    bool           noted;
    bool           flushing;
    bool           flushed;
    // Sync only, under c->lock: the reader that reads my reply applies it into
    // `out` and `into` at once and records `apply_rc` (ARCH 21.11 part 4), so my
    // tag is free when the reply is read, not when I next run.
    int            apply_rc;
    struct p9_dispatch_result *out;
    struct p9_reply_into       into;
    // The caller may not wait for the server (a clunk from a thread no kill
    // reaches): where it would wait for a free tag or for room in the
    // request ring, it is refused with nothing on the wire instead. On an async
    // submit: the submitter holds a lock others need, so the table grows out of
    // what memory is free now (p9_client_async_prepare before that lock).
    bool           no_wait;
    // An async op that the server answers at once and a thread waits for (a poll's
    // snapshot): it has a tag of the op share, as a sync op has, and requests parked
    // on the server cannot hold them all.
    bool           awaited;
    bool           no_mem;     // never sent for want of memory for its frame
    // The caller may send this only if no stop of its Proc has come since it cleared
    // its thread's job_continued: one that finds it unsent takes it back, and
    // `stopped` says so.
    bool           stop_ends;
    bool           stopped;
};

// Receives a fid the server holds and nobody owns. Called under c->lock, so it
// must not sleep. Returns 0 when it took the fid, -1 when the fid stays bound.
// `exempt`: whether the walk that bound it was for an exempt Proc, the class
// its Tclunk's reservation carries (ARCH 21.12 part 6).
typedef int (*p9_orphan_sink_fn)(void *arg, u32 fid, bool exempt);

// Gives back the kernel's fids on this client's session (ARCH 21.12 part 7): its
// parked directory fids, then the idle images whose file is on it, each one's
// Tclunk sent for a Proc that is (`exempt`) or is not exempt -- the walk's class.
// Called with c->lock NOT held, by a walk about to wait or be refused; it may
// sleep. Returns how many fids it gave back.
typedef int (*p9_reclaim_fn)(void *arg, bool exempt);

// A fan-in waiter's hook on one client (LOOM.md 8.6): on the role-waiter list
// while another thread holds the role, else on the transport's readiness list,
// never both. The holder reads what arrives, and one that leaves over a frame
// already arrived walks only the role list (loom_role.tla).
enum p9_hook_place { P9_HOOK_NONE = 0, P9_HOOK_ROLE = 1, P9_HOOK_READY = 2 };
struct p9_reader_hook {
    struct poll_waiter pw;      // poll_waiter_init()ed onto the waiter's Rendez
    u8                 place;   // enum p9_hook_place
};

struct p9_attached;

// Exclusive native service progress. The enclosing scope owns this storage and
// backend until client destruction, and never exports the client as a Spoor.
struct p9_client_progress {
    struct p9_transport_progress io;
    struct p9_handshake_progress handshake;
    struct p9_rpc *sending;
    bool rx_next;
};

// Lost write-behind runs (LARDER-DESIGN 12.6, votes M27, M30a): one record per
// file, for the next fsync of each open not yet told, as Linux's errseq. dev9p
// keeps the policy; this is only the table. The lock is a leaf: nothing is taken
// under it (dev9p takes it under an open's wb_lock at a refusal).
#define P9_WB_LOSS_MAX 16u
struct p9_wb_loss {
    u64  path;
    u64  gen;      // the file's generation, when has_gen (vote M31)
    bool has_gen;
    u64  seq;      // 0: a free slot
    int  err;      // positive errno
    bool seen;     // some open has been told
};
struct p9_wb_losses {
    spin_lock_t       lock;
    u64               seq;     // the last sequence handed out; 0 until a loss
    struct p9_wb_loss rec[P9_WB_LOSS_MAX];
};

// The chunks a client's tag table grows into before it asks for memory (ARCH 21.11
// part 1). They cost nothing: the struct's block has this much room to spare.
#define P9_CLIENT_TAG_CHUNKS  3u

struct p9_client {
    u32                  magic;
    // Per-client lock. Protects the session's tag table (with each tag's
    // registered rpc), the session's fid table, out_buf,
    // total_ops/total_errors, and reader_active / dead. Held across build + send + dispatch, but DROPPED
    // across the blocking reader recv and the per-rpc sleep (ARCH §21.10 --
    // the #841 elected-reader restoration; never held across a blocking wait).
    spin_lock_t          lock;
    struct p9_session    session;
    struct p9_tag_chunk  tags_own[P9_CLIENT_TAG_CHUNKS];
    struct p9_transport  transport;
    struct p9_client_progress *progress; // NULL legacy; immutable after private bind
    // Shared outbound Tmsg buffer. Used only under c->lock during the
    // build+send of one op (serialized), so the elected-reader pipeline can
    // share it across ops without per-op allocation. NOTE (#375): on c2s
    // back-pressure the send returns EAGAIN with NOTHING on the ring, and
    // client_send_flow drops c->lock to pump/park -- so out_buf content is
    // UNDEFINED across any lock drop (a peer may rebuild it). client_send_flow
    // therefore SPILLS the frame to a private buffer at the first EAGAIN and
    // retries from the spill; no path may re-read out_buf after
    // client_pump_or_park_locked has run (the sole exception is the NOTAG
    // handshake exchange -- private client by construction, #360).
    //
    // Two-tier (CF-3 B): `out_buf` points at `out_buf_inline` for a
    // default-msize session (<= P9_CLIENT_OUT_BUF_MAX; every static test
    // client and small-frame service), or at a kmalloc'd `msize`-byte
    // buffer for a bulk session (freed at destroy). `out_buf_cap` is the
    // usable size -- EVERY frame build passes it as the cap (never
    // sizeof), and the CF-3 A write clamp min(msize, out_buf_cap) keeps
    // the two tiers correct by construction.
    u8                   out_buf_inline[P9_CLIENT_OUT_BUF_MAX];
    u8                  *out_buf;
    u32                  out_buf_cap;
    bool                 out_buf_owned; // only legacy allocated bulk storage is freed here
    // Pipeline state (ARCH §21.10). The rpc registered on a tag's session
    // entry (its `owner`) is the submitter's p9_rpc for the op holding the
    // tag, or NULL (no submitter waits: an async clunk, or an op whose owner
    // died + unwound, its tag left active for stray-reply reclaim).
    // reader_active is the single-reader election flag; dead latches on
    // transport EOF/error (every op then returns -P9_E_IO). All under c->lock.
    bool                 reader_active;
    bool                 dead;
    // Why, set by the death that set `dead`: the server's end is gone, not a
    // broken transport. Every async op the death ends, and every one submitted
    // after it, completes with this reason (I-29).
    bool                 devgone;
    // Bytes of the frame being read already in transport.recv_buf. They stay
    // across readers: a pump that finds the rest not yet sent returns and the
    // next reader resumes (LOOM.md 8.6). Written only by the role holder.
    u32                  rx_got;
    // #210 loss discriminator (all under c->lock; demux_frame_locked is the
    // sole mutation site). frames_rx counts every steady-state frame that
    // reached the demux; owned/orphan split it by whether the tag had an
    // owner registered; wakes counts sync-owner wakeups actually issued.
    // Read by /ctl/9p-sessions via p9_client_ctl_snapshot. A bumped
    // demux_orphan with a parked submitter is the misdemux/tag arm; an
    // advanced demux_owned with the submitter still parked is the
    // lost-wake arm (I-9).
    //
    // orphan_clunk / orphan_flush / orphan_late are the LEGITIMATE TWINS
    // split out (the #214-F1 lesson: ask what else increments a pathology
    // counter). p9_client_clunk_async is fire-and-forget — it never
    // registers an owner, so every async Rclunk arrives ownerless by
    // design (constant FID-LIFECYCLE background). The #845 abandon path
    // sends its Tflush ownerless, so every abandon's Rflush lands here by
    // design (death-driven). An abandoned op's LATE ORIGINAL reply is the
    // third: its tag is still active + awaiting_flush (or, when no Tflush
    // could go out, `abandoned`) in the session table, which the demux
    // checks to classify it. With all three split,
    // demux_orphan == 0 holds on every healthy boot INCLUDING death
    // flows — a nonzero value is a frame NO living mechanism accounts
    // for (misroute / tag corruption / genuine loss surfacing).
    u64                  frames_rx;
    u64                  demux_owned;
    u64                  demux_orphan;
    u64                  demux_orphan_clunk;
    u64                  demux_orphan_flush;
    u64                  demux_orphan_late;
    u64                  demux_wakes;
    // flush(5), after a caught note interrupted a sync op: the flush waits that
    // ended with the original reply honoured, and those the Rflush cancelled.
    u64                  flush_honoured;
    u64                  flush_cancelled;
    // FID-LIFECYCLE section 9: where an ownerless dispatch sends a fid the
    // server holds and nobody owns -- a flushed or abandoned walk's late
    // reply binds one. Set once by the attach path before the root Spoor
    // publishes, like `cape`; NULL on a test client, whose orphans stay bound
    // and are counted in orphan_kept. Under c->lock.
    p9_orphan_sink_fn    orphan_sink;
    void                *orphan_sink_arg;
    u64                  orphan_handed;
    u64                  orphan_kept;
    // ARCH 21.12 part 7: the attach path's reclaim, set with the orphan sink;
    // NULL on a session nothing parks on. One pass runs at a time:
    // `reclaiming`, from the unlock that starts it to the lock that ends it.
    // reclaims counts the passes begun, so it numbers the one that runs;
    // reclaim_gave is the number of the last one that gave a fid back (at the
    // reserve boundary a walk needs one begun since it asked, its own or another
    // walk's: part 6), and reclaim_parks is park_events as it stood when the last
    // one that has ended began. Under c->lock.
    p9_reclaim_fn        reclaim;
    void                *reclaim_arg;
    u64                  reclaim_gave;
    bool                 reclaiming;
    u64                  reclaims;
    u64                  reclaim_parks;
    // #349 send flow control. A send whose c2s ring is transiently FULL (under
    // #841 pipelining + concurrent large frames) is back-pressure, NOT a death:
    // the sender waits, then retries from its spill (client_send_flow). What
    // frees c2s is the server's read of a request, not its reply (vote M65): a
    // server may read requests and hold their replies. So the sender waits for
    // whichever comes first, reader progress or room for its frame. A reader
    // bumps send_progress + (iff send_waiters) wakes the parked senders on each
    // demux and on reader departure; room is announced on the transport's room
    // list (p9_transport send_ready), which only the server's drains of c2s and
    // a teardown walk (vote M66). send_progress, send_waiters and send_parks are
    // under c->lock; a parked sender's cond reads send_progress and its room
    // hook's flag under ITS OWN rendez lock -- the poll() register-then-observe
    // pattern (I-9, no lost wake; poll.tla).
    //
    // MULTI-WAITER (R2-F1): the client is shared across every Proc whose territory
    // resolves through its dev9p mount, so N senders can be back-pressured at once.
    // A single `Rendez` is single-waiter (extincts on the 2nd sleeper, rendez.h) --
    // an unprivileged SMP-reachable panic on exactly this workload (parallel writers
    // filling the shared c2s). So senders park on a `poll_waiter_list`: each holds
    // its OWN stack `Rendez` via a `poll_waiter`, and the reader wakes them all with
    // `poll_waiter_list_wake`. send_waiters is the registered-waiter count, gating
    // the wake off the hot demux path.
    struct poll_waiter_list send_waiters_list;
    u64                  send_progress;
    u32                  send_waiters;
    u64                  send_parks;    // parks ever made; send_waiters counts those listed now
    // Threads waiting for the reader role itself, not for a reply: a fan-in
    // waiter (a Loom ENTER or SQPOLL kthread, the dev9p poll kthread) whose
    // async reply sits unread while another thread holds the role (LOOM.md
    // 8.6). That holder may be a foreign sync op's reader, and the handoff
    // designates only sync ops, so a handoff that leaves the role free and
    // undesignated wakes this list, as does the session's death. The same
    // multi-waiter shape as send_waiters_list; role_waiters counts the hooks.
    // Under c->lock.
    struct poll_waiter_list role_waiters_list;
    u32                  role_waiters;
    // Both lists are walked under c->lock, so their walks are deferred past
    // it (poll.h, poll_wake_deferred). The client is their WAIT owner: no op
    // is in flight at destroy, which awaits both.
    struct poll_deferred send_owed;
    struct poll_deferred role_owed;
    // The dev9p poll kthread's fan-in entry for this client (dev9p_poll.c).
    // One kthread, so one entry per client and no cap; written by that thread
    // alone, so no lock. poll_pin is the session ref it holds across the pump
    // and the hook; poll_listed marks the client on its collect list.
    struct p9_client       *poll_next;
    struct p9_attached     *poll_pin;
    struct p9_reader_hook   poll_hook;
    bool                    poll_listed;
    bool                    poll_for_server;   // listed for its starved server alone
    // POUNCE per-session capability latch (dev9p_walk_attrs). Twalkgetattr is
    // a Stratum extension; a server that does not implement it (netd's /net,
    // any plain 9P2000.L peer) answers the first probe with Rlerror ENOSYS /
    // EOPNOTSUPP -- dev9p latches this true and every later walk_attrs on the
    // session returns the unsupported sentinel WITHOUT an RPC (the resolver
    // falls back to the per-component loop). One-way false -> true; a benign
    // one-word race (two concurrent probes both latch the same value).
    bool                 wga_unsupported;
    // L1e cacheability gate: true once this mount's server has proven it is a
    // content-versioned FS by answering a Twalkgetattr (POUNCE) successfully --
    // the v1.0 proxy for "offset-stable, content-versioned reads" (Stratum). The
    // whole Larder (attr + page) engages ONLY for a cacheable client: a stream /
    // control server (netd /net -- consuming reads, qid.version always 0) answers
    // Twalkgetattr Rlerror ENOSYS, so it never latches cacheable and is never
    // cached (a re-read of an offset would serve stale stream bytes). FAIL-SAFE:
    // default false; set only on proven support (before any read -- a file is
    // resolved via walk_attrs before it is read). One-way false -> true; a benign
    // one-word race. Accessed with __atomic (relaxed -- a monotonic optimization
    // hint; the Larder lock orders the cached data itself).
    bool                 cacheable;
    // B1 per-attach loose mode (I-38 opt-in; user-voted option B 2026-07-11,
    // docs/chase/B1-VOTE.md + the ARCH I-38 row): a cached-open whose RPC-free
    // hint FULLY hits skips the per-open forced-wire revalidation and
    // snapshots at the CACHED cvers. Set ONCE by the attach path (from the
    // validated SYS_ATTACH_9P_LOOSE flag) BEFORE the root Spoor publishes --
    // ordered by the handle publication, never flipped at runtime, so a plain
    // read is sound. Default false = strict close-to-open (I-38's default).
    bool                 loose;
    // The identity cape (IDENTITY-DESIGN 3.2, HAUL-DESIGN 4.7): every stat from
    // this session reports cape_uid:cape_gid -- the ATTACHING principal and its
    // primary group -- as the owner, with the server's mode kept, and nothing
    // identity-bearing goes to the server (the Tattach names no user, a create
    // sends P9_NOGID, chown/chgrp are refused). Stamped ONCE by the attach path
    // (p9_client_set_cape) before the root Spoor publishes -- ordered by that
    // publication like `loose`, never flipped, so plain reads are sound.
    bool                 cape;
    u32                  cape_uid;
    u32                  cape_gid;
    // LR-1 (HAUL-DESIGN 4.8): the attacher or the /srv poster declared that this
    // session's transport leaves the machine. Read (via dev9p_spoor_remote) by
    // territory_format_ns, the label, and by the resolver, which contains a
    // symlink the session serves beneath the mount it was reached through
    // (DISTRO 4.6) -- it only narrows a resolution, and nothing that checks
    // permission, caches or vouches for exec consults it. Stamped once by the
    // attach path before the root Spoor publishes, like `cape`, never flipped.
    bool                 remote;
    // The session's two ends (IDENTITY-DESIGN 9.7 M7): the principal the server
    // authenticates (a /srv conn's opener, or a caller-supplied transport's
    // attacher) and the /srv poster (PRINCIPAL_INVALID for a caller-supplied
    // transport). A create through the session is admitted only to one of them
    // (dev9p_create_admits). Stamped once by the attach path before the root
    // Spoor publishes, like `cape`, never flipped; a client never stamped holds
    // PRINCIPAL_INVALID in both and admits no create.
    u32                  client_end;
    u32                  server_end;
    // The Proc that serves the session, by its stripes: the /srv service's
    // poster, as the conn recorded it. 0 for a caller-supplied transport, whose
    // server the kernel does not know. SYS_WEFT_MAP claims only a share this
    // Proc made, or one it relays (weft_share_claim_offered). Stamped once by
    // the attach path before the root Spoor publishes, like `cape`.
    u64                  server_stripes;
    // The Larder -- the guest-side FS cache (L1c; docs/LARDER-DESIGN.md, I-38).
    // Shared by every Proc/thread resolving through this mount; protected by its
    // OWN near-leaf lock, below c->lock (a forget nests it, and nothing takes them
    // the other way: the RPCs that take c->lock run outside it). Serves the base X-check re-stat storm + fstat
    // from local metadata; own-write invalidation keeps it close-to-open coherent.
    struct larder        larder;
    // G2 (term-4): the dir-fid cache -- PARKED, walk-fresh (never-opened) server
    // fids for DIRECTORIES, keyed by qid.path (docs/FID-LIFECYCLE-DESIGN.md
    // section 4). A by-name op (unlink/rename/create-in) resolves its parent dir
    // with a bind-form walk whose ONLY wire purpose is minting the fid once the
    // Larder chain fully serves; parking the fid at close and re-issuing it at
    // the next bind-form resolve makes the repeat resolution ZERO wire ops.
    // Ownership is exclusive: a take REMOVES the entry (one Spoor per fid,
    // I-11), a put re-parks it (dedup: a second fid for a parked qid is clunked
    // by the caller). The POLICY (donate/consume/drop hooks) lives in dev9p.c;
    // p9_client_dirfid_* are only the table, each one hold of `lock` (evict and
    // dedup clunks run outside it). Fids die with the session, so destroy needs
    // no wire teardown.
    struct p9_dirfid_cache dirfid;
    // The devno dev9p gave this session's Spoors (dev9p_attach_client, before
    // the root publishes): the reclaim's key for the image cache's entries.
    u64                  spoor_devno;
    struct p9_wb_losses  wb_loss;
    // Diagnostics.
    u32                  total_ops;
    u32                  total_errors;
    u32                  unsent_resends;   // sends again of a frame that never left
};

// The session has a user at one end: what it caches and what its tables grow by is
// user memory. Before the root is published. `payer` is the attach's (p9_session_charge).
static inline void p9_client_use_pool(struct p9_client *c, struct MemoryAccount *payer) {
    larder_use_pool(&c->larder);
    p9_session_use_pool(&c->session, payer, c->tags_own, P9_CLIENT_TAG_CHUNKS);
}

// Stamp the identity cape on a client no other thread can reach yet: the
// attach path, before the root Spoor publishes.
static inline void p9_client_set_cape(struct p9_client *c, u32 uid, u32 gid) {
    c->cape_uid = uid;
    c->cape_gid = gid;
    c->cape     = true;
}

// Stamp the remote declaration, under the same rule as the cape.
static inline void p9_client_set_remote(struct p9_client *c) {
    c->remote = true;
}

// Stamp the session's two ends, under the same rule as the cape.
static inline void p9_client_set_ends(struct p9_client *c, u32 client_end,
                                      u32 server_end) {
    c->client_end = client_end;
    c->server_end = server_end;
}

// Stamp the serving Proc, under the same rule as the cape.
static inline void p9_client_set_server(struct p9_client *c, u64 stripes) {
    c->server_stripes = stripes;
}

// =============================================================================
// Lifecycle.
// =============================================================================

// Initialize a client: configures the embedded session + transport.
// `root_fid` and `msize` configure the session; `transport_ops` +
// `recv_buf` / `recv_cap` configure the transport. Returns 0 on
// success, -EINVAL on arg violation.
int  p9_client_init(struct p9_client *c,
                     u32 root_fid, u32 msize,
                     struct p9_transport_ops transport_ops,
                     u8 *recv_buf, size_t recv_cap);

// Allocation-free initialization for an exclusive owner with precharged storage.
// Both buffers must hold the proposed msize and remain disjoint from each other
// and *c, exclusively owned through destroy (including progress_abort callbacks).
// init failure leaves the caller owning both buffers; destroy never frees them.
// The client must be fresh or previously destroyed, never concurrently in use.
// This does not itself bind the private transport or grant service authority.
int p9_client_init_preallocated(struct p9_client *c, u32 root_fid, u32 msize,
                                struct p9_transport_ops transport_ops,
                                u8 *recv_buf, size_t recv_cap,
                                u8 *send_buf, u32 send_cap);

// Tear down: clobbers magic, destroys session + transport.
void p9_client_destroy(struct p9_client *c);

// Graceful close: closes the transport, then session.
int  p9_client_close(struct p9_client *c);

// =============================================================================
// #210 /ctl/9p-sessions snapshot.
// =============================================================================

// At most this many in-flight tags are reported per snapshot (the live
// table may grow to P9_TAG_LIMIT tags; a wedge holds 1-2).
#define P9_CTL_INFLIGHT_MAX 8

struct p9_client_ctl {
    u64  frames_rx, demux_owned, demux_orphan, demux_orphan_clunk,
         demux_orphan_flush, demux_orphan_late, demux_wakes;
    u32  total_ops, total_errors;
    bool reader_active, dead;
    u32  msize;                    // the one in force: what the server agreed to
    u32  send_waiters;
    u32  n_inflight;               // live tags found (may exceed the array)
    struct {
        u16  tag;
        bool done;                 // reply delivered to the submitter's buf
        bool async;                // Loom on_complete op (no parked submitter)
        u8   kind;                 // the sent T-type (the tag's session entry)
        u32  fid;                  // the op's primary target fid
    } tags[P9_CTL_INFLIGHT_MAX];
};

// Fill *out under c->lock — a consistent instant of the demux counters +
// the in-flight table. Safe on any live client; must not be called with
// c->lock already held.
void p9_client_ctl_snapshot(struct p9_client *c, struct p9_client_ctl *out);

// Whether the session's server asked for a reader and its answers are not all
// read yet (p9_transport_ops.server_starved). No lock.
bool p9_client_server_starved(const struct p9_client *c);

// =============================================================================
// Handshake.
// =============================================================================

// Drive the Tversion + Tattach handshake. After this returns 0 the
// session is OPEN and the root_fid is bound. Returns 0 on success,
// negative errno on failure. On Rlerror, returns -Rlerror.ecode (EBADF
// reads -EIO, as for every op).
int  p9_client_handshake(struct p9_client *c,
                          const u8 *uname, size_t uname_len,
                          const u8 *aname, size_t aname_len,
                          u32 n_uname);

// =============================================================================
// Path operations.
// =============================================================================

// Walk from `src_fid` to a new fid along `nwname` components. Each
// component is a (name_ptr, name_len) pair; `names` is `nwname`
// pointers, `name_lens` is `nwname` lengths. `nwname == 0` clones
// `src_fid`. The new fid's number is taken at the walk's reservation (ARCH
// 21.12 part 4); *new_fid is it when the walk bound it -- a full walk -- and
// P9_NOFID otherwise, with nothing left to clunk. The output qids array is
// filled with up to `nwname` entries; `*out_nwqid` is set to the actual count.
// The walk is for the calling thread's Proc (part 6: the reserve). Returns 0
// on success; -P9_E_NFILE with no slot for this caller and nothing to wait
// for, -P9_E_NOMEM when the table could not grow and no reply is owed.
int  p9_client_walk(struct p9_client *c,
                     u32 src_fid, u32 *new_fid,
                     u16 nwname,
                     const u8 *const *names, const size_t *name_lens,
                     u16 *out_nwqid, struct p9_qid *out_qids);

#ifdef KERNEL_TESTS
// Convenience: walk a single component from `src_fid`; *new_fid as
// p9_client_walk's.
int  p9_client_walk_one(struct p9_client *c,
                         u32 src_fid, u32 *new_fid,
                         const u8 *name, size_t name_len,
                         struct p9_qid *out_qid);
#endif // KERNEL_TESTS

// Fused walk+getattr (POUNCE, Twalkgetattr 140; docs/POUNCE-DESIGN.md):
// p9_client_walk's contract PLUS each walked component's full attribute
// record in out_attrs[i] (caller capacity >= nwname). new_fid may be
// NULL: the walk-QUERY form -- the server walks + samples and binds
// NOTHING (nothing to clunk; the 1-RPC stat). Otherwise the new fid binds
// ONLY on a full walk (nwqid == nwname); a partial walk returns the walked
// prefix's qids+attrs with *new_fid P9_NOFID. Returns 0 on success (which
// includes a partial walk -- the caller checks *out_nwqid).
int  p9_client_walkgetattr(struct p9_client *c,
                           u32 src_fid, u32 *new_fid,
                           u64 request_mask,
                           u16 nwname,
                           const u8 *const *names, const size_t *name_lens,
                           u16 *out_nwqid, struct p9_qid *out_qids,
                           struct p9_attr *out_attrs);

#ifdef KERNEL_TESTS
// Clunk (release) a fid, waiting for the Rclunk. Returns 0 once the Tclunk is
// on the wire and answered -- or on the wire with its waiter dying or
// interrupted, since a Tclunk is never flushed (FID-LIFECYCLE section 9): it
// completes without an owner. A full tag pool is drained first, as by
// p9_client_clunk_async. -P9_E_AGAIN: the Tclunk could not be sent (a dying
// caller, or a spill that could not be allocated) on a live
// session; nothing reached the wire, the tag is free and the fid is STILL
// BOUND, so the caller hands it to the closer. -P9_E_IO: the session is dead
// (its fids died with it) or the fid cannot be clunked here (unbound, the
// root, a live op on it).
int  p9_client_clunk(struct p9_client *c, u32 fid);
#endif // KERNEL_TESTS

// Fire-and-forget clunk (FID-LIFECYCLE async-clunk): send the Tclunk, do NOT
// block on Rclunk. The fid unbinds at send (I-11; its slot, and so its number,
// stays reserved until the Rclunk is read); the ownerless Rclunk drains via a
// later op's elected reader (I-10, the #845 Tflush discipline). For the hot
// close path (dev9p_close) where the submitter need not wait for the release.
// The Tclunk is for the calling thread's Proc. Returns 0 on send; -P9_E_AGAIN
// and -P9_E_IO as p9_client_clunk.
int  p9_client_clunk_async(struct p9_client *c, u32 fid);

// p9_client_clunk_async for a Tclunk sent on another's behalf: the closer's,
// for the close that queued it, whose class `exempt` records (ARCH 21.12
// part 6).
int  p9_client_clunk_async_for(struct p9_client *c, u32 fid, bool exempt);

// The calling thread's Proc is exempt from the resource floor
// (proc_resource_exempt): the class a walk or a Tclunk it makes carries.
bool p9_client_caller_exempt(void);

// Would an op sent now fail for want of a server? True of a dead session, and of one whose
// server has gone while nothing was sent or read, which has not found out: `dead` latches at
// a send or a recv alone. Sends nothing and latches nothing. Takes c->lock and may be
// overtaken by a death that comes right after a "no".
bool p9_client_is_gone(struct p9_client *c);

// p9_client_clunk_async for a caller no kill can pull out of a wait (ARCH
// 8.8.1.1): it never waits for the server. -P9_E_AGAIN, with the fid STILL
// BOUND, also where p9_client_clunk_async would wait -- no free tag in the op
// share, or a full request ring -- so the caller hands the fid to the closer.
int  p9_client_clunk_nowait(struct p9_client *c, u32 fid);

// Install the orphan-fid sink (the attach layer's closer hand-off). Call once,
// before the client is published.
void p9_client_set_orphan_sink(struct p9_client *c, p9_orphan_sink_fn fn,
                               void *arg);
// Install the reclaim (ARCH 21.12 part 7), as the orphan sink is installed.
void p9_client_set_reclaim(struct p9_client *c, p9_reclaim_fn fn, void *arg);

// The kernel's hand-overs of a bound fid (ARCH 21.12 parts 5 and 7): each drops
// the slot's charge. keep: the image cache keeps the file. queue: the closer will
// send its Tclunk, for a Proc that is (`exempt`) or is not exempt; a walk at its
// limit waits for that push. 0, or -1 for a fid not bound, the root, or one
// already parked or queued.
int  p9_client_fid_keep(struct p9_client *c, u32 fid);
int  p9_client_fid_queue(struct p9_client *c, u32 fid, bool exempt);
// A queued fid's Tclunk will not be sent after all: a walk waiting for it looks
// again. A fid not queued is left alone.
void p9_client_fid_unqueue(struct p9_client *c, u32 fid);

// The table of parked directory fids (FID-LIFECYCLE section 4; ARCH 21.12 part
// 7). A fid is marked parked exactly while an entry names it, and one that leaves
// for its Tclunk is marked queued in the same hold of the client's lock, in the
// caller's class: a walk at its limit finds it by a reclaim or, if it may wait for
// that class (part 6), waits for its Tclunk. The caller sends that Tclunk at once,
// before it walks or waits for anything.
//   take  -- the fid parked for `qid_path` at `epoch`, no longer parked and
//            charged to the calling Proc as its walk's would be; else -1. *clunk
//            is then a fid to clunk, or -1: one parked at another epoch, or one
//            the Proc's share has no room for.
//   put   -- parks `fid`, which the caller owned. Returns a fid to clunk, or -1:
//            `fid` itself when its directory has one parked already, the entry it
//            replaced, or the one it pushed out.
//   drop  -- removes the entry for `qid_path`. Returns its fid to clunk, or -1.
//   drain -- removes every entry; `fids` has room for P9_DIRFID_ENTRIES. Returns
//            how many; the Tclunks go out in the walk's class, `exempt`.
s64  p9_client_dirfid_take(struct p9_client *c, u64 qid_path, u64 epoch, s64 *clunk);
s64  p9_client_dirfid_put(struct p9_client *c, u64 qid_path, u32 fid, u64 epoch);
s64  p9_client_dirfid_drop(struct p9_client *c, u64 qid_path);
u32  p9_client_dirfid_drain(struct p9_client *c, u32 *fids, bool exempt);

// The slot of a walk the caller will make later, for an op that changes the
// server first and needs a second fid after it (mkdir): waits, charges and
// refuses as p9_client_walk does (-P9_E_MFILE at the share, -P9_E_NFILE at the
// table's limit), and sends nothing. walk_held then makes the walk, cannot be
// refused for room, and ends the hold whatever comes of it; unhold gives back the
// slot of a walk that will not be made, and does nothing once the hold has ended.
// No walk waits for a hold: its holder may be stopped before it walks, with no
// reply owed until it does.
struct p9_walk_hold {
    u32  fid;       // P9_NOFID: nothing held
    bool exempt;    // the class it was taken in
};
int  p9_client_walk_hold(struct p9_client *c, struct p9_walk_hold *h);
void p9_client_walk_unhold(struct p9_client *c, struct p9_walk_hold *h);
int  p9_client_walk_held(struct p9_client *c, struct p9_walk_hold *h,
                         u32 src_fid, u32 *new_fid,
                         u16 nwname,
                         const u8 *const *names, const size_t *name_lens,
                         u16 *out_nwqid, struct p9_qid *out_qids);

// =============================================================================
// IO operations.
// =============================================================================

// Open `fid` with Linux O_* flags. Returns iounit (server's
// recommended max single-IO count; 0 = no recommendation) in
// `*out_iounit`; the entry's qid in `*out_qid`.
int  p9_client_lopen(struct p9_client *c, u32 fid, u32 flags,
                      struct p9_qid *out_qid, u32 *out_iounit);

// Create `name` in directory `fid` with Linux flags/mode/gid. After
// this call, `fid` server-side refers to the new file (not the
// parent dir).
int  p9_client_lcreate(struct p9_client *c, u32 fid,
                        const u8 *name, size_t name_len,
                        u32 flags, u32 mode, u32 gid,
                        struct p9_qid *out_qid, u32 *out_iounit);

// Read up to `count` bytes from `fid` at `offset`. The returned data
// is copied into `out_data` (caller-provided); `*out_count` is the
// actual byte count read (may be < count at EOF).
// NB: this is a copy semantics. The lower-layer Rread is zero-copy
// (aliases the transport's recv buffer); the client copies it out so
// the caller doesn't need to know about the recv-buffer lifetime.
int  p9_client_read(struct p9_client *c, u32 fid, u64 offset,
                     u32 count, u8 *out_data, u32 *out_count);

// The same for a read whose right to be made can end while its Proc is stopped (a
// terminal's, PTY-DESIGN 4.2). It is never sent once a stop has come since the caller
// cleared its job_continued: one that met it in the wait for a tag or for room is
// taken back, with nothing at the server, and this answers P9_CLIENT_STOPPED. The
// caller parks, clears the mark and asks again whether it may read.
#define P9_CLIENT_STOPPED 1
int  p9_client_read_unless_stopped(struct p9_client *c, u32 fid, u64 offset,
                                   u32 count, u8 *out_data, u32 *out_count);

// The most one of them reads: what a message of the negotiated size carries.
u32  p9_client_read_most(const struct p9_client *c);

// Write `count` bytes from `data` to `fid` at `offset`. `*out_accepted`
// is set to the server-reported accepted count (may be < count under
// back-pressure).
int  p9_client_write(struct p9_client *c, u32 fid, u64 offset,
                      u32 count, const u8 *data, u32 *out_accepted);

// =============================================================================
// Metadata operations.
// =============================================================================

int  p9_client_getattr(struct p9_client *c, u32 fid,
                        u64 request_mask, struct p9_attr *out_attr);
// p9_client_getattr, but a Tgetattr that never reached the wire (its reply
// buffer, or its frame's spill, could not be allocated) is sent again until the
// server answers. The wait between sends ends at a death, and at a caught note
// where the thread opted in (-P9_E_INTR).
int  p9_client_getattr_patient(struct p9_client *c, u32 fid,
                               u64 request_mask, struct p9_attr *out_attr);
int  p9_client_setattr(struct p9_client *c, u32 fid,
                        const struct p9_setattr *attr);
int  p9_client_readdir(struct p9_client *c, u32 fid, u64 offset,
                        u32 count, u8 *out_data, u32 *out_count);
#ifdef KERNEL_TESTS
int  p9_client_statfs(struct p9_client *c, u32 fid,
                       struct p9_statfs *out_statfs);
#endif // KERNEL_TESTS
int  p9_client_fsync(struct p9_client *c, u32 fid, u32 datasync);

// Tlock / Tgetlock (B-3h, ARCH 9.6.11). A conflict is *status ==
// P9_LOCK_BLOCKED, not an error: the server never waits. `client` is Tlock's
// client_id, the identity a take's records count against; an unlock sends none.
int  p9_client_lock(struct p9_client *c, u32 fid, u8 type, u32 flags,
                    u64 start, u64 length, const u8 *client, u16 client_len,
                    u8 *status);
// A Tlock UNLCK that never reached the wire told the server nothing, and on a
// live session nothing else releases the range before the fid's clunk. So it is
// sent again, after a wait no note ends, up to `max_resends` times:
// P9_RESEND_UNBOUNDED, for a thread a kill reaches, until it is answered;
// P9_RESEND_CLOSER, about a second, a closer's own patience. -P9_E_UNSENT: it
// never left (that bound, or a death). A dead session or an unbound fid ends it
// at once, and the server drops the fid's locks in both. Otherwise
// p9_client_lock's contract.
#define P9_RESEND_UNBOUNDED  0xffffffffu
#define P9_RESEND_CLOSER     21u   // 1, 2, ... 32 ms, then 15 x 64: 1023 ms, as a
                                   // closer's own ten doubling retries
int  p9_client_unlock(struct p9_client *c, u32 fid, u64 start, u64 length,
                      const u8 *client, u16 client_len, u32 max_resends,
                      u8 *status);
int  p9_client_getlock(struct p9_client *c, u32 fid, u8 type,
                       u64 start, u64 length, const u8 *client, u16 client_len,
                       struct p9_getlock *out);

// =============================================================================
// Weft operations (Weft-6; NET-THROUGHPUT.md section 6).
// =============================================================================

// Tweft: request the per-flow zero-copy ring for the flow bound to `fid`. On
// success `*out` holds the netd-minted share_id + ring geometry. The kernel
// dev9p / weft layer joins the share_id to the pinned ring Burrow + maps it
// into the guest (SYS_WEFT_MAP), if the session's server made it
// (weft_share_claim_offered).
int  p9_client_weft(struct p9_client *c, u32 fid,
                     struct p9_weft_geom *out);

// Tweftio (Weft-6b-2): drive `len` payload bytes at ring offset `off` for the
// flow bound to `fid`, in direction `dir` (WEFT_DIR_WRITE / WEFT_DIR_READ). The
// descriptor is already kernel-validated against the flow's private ring view;
// netd reads/writes the shared ring IN PLACE + replies the moved-byte count
// (`*out_count`, plain scalar, safe past the call). Returns 0 on success, a
// -errno on a transport / server error.
int  p9_client_weftio(struct p9_client *c, u32 fid,
                      u32 off, u32 len, u32 dir, u32 *out_count);

// =============================================================================
// Mutation operations.
// =============================================================================

int  p9_client_readlink(struct p9_client *c, u32 fid,
                         u8 *out_target, u16 *out_target_len);

int  p9_client_mkdir(struct p9_client *c, u32 dfid,
                      const u8 *name, size_t name_len,
                      u32 mode, u32 gid, struct p9_qid *out_qid);

int  p9_client_renameat(struct p9_client *c, u32 olddirfid,
                         const u8 *oldname, size_t oldname_len,
                         u32 newdirfid,
                         const u8 *newname, size_t newname_len);

int  p9_client_unlinkat(struct p9_client *c, u32 dfid,
                         const u8 *name, size_t name_len, u32 flags);

// =============================================================================
// Query helpers.
// =============================================================================

bool   p9_client_is_open(const struct p9_client *c);
// The server still holds `fid` and the client knows it: the session is live
// (not latched dead, OPEN) and the fid is bound. A clunk that failed on such a
// fid is a real leak; on a dead session the fid died with it, and an unbound
// fid has nothing to leak (or its Tclunk is already on the wire).
bool   p9_client_fid_held(struct p9_client *c, u32 fid);
#ifdef KERNEL_TESTS
size_t p9_client_inflight(const struct p9_client *c);
#endif // KERNEL_TESTS

// =============================================================================
// Asynchronous (Loom) front-end (Loom-2b; the pluggable-completion seam).
//
// The synchronous p9_client_* ops above block their caller until the reply.
// The async surface submits an op WITHOUT blocking: the reply is demuxed later
// by whichever thread drives the reader (a fan-in waiter's
// p9_client_reader_pump_ready, or the role holder), which invokes
// rpc->on_complete to post a CQE. One engine (the #841 elected reader), two completion front-ends.
// =============================================================================

// A Tmsg builder: call exactly one p9_session_send_* into `out` (cap bytes),
// allocating the 9P tag, and return the framed length (>0) or <=0 on failure.
// Invoked by p9_client_submit_async under c->lock.
typedef int (*p9_session_build_fn)(struct p9_session *s, u8 *out, size_t cap,
                                   void *ctx);

// Submit an asynchronous op. `rpc->on_complete` MUST be set (the POST_CQE
// front-end). Under c->lock: build the Tmsg via `build` (which allocates the
// tag), register `rpc` as an async in-flight op, and send -- then return
// WITHOUT waiting. Returns 0 if the op is in flight (its reply will drive
// on_complete); -P9_E_AGAIN if it cannot be sent now (no free tag, or a full
// send ring: nothing reached the server, the session is intact, and the op
// may be resubmitted); or -P9_E_IO / -P9_E_INVAL on failure.
//
// TAKES OWNERSHIP of `rpc`: on EVERY return exactly one on_complete has fired
// or will fire -- a build/peek/send failure fires on_complete(rpc, -errno,
// NULL) before returning; success fires it later via demux / mark_dead. The
// caller must not touch `rpc` after this returns (the callback may already have
// freed its container). `rpc->on_complete` NULL or a NULL `build` is rejected
// (-P9_E_INVAL) WITHOUT firing a callback -- nothing was taken over.
int p9_client_submit_async(struct p9_client *c, struct p9_rpc *rpc,
                           p9_session_build_fn build, void *build_ctx);

// Room for one async op more in the session's tables, if memory allows: what the
// pool reclaims for it is reclaimed here, and a limit asked. Promises nothing to the
// submit.
void p9_client_async_prepare(struct p9_client *c);

// Bind a fresh, unpublished client to caller-owned progress storage; queues
// version without I/O. No peer wait. Borrow ends only at client destruction.
int p9_client_progress_bind(struct p9_client *c, struct p9_client_progress *p,
                            struct p9_transport_try_ops ops, u32 principal,
                            u64 deadline_ns);
// One transport callback and at most one complete reply per visit. Alternates
// partial TX/RX so a full sender cannot starve replies. Returns 0 pending,
// 1 ready/progress, or negative terminal error: -P9_E_NODEV when the server hung
// up between two frames, whether a send or the reader met it first, and -P9_E_IO
// for every other death. Caller supplies monotonic time.
int p9_client_progress_step(struct p9_client *c, u64 now_ns);
// Abort only this exclusive client, complete every accepted RPC exactly once,
// and detach all parser/TX borrows locally. Does not free enclosing storage.
void p9_client_progress_abort(struct p9_client *c);

// The result of p9_client_reader_pump_ready (a SIGNED enum).
enum p9_pump_result {
    P9_PUMP_DEAD     = -1,  // the session is dead (its ops have their errors)
                            // or its transport closed
    P9_PUMP_IDLE     =  0,  // the role is free and nothing waits to be read
    P9_PUMP_PROGRESS =  1,  // demuxed exactly one reply frame
    P9_PUMP_BUSY     =  2,  // another thread holds the reader role
};

// Drive the elected reader for ONE frame, over a ready stream only (LOOM.md
// 8.6). Under c->lock: a dead session is DEAD, a held role BUSY, a transport
// with nothing to read IDLE. Otherwise take the role, read and demux one frame
// (posting any async completion, waking any sync owner), then release the role
// and hand it on. Only the role holder consumes the stream, so the recv never
// blocks at a frame boundary; it blocks only inside a frame whose bytes have
// begun to arrive, which the trusted server bounds. Async ops have no thread of
// their own, so their replies are read here by a fan-in waiter (the ENTER, the
// SQPOLL kthread, the dev9p poll kthread) or by whoever holds the role.
int p9_client_reader_pump_ready(struct p9_client *c);

#ifdef KERNEL_TESTS
// Hand the elected-reader role to a pending SYNC op (async ops are skipped --
// they have no thread to run the reader loop). Exposed for the handoff-skip
// regression; the reader loop uses the internal locked form.
void p9_client_handoff_reader(struct p9_client *c);

// Run `fn` on `c` between a back-pressured frame's failed push and its wait's
// room sample, with c->lock dropped; NULL disarms. One client at a time.
void p9_client_test_set_backpressure_hook(struct p9_client *c,
                                          void (*fn)(struct p9_client *c));
// Every send on `c` that could wait for room -- a sync op's, an async clunk's, a
// flush's -- fails with nothing on the wire, as one does that finds neither room nor
// the memory to wait for it in; NULL ends it. One client at a time.
void p9_client_test_set_unsent(struct p9_client *c);
// The test runner's release, after every test: disarms both and says whether a
// test left one armed.
bool p9_client_test_backpressure_hook_release(void);
#endif // KERNEL_TESTS

// Hook `h` to learn when pumping `c` could make progress. Returns -P9_E_IO if
// the session is dead or its transport closed, and 0 if a frame waits on a
// free role (pump now), filing nothing; otherwise files h->pw and returns 1. A release of the role with no
// designee, an arrival on the transport, or (on the role list) the session's
// death then sets h->pw.ready and wakes its Rendez; a death seen through the
// readiness list arrives as the EOF or error that killed the session. After a 1
// the caller keeps `c` alive and calls p9_client_reader_unhook before `h` goes
// out of scope. The unhook is a no-op on a hook that was never filed.
int  p9_client_reader_hook(struct p9_client *c, struct p9_reader_hook *h);
void p9_client_reader_unhook(struct p9_client *c, struct p9_reader_hook *h);

// Abandon ONE in-flight async op (Loom ring teardown / #898). The async analog
// of client_run's CLIENT_WAIT_DIED Tflush-on-abandon (#845): UNDER c->lock, if
// `rpc` is still registered (its reply has not been demuxed) drop the
// registration -- so no future demux / mark_dead can fire rpc->on_complete --
// and Tflush the op (reserving its tag awaiting_flush so a late original reply
// is discarded ownerless, the I-10 reuse guard) -- except a Tclunk, which is
// never flushed and completes without an owner. If `rpc` already completed
// (its registration dropped / the tag reused), this is a no-op. After it
// returns, `rpc` is registered nowhere and the caller owns the container teardown with no
// concurrent completer. Idempotent on a NULL/foreign rpc. Best-effort: a failed
// Tflush build/send latches the session dead (no regression vs the pre-#845
// reclaim). The caller must NOT touch the engine for `rpc` afterward.
void p9_client_abandon_async(struct p9_client *c, struct p9_rpc *rpc);

// What an async op answers when a synchronous call made for it, before its own
// submit, failed with `rc`: the reason the session died, as submit_async answers
// (I-29: one reason for every op of a dead session), or `rc` while it lives.
int p9_client_async_error(struct p9_client *c, int rc);

#ifdef KERNEL_TESTS
// Mark the whole session DEVICE-GONE (MENAGERIE.md section 10): latch it dead
// and complete every in-flight ASYNC (Loom) op with a -P9_E_NODEV terminal CQE
// -- the device-gone result, distinct from the generic -P9_E_IO a transport
// error fires. The explicit entry point for a device-teardown path that HOLDS
// the client (the dev9p layer; a warden / driver-removal hook) and wants to
// proactively fail a doomed session. The AUTOMATIC path needs no caller: a
// peer-gone EOF (the server endpoint torn down -- recv 0) is classified
// device-gone by the reader, so a driver group-terminated by a DeviceRemoved
// already yields device-gone CQEs to its consumers without this call. Idempotent
// (a no-op on an already-dead session: its in-flight slots are cleared). Under
// c->lock internally. NULL / magic-mismatch safe.
void p9_client_mark_devgone(struct p9_client *c);
#endif // KERNEL_TESTS

// =============================================================================
// Errno convention.
//
// All ops return:
//   0       — success
//   -errno  — failure
//
// Mapping:
//   -EINVAL — bad arguments at the client layer (NULL, magic mismatch,
//             arg too long).
//   -EBUSY  — session not OPEN (handshake hasn't run).
//   -EIO    — lower-layer failure: send/recv error, frame malformed,
//             fid bookkeeping conflict, the session died, or the caller
//             is dying, etc.
//   -EAGAIN — an ASYNC op could not be sent now: the async share or the
//             tag table was full, or the send ring was. Nothing reached
//             the server and the session is intact; the op may be
//             resubmitted. The sync front-end never returns it: it waits
//             a full ring out (client_send_flow) and waits for a tag
//             (ARCH 21.11).
//   -ENODEV — the backing device/service disappeared: the session died
//             because the SERVER endpoint vanished (a clean peer-gone
//             EOF), distinct from a generic -EIO transport error. The
//             Loom device-gone terminal (MENAGERIE.md section 10); maps
//             to the CQE -T_E_NODEV. Only the async (POST_CQE) completion
//             path carries it -- the sync front-end keeps -EIO.
//   -<n>    — Rlerror surface: n = the Linux errno the server returned,
//             except EBADF, which reads -EIO (only the kernel's handle gate
//             answers EBADF).
// =============================================================================

#define P9_E_OK       0
#define P9_E_INVAL   22       // EINVAL
#define P9_E_BUSY    16       // EBUSY
#define P9_E_IO       5       // EIO
#define P9_E_NODEV   19       // ENODEV (the device-gone terminal; T_E_NODEV)
#define P9_E_AGAIN   11       // EAGAIN (== T_E_AGAIN): an async op could not be sent
                              // now -- no free tag, or a full send ring -- or a
                              // Tclunk could not be sent on a live session (its fid
                              // is still bound; FID-LIFECYCLE section 9). Nothing
                              // reached the server; the session is intact.
#define P9_E_NFILE   23       // ENFILE (== T_E_NFILE): a walk naming a new fid found
                              // no slot below its limit (the cap, or the reserve
                              // boundary), with no reply owed it may wait for
                              // (ARCH 21.12).
#define P9_E_MFILE   24       // EMFILE (== T_E_MFILE): a walk naming a new fid would
                              // pass its Proc's fid share (ARCH 21.12 part 5).
#define P9_E_NOMEM   12       // ENOMEM (== T_E_NOMEM): a walk naming a new fid needed
                              // the table to grow, the chunk could not be had, and no
                              // reply is owed (ARCH 21.12 part 3).
#define P9_E_INTR     4       // EINTR (== T_E_INTR); item 11 caught-note unwind of a
                              // blocked client read/wait -- the thread LIVES, the note
                              // delivers at its EL0-return tail (11b-9p, ARCH 8.8.3)
#define P9_E_UNSENT 4096      // no wire ecode (map_error stops at 4095): a frame that
                              // never reached the wire, from p9_client_unlock and
                              // p9_client_getattr_patient. dev9p_wire_errno folds it
                              // to EIO before it can reach a program.

#endif  // THYLACINE_9P_CLIENT_H

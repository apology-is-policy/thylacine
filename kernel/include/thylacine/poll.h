// poll — the multi-fd wait/wake primitive (P5-poll-a).
//
// Per ARCHITECTURE.md §23.3 + specs/poll.tla. `poll(fds, nfds,
// timeout_ms)` parks the caller until at least one of N fds is ready,
// or a timeout elapses. Thylacine has no separate fd layer — an `fd` is
// a handle index (hidx_t) — and a thread can wait on only ONE `Rendez`
// (single-waiter; rendez.h extincts on a second). poll therefore does
// NOT make `Rendez` multi-waiter: the poller sleeps on its OWN private
// `Rendez` via `tsleep`, and registers a lightweight `struct
// poll_waiter` hook on each polled object's poll-hook list.
//
// LOAD-BEARING DISCIPLINE
//
//   REGISTER-THEN-OBSERVE. `dev->poll(spoor, events, pw)` installs the
//   hook AND samples readiness in ONE locked step under the object's
//   own lock. No readiness event between the sample and the sleep can
//   reach a still-empty hook list. specs/poll.tla `Register` ↔
//   `dev->poll(c, events, pw)` is the binding spec action.
//
//   Producer side: every readiness site (devpipe, every SrvConn ring
//   mutation, the listener, notes, loom, dev9p, the console relay) walks
//   the object's poll-hook list, sets each registered `poll_waiter`'s
//   `ready` flag, and signals that poller's private `Rendez`.
//   specs/poll.tla `MakeReady(f)` ↔ `poll_waiter_list_wake`.
//
//   A FLAG IS A HINT, NOT A VERDICT (the re-arm, 2026-09-21). One hook list
//   serves every poller of an object whatever each asked for -- a SrvConn's
//   list carries four readiness edges for two endpoints -- and readiness is a
//   LEVEL a competing reader can lower between the wake and the poller's look.
//   So after a wake the poller takes every hook off its list (clearing it),
//   THEN calls each `.poll` WITH its hook again -- a fresh register+sample --
//   and an empty re-sample leads to ANOTHER tsleep against the same absolute
//   deadline: poll returns 0 only at its deadline. A `.poll` impl or a wake
//   site may therefore walk its list for ANY state change; what it may never
//   do is fail to walk it for one. And because every pass re-registers, a
//   `.poll` may choose WHICH list to register on by the state it samples (the
//   console's episode list) -- the next pass re-chooses. specs/poll.tla
//   `Rearm` / `Resample` / `EvaluateWake`; `NoSpuriousZero`;
//   cons_poll.tla `BUGGY_NO_REREGISTER`.
//
// HOOK LIFETIME — STACK-ALLOCATED FOR ONE PASS OF A poll CALL
//
//   One hook per pollfd, `nfds ≤ POLL_MAX_NFDS`: on the frame a pass
//   has to itself (`pass_few`, or `pass_one` for the wait of a
//   terminal's reader) up to POLL_FEW_NFDS of them, in pages of the
//   call's own above that. The hook MUST be unregistered before the pass
//   returns; a leftover hook is a dangling pointer the next
//   readiness event will walk. specs/poll.tla `NoStaleHook` is the
//   invariant. The references that keep the polled objects alive are
//   on the caller's frame, `sys_poll_for_proc`'s, and dropped there
//   once the pass's frame is gone: the last one of an object closes
//   it, which can be the deepest thing a poll does.
//
// PER-OBJECT LIST OWNS ITS OWN LOCK
//
//   `struct poll_waiter_list` carries its own spinlock — separate from
//   the polled object's lock. The Dev's `.poll` implementation takes
//   the object lock for the readiness sample, then calls
//   `poll_waiter_list_register` (which takes the list lock internally)
//   to install the hook ATOMICALLY with the sample under the object
//   lock. The producer's wakeup site mutates readiness under the
//   object lock; after releasing it the site calls
//   `poll_waiter_list_wake` (which takes the list lock internally) —
//   any concurrent register's "sample" either happens-before the
//   producer's mutation (and sees the un-mutated state, OK because the
//   producer's wake will then find the hook and set ready) or after
//   (and the sample sees the mutation directly).
//
//   `poll_waiter_list_unregister(pw)` takes ONLY the list lock — no
//   object lock — and is O(1): the list is doubly linked, so a poller's
//   re-arm costs it nothing per hook of anyone else's. Lock order globally:
//     object → list → rendez → cpu_sched
//   The list lock is taken IRQSAVE by every operation (register,
//   unregister, wake, empty). An interrupt handle's list is walked by its
//   IRQ handler, one hook at most (`poll_waiter_list_register_sole`). The
//   others are not, but they nest
//   under object locks that IRQ handlers DO take (`g_cons.lock` and
//   `g_cons_drain.lock`, by the UART RX IRQ), and a lock nested under an
//   IRQ-taken lock must be held with IRQs masked everywhere -- otherwise
//   a holder with IRQs on (console_mgr is a kthread) is interrupted by
//   an IRQ spinning on the object lock another CPU holds while it spins
//   on this list lock (B-0 audit round 4 F3; until then this lock was
//   plain). The wake's inner `wakeup(pw->rendez)` takes
//   the `rendez.lock` (irqsave) then the per-CPU
//   `cs->lock` (in ready()). Unregister takes only list, so no
//   inversion. The hook stores a back-pointer `pw->list` set at register
//   time so the kernel-side unregister sweep knows which list each hook
//   is on without consulting the Dev.
//
// THE WALK GOES IN BATCHES (operator vote 12, 2026-10-27; specs/poll_walk.tla)
//
//   Nothing bounds how many hooks one list carries: every poll call and
//   every multi-waiter of every thread that can reach the object. So the
//   wake reaches at most POLL_WAKE_BATCH hooks per hold of the list lock.
//   Between holds it leaves a BOOKMARK -- a poll_waiter of its own, on the
//   producer's stack, magic POLL_MARK_MAGIC, owned by no poller -- behind
//   the last hook it reached, drops the lock (IRQs back on; preemptible
//   when the caller holds nothing else) and goes on from the bookmark.
//   Other walks step over it, and so does poll_waiter_list_empty. A walk
//   owes only the hooks listed when it began: register pushes at the HEAD
//   and the walk goes head to tail, so every hook past its bookmark is
//   older than the walk, the walk never meets a newer one, and it ends
//   (poll_walk.tla Covered / NoStray / WalkEnds). A hook that leaves and
//   comes back is a new registration with a new sample, owed nothing.
//   specs/poll.tla's Walk + Reach split the reach from the mutation.
//
//   ONE HOOK PER LIST PER CALL. Every wake re-samples every fd of the
//   call, so a second hook of the same call on the same list (the same
//   fd twice, two fds of one object) only lengthens the producers' walk:
//   sys_poll_for_proc drops it right after it goes on. The earlier hook
//   went on before the dropped one's sample, so every walk of a mutation
//   that sample did not see reaches it.
//
// REGISTERED-OBJECT LIFETIME (multi-thread-Proc safe -- RW-2 2C-F1)
//
//   The dangerous window is not merely "between the two scans" -- it is
//   the entire time a stack waiter stays listed on an object's embedded
//   `poll_waiter_list` (`r->poll_list` in a pipe ring, `cn->poll_list`
//   in a SrvConn): the first scan REGISTERS, the poller SLEEPS, and the
//   waiter remains listed across the whole sleep. Multi-thread Procs
//   landed at P6-pouch-threads, so a SIBLING thread sharing the handle
//   table can `handle_close` the last handle to that object DURING the
//   sleep -> `spoor_clunk` / `srvconn_unref` frees the object and its
//   embedded list, leaving the still-listed stack waiter's `pw->list`
//   dangling -> `poll_waiter_list_unregister` would spin_lock freed
//   memory (and `poll_waiter_list_wake` would walk a freed list).
//
//   FIX (applied): `poll_resolve_one` takes the `handle_get` obj ref
//   (the `struct Handle` snapshot) before the pass, for every entry whose
//   object can register a waiter or be sent a snapshot, and
//   `sys_poll_for_proc` drops them all AFTER the pass has returned, and so
//   after its unregister sweep.
//
//   Two of the three REAL registering paths are KOBJ_SPOOR, and the
//   retained Spoor handle ref keeps the object alive TRANSITIVELY (the
//   third, KOBJ_LOOM, is safe for a different reason: `handle_get` on a
//   Loom handle takes a DIRECT `loom_ref`, retained the same way):
//     - pipe ring: `devpipe_close` drops the ring ref only at the Spoor's
//       last `spoor_clunk`, so a live Spoor handle ref defers the free of
//       `r->poll_list`.
//     - devsrv connection Spoor (the live corvus `/srv` path, a KOBJ_SPOOR
//       with a `SRV_CONN_MAGIC` aux): `devsrv_close` -> `srvconn_unref`
//       likewise runs only at the Spoor's last clunk, deferring the free of
//       `cn->poll_list`.
//
//   KObj_Srv listener snapshots take a covering srv_registry_ref through
//   handle_get. The registry contains both the service entry and poll list;
//   retaining it until AFTER the sweep prevents their destruction even when
//   a peer closes the listener and the last namespace root concurrently.
//
//   A room list (`cn->room_list` in a SrvConn, `r->room_list` in a pipe
//   ring) takes only the kernel 9P client's room hooks (send_ready), never
//   a sys_poll waiter's. Each is a back-pressured sender's stack hook, and
//   its object rests on the transport's own reference (the SrvConn, or the
//   tx pipe end's Spoor), held until p9_client_close.
//
// THE Dev.poll vtable op (declared in <thylacine/dev.h>)
//
//   short (*poll)(struct Spoor *c, short events, struct poll_waiter *pw);
//
//   Returns the currently-ready `revents` (POLLIN/POLLOUT subset of
//   `events`, plus output-only POLLERR/POLLHUP if the device sees an
//   error / hangup). If `pw` is non-NULL, atomically registers `pw` on
//   the object's hook list under the object's lock. If `pw` is NULL,
//   the call is sample-only: a pass past the deadline (timeout 0 among
//   them) hooks nothing, because it returns whatever it finds.
//
//   A NULL `Dev.poll` slot means the fd is always ready for the
//   requested events — the POSIX-correct answer for a regular file, so
//   only objects with genuine readiness state (devpipe at v1.0; devsrv
//   at P5-poll-b) implement a real `.poll`.
//
// REMOTE READINESS: SAMPLE AND ARM ARE SEPARATE (#98; ARCH 23.3, NET-DESIGN
// 12.2, specs/poll.tla + specs/net_poll.tla)
//
//   A file whose readiness lives in the server that serves it (dev9p's
//   QTPOLL files) cannot be sampled under a lock: the kernel has to ask. Such
//   a Dev fills `.poll_snapshot` / `.poll_snapshot_release` / `.poll_arm`
//   instead of `.poll`, and every pass of `sys_poll_for_proc` runs
//
//     SCAN    each local fd registers + samples; each remote fd's server is
//             sent a SNAPSHOT, which it answers at once, 0 included.
//     SETTLE  wait until every snapshot of the pass is answered. A snapshot a
//             shortage kept off the wire (no free tag, a full send ring, no
//             memory) is resent every POLL_SNAP_RESEND_NS; one still
//             unanswered POLL_SNAP_BOUND_NS after the scan is taken back and
//             reported not ready -- the FAIL-SAFE, counted and printed. The
//             call's own deadline never shortens that bound: a poll may return
//             late by one server round trip, never early on a guess.
//     VERDICT ready returns; nothing ready returns 0 once the deadline has
//             passed -- the snapshots' answers ARE the answer -- and otherwise:
//     ARM     each remote fd's hook goes on its list, THEN its arm (a read the
//             server holds until the fd is ready, evaluated on arrival) goes on
//             the wire. An arm is only ever a WAKE; the next pass samples
//             again. An arm a shortage could not send bounds the park by
//             POLL_ARM_RETRY_NS, and that timer's expiry is a wake too: whether
//             the call has timed out is the CLOCK's answer, never tsleep's.
//     PARK    tsleep on the flags, as for local fds.
//
//   The snapshot slot is the core's (`struct poll_snap`, on the poller's
//   stack); the request in flight is the Dev's (`op`). The Dev's release is a
//   barrier: after it returns no answer can touch the slot, and a snapshot
//   still unanswered has been flushed at its server. The core releases every
//   snapshot BEFORE it drops the object refs it holds for the pass, so a close
//   that follows never overtakes a read still outstanding on the same fid.

#ifndef THYLACINE_POLL_H
#define THYLACINE_POLL_H

#include <thylacine/rendez.h>
#include <thylacine/spinlock.h>
#include <thylacine/types.h>

struct Proc;

// =============================================================================
// User-facing ABI: struct pollfd + event constants.
// =============================================================================
//
// The userspace ABI of SYS_POLL (syscall 29). Linux-shaped so the
// future musl shim is a no-op — pollfd has the same layout and event
// values as Linux's <poll.h>.

struct pollfd {
    s32 fd;            // a handle index (hidx_t); negative ⇒ POLLNVAL
    s16 events;        // requested events bitmask
    s16 revents;       // returned events bitmask (kernel-filled)
};

_Static_assert(sizeof(struct pollfd) == 8,
               "struct pollfd is a SYS_POLL ABI type — pinned at 8 bytes");
_Static_assert(__builtin_offsetof(struct pollfd, fd) == 0,
               "pollfd.fd at ABI offset 0");
_Static_assert(__builtin_offsetof(struct pollfd, events) == 4,
               "pollfd.events at ABI offset 4");
_Static_assert(__builtin_offsetof(struct pollfd, revents) == 6,
               "pollfd.revents at ABI offset 6");

// Event bits — Linux values, the future musl shim is a no-op.
#define POLLIN     0x001    // data may be read without blocking
#define POLLOUT    0x004    // writing will not block
#define POLLERR    0x008    // error condition (output-only)
#define POLLHUP    0x010    // hang up — peer closed (output-only)
#define POLLNVAL   0x020    // fd not open / invalid handle (output-only)

// The subset of bits a caller may request in `events`. POLLERR /
// POLLHUP / POLLNVAL are output-only — the kernel sets them regardless
// of `events`. POLLIN / POLLOUT are gated by request.
//
// A hang-up is about reading. An object on which a write would fail at once tells a
// writer so with POLLOUT (a socket: the write answers) or POLLERR (a pipe), and never
// with POLLHUP alone, because select puts POLLHUP in its read set only. What says POLLHUP
// alone to a writer is an open file that no write can use, and it says so for good.
#define POLL_REQUESTABLE     (POLLIN | POLLOUT)
#define POLL_OUTPUT_ONLY     (POLLERR | POLLHUP | POLLNVAL)

// Entries of ONE poll() call: as many as a Linux Proc can have descriptors, which is
// Linux's bound too, its RLIMIT_NOFILE. A native Proc may hold more and asks about
// them in several calls (poll.c pins it between the two limits). It is on the array's
// length, so an entry named twice counts twice.
#define POLL_MAX_NFDS        1024

// As many are polled out of the call's own frame: what it keeps for an entry is
// ~88 bytes, so 64 of them are 5.5 KiB of the 16 KiB of a kernel stack and 1024
// would be 88. A longer call takes the rest in pages of the user pool, counted on
// its Proc (proc_call_alloc), and may so answer -T_E_NOMEM.
#define POLL_FEW_NFDS        64

// =============================================================================
// kernel-internal poll_waiter hook + per-object hook list.
// =============================================================================

struct poll_waiter_list;

// A poll_waiter is the kernel-side hook a polling thread installs on a
// pollable object's hook list. The poller stack-allocates one per fd.
// The producer (a wakeup site) walks the object's list, sets `ready`,
// and signals `rendez` to wake the sleeping poller.
//
// Lifetime: stack-allocated in `sys_poll_for_proc`; valid only for the
// duration of one poll call. MUST be unregistered before the poll
// returns (specs/poll.tla NoStaleHook).
//
// `magic` is a defense-in-depth check: a walk that hits a non-magic
// link is a use-after-free of a leftover hook (or a memory
// corruption). `extinction`-asserted by `poll_waiter_list_wake`.
//
// `list` is set by `poll_waiter_list_register` and cleared by
// `poll_waiter_list_unregister`. A non-NULL `list` means "this hook is
// currently on `*list`"; the kernel-side unregister sweep uses this
// back-pointer to find each hook's home without a Dev vtable op.
struct poll_waiter {
    u32                       magic;   // POLL_WAITER_MAGIC (POLL_MARK_MAGIC: a walk's bookmark)
    bool                      ready;   // set under list->lock by a producer
    bool                      parks;   // `rendez` is a poll_park's
    struct Rendez            *rendez;  // back-ref to the poller's private Rendez
    struct poll_waiter_list  *list;    // non-NULL while listed; NULL otherwise
    struct poll_waiter       *next;    // valid only while listed
    struct poll_waiter       *prev;    // valid only while listed; NULL at the head
};

// What the hooks of one poll call share: the rendez they wake, and the first time at
// which something a pass sampled is ready by itself. One for the call and none in
// each hook: 64 hooks stand in a frame of the deepest call chain there is.
struct poll_park {
    struct Rendez  rendez;             // first: a hook of the call points at it
    u64            due_ns;             // 0: never. The poller's own thread alone uses it
};
_Static_assert(__builtin_offsetof(struct poll_park, rendez) == 0, "poll_waiter_due casts the rendez");

#define POLL_WAITER_MAGIC  0x504F4C57u   // "POLW" little-endian
#define POLL_MARK_MAGIC    0x504F4C4Du   // "POLM": a wake's bookmark, never a hook

// Hooks one wake reaches per hold of the list lock.
#define POLL_WAKE_BATCH    32u

// A pollable object embeds one of these — `struct pipe_ring` at v1.0,
// `struct SrvService` + `struct SrvConn` at P5-poll-b. The list lock
// is internal: register / unregister / wake all take it. The polled
// object's existing lock serializes readiness mutations; the list lock
// serializes hook-list mutations. They compose by lock order object →
// list — see this header's preamble.
struct poll_waiter_list {
    spin_lock_t         lock;
    struct poll_waiter *head;     // doubly linked; NULL when empty
};

// Initialize a poll_waiter for one poll call. Sets `magic`, `rendez`,
// clears `ready`, `list`, `next`. Does NOT touch any list.
void poll_waiter_init(struct poll_waiter *pw, struct Rendez *r);
// The hook of a poll call, whose objects may name a due time.
void poll_waiter_init_park(struct poll_waiter *pw, struct poll_park *k);

// Initialize a per-object hook list. Idempotent; safe at registration
// boot order. Static init via `POLL_WAITER_LIST_INIT` works for
// file-scope or struct-embedded lists when an explicit zero-init isn't
// otherwise guaranteed.
void poll_waiter_list_init(struct poll_waiter_list *l);
#define POLL_WAITER_LIST_INIT  { SPIN_LOCK_INIT, NULL }

// Register `pw` on `l`. Takes `l->lock` internally. The caller
// (typically a Dev's `.poll`) holds the object's lock when calling so
// the install is atomic with the same call's readiness sample under
// the object lock — this is the register-then-observe step.
//
// Extincts on: `pw->magic` corrupted, `pw->list != NULL` (a double-
// register — the caller missed an unregister).
void poll_waiter_list_register(struct poll_waiter_list *l,
                               struct poll_waiter *pw);

// Register `pw` on a list that takes one poll call's hook at a time: the list of
// an object whose wake runs in an interrupt handler, where a walk must have a
// bound. False, with nothing listed, when another call's hook is on. A second
// hook of the same call is not listed either (the first wakes the call) and
// answers true. Otherwise as poll_waiter_list_register.
bool poll_waiter_list_register_sole(struct poll_waiter_list *l,
                                    struct poll_waiter *pw);

// For a `.poll` that found a time instead of an event: the object will be ready
// at `ns` on the timer_now_ns timebase, and no producer will say so (a ticket
// held back, a deadline applied when next asked). The park then ends by `ns`,
// and the pass after it samples again. Name it only while it is ahead and the
// object is not ready; walk the list when it moves earlier. A later time, or none,
// owes no walk: the park ends at the old one, for nothing. A NULL `pw` is a pass
// that will not park, and a hook without a poll_park belongs to a wait that no pollable
// object with a due time is part of (specs/poll_due.tla).
static inline void poll_waiter_due(struct poll_waiter *pw, u64 ns) {
    if (!pw || !pw->parks) return;
    struct poll_park *k = (struct poll_park *)pw->rendez;
    if (k->due_ns == 0 || ns < k->due_ns) k->due_ns = ns ? ns : 1;
}

// Unregister `pw` from its list, in O(1). Takes `pw->list->lock`
// internally; requires NO outer lock. Idempotent: a hook that is already
// unregistered (`pw->list == NULL`) is a no-op. Used by every
// `sys_poll_for_proc` re-arm pass and by its return sweep. Extincts when
// the hook's neighbours do not point back at it (a corrupted list).
void poll_waiter_list_unregister(struct poll_waiter *pw);

// Wake every registered poller: walk `l`, set each hook's `ready` flag,
// then signal each hook's `rendez` -- POLL_WAKE_BATCH hooks per hold of
// `l->lock`, behind a bookmark between holds (THE WALK GOES IN BATCHES
// above). A caller holding a spinlock across the call keeps its own
// masking and its own non-preemptibility between the batches, so the
// sites walk after dropping their object lock.
//
// THE CONTRACT is an ORDER, not a lock: the walk must FOLLOW the
// readiness mutation's becoming visible under the lock the Dev's
// register+sample holds. Then a concurrent register either sampled
// before the mutation (and its hook is on the list when the walk runs)
// or after it (and its sample saw the mutation). A site may walk while
// still holding that object lock (the lock chain object → list → rendez
// is acyclic) or after dropping it -- most do the latter, because the
// walk nests a `wakeup` per poller (the SrvConn rings, the pipe).
//
// Idempotent: walking an empty list is a no-op.
//
// Extincts on a corrupted `pw->magic` mid-walk (UAF on a stale hook).
void poll_waiter_list_wake(struct poll_waiter_list *l);

// Whether `l` has no registered hooks (a momentary snapshot under l->lock;
// a walk's bookmark is not a hook). Used
// by the dev9p_poll GC (net-6b-2b) to detect a stranded readiness op (no poller
// cares) while holding g_dev9p_poll_lock -- so the check is atomic with the
// op unlink vs a concurrent poller that registers its hook before reusing the op.
bool poll_waiter_list_empty(struct poll_waiter_list *l);

// Block the caller until `l` is walked: the blocking half of a Dev whose
// waiters are its pollers' neighbours (a pipe, a hypha).
//
// ENTERED WITH `lock` HELD, the object's lock, and that is the whole protocol.
// The caller sampled the object under it and found it not ready, so putting the
// hook on in the SAME hold makes the sample and the registration one step
// (register-then-observe, specs/poll.tla): every change walks the list after it
// lands, so the hook is either on before that walk (woken) or went on after a
// sample that already saw the change. Drops `lock`, sleeps on a Rendez private
// to this call (one sleeper per Rendez, however many threads share the object),
// and takes the hook off on every exit (NoStaleHook). `lock` must not be a
// deferring lock, nor be taken by an IRQ handler.
//
// Returns sleep()'s verdict: SLEEP_OK means sample again, another waiter may
// have taken what the wake was for; SLEEP_INTR that the Proc is dying and the
// caller unwinds (#811); SLEEP_NOTEINTR that a caught note ended the wait (ARCH
// 8.8.3), and the caller returns -T_E_INTR with nothing moved.
//
// A caught note does not end the wait of an elected 9P reader (`stop_no_park`)
// whose client did not opt its receive in: the byte-pipe transport receives
// through this wait, and a send-path pump that unwound would drain nothing and
// spin its retry. srvconn_client_recv has the same rule for the same reader.
int poll_block_locked(struct poll_waiter_list *l, spin_lock_t *lock);

// The same as a brief wait (sleep_brief, rendez.h): SLEEP_OK, or SLEEP_INTR for a death that is
// decided.
int poll_block_brief_locked(struct poll_waiter_list *l, spin_lock_t *lock);

// A walk owed to a hook list (operator vote 13; specs/poll_owed.tla). A
// producer that must not walk where it stands -- under g_proc_table_lock,
// which masks IRQs and is also what keeps the list's owner alive -- OWES the
// walk instead: poll_owe chains the list's record on the producer's own
// chain. The lock's release begins each owed walk while still holding it
// (poll_owed_begin lists a bookmark at the list's head, and that bookmark
// pins the owner: its free waits in poll_waiter_list_await_unmarked) and
// finishes it after the drop (poll_waiter_list_wake_from). One lock -- the
// caller's -- serializes every chain and every record; a record is on at
// most one chain.
struct poll_owed_chain;
struct poll_owed {
    struct poll_waiter_list *list;
    struct poll_owed_chain  *chain;   // non-NULL while owed
    struct poll_owed        *next;
    struct poll_owed        *prev;    // NULL at the chain's head
};
struct poll_owed_chain {
    struct poll_owed *head;
};

void poll_owed_init(struct poll_owed *o, struct poll_waiter_list *l);

// Owe `o`'s walk on `c`. A record owed already, on any chain, stays where it
// is: its walk has not begun, so it begins after this event and reaches every
// hook listed now.
void poll_owe(struct poll_owed_chain *c, struct poll_owed *o);

// Take `o` off its chain, if it is on one. For the reap: the owner's threads,
// and so its hooks, are gone.
void poll_owed_cancel(struct poll_owed *o);

// Pop one record off `c` and list `mark` at the head of its list; returns the
// list, or NULL when nothing is owed. The walk owes every hook behind `mark`.
struct poll_waiter_list *poll_owed_begin(struct poll_owed_chain *c,
                                         struct poll_waiter *mark);

// Finish the walk poll_owed_begin began: from `mark` to the tail, in batches,
// then `mark` comes off. The caller holds no lock.
void poll_waiter_list_wake_from(struct poll_waiter_list *l,
                                struct poll_waiter *mark);

// Spin until no walk's bookmark is on `l`, before its owner is freed. The
// owner's threads are gone, so a hook still listed would dangle: extinction.
void poll_waiter_list_await_unmarked(struct poll_waiter_list *l);

// A walk deferred past a DEFERRING lock (operator vote 13;
// specs/poll_defer.tla): the 9P client's c->lock and g_dev9p_poll_lock, which
// nests around it. Unlike the table lock's, these records can be owed by
// threads holding different locks (a Loom's CQ list, from completions on two
// clients), so a record's `chain` is tested and set under its LIST's lock;
// `next` belongs to the thread whose chain holds the record. Nothing holds the
// owner across the drain, so each owner keeps itself alive one of two ways:
//  - `ops` set: the owe takes a reference (ops->tryget) and the walk's end
//    drops it (ops->put, which may free the owner);
//  - `ops` NULL: the owner is freed only once no deferring-lock holder can
//    post to it, and its free first calls poll_deferred_await.
struct poll_defer_ops {
    bool (*tryget)(void *owner);   // false: the owner is in its free
    void (*put)(void *owner);
};
struct poll_defer_chain;
struct poll_deferred {
    struct poll_waiter_list     *list;
    const struct poll_defer_ops *ops;
    void                        *owner;   // ops' argument
    struct poll_defer_chain     *chain;   // under list->lock; non-NULL while owed
    struct poll_deferred        *next;
};
struct poll_defer_chain {
    struct poll_deferred *head;
};

void poll_deferred_init(struct poll_deferred *d, struct poll_waiter_list *l,
                        const struct poll_defer_ops *ops, void *owner);

// Count a deferring lock just taken, and one just dropped. The release that
// leaves the thread in none drains its chain there, holding nothing: each
// record's walk begins (its bookmark at the head) in the same hold of the list
// lock that takes it off the chain.
void poll_defer_enter(void);
void poll_defer_exit(void);

// Walk `d`'s list now, or -- inside a deferring lock -- owe the walk. A record
// owed already stays where it is (its walk has not begun). A REF owner already
// in its free has no poller, so its list is walked at once: it is empty.
void poll_wake_deferred(struct poll_deferred *d);

// For a WAIT owner's free, once no deferring-lock holder can reach it: spin
// until its record is on no chain and no bookmark is on its list. A free by
// the thread that owes the walk itself would spin forever: extinction.
void poll_deferred_await(struct poll_deferred *d);

// =============================================================================
// Remote readiness: the per-fd snapshot slot (see REMOTE READINESS above).
// =============================================================================

// A remote snapshot is resent this often while a shortage keeps it off the
// wire, and taken back as not ready this long after the scan that sent it
// (the operator's fixed 1 s, never cut by the call's timeout). An arm a
// shortage could not send bounds its park by the retry interval.
#define POLL_SNAP_RESEND_NS   (1000ull * 1000ull)                 // 1 ms
#define POLL_SNAP_BOUND_NS    (1000ull * 1000ull * 1000ull)       // 1 s
#define POLL_ARM_RETRY_NS     (10ull * 1000ull * 1000ull)         // 10 ms

// The slot's state. Written by the core (NONE, EXPIRED), by the Dev's
// .poll_snapshot (SENT, UNSENT, or ANSWERED for a local answer) and by the
// Dev's completion (ANSWERED, after `revents`, RELEASE). Read with ACQUIRE.
enum poll_snap_state {
    POLL_SNAP_NONE     = 0,   // no snapshot this pass
    POLL_SNAP_UNSENT   = 1,   // a shortage kept it off the wire: the settle resends
    POLL_SNAP_SENT     = 2,   // on the wire, unanswered
    POLL_SNAP_ANSWERED = 3,   // `revents` holds the answer
    POLL_SNAP_EXPIRED  = 4,   // the fail-safe took it back unanswered: not ready
};

// One fd's snapshot for one pass. The core owns the slot (stack, per call) and
// hands it to the Dev; `op` is the Dev's request, NULL once released.
struct poll_snap {
    struct Rendez *rendez;    // the poller's private Rendez: an answer wakes it
    void          *op;        // the Dev's in-flight request; NULL = none
    u16            revents;   // the answer, valid once state is ANSWERED
    u8             state;     // enum poll_snap_state (atomic)
    bool           remote;    // the Dev sent a snapshot: release it, arm the fd
};

// =============================================================================
// The SYS_POLL testable core. The user-VA wrapper sys_poll_handler
// lives in kernel/syscall.c.
// =============================================================================

// sys_poll_for_proc — the kernel-side `poll(fds, nfds, timeout_ms)`.
// Operates on a kernel-side `kfds[]` array (the handler copies user-VA
// in, then back). Returns:
//   ≥ 0 — number of pollfds with revents != 0
//   -1  — error (nfds out of range; p NULL).
//   -T_E_NOMEM — no memory for a call of more than POLL_FEW_NFDS entries.
//
// `timeout_ms`:
//   < 0 — block indefinitely (no deadline).
//   = 0 — return immediately after the first scan (a non-blocking
//         readiness probe). No tsleep.
//   > 0 — block for at most `timeout_ms` milliseconds. SYS_POLL's own is an
//         int; a Linux timespec and SYS_NOTE_WAIT ask for longer.
//
// `nfds` MUST be 1..POLL_MAX_NFDS — the bound is on the ARRAY LENGTH, not on the
// fd VALUES in it, which may be any handle the Proc holds. specs/
// poll.tla `Register` ↔ the first scan; `TSleepCommit` ↔ the flag-
// check + tsleep; `Rearm` / `LoopCheck` / `Resample` ↔ each loop pass;
// `MakeReady` ↔ a producer's `poll_waiter_list_wake`; `Point` ↔ the
// interrupts-on syscall body it runs in (ARCH 8.12), which replaced the
// preemption point this loop used to cross on every re-loop.
//
// A dying caller returns 0 from any pass (the thread dies at its EL0-return
// tail). A Linux caller in a listed call returns -T_E_INTR for a caught note
// (ARCH 8.8.3) from a pass that found nothing ready -- at or past its deadline
// too, Linux's order -- or from a park the note unwound; a native caller's
// waits stay death-only. A
// stopped caller parks inside the call and resumes the same poll against the
// same deadline: with no hook listed when the loop's own check catches the
// stop, and STILL LISTED when tsleep's detour catches it first -- a walk then
// only sets a flag the resumed tsleep reads. A caller kept awake by noise yields
// its CPU each re-loop; the syscall body runs interrupts-on throughout (ARCH
// 8.12), so no re-loop holds off an interrupt.
s64 sys_poll_for_proc(struct Proc *p, struct pollfd *kfds, u64 nfds,
                      s64 timeout_ms);

// The instant, on timer_now_ns's clock, at which a wait of `timeout_ms` begun at
// `now_ns` is over. PURE. 0 is "no deadline" to a sleep and stands for timeouts <= 0
// alone; a time past the end of the clock is the end of the clock.
u64 poll_deadline_at(u64 now_ns, s64 timeout_ms);

// The same poll, with entries the caller has already resolved: where pre[i] is
// non-NULL the pass polls that Spoor and never looks kfds[i].fd up in `p`'s
// handle table, so an object held outside the table (the vivarium's socket
// readiness cache, NP-5) is polled without minting an fd for it; kfds[i].fd
// still names the entry for the caller. The call takes its own reference per
// pass, as a table lookup does; the caller keeps pre[i] alive across it.
// pre == NULL is sys_poll_for_proc.
struct Spoor;
s64 sys_poll_for_proc_spoors(struct Proc *p, struct pollfd *kfds, u64 nfds,
                             s64 timeout_ms, struct Spoor *const *pre);

// The same wait for one file, in a frame small enough to stand inside a read:
// until `sp` may be read, hangs up or fails. It ends as well, with 0, when a job
// stop of the caller's Proc has ended (Thread.job_continued), for who may read a
// terminal can change while its reader stands stopped (PTY-DESIGN 4.2). The
// caller clears the mark before it asks that question, and only then waits.
// Otherwise a poll without a deadline: > 0, -T_E_INTR, or 0 for a dying caller.
s64 poll_readable(struct Spoor *sp);

// Park the caller for `timeout_ms` (negative ⇒ indefinitely), then return 0,
// or -T_E_INTR when a caught note ends the wait or is pending as it ends -- a
// zero timeout included (ARCH 8.8.3, Linux's order).
//
// This is poll's slow path with the fd array removed: a private Rendez nothing
// can signal, a cond that is never true, and the same deadline arithmetic — so
// it ends on the deadline, on death or on a caught note, never on another wake.
//
// IT EXISTS BECAUSE ZERO-FD WAITS ARE A REAL POSIX IDIOM. `select(0, NULL, NULL,
// NULL, &tv)` is the classic portable sleep and `poll(NULL, 0, ms)` is its twin;
// both are legal, and both are what a Linux guest reaches for when it wants to
// wait without watching anything (VIVARIUM.md §5.5.4). `sys_poll_for_proc`
// rejects nfds == 0 and that rejection is DELIBERATELY LEFT ALONE — it is a
// native ABI a native caller may rely on. This is a separate entry point rather
// than a relaxation of that one.
//
// Death-interruptible by construction: a group-terminate returns TSLEEP_INTR
// (#811) and the caller unwinds at the EL0 tail like any other blocked syscall.
// Its callers are all Linux calls on signal(7)'s list (ppoll, pselect6), so the
// wait also opts in to the caught-note unwind. Nothing is held across the sleep — no
// lock, no handle, no ref — and the Rendez is stack-local, so nothing can
// reference it after the return.
s64 sys_poll_sleep_for(s64 timeout_ms);

// =============================================================================
// Diagnostics.
// =============================================================================

#ifdef KERNEL_TESTS
// Monotonic counter of poll calls that slept on tsleep. Distinguishes
// the fast path (any fd ready at first scan) from the slow path.
u64 poll_total_slept(void);
u64 poll_total_resleeps(void);

// Remote readiness. FAIL-SAFES: snapshots a server left unanswered for the
// whole bound -- zero on a healthy system; each one prints a `poll: FAILSAFE`
// line the boot gates fail on. ARM RETRIES: parks an arm could not cover,
// bounded by the retry timer instead.
u64 poll_total_snap_failsafes(void);
u64 poll_total_arm_retries(void);

// Test hook: run the snapshot fail-safe after `bound_ns` instead of
// POLL_SNAP_BOUND_NS, counted but NOT printed (a test that makes it fire must
// not fail the gate that greps for it). 0 restores the real bound.
void poll_test_set_snap_bound_ns(u64 bound_ns);

// The test runner's release, after every test: restores the real bound and says
// whether a test left its own set -- a quiet bound left behind would hide every
// later fail-safe from the gates.
bool poll_test_snap_bound_release(void);
#endif // KERNEL_TESTS

#ifdef KERNEL_TESTS
// Tests only: run between two batches of a wake, with the list lock dropped
// and the walk's bookmark listed; NULL runs nothing.
extern void (*volatile g_poll_wake_batch_hook)(struct poll_waiter_list *l);
// Tests only: run in sys_poll_for_proc after entry i's scan and dedupe, before
// entry i + 1's; NULL runs nothing.
extern void (*volatile g_poll_scan_hook)(u64 i);
// The test runner's release, after every test: clears both hooks and says
// whether a test left one set -- every later wake or poll would run it.
bool poll_test_wake_hook_release(void);
// Tests only: the hooks on `l` (bookmarks not counted), under its lock.
u32 poll_waiter_list_count_for_test(struct poll_waiter_list *l);
u32 poll_waiter_list_marks_for_test(struct poll_waiter_list *l);
#endif


#endif // THYLACINE_POLL_H

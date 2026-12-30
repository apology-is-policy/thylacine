// dev9p — Dev vtable proxying to a kernel 9P client (P5-attach-dev).
//
// Per ARCHITECTURE.md §9.6 "filesystem-as-Spoor". This Dev is the
// proxy that makes a remote 9P server look exactly like a kernel-
// internal filesystem: every Dev vtable op (walk / open / read /
// write / clunk / stat) routes through a `p9_client` instance to
// the server.
//
// Layering:
//
//   Spoor walk / open / read / write              ← kernel callers
//      │  (Dev vtable dispatch)
//   dev9p_walk / dev9p_open / dev9p_read / ...    (this module)
//      │
//   p9_client_walk_one / p9_client_lopen / ...
//      │
//   p9_session + p9_transport
//      │
//   {loopback, Spoor-over-Unix-socket, ...}
//
// Each `dev9p`-backed Spoor carries a `struct dev9p_priv` in its
// `aux` field with (client, fid) — the client pointer + the 9P fid
// this Spoor represents. A walk takes a fresh fid, whose number is
// its slot in the session's fid table (ARCH 21.12); close clunks the fid.
//
// Lifecycle ownership (v1.0):
//
//   - dev9p does NOT own the p9_client. The client is allocated +
//     destroyed by a higher layer (eventually the attach_9p syscall;
//     for now, tests).
//   - Each Spoor's aux carries the (client *, fid) pair. The pointer
//     is stable for the Spoor's lifetime; no refcounting on the
//     client struct itself.
//   - Spoor close → dev9p_close → clunk the fid + kfree the priv.
//   - When the higher layer destroys the client, ALL Spoors backed by
//     it must already be released. v1.0 enforces this by convention
//     (test discipline + the future attach_9p syscall tearing down
//     in the right order).
//
// The Dev struct is registered in the bestiary like any other Dev,
// but its `attach(spec)` slot returns NULL — dev9p Spoors are not
// constructed via the standard Dev attach path. Instead, kernel
// callers use `dev9p_attach_client(client, root_fid)` to construct
// the root Spoor of a 9P-mounted tree. (The attach_9p syscall will
// be the user-visible entry point in P5-attach-syscall.)

#ifndef THYLACINE_DEV9P_H
#define THYLACINE_DEV9P_H

#include <thylacine/types.h>
#include <thylacine/caps.h>      // caps_t (dev9p_create_admits)
#include <thylacine/poll.h>      // struct poll_waiter_list (who waits for a flush)
#include <thylacine/spinlock.h>  // spin_lock_t (the write-behind wb_lock)
#include <thylacine/syscall.h>   // struct t_stat (the cached-open co_stat field)

struct p9_client;
struct p9_attached;
struct p9_spoor_transport;
struct Spoor;
struct Dev;
struct poll_waiter;
struct dev9p_poll_state;   // net-6b-2b: lazily-allocated per-Spoor poll state (dev9p_poll.c)
struct weft_binding;       // Weft-6a-2: lazily-bound per-flow ring share (weft.c)
struct Path;               // the session root's origin name (path.h)

// Device character for dev9p — '9'. Distinct from all kernel-Dev
// characters (-, c, 0, z, r, p, C, m).
#define DEV9P_DC  '9'

#ifdef KERNEL_TESTS
// The dev9p Dev struct (vtable). Registered in the bestiary by
// dev9p_init (called from dev_init's startup sequence).
extern struct Dev dev9p;
// The wire qid type byte (P9_QT*) as the kernel's QT* bits.
u8 qid_type_p9_to_kernel(u8 p9);
#endif // KERNEL_TESTS

// Per-Spoor private state. Allocated by dev9p_attach_client and by
// dev9p_walk; freed by dev9p_close.
//
// P5-stratumd-stub-bringup audit close F2 (F236 deferred close):
// `attached_owner` semantics extended — EVERY dev9p_priv derived from
// a SYS_ATTACH_9P session now carries a non-NULL attached_owner and
// holds one ref via p9_attached_ref. dev9p_close drops the ref; the
// last unref runs the attached's full teardown (client + transport +
// adapter). Walked privs propagate the parent's attached_owner pointer
// and bump the ref at priv_alloc. Pre-fix only the root carried this
// pointer, leaving walked privs dangling after the root's close ran
// p9_attached_destroy immediately (R15 F236).
//
// For test paths that construct a Spoor via dev9p_attach_client(client,
// root_fid) directly (no p9_attached wrapper), attached_owner stays
// NULL and dev9p_close skips the unref. The fid_owned semantics still
// apply: walks from those test roots clunk their fid as today.
// What dev9p_priv.lock_gen holds.
enum dev9p_lock_ident_state {
    DEV9P_IDENT_UNKNOWN = 0,   // not asked yet
    DEV9P_IDENT_GEN     = 1,   // lock_gen is the file's generation
    DEV9P_IDENT_NONE    = 2,   // the server reports none: identity by qid.path
};

// What dev9p_priv.wb_name holds (LARDER-DESIGN 12.6, votes M31, M33).
enum dev9p_wb_name {
    DEV9P_WB_UNASKED = 0,   // a session that does not stage, or not a plain file
    DEV9P_WB_GEN     = 1,   // wb_gen is the file's generation
    DEV9P_WB_NONE    = 2,   // the server reports none: the number names the file
    DEV9P_WB_FAILED  = 3,   // the Tgetattr that would have named it failed
};

// LARDER-DESIGN 12.6 (vote M31): a file by its number and, where the server
// reports one, its generation. A name with no generation matches every
// generation of its number. `unnamed`: the open has no name at all (vote M35),
// as against one whose server reports no generation.
struct dev9p_fkey {
    u64  path;
    u64  gen;
    bool has_gen;
    bool unnamed;
};

// LARDER-DESIGN 12.6 (vote M23): an entry in the holder registry -- the file's
// one holder on its client, or the closer job that open's last reference handed
// its run to (holder NULL). Keyed by client and file (number and generation,
// vote M31), which a job keeps only as a key; next and linked are stored under
// the bucket lock.
struct dev9p_wb_reg {
    struct dev9p_wb_reg *next;
    struct p9_client    *cl;
    struct dev9p_priv   *holder;
    struct p9_close_job *job;      // with no holder: the closer's job that has the run
    u64                  path;
    u64                  gen;
    u64                  seq;      // registration order in its bucket, newest at the head
    bool                 has_gen;
    bool                 linked;
};

struct dev9p_priv {
    u32                magic;
    struct p9_client  *client;     // pointer to the client; lifecycle managed externally
    u32                fid;        // the 9P fid this Spoor represents
    bool               fid_owned;  // true iff close should clunk; root Spoor's fid
                                   // (the one from p9_client_handshake) is NOT clunked
                                   // by dev9p — the higher layer manages it.
    // The session's root, or a clone of it: set where the root is made, copied by a walk of
    // no names, before the priv is published. The qid does not say so: the root's path is a
    // placeholder 0 (dev9p_attach_client), which a server may give a directory below it.
    bool               at_root;
    // G2 (the dir-fid cache; docs/FID-LIFECYCLE-DESIGN.md section 4):
    // fid_gen is the Larder invalidation-gen snapshot at the fid's MINT (the
    // RPC bind tail or a dir-fid consume). dev9p_close parks an unopened dir
    // fid ONLY if no invalidation event has named this qid since fid_gen
    // (larder_qid_staled_since over the G4 ring) -- a checked-out fid whose
    // dir was rmdir'd/replaced mid-use must die, never re-park. fid_suspect
    // latches when a by-name op (create/unlink/rename/wstat) ERRORS through
    // this priv -- the backstop that breaks the stale-fid re-park loop when
    // the staleness event was unknowable (the evicted-dentry residual): a fid
    // that misbehaved once is clunked at close, never re-served.
    u64                fid_gen;
    bool               fid_suspect;
    // B-3h: this fid is a Proc lock owner (dev9p_lock_owner), so it may carry
    // server-side locks: its close clunks it, and never parks it in the
    // dir-fid cache, where a later consumer would inherit the locks.
    bool               fid_locks;
    // B-3h: a lock may stand on this priv's lock fid, so its last close waits for
    // an unlock. Set at a grant (and a take a death abandoned), taken by that
    // close. Sequentially consistent against Spoor.fd_refs: a take in flight
    // when the last descriptor closes either has its grant seen by the close or
    // sees the close (sys_file_lock_handler).
    bool               lock_granted;
    // The principal the fid's latest take named in Tlock's client_id; every later
    // request on the fid names it too. PRINCIPAL_INVALID for none yet, and always
    // on a caped session.
    u32                lock_principal;
    // B-3h: the inode generation of the file the fid names, learned once by
    // dev9p_lock_ident (a file keeps its generation for life; a file that
    // takes a dead one's inode number gets a new one). lock_ident is a
    // dev9p_lock_ident_state, published with release after lock_gen.
    u64                lock_gen;
    u8                 lock_ident;
    // The name write-behind knows the fid's file by (votes M31, M33): set where
    // the fid is made, before the priv is published, and never changed after --
    // a generation the file locks learn later stays theirs, so an open's sample
    // and its report read the same records. wb_name is a dev9p_wb_name.
    u64                wb_gen;
    u8                 wb_name;
    // #99 (#102 errno-loss): the last dev9p_create failure's real errno, in the
    // syscall passthrough range (e.g. -T_E_EXIST on a racing/duplicate create).
    // Transient create-path state: born 0 (kzalloc), set by dev9p_create on a
    // Rlerror, read once by sys_walk_create_handler via dev9p_create_errno()
    // immediately after a NULL create -- BEFORE the handler-local `nc` is clunked
    // (freeing this priv). Never shared: `nc` is a fresh clone-walk, not yet a
    // handle. 0 means "not recorded" -> the accessor returns -1 (prior behavior).
    int                create_errno;
    // Dev.open also returns a pointer, so preserve its Rlerror on the fresh,
    // unpublished walk result. Read before clunk; reset on every open attempt.
    int                open_errno;
    // F2: attached_owner is the session-resource holder. NULL when the
    // p9_client is externally owned (test path); non-NULL for every priv
    // derived from a SYS_ATTACH_9P session (root + walks). Each non-NULL
    // owner contributes one p9_attached_ref; dev9p_close drops it.
    struct p9_attached       *attached_owner;
    // The file this session came over (operator vote 2026-09-28; ARCH 9.6.9),
    // on the session ROOT alone: stamped by dev9p_stamp_origin from the attach
    // handler before the root is published, never changed after. origin holds a
    // ref on that file's name; origin_dc is its device char when it has none (a
    // pipe). Display only (I-33) -- territory_format_ns is the one reader. A
    // walk gives its result a fresh priv, so no walked Spoor carries one.
    struct Path              *origin;
    char                      origin_dc;
    // net-6b-2b: lazily-allocated poll state for a QTPOLL (netd `ready`) Spoor;
    // NULL for every regular dev9p file (the common path). Allocated by the first
    // readiness ARM of a readiness file (dev9p_poll_arm; a snapshot needs none).
    // #294: independently REFCOUNTED -- the priv holds one ref (dropped via
    // dev9p_poll_priv_release at dev9p_close), each outstanding arm holds one;
    // freed when both drop (so an arm the kthread still owns keeps it alive after
    // this priv frees). Owned by THIS priv (not shared across walks -- each walked
    // Spoor gets its own priv).
    struct dev9p_poll_state  *poll;
    // Weft-6a-2: lazily-bound per-flow ring share for a /net data fid; NULL for
    // every fd that has not gone zero-copy (the common path). Installed by
    // SYS_WEFT_MAP on the first large transfer (holds the I-30 registration pin);
    // released by dev9p_close. Multi-thread-reachable (a data fd is handle_dup-
    // shareable), so SYS_WEFT_MAP installs it via an __atomic CAS + reads it
    // __atomic-acquire; dev9p_close reads it plainly (it runs at the LAST ref, so
    // no concurrent mapper exists).
    struct weft_binding      *weft;
    // FID-LIFECYCLE cached-open (docs/FID-LIFECYCLE-DESIGN.md section 3.3): an
    // open served from a snapshot. co_buf holds the [0, co_size) content taken
    // at open (NULL iff co_size == 0 -- the empty-file open), immutable for the
    // Spoor's lifetime (reads copy out with no lock); dev9p_close frees it and
    // uncharges the global budget. A strict client's cached open keeps its
    // revalidating walk's fid, never opened, in `fid` (fid_owned; operator vote
    // 20): fstat, a wstat and a lock address it. A loose client's has no fid,
    // and co_stat, the open-time metadata, serves its fstat. co_rfid stays
    // P9_NOFID until the open must read what the server holds (a lock's
    // Dev.lock_sync, a Loom registration): then a clone of its lock fid
    // (`fid`, or a loose open's co_kfid), opened for reading, is installed once
    // (CAS), and reads go through it.
    bool                      cached_open;
    u8                       *co_buf;
    u64                       co_size;
    struct t_stat             co_stat;
    u32                       co_rfid;
    // A loose cached open binds no fid at mint (B1: its open is wire-free).
    // co_start (a reference) and co_names (co_nname names, each a little-endian
    // u16 length and its bytes) are the run that minted it, walked again on the
    // first need. co_kfid is the fid that walk bound: P9_NOFID until then,
    // installed once. The budget's charge is co_size + co_names_len.
    struct Spoor             *co_start;
    bool                      co_start_kept;   // held by a keep, since the handover
    bool                      unheld;          // handed over: attached_owner's reference holds no more
    u8                       *co_names;
    u32                       co_names_len;
    u8                        co_nname;
    u32                       co_kfid;
    // F1 write-behind (LARDER-DESIGN section 12): the per-open-file append-run
    // staging state. wb_lock is a PURE LEAF (only byte copies + state reads
    // under it -- wire I/O never; nothing else is ever acquired under it). The
    // one lock held while it is taken is the holder registry's bucket lock
    // (section 12.6).
    // The run is the single contiguous byte range [wb_off, wb_off + wb_len)
    // held in wb_buf; wb_base is the append ANCHOR (the file's known current
    // end -- valid iff wb_known, born 0 at create/OTRUNC, advanced by
    // completed flushes + completed write-throughs). wb_flushers counts
    // in-flight flushes: while nonzero the run is FROZEN (no stage, no growth
    // realloc -- a flusher reads wb_buf outside the lock) and concurrent
    // writes wait on wb_waiters; readers overlay the still-visible run.
    // wb_run numbers the runs from 1, for a wait that owes one of them. Whoever
    // ends a flight sets wb_ended and lets the lock go by wb_unlock, which walks
    // the list behind it.
    // wb_err latches the first flush failure (positive errno); once set,
    // every subsequent write/fsync on this fd, and its last close, returns
    // it (the voted NFS error model) and the run is dropped.
    spin_lock_t               wb_lock;
    bool                      wb_eligible;  // create/OTRUNC-born + loose+cacheable plain file
    bool                      wb_known;     // wb_base is the file's true current end
    u32                       wb_flushers;  // in-flight flush count (freezes the run)
    int                       wb_err;       // latched flush errno (0 = none)
    u8                       *wb_buf;       // staged bytes (budget-charged wb_cap)
    u32                       wb_cap;       // wb_buf allocation size
    u32                       wb_len;       // staged byte count
    u64                       wb_off;       // run start offset
    u64                       wb_base;      // append anchor (valid iff wb_known)
    u64                       wb_since;     // when the run's first byte came (valid iff wb_len)
    u64                       wb_run;       // the newest run's number
    struct poll_waiter_list   wb_waiters;   // who waits for a flight to end
    bool                      wb_ended;     // one has, and the list is still to be walked
    bool                      wb_aging;     // the ager has queued a flush of it (12.7)
    // The open's last descriptor has closed: nobody reads wb_err any more, so who loses
    // a run says so. wb_untold is that loss until wb_unlock has let the lock go.
    bool                      wb_closed;
    int                       wb_untold;    // a negative errno, 0 = none
    // LARDER-DESIGN 12.6 (vote M23): the open's entry while it is the file's
    // one holder on this client, and its own Spoor for a leg's reference.
    struct dev9p_wb_reg       wb_reg;
    struct Spoor             *wb_spoor;
    // Votes M27, M30a: the sequence of the last lost run of this file the open
    // has been told of, sampled at open; under the client's wb_loss lock after.
    u64                       wb_errseq;
};

// Cached-open bounds (FID-LIFECYCLE section 3.3; the CF-3 bounce-budget class --
// the snapshot is user-drivable kernel heap). Per-file cap: beyond it the fid
// RTs amortize against the read volume anyway (the target is the small go-cache
// file, ~1.6 pages measured). Global outstanding-bytes budget: GLOBAL, not
// per-Proc -- a cached-open fd crosses Proc boundaries (rfork inheritance,
// handle transfer), so a per-Proc charge would unbalance at close-by-inheritor.
// Exhaustion degrades the fast path only (the fallback is the normal open).
#define DEV9P_CO_MAX_SIZE  (128u * 1024u)
#define DEV9P_CO_BUDGET    (8u * 1024u * 1024u)

#ifdef KERNEL_TESTS
// Diagnostics: bytes currently held by live cached-open snapshots (the global
// budget's occupancy). Tests assert the charge/uncharge balance.
u64 dev9p_co_budget_used(void);
#endif // KERNEL_TESTS

// Write-behind bounds (F1, LARDER-DESIGN section 12; the DEV9P_CO_* class).
// Per-run buffer cap: two msize payloads -- steady-state staging turns the
// measured 4-KiB write dribble into full-msize wire writes. Stage-size cap:
// a bigger write is already wire-efficient and would stretch the copy held
// under the priv spinlock -- it flushes the run then writes through. Global
// outstanding-staged-bytes budget: GLOBAL, not per-Proc -- the priv crosses
// Proc boundaries (handle_dup / rfork inheritance / the #926 close-at-exit
// runs in whichever holder dies last), so a per-Proc charge would unbalance
// at close-by-inheritor, exactly the DEV9P_CO_BUDGET reasoning above.
// Exhaustion degrades to write-through (the strict-mount behavior).
#define DEV9P_WB_CAP        (256u * 1024u)
#define DEV9P_WB_STAGE_MAX  (32u * 1024u)
#define DEV9P_WB_BUDGET     (8u * 1024u * 1024u)
// How old a run may get (LARDER-DESIGN 12.7).
#define DEV9P_WB_AGE_NS     1000000000ull

// The ager's thread: sleeps while nothing is held, then has each run flushed a
// second after its first byte.
void dev9p_wb_ager_main(void);

#ifdef KERNEL_TESTS
// Diagnostics: bytes currently held by live staged-run buffers (the global
// wb budget's occupancy). Tests assert the charge/uncharge balance.
u64 dev9p_wb_budget_used(void);

// Diagnostics: waits for a peer's flush, one for each flight that was waited out.
u64 dev9p_wb_flush_sleeps(void);

// Diagnostics: runs another open's operation landed for a file's holder
// (LARDER-DESIGN 12.6); registry entries now (holders, and closer jobs that
// took a holder's place); waits a leg took for a run on its way to a closer.
u64 dev9p_wb_holder_flushes(void);
u32 dev9p_wb_holders(void);
u64 dev9p_wb_leg_waits(void);
// Sleeps those waits took (every leg wait sleeps, a user thread's included).
u64 dev9p_wb_leg_sleeps(void);
// Looks again of a dying thread's close, for a run on its way to a closer.
u64 dev9p_wb_queue_waits(void);

// The holder registry's test hooks (votes M24, M24a): the pins standing on
// (cl, path) now; a static pin linked or unlinked by hand; a static entry with
// no holder, as a closer job carrying a run is; and the release a failed test
// needs, which unlinks every entry and pin of cl and returns how many.
u32  dev9p_wb_pins(struct p9_client *cl, u64 path);
void dev9p_wb_test_pin(struct p9_client *cl, u64 path, bool on);
void dev9p_wb_test_job(struct p9_client *cl, u64 path, bool on);
// The same entry for a file named by a generation: a holder of another generation
// registers beside it, so it can stand between two holders.
void dev9p_wb_test_job_gen(struct p9_client *cl, u64 path, u64 gen, bool on);
u32  dev9p_wb_test_purge(struct p9_client *cl);
// One look of the ager's as if it were `now`: when the next is due, or 0. And the
// moment the open's run began, 0 with none.
u64  dev9p_wb_sweep_for_test(u64 now);
// The ager's body, once: asleep until something is held, then until all of it is on
// its way.
void dev9p_wb_ager_turn_for_test(void);
u64  dev9p_wb_since_for_test(struct Spoor *c);
bool dev9p_wb_ager_armed_for_test(void);
int  dev9p_wb_queue_for_test(struct Spoor *c);   // a closer's flush of c's run, now
// A hook run once, with no lock held, the next time a thread comes to one of these.
enum dev9p_window {
    DEV9P_WINDOW_LOOK,      // a leg, before it looks for a holder
    DEV9P_WINDOW_LEG,       // a leg that found a run held, between its look and its flush
    DEV9P_WINDOW_SWEEP,     // the ager, behind its look at every holder
    DEV9P_WINDOW_REPORT,    // an fsync of a plain file, between its leg and its loss report
    DEV9P_WINDOW_SERVE,     // an fstat, behind the Larder's answer
    DEV9P_WINDOW_GIVEN,     // the ager, behind a run it queued
    DEV9P_WINDOW_LAST_REF,  // a last reference with a run, before a job takes the run
    DEV9P_WINDOW_HAND_OFF,  // the same, between that and the job's place in the queue
    DEV9P_WINDOWS
};
void dev9p_wb_test_window(enum dev9p_window w, void (*fn)(void *), void *arg);
// Another thread's flush of c's run, by hand: it begins; it lands and nothing is held
// behind it; it lands, and before anybody looks the file's writer has the next run in
// the air; or a caught note has ended it, with the run kept.
enum dev9p_flight { DEV9P_FLIGHT_BEGINS, DEV9P_FLIGHT_LANDS, DEV9P_FLIGHT_NEXT, DEV9P_FLIGHT_GIVEN_UP };
void dev9p_wb_test_flight(struct Spoor *c, enum dev9p_flight what);
// A lost run recorded by hand (vote M27).
void dev9p_wb_test_loss(struct p9_client *cl, u64 path, int err);
void dev9p_wb_test_loss_gen(struct p9_client *cl, u64 path, u64 gen, int err);
// Close-job allocations to fail from now on (the hand-off's no-job arm); returns
// the count it replaces.
u32  dev9p_wb_fail_close_jobs_for_test(u32 n);
// Run buffers to fail likewise (a write's no-memory arm).
u32  dev9p_wb_fail_buffers_for_test(u32 n);
// The runner's release, after every test: the failures asked for, the windows and
// the budget bias a failed test left set, cleared; which were, as bits, a window's
// at its own place above DEV9P_TEST_KNOB_WINDOW.
enum {
    DEV9P_TEST_KNOB_CLOSE_JOB = 1u << 0,
    DEV9P_TEST_KNOB_BUDGET    = 1u << 1,
    DEV9P_TEST_KNOB_BUFFER    = 1u << 2,
    DEV9P_TEST_KNOB_WINDOW    = 1u << 3,
};
u32  dev9p_wb_test_release_knobs(void);

// Test-only: bias the wb budget occupancy by +/-n (a signed add). Lets the
// budget-denial fallback be exercised without minting DEV9P_WB_BUDGET worth
// of live runs. Balanced add/subtract pairs only; never in production paths.
void dev9p_wb_budget_bias_for_test(s64 n);
#endif // KERNEL_TESTS

#define DEV9P_PRIV_MAGIC 0x44395050u   // "D9PP" little-endian

// Initialize the dev9p subsystem. Idempotent guard extincts on
// re-call. Must run after spoor_init + dev_init (registers dev9p in
// the bestiary). Called from boot bring-up in `kernel/main.c`.
void dev9p_init(void);

// Construct the root Spoor of a 9P-mounted tree.
//
// Returns a new Spoor backed by dev9p whose aux = (client, root_fid).
// `client` must be in OPEN state (handshake completed; root_fid
// bound). The returned Spoor's `fid_owned` is FALSE — closing this
// Spoor does NOT clunk root_fid (the caller manages the root fid +
// client lifecycle).
//
// Subsequent walks through this Spoor take fresh fids (p9_client_walk);
// those walk-derived Spoors have `fid_owned = true` and clunk their
// fids on close.
//
// Returns NULL on:
//   - client == NULL or not in OPEN state
//   - SLUB OOM (spoor_alloc or kmalloc)
struct Spoor *dev9p_attach_client(struct p9_client *client, u32 root_fid);

// ARCH 21.12 part 7: give back this session's kernel fids for a walk about to
// wait or be refused -- every parked directory fid, then every idle image whose
// file is on this session -- each Tclunk sent for a Proc that is (`exempt`) or is
// not exempt; one that cannot be sent goes to `owner`'s closer. c->lock not held;
// may sleep. Returns how many fids it gave back.
int dev9p_reclaim(struct p9_client *cl, struct p9_attached *owner, bool exempt);

// Resolve a dev9p-backed Spoor to its (p9_client, 9P fid) -- the Loom
// submit-time pin (I-30; docs/LOOM.md §8.5) reads these to dispatch an async op
// directly to the engine. Returns 0 on success (*out_client + *out_fid set), -1
// if `c` is not a dev9p Spoor (dc != DEV9P_DC) or its priv is missing/corrupt.
// The returned client pointer is valid only while the caller holds a ref on `c`
// (a live dev9p Spoor implies a live client -- dev9p's lifecycle invariant).
int dev9p_client_fid(struct Spoor *c, struct p9_client **out_client, u32 *out_fid);

// The dev9p side of a Loom registration: a staged write-behind run is flushed,
// the Spoor stops staging and its Larder pages are dropped, so no Loom op
// meets bytes still staged. May wait for the server. 0 (also for a non-dev9p
// Spoor), or a negative errno: one latched by an earlier flush, or this
// flush's, with the run still staged when a death ended it.
int dev9p_loom_register(struct Spoor *c);

// Weft-6b-2 data drive: try the zero-copy write path for a /net data fd whose
// SYS_WRITE buffer points INTO its weft-bound shared ring. The kernel validates
// the descriptor against the flow's private ring view (the I-30 validator-once)
// and issues Tweftio(WRITE); netd reads the ring in place + replies the count.
// Returns 1 if handled (*accepted = bytes moved), 0 if NOT a weft write (the
// caller falls back to the byte-copy path), or a negative errno (the server's, or
// -T_E_IO). Called from the write syscall handler with the caller's user VA
// (before any copy-in).
int dev9p_weft_try_write(struct Spoor *spoor, u64 ubuf_va, u32 len, u32 *accepted);

// Weft-6b-3 data drive (RX): try the zero-copy read path for a /net data fd whose
// SYS_READ buffer points INTO its weft-bound shared ring. The kernel validates the
// destination descriptor against the flow's private ring view (the I-30
// validator-once) and issues Tweftio(READ); netd recvs IN PLACE into the ring +
// replies the count. Returns 1 if handled (*got = bytes recv'd, written directly
// into the guest's ring), 0 if NOT a weft read (the caller falls back to the
// byte-copy path), or a negative errno, as above. Called from the read syscall
// handler with the caller's user VA; on a handled read the handler does NO
// uaccess_store (netd already wrote the bytes into the guest's shared mapping).
int dev9p_weft_try_read(struct Spoor *spoor, u64 ubuf_va, u32 len, u32 *got);

// Resolve a dev9p-backed Spoor to its `struct dev9p_priv *` (dc + magic gated;
// NULL if `c` is not a live dev9p Spoor). Exposed for kernel/dev9p_poll.c (the
// readiness bridge reads p->poll + p->client + p->fid) + the dev9p_poll tests.
struct dev9p_priv *dev9p_priv_of(struct Spoor *c);

// LR-1 (HAUL-DESIGN 4.8): does `c` belong to a 9P session whose attacher or
// /srv poster declared it remote? A lock-free read of a flag stamped before the
// session's root published; the caller's reference on `c` keeps its priv and
// client alive. False for anything that is not a dev9p Spoor with a valid priv.
// Read by territory_format_ns (the label) and, as dev9p's Dev.remote, by the
// resolver, which contains a link the session serves beneath the mount it was
// reached through (DISTRO 4.6) -- a narrowing; the declaration grants nothing.
bool dev9p_spoor_remote(struct Spoor *c);

// Name a session ROOT by the file its session came over (operator vote
// 2026-09-28): `transport`'s namespace name, else its device char. The attach
// handlers call it between minting the root and publishing it (I-33's
// set-before-publish). Only an unstamped root takes it -- a walked or
// cached-open priv is left alone -- and it cannot fail: the name is shared by
// reference, never copied.
void dev9p_stamp_origin(struct Spoor *root, const struct Spoor *transport);

// The name dev9p_stamp_origin gave a session root: true with *name (borrowed;
// alive while the caller holds `c`), or with *name NULL and *dc the file's
// device char. False for anything else. Its one caller is territory_format_ns.
bool dev9p_spoor_origin(struct Spoor *c, const struct Path **name, char *dc);

// #99: the create errno accessor for sys_walk_create_handler. Returns the errno
// dev9p_create recorded for the last create failure on this Spoor -- clamped to
// the syscall passthrough range [-4095, -2] so it reaches EL0 as the true POSIX
// errno (e.g. -T_E_EXIST). Self-gating: returns -1 (the prior generic-failure
// sentinel) for a non-dev9p Spoor, an unrecorded value, or an out-of-range one.
s64 dev9p_create_errno(struct Spoor *c);

// M7 (IDENTITY-DESIGN 9.7): may a Proc of `principal` that holds `caps` create
// through the 9P session `c` belongs to? True for one of the session's two
// recorded ends (p9_client_set_ends), and for a holder of CAP_DAC_OVERRIDE,
// which imperium confers, or CAP_HOSTOWNER where BOTH ends are PRINCIPAL_SYSTEM,
// since the server then names the system as the creator (M158). Never for PRINCIPAL_INVALID, so a session whose ends were
// never stamped admits no create. A Spoor of any other Dev is not a 9P session
// and answers true; a dev9p Spoor without a valid priv answers false.
bool dev9p_create_admits(struct Spoor *c, u32 principal, caps_t caps);
// Failed Tlopen cause in [-4095,-2], otherwise -1; only before clunk.
s64 dev9p_open_errno(struct Spoor *c);

// =============================================================================
// dev9p's remote readiness -- the SAMPLE/ARM bridge (net-6b-2b, #98; NET-DESIGN
// section 12.2, specs/net_poll.tla). Defined in kernel/dev9p_poll.c.
// =============================================================================

struct poll_snap;

// The Dev `.poll_snapshot` slot (<thylacine/dev.h> documents the contract). For a
// QTPOLL file it sends the snapshot read (offset =
// the requested events | P9_POLL_SNAPSHOT), which the server answers at once;
// any other dev9p file is answered here, POSIX always-ready
// (`events & POLL_REQUESTABLE`).
void dev9p_poll_snapshot(struct Spoor *c, short events, struct poll_snap *s);

// The Dev `.poll_snapshot_release` slot: flush the snapshot if unanswered (the
// c->lock barrier), unlink it, free it.
void dev9p_poll_snapshot_release(struct Spoor *c, struct poll_snap *s);

// The Dev `.poll_arm` slot: register `pw` on the Spoor's poll-state hook list,
// then ensure an arm (offset = the events) covering them is on the wire. 1 =
// armed; 0 = a shortage (no memory, no free tag, a full send ring) or a dead
// session left the file uncovered.
int dev9p_poll_arm(struct Spoor *c, short events, struct poll_waiter *pw);

// Initialize the global poll-pump registry + lock + kthread rendez. Idempotent.
// Call once at boot, before spawning the pump kthread.
void dev9p_poll_init(void);

// The global poll-pump kthread entry (the cons_poll console_mgr + Loom-4 SQPOLL
// analog). Spawned once at boot via thread_create(kproc(), dev9p_poll_pump_main).
// Drives the 9P elected reader for every client with an arm or a snapshot out
// (borrowing the client through a session ref), walks the poll-state hook lists
// when an arm is answered (in process context), reaps answered arms, and
// garbage-collects stranded ones. Snapshots are their pollers' to release.
// Reads too for every session whose server waits for a reader
// (docs/SRV-DRAIN-DESIGN.md).
void dev9p_poll_pump_main(void);

// Release a priv's poll state at dev9p_close (#294 cancel-at-close,
// specs/net_poll_teardown.tla). A registered poller holds the Spoor obj-ref, so
// poll_list is empty at close, but an outstanding readiness op may still be live
// (it pins the refcounted poll-state + the session, NOT the Spoor). This grabs +
// cancels that op at the client (Tflush) -- so the subsequent `ready`-fd Tclunk in
// dev9p_close frees the netd slot deterministically without orphaning the held
// readiness Tread -- and drops the priv's poll-state ref.
void dev9p_poll_priv_release(struct dev9p_priv *p);

#ifdef KERNEL_TESTS
// Test accessors (test_dev9p): the arm registry's length, and the snapshots still
// linked. Let a test assert a teardown (a count back to its baseline) without
// exposing the static registries.
u32 dev9p_poll_op_count_for_test(void);
u32 dev9p_poll_snap_count_for_test(void);

// Test accessor: the poll-pump kthread is asleep on its park (so it is pumping no
// client). A test waits for it before destroying a client the kthread served.
bool dev9p_poll_parked_for_test(void);
#endif // KERNEL_TESTS

// Test hook: the poll collector's mode. dev9p_poll_test_gc_release is the
// runner's release after every test (back to RUN; whether it was left set).
enum dev9p_poll_test_gc_mode {
    DEV9P_POLL_GC_RUN  = 0,   // collect stranded arms (production)
    DEV9P_POLL_GC_SKIP = 1,   // leave them for a close to cancel
    DEV9P_POLL_GC_HOLD = 2,   // stop between the collect and the frees
    DEV9P_POLL_HOOK_HOLD = 3, // stop before the hooks, over a starved session's emptied ring
    DEV9P_POLL_MARK_HOLD = 4, // stop before the hook of a session that is starved still
};
#ifdef KERNEL_TESTS
void dev9p_poll_test_gc(enum dev9p_poll_test_gc_mode mode);
bool dev9p_poll_gc_held_for_test(void);
bool dev9p_poll_test_gc_release(void);
#endif // KERNEL_TESTS

#ifdef KERNEL_TESTS
// Tests only: run fn(arg) holding the poll lock through its own wrappers, so a
// walk owed inside drains at their release; and whether that lock is held now.
void dev9p_poll_test_under_lock(void (*fn)(void *), void *arg);
bool dev9p_poll_test_lock_held(void);
void dev9p_poll_test_set_prepared(void (*fn)(void));
bool dev9p_poll_test_prepared_release(void);
#endif

#endif  // THYLACINE_DEV9P_H

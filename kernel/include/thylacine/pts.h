// The pts registry (PTY-1c) -- the kernel-side pts identity that makes the
// PTY signal seam realizable (PTY-DESIGN.md section 3, round-1 F1/F2 +
// round-2 R2-F1/R2-F4).
//
// The design names this "KObj_Pts". The realization is a gen-stamped kernel
// REGISTRY (the Weft share_id shape, kernel/weft.c), NOT a handle-table
// kobj kind: no terminal-byte/signal authority handle exists. HI-1 watch
// Spoors observe ownership only and recheck the caller; the pts is named EITHER by a `pts_id` the
// kernel returned to the registered server (ptyfs) OR by resolving a
// slave/master fd the caller already holds (the grant-is-the-share
// correlation). This is the recorded ABI narrowing, flagged at signoff.
//
// The correlation model (server-mediated, at both ends -- R2-F1):
//
//   ptyfs (server)                          the kernel
//   --------------                          ----------
//   serves a /dev/ptmx open                 SYS_PTY_REGISTER(MINT,
//     -> mints pty pair N,                    conn_fd, master_qid)
//        rebinds the fid onto                 -> pts_mint: stamp a registry
//        the master qid                          entry { server_pid,
//                                                 (conn, master_qid) },
//                                                 return pts_id (gen|idx)
//   serves a /dev/pts/<n> open              SYS_PTY_REGISTER(SLAVE,
//     -> replies Rlopen with the              conn_fd, slave_qid, pts_id)
//        slave qid                            -> pts_bind_slave: add the
//                                                (conn, slave_qid) binding
//
//   a slave-fd holder (the shell)           pts_resolve_spoor(fd's Spoor):
//     calls SYS_TTY_ACQUIRE /                 fd -> dev9p client -> the
//     SET_FG / GET_FG (PTY-1d)                underlying SrvConn (transport
//                                             downcast) + the Spoor's qid
//                                             -> registry match -> pts_id
//
// Both endpoints of one connection share ONE `struct SrvConn` (the server's
// accepted conn Spoor and the client mount's dev9p transport wrap the same
// object), so pointer identity is the correlation key. Each binding HOLDS a
// srvconn_ref, so a registered pointer can never be freed-and-reused while
// bound (no ABA); the resolve only ever POINTER-COMPARES a candidate against
// ref-held bindings -- it never dereferences it -- so a non-matching or
// stale candidate fails closed.
//
// Authority (R2-F4): minting is gated at the syscall on the caller being a
// SERVER-endpoint conn-Spoor holder + carrying PROC_FLAG_MAY_POST_SERVICE
// (the trusted-service tier -- the Weft-7 F1 registry-squat lesson; only a
// flag holder can post a service and therefore be a 9P server at all, so
// the check is defense-in-depth). SLAVE binds and FREE are gated on the
// MINTING server's pid (u32, monotonically allocated, never reused) -- a
// second server, or a restarted ptyfs under a new pid, cannot mutate
// another instance's entries; reclaim after a server death is the torn-conn
// lazy GC at mint (a dead server's conns are TORN by its handle-close
// teardown, #841's server-endpoint-always-tears-down).
//
// The gen (round-1 F11 / SA-8): every returned pts_id carries the slot's
// generation; free bumps it before the index is reusable, so a stale id --
// held across a free + re-mint -- fails every later lookup instead of
// mis-routing to the new occupant (the netd slot-gen / net-3d F1 lesson).
//
// Controlling-terminal state (ct_sid / fg_pgid) lives ON the entry --
// kernel state, never server-held (the F1 seam) -- zeroed at mint; PTY-1d's
// acquisition / tcsetpgrp syscalls are the only mutators.
//
// Locking: `g_pts_lock` covers the registry and interaction pool. The HI-1
// path takes process lifecycle before pts; poll registration nests its list
// lock under pts. A wake pin protects the list after pts is released.
// srvconn_ref (atomic) is taken under it; srvconn_unref is NEVER called
// under it (the last unref tears down + frees, which takes chan/slab locks
// -- the #847 leaf discipline): drops are staged and run after release.
// srvconn_is_live (reads cn->state, a leaf) nests under g_pts_lock; nothing
// in srvconn/devsrv takes g_pts_lock, so the order is acyclic.

#ifndef THYLACINE_PTS_H
#define THYLACINE_PTS_H

#include <thylacine/types.h>

struct Proc;
struct SrvConn;
struct Spoor;

// Registry bounds. PTS_MAX matches WEFT_MAX_SHARES (64 concurrent ptys is
// ample for v1.0 -- tmux-scale); PTS_BINDINGS_MAX covers the master + the
// slave binding on the v1.0 shared mount, with slack for per-user mounts
// (a slave open served on a second connection binds a second row).
#define PTS_MAX          64
#define PTS_BINDINGS_MAX 4

// A pts_id encodes (gen << 16 | idx); gen is never 0, so a valid id is
// always > 0 and the error space (negative -T_E_*) never collides.
#define PTS_IDX_BITS     16

// Mint a pts: record the master-side (cn, master_qid) binding + the minting
// server, return the gen-stamped pts_id (> 0). Fails: -T_E_INVAL (bad args;
// master_qid 0 is reserved -- it is the dev9p attach-root qid), -T_E_EXIST
// ((cn, master_qid) already bound to a live pts), -T_E_AGAIN (registry full
// and no torn-conn entry to reclaim). Takes a srvconn_ref on `cn` for the
// binding's lifetime.
s64 pts_mint(struct Proc *server, struct SrvConn *cn, u64 master_qid);

// Bind a slave-side (cn, slave_qid) to an existing pts. Idempotent for an
// identical re-bind (the same slave re-opened on the same connection has
// the same qid). Fails: -T_E_INVAL (bad args / stale or malformed pts_id),
// -T_E_ACCES (caller is not the minting server), -T_E_EXIST ((cn, qid)
// bound to a DIFFERENT live pts -- a qid resolves to at most one pts),
// -T_E_NOMEM (the entry's binding rows are full).
int pts_bind_slave(struct Proc *server, struct SrvConn *cn, u64 slave_qid,
                   u64 pts_id);

// Free a pts: drop every binding's srvconn_ref, bump the slot gen (stale
// ids fail from here on), clear the entry. Fails: -T_E_INVAL (stale or
// malformed id), -T_E_ACCES (not the minting server).
int pts_free(struct Proc *server, u64 pts_id);

#ifdef KERNEL_TESTS
// Resolve a (connection, qid) to its live pts_id, or -T_E_NOENT. Pure
// registry scan -- `cn` is only pointer-compared against ref-held bindings,
// never dereferenced, so any candidate pointer is safe. `is_master_out`
// (optional) reports which side matched: PTY-1d's acquisition requires a
// SLAVE binding (POSIX acquisition happens at slave open), while tcgetpgrp
// is legal from either end.
s64 pts_resolve_conn_qid(struct SrvConn *cn, u64 qid, bool *is_master_out);
#endif // KERNEL_TESTS

// Resolve an fd's Spoor to its pts: dev9p Spoor -> the kernel 9P client ->
// the underlying SrvConn (srvconn-transport downcast; NULL for loopback /
// spoor-backed clients, which can never carry a pts) -> the (cn, qid)
// lookup above. -T_E_INVAL for a non-dev9p Spoor; -T_E_NOENT for no match.
s64 pts_resolve_spoor(struct Spoor *sp, bool *is_master_out);

// What job control says about a read of (cn, qid) by `p` (PTY-DESIGN 4.2). A
// file that is no terminal, a master, and the terminal of another session or of
// none are FREE: there is nobody to ask. Without a `p` (a Loom ring whose creator is
// gone) any session's terminal is BEHIND.
enum pts_reader { PTS_READ_FREE, PTS_READ_FRONT, PTS_READ_BEHIND };
enum pts_reader pts_reader_of(const struct Proc *p, struct Spoor *sp);

// The extraction half of the resolve, for the PTY-1d syscall fronts (which
// gate on the registry entry themselves): dev9p Spoor -> (underlying
// SrvConn, qid.path). Same identity-only contract on the returned pointer.
// 0 on success; -T_E_INVAL (non-dev9p) / -T_E_NOENT (not srvconn-backed).
int pts_spoor_conn_qid(struct Spoor *sp, struct SrvConn **cn_out,
                       u64 *qid_out);

// =============================================================================
// PTY-1d: the tty seam + the controlling-terminal syscalls' cores
// (PTY-DESIGN.md section 3). The seam property: the server can NEVER name a
// process group -- pts_tty_signal routes pts -> its controlling session ->
// that session's fg_pgid; the slave-side cores mutate only the pts the
// caller's fd resolves to. All POSIX-EPERM contours answer -T_E_ACCES (the
// errno.h -1-alias rule).
// =============================================================================

// The server's sole signal authority: report a signal-class event on a pts
// it MINTED (server_pid + the gen validate under g_pts_lock). Routes the
// class's note to the controlling session's foreground group via
// notes_post_pgrp; TTY_SIG_HUP additionally reaches the controlling process
// (the session leader) when it is not in the foreground group (F13's two
// POSIX carrier-loss targets); TTY_SIG_TSTP (live since PTY-1f) routes to
// proc_job_stop_pgrp instead -- the job-control stop fan (the per-member
// catchability gate: a caught susp is a note, never a stop [R2-F3]; the
// orphaned-group discard; the default STOP + the PTY-1e stop report).
// Returns the posted/affected count (0 when the pts has
// no controlling session -- a terminal nobody controls routes nowhere);
// -T_E_ACCES (not the minting server); -T_E_INVAL (stale id / bad class).
// The route targets are SNAPSHOTTED under the gen-valid lock hold and the
// posts run after release (no g_pts_lock -> g_proc_table_lock nesting); a
// concurrent free/re-mint cannot redirect an in-flight signal (the fg value
// was captured while the id was valid -- the F11 property), and a post to a
// group that emptied in the window is the benign POSIX race.
s64 pts_tty_signal(struct Proc *server, u64 pts_id, u32 sig_class);

// Controlling-terminal acquisition (the POSIX dance, F7): the caller must
// be a session leader (sid == pid) whose session has no controlling
// terminal yet; the (cn, qid) must be a SLAVE binding (POSIX acquisition
// happens at slave open; a master-side fd answers -T_E_INVAL). A pts
// already controlled by ANOTHER session is never stolen (-T_E_ACCES; the
// caller's own -> 0, the second-open-inherits idempotency). On success the
// kernel binds session <-> pts and seats fg_pgid = the leader's pgid.
s64 pts_tty_acquire(struct Proc *p, struct SrvConn *cn, u64 qid);

// tcsetpgrp: seat `pgid` as the pts's foreground group. The caller must be
// in the pts's controlling session (-T_E_ACCES) and `pgid` must name a
// group with an ALIVE member in that session (proc_pgrp_in_session; checked
// UNLOCKED before the seat -- a group that empties in the window is the
// benign POSIX race, fixed by the next tcsetpgrp). -T_E_NOENT for an
// unbound (cn, qid).
s64 pts_tty_set_fg(struct Proc *p, struct SrvConn *cn, u64 qid, u32 pgid);

// The same, but only while `expected` is the foreground group: -T_E_BUSY else, asked last
// and in the hold that seats, with nothing changed. 0 expects nothing.
s64 pts_tty_set_fg_if(struct Proc *p, struct SrvConn *cn, u64 qid, u32 pgid, u32 expected);

// tcsetpgrp for a child that does not exist yet (SPAWN_EXT_JOB): may_set_fg answers what
// set_fg would, but for the group, and changes nothing; seat_fg_locked does it.
s64 pts_tty_may_set_fg(struct Proc *p, const struct SrvConn *cn, u64 qid);

// tcgetpgrp: read the foreground pgid (0 = none seated). A MASTER-side fd
// reads unconditionally (the terminal emulator owns the terminal); a
// SLAVE-side fd requires the caller in the controlling session.
s64 pts_tty_get_fg(struct Proc *p, struct SrvConn *cn, u64 qid);

// SYS_TTY_CONT (PTY-1f; signed off 2026-07-17): resume job-stopped `pgid`
// via a slave fd of the caller's controlling terminal -- the shell's
// `fg`/`bg` path. Gated exactly like tcsetpgrp (session membership of pgid
// checked UNLOCKED, then the binding + ct-session gates under g_pts_lock),
// then the proc_job_cont_pgrp fan with the registry leaf RELEASED (tty:cont
// note per member + the per-owner job resume -- a debugger-stopped member
// re-parks, StopCompatI39). Returns the visited-member count; -T_E_ACCES
// (pgid not a live group in the caller's session / not the caller's
// controlling terminal); -T_E_NOENT (unbound fd); -T_E_INVAL.
s64 pts_tty_cont(struct Proc *p, struct SrvConn *cn, u64 qid, u32 pgid);


// HI-1: process-lifecycle lock precedes pts. These are kernel-only arguments;
// the syscall front captures transport identities and marshals user records.
#include <thylacine/syscall.h>
struct poll_waiter;
struct pts_interaction_call {
    u64 binding_id;
    u64 pts_id;
    u64 observer_stripes;
    struct t_pty_interaction_check request;
    struct t_pty_interaction_state state;
    void *reservation;
    struct poll_waiter *waiter;
    short events;
};
#define PTS_INTERACTION_RESERVE_WATCH 32u
#define PTS_INTERACTION_PUBLISH_WATCH 33u
#define PTS_INTERACTION_READ_WATCH 34u
#define PTS_INTERACTION_POLL_WATCH 35u
// The sole lock-taking process wrapper. No allocation/uaccess while held.
s64 proc_pts_interaction(struct Proc *p, u64 op, struct pts_interaction_call *call);
// The bindings a change under g_proc_table_lock must wake, as pool slot
// indices (small enough for the exit and exec frames). Any number of pollers may
// be on a binding's list, so no walk runs under that lock (specs/poll_owed.tla):
// the caller runs pts_interaction_wake after its release. Each listed binding
// holds a wake reference until then.
struct pts_wakes {
    u8  slot[PTS_MAX];
    u32 n;
};
// The following two helpers REQUIRE the process lifecycle lock.
struct Proc *proc_pts_live_locked(u64 stripes);
s64 pts_interaction_locked(struct Proc *p, u64 op, struct pts_interaction_call *call,
                           struct pts_wakes *w);
void pts_interaction_invalidate_locked(struct Proc *p, bool retire_role, struct pts_wakes *w);
void pts_interaction_wake(struct pts_wakes *w);
// REQUIRES the process lifecycle lock, under which `pgid` has a live member in `sid`. A
// terminal that has gone, or that `sid` no longer controls, is left alone.
void pts_tty_seat_fg_locked(const struct SrvConn *cn, u64 qid, u32 sid, u32 pgid,
                            struct pts_wakes *w);
// Allocate only after reserving one of the two bounded watcher slots.
struct Spoor *pts_interaction_watch(struct Proc *p, u64 binding_id, s64 *error);

#ifdef KERNEL_TESTS
// Boot-fixture boundaries only; absent from the lean production kernel.
bool pts_interaction_test_counters(u64 binding_id, u64 epoch, u64 revision);
u64 pts_interaction_test_exchange_next_id(u64 next);
s64 sys_pty_register_test_native(u64 op, u64 a1, u64 a2, u64 a3);
// Every terminal the registry holds, freed, and no hang-up posted for it: a finished test's
// session has nobody left to tell. With them the bindings, watched or not, and a seeded next ID.
// Returns how many there were.
u32 pts_test_release(void);
#endif

#endif // THYLACINE_PTS_H

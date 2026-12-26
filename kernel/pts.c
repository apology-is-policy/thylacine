// The pts registry (PTY-1c). See <thylacine/pts.h> for the model, the
// authority anchors, and the locking contract; PTY-DESIGN.md section 3 is
// the binding design.

#include <thylacine/pts.h>
#include <thylacine/dev.h>
#include <thylacine/poll.h>
#include <thylacine/thread.h>
#include <thylacine/extinction.h>
#include <thylacine/cons.h>
#include <thylacine/9p_client.h>
#include <thylacine/9p_srvconn_transport.h>
#include <thylacine/dev9p.h>
#include <thylacine/errno.h>
#include <thylacine/notes.h>
#include <thylacine/proc.h>
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>
#include <thylacine/srvconn.h>
#include <thylacine/syscall.h>   // the TTY_SIG_* class ABI
#include <thylacine/visibility.h>

struct pts_binding {
    bool            used;
    bool            master;    // the mint-side binding vs a slave-serve one
    struct SrvConn *conn;      // srvconn_ref held while bound (no ABA)
    u64             qid;       // qid.path on that connection
};

struct pts_entry {
    bool live;
    u32  gen;          // 0 = virgin slot; stamped >= 1 at mint; bumped at free
    u32  server_pid;   // the minting server (pids are never reused)
    struct pts_binding bindings[PTS_BINDINGS_MAX];
    // Controlling-terminal state -- kernel-owned (the F1 seam). Zeroed at
    // mint; PTY-1d's acquisition / tcsetpgrp are the only mutators. 0 = none.
    u32  ct_sid;
    u32  fg_pgid;
    u64 interaction_epoch;
    bool interaction_disabled;
};

static struct pts_entry g_pts[PTS_MAX];
static spin_lock_t      g_pts_lock;

// No namespace attachment: these watch Spoors can only be minted from an
// existing role-bound binding. The static pool also bounds retired watches.
struct pti_binding;
struct pti_watch {
    struct pti_binding *binding;
    u64 seen;
    bool reserved;
    unsigned role;
};
struct pti_binding {
    bool used, live;
    u64 id, pts_id, binder, observer, acknowledged, subject, revision;
    u32 binder_pid, principal;
    u32 wake_refs;
    struct pti_watch watches[2];
    struct poll_waiter_list pollers;
};
static struct pti_binding g_pti[PTS_MAX];
static u64 g_pti_next_id = 1;
static struct pti_binding *pti_change_locked(struct pts_entry *e, bool retire);
static void pti_wake(struct pti_binding *b);


// Decode + validate a pts_id against the live registry. Lock held by caller.
static struct pts_entry *pts_lookup_locked(u64 pts_id) {
    u32 idx = (u32)(pts_id & ((1u << PTS_IDX_BITS) - 1u));
    u32 gen = (u32)(pts_id >> PTS_IDX_BITS);
    if (pts_id == 0 || (pts_id >> (PTS_IDX_BITS + 32)) != 0 ||
        idx >= PTS_MAX || gen == 0) return NULL;
    struct pts_entry *e = &g_pts[idx];
    if (!e->live || e->gen != gen) return NULL;
    return e;
}

static u64 pts_id_of_locked(const struct pts_entry *e) {
    u32 idx = (u32)(e - g_pts);
    return ((u64)e->gen << PTS_IDX_BITS) | idx;
}

// True iff (cn, qid) is bound on any LIVE entry; reports where. Lock held.
static struct pts_entry *pts_find_binding_locked(const struct SrvConn *cn, u64 qid,
                                                 struct pts_binding **b_out) {
    for (u32 i = 0; i < PTS_MAX; i++) {
        struct pts_entry *e = &g_pts[i];
        if (!e->live) continue;
        for (u32 j = 0; j < PTS_BINDINGS_MAX; j++) {
            struct pts_binding *b = &e->bindings[j];
            if (b->used && b->conn == cn && b->qid == qid) {
                if (b_out) *b_out = b;
                return e;
            }
        }
    }
    return NULL;
}

// Clear an entry: stage its binding conns for the caller to srvconn_unref
// AFTER g_pts_lock drops (the last unref tears down + frees -- chan/slab
// locks; never under the registry leaf), and stage the controlling-terminal
// snapshot (ct_sid, fg_pgid) for the caller's F8 teardown fan -- ALSO after
// release (the F11 no-nesting discipline: no note post / proc-table walk
// under g_pts_lock). Bumps the gen so every stale id fails from here on.
// Lock held.
static int pts_clear_locked(struct pts_entry *e,
                            struct SrvConn *drop[PTS_BINDINGS_MAX],
                            u32 *ct_sid_out, u32 *fg_out, struct pti_binding **wake) {
    *wake = pti_change_locked(e, true);
    int ndrop = 0;
    for (u32 j = 0; j < PTS_BINDINGS_MAX; j++) {
        if (e->bindings[j].used) drop[ndrop++] = e->bindings[j].conn;
        e->bindings[j] = (struct pts_binding){0};
    }
    if (ct_sid_out) *ct_sid_out = e->ct_sid;
    if (fg_out)     *fg_out     = e->fg_pgid;
    e->live       = false;
    e->server_pid = 0;
    e->ct_sid     = 0;
    e->fg_pgid    = 0;
    e->gen++;
    if (e->gen == 0) e->gen = 1;   // u32 wrap backstop; 0 stays "virgin"
    return ndrop;
}

// F8 (PTY-1f): the pts-teardown carrier-loss fan, run with g_pts_lock
// RELEASED on the (ct_sid, fg) snapshot pts_clear_locked staged. The pts is
// gone (explicit FREE, or GC of a dead server's entry) -- POSIX modem-hangup:
// tty:hup to the foreground group AND (F13) the controlling process (the
// session leader) when it sits outside the fg group, THEN tty:cont + the
// job-resume to the fg group, per-member hup-before-cont (POSIX 2.4.3's
// order -- the resume lets an uncaught hup's terminate actually run, and a
// hup-catching survivor actually handle it; "no group stranded with a dead
// SIGCONT source"). Groups stopped via this pts that are NOT the fg at
// teardown (the shell re-seated itself after a ^Z -- the standard sequence)
// are covered by the composition, not tracked provenance: the shell/leader
// receives this hup; if it dies, proc_become_zombie_locked's orphan rule
// delivers hup+cont to its newly-orphaned stopped groups; if it catches the
// hup and survives, its slave fd still resolves (the registry compares
// POINTERS -- a TORN conn still matches), so SYS_TTY_CONT keeps working...
// on the still-LIVE entry. Once the entry is FREED that path dies with it --
// the hup-surviving-shell-with-stopped-bg-jobs corner is a recorded v1.x
// seam (a kill-authority SIGCONT). `caller` feeds proc_getpgid's leader
// lookup (any Proc may query -- PTY-1a).
static void pts_teardown_fan(struct Proc *caller, u32 ct_sid, u32 fg) {
    if (ct_sid == 0 || fg == 0) return;   // nobody controlled this terminal
    (void)notes_post_pgrp(fg, NOTE_NAME_TTY_HUP, 0);
    s64 lp = proc_getpgid(caller, (int)ct_sid);
    if (lp > 0 && (u32)lp != fg)
        (void)notes_post_pid((int)ct_sid, NOTE_NAME_TTY_HUP, 0);
    (void)proc_job_cont_pgrp(fg);
}

// Reclaim ONE entry whose every binding conn is torn (a dead server's conns
// are TORN by its handle-close teardown), making room for the caller's mint.
// A live slave conn on an otherwise-dead entry blocks reclaim -- conservative;
// the pts may still be serving through that side. srvconn_is_live reads
// cn->state (LIVE -> TORN is monotonic), a leaf nested under g_pts_lock.
// PTY-1f (F8): the reclaimed entry's (ct_sid, fg) is staged for the caller's
// post-release pts_teardown_fan -- a dead server's controlled session gets
// its carrier-loss hup + the stopped-fg resume at GC time (lazy: at the next
// mint-full; the interim is covered by the orphan rule + the torn-conn
// SYS_TTY_CONT resolve, see pts_teardown_fan's composition note).
static struct pts_entry *pts_gc_one_locked(struct SrvConn *drop[PTS_BINDINGS_MAX],
                                           int *ndrop_out,
                                           u32 *ct_sid_out, u32 *fg_out, struct pti_binding **wake) {
    for (u32 i = 0; i < PTS_MAX; i++) {
        struct pts_entry *e = &g_pts[i];
        if (!e->live) continue;
        bool all_torn = true;
        for (u32 j = 0; j < PTS_BINDINGS_MAX && all_torn; j++) {
            if (e->bindings[j].used && srvconn_is_live(e->bindings[j].conn))
                all_torn = false;
        }
        if (all_torn) {
            *ndrop_out = pts_clear_locked(e, drop, ct_sid_out, fg_out, wake);
            return e;
        }
    }
    return NULL;
}

s64 pts_mint(struct Proc *server, struct SrvConn *cn, u64 master_qid) {
    if (!server || !cn || master_qid == 0) return -T_E_INVAL;

    struct SrvConn *drop[PTS_BINDINGS_MAX];
    int ndrop = 0;
    struct pti_binding *wake = NULL;
    u32 gc_ct_sid = 0, gc_fg = 0;   // the GC'd entry's F8 fan snapshot
    s64 ret;

    spin_lock(&g_pts_lock);
    if (pts_find_binding_locked(cn, master_qid, NULL)) {
        ret = -T_E_EXIST;
        goto out;
    }
    struct pts_entry *e = NULL;
    for (u32 i = 0; i < PTS_MAX; i++) {
        if (!g_pts[i].live) { e = &g_pts[i]; break; }
    }
    if (!e) e = pts_gc_one_locked(drop, &ndrop, &gc_ct_sid, &gc_fg, &wake);
    if (!e) {
        ret = -T_E_AGAIN;
        goto out;
    }
    if (e->gen == 0) e->gen = 1;   // virgin slot's first generation
    e->live       = true;
    e->server_pid = (u32)server->pid;
    e->ct_sid     = 0;
    e->fg_pgid    = 0;
    e->interaction_epoch = 1;
    e->interaction_disabled = false;
    srvconn_ref(cn);               // atomic; safe under the spinlock
    e->bindings[0] = (struct pts_binding){
        .used = true, .master = true, .conn = cn, .qid = master_qid,
    };
    ret = (s64)pts_id_of_locked(e);
out:
    spin_unlock(&g_pts_lock);
    pti_wake(wake);
    for (int k = 0; k < ndrop; k++) srvconn_unref(drop[k]);
    // F8: the GC victim's carrier-loss fan -- after the lock + the unrefs
    // (the fan takes g_proc_table_lock + note queue locks; never under the
    // registry leaf). The minter is the proc_getpgid query caller.
    pts_teardown_fan(server, gc_ct_sid, gc_fg);
    return ret;
}

int pts_bind_slave(struct Proc *server, struct SrvConn *cn, u64 slave_qid,
                   u64 pts_id) {
    if (!server || !cn || slave_qid == 0) return -T_E_INVAL;

    int ret;
    spin_lock(&g_pts_lock);
    struct pts_entry *e = pts_lookup_locked(pts_id);
    if (!e) {
        ret = -T_E_INVAL;
        goto out;
    }
    if (e->server_pid != (u32)server->pid) {
        ret = -T_E_ACCES;
        goto out;
    }
    struct pts_entry *holder = pts_find_binding_locked(cn, slave_qid, NULL);
    if (holder == e) {
        ret = 0;                   // identical re-bind: idempotent
        goto out;
    }
    if (holder) {
        ret = -T_E_EXIST;          // bound to a DIFFERENT live pts
        goto out;
    }
    struct pts_binding *b = NULL;
    for (u32 j = 0; j < PTS_BINDINGS_MAX; j++) {
        if (!e->bindings[j].used) { b = &e->bindings[j]; break; }
    }
    if (!b) {
        ret = -T_E_NOMEM;
        goto out;
    }
    srvconn_ref(cn);
    *b = (struct pts_binding){
        .used = true, .master = false, .conn = cn, .qid = slave_qid,
    };
    ret = 0;
out:
    spin_unlock(&g_pts_lock);
    return ret;
}

int pts_free(struct Proc *server, u64 pts_id) {
    if (!server) return -T_E_INVAL;

    struct SrvConn *drop[PTS_BINDINGS_MAX];
    int ndrop = 0;
    struct pti_binding *wake = NULL;
    u32 ct_sid = 0, fg = 0;
    int ret;

    spin_lock(&g_pts_lock);
    struct pts_entry *e = pts_lookup_locked(pts_id);
    if (!e) {
        ret = -T_E_INVAL;
    } else if (e->server_pid != (u32)server->pid) {
        ret = -T_E_ACCES;
    } else {
        ndrop = pts_clear_locked(e, drop, &ct_sid, &fg, &wake);
        ret = 0;
    }
    spin_unlock(&g_pts_lock);
    pti_wake(wake);
    for (int k = 0; k < ndrop; k++) srvconn_unref(drop[k]);
    // F8: the explicit-FREE (last-master-close) carrier-loss fan, after the
    // lock + the unrefs. (ct_sid, fg) stay 0 on the error arms -> no-op.
    pts_teardown_fan(server, ct_sid, fg);
    return ret;
}

VISIBLE_IF_KERNEL_TESTS
s64 pts_resolve_conn_qid(struct SrvConn *cn, u64 qid, bool *is_master_out) {
    if (!cn || qid == 0) return -T_E_INVAL;

    s64 ret = -T_E_NOENT;
    spin_lock(&g_pts_lock);
    struct pts_binding *b = NULL;
    struct pts_entry *e = pts_find_binding_locked(cn, qid, &b);
    if (e) {
        if (is_master_out) *is_master_out = b->master;
        ret = (s64)pts_id_of_locked(e);
    }
    spin_unlock(&g_pts_lock);
    return ret;
}

int pts_spoor_conn_qid(struct Spoor *sp, struct SrvConn **cn_out,
                       u64 *qid_out) {
    if (!sp || !cn_out || !qid_out) return -T_E_INVAL;
    struct p9_client *cl = NULL;
    if (dev9p_client_fid(sp, &cl, NULL) != 0 || !cl) return -T_E_INVAL;
    // The transport downcast: NULL for a loopback / spoor-backed client --
    // those sessions carry no SrvConn, so no pts can be registered on them
    // and the resolve fails closed. The returned pointer is only ever
    // pointer-compared against ref-held bindings (pts.h contract).
    struct SrvConn *cn = p9_srvconn_transport_conn(cl);
    if (!cn) return -T_E_NOENT;
    *cn_out  = cn;
    *qid_out = sp->qid.path;
    return 0;
}

s64 pts_resolve_spoor(struct Spoor *sp, bool *is_master_out) {
    struct SrvConn *cn = NULL;
    u64 qid = 0;
    int rc = pts_spoor_conn_qid(sp, &cn, &qid);
    if (rc != 0) return (s64)rc;
    return pts_resolve_conn_qid(cn, qid, is_master_out);
}

enum pts_reader pts_reader_of(const struct Proc *p, struct Spoor *sp) {
    struct SrvConn *cn = NULL;
    u64 qid = 0;
    if (pts_spoor_conn_qid(sp, &cn, &qid) != 0 || qid == 0) return PTS_READ_FREE;
    enum pts_reader r = PTS_READ_FREE;
    spin_lock(&g_pts_lock);
    struct pts_binding *b = NULL;
    const struct pts_entry *e = pts_find_binding_locked(cn, qid, &b);
    if (e && !b->master && e->ct_sid != 0 && (!p || e->ct_sid == p->sid))
        r = !p || (e->fg_pgid != 0 && e->fg_pgid != p->pgid) ? PTS_READ_BEHIND : PTS_READ_FRONT;
    spin_unlock(&g_pts_lock);
    return r;
}

// =============================================================================
// PTY-1d: the tty seam + controlling-terminal cores (pts.h contracts).
// =============================================================================

// The carrier-loss witness: one diag line per hangup the seam routes (or
// cannot route), so a pts whose leader outlives its master can be read off
// the console log rather than inferred.
static void pts_hup_diag(u64 pts_id, u32 ct_sid, u32 fg, s64 posted) {
    u8 bytes[CONS_DIAG_LINE_MAX];
    struct cons_diag_line dl;
    cons_diag_line_init(&dl, bytes, sizeof(bytes));
    cons_diag_line_puts(&dl, "pts: carrier loss pts_id=");
    cons_diag_line_putdec(&dl, pts_id);
    cons_diag_line_puts(&dl, " ct_sid=");
    cons_diag_line_putdec(&dl, (u64)ct_sid);
    cons_diag_line_puts(&dl, " fg=");
    cons_diag_line_putdec(&dl, (u64)fg);
    if (posted < 0) {
        cons_diag_line_puts(&dl, " -> nobody controls it\n");
    } else {
        cons_diag_line_puts(&dl, " -> tty:hup posted to ");
        cons_diag_line_putdec(&dl, (u64)posted);
        cons_diag_line_puts(&dl, "\n");
    }
    cons_diag_line_emit(&dl);
}

s64 pts_tty_signal(struct Proc *server, u64 pts_id, u32 sig_class) {
    if (!server) return -T_E_INVAL;
    if (sig_class < TTY_SIG_INT || sig_class > TTY_SIG_HUP) return -T_E_INVAL;

    u32 ct_sid, fg;
    spin_lock(&g_pts_lock);
    struct pts_entry *e = pts_lookup_locked(pts_id);
    if (!e) {
        spin_unlock(&g_pts_lock);
        return -T_E_INVAL;
    }
    if (e->server_pid != (u32)server->pid) {
        spin_unlock(&g_pts_lock);
        return -T_E_ACCES;
    }
    ct_sid = e->ct_sid;
    fg     = e->fg_pgid;
    spin_unlock(&g_pts_lock);

    // PTY-1f: the suspend class is LIVE -- the job-control stop fan-out
    // (proc_job_stop_pgrp: per-member catchability gate [a caught susp is a
    // note, not a stop -- R2-F3] + the orphaned-group discard + the default
    // STOP with the PTY-1e stop report). Runs with g_pts_lock RELEASED on
    // the snapshot, exactly like the note fans below (the F11 no-nesting
    // discipline). No controlling session / no fg seated -> 0, like INT.
    if (sig_class == TTY_SIG_TSTP) {
        if (ct_sid == 0 || fg == 0) return 0;
        return (s64)proc_job_stop_pgrp(fg);
    }

    const char *name;
    switch (sig_class) {
    case TTY_SIG_INT:   name = NOTE_NAME_INTERRUPT; break;
    case TTY_SIG_QUIT:  name = NOTE_NAME_TTY_QUIT;  break;
    case TTY_SIG_WINCH: name = NOTE_NAME_TTY_WINCH; break;
    default:            name = NOTE_NAME_TTY_HUP;   break;
    }
    if (ct_sid == 0 || fg == 0) {
        if (sig_class == TTY_SIG_HUP) pts_hup_diag(pts_id, ct_sid, fg, -1);
        return 0;   // nobody controls this terminal
    }

    s64 n = (s64)notes_post_pgrp(fg, name, 0);
    if (sig_class == TTY_SIG_HUP) {
        // F13: carrier loss also reaches the controlling process (the
        // session leader, pid == ct_sid) when it is not in the foreground
        // group. proc_getpgid answers for a ZOMBIE leader too; the ALIVE
        // gate lives in notes_post_pid.
        s64 lp = proc_getpgid(server, (int)ct_sid);
        if (lp > 0 && (u32)lp != fg)
            n += (s64)notes_post_pid((int)ct_sid, name, 0);
        pts_hup_diag(pts_id, ct_sid, fg, n);
    }
    return n;
}

s64 pts_tty_acquire(struct Proc *p, struct SrvConn *cn, u64 qid) {
    if (!p || !cn || qid == 0) return -T_E_INVAL;
    if (p->sid != (u32)p->pid) return -T_E_ACCES;   // not a session leader
    // The leader's own sid is self-stable (only setsid mutates it, self-
    // only); pgid is racy-benign in principle but a session leader's pgid
    // is pinned == pid (setpgid rejects session-leader targets).
    u32 sid  = p->sid;
    u32 pgid = p->pgid;

    s64 ret;
    struct pti_binding *wake = NULL;
    spin_lock(&g_pts_lock);
    struct pts_binding *b = NULL;
    struct pts_entry *e = pts_find_binding_locked(cn, qid, &b);
    if (!e) {
        ret = -T_E_NOENT;
    } else if (b->master) {
        ret = -T_E_INVAL;              // acquisition is a slave-side act
    } else if (e->ct_sid == sid) {
        ret = 0;                       // already ours: the second open inherits
    } else if (e->ct_sid != 0) {
        ret = -T_E_ACCES;              // another session's terminal: no steal
    } else {
        // One session, at most one controlling terminal (POSIX): reject if
        // this session already controls a different pts.
        bool has = false;
        for (u32 i = 0; i < PTS_MAX && !has; i++) {
            if (g_pts[i].live && g_pts[i].ct_sid == sid) has = true;
        }
        if (has) {
            ret = -T_E_ACCES;
        } else {
            e->ct_sid  = sid;
            e->fg_pgid = pgid;
            ret = 0;
        }
    }
    if (ret == 0) wake = pti_change_locked(e, false);
    spin_unlock(&g_pts_lock);
    pti_wake(wake);
    return ret;
}

s64 pts_tty_may_set_fg(struct Proc *p, const struct SrvConn *cn, u64 qid) {
    if (!p || !cn || qid == 0)  return -T_E_INVAL;
    spin_lock(&g_pts_lock);
    struct pts_binding *b = NULL;
    struct pts_entry *e = pts_find_binding_locked(cn, qid, &b);
    s64 ret = !e ? -T_E_NOENT : (e->ct_sid == 0 || e->ct_sid != p->sid) ? -T_E_ACCES : 0;
    spin_unlock(&g_pts_lock);
    return ret;
}

s64 pts_tty_set_fg(struct Proc *p, struct SrvConn *cn, u64 qid, u32 pgid) {
    return pts_tty_set_fg_if(p, cn, qid, pgid, 0);
}

s64 pts_tty_set_fg_if(struct Proc *p, struct SrvConn *cn, u64 qid, u32 pgid, u32 expected) {
    if (!p || !cn || qid == 0)  return -T_E_INVAL;
    if (pgid == 0 || (s32)pgid < 0) return -T_E_INVAL;
    // The membership gate runs UNLOCKED before the seat (no g_pts_lock ->
    // g_proc_table_lock nesting); the group-empties-in-the-window race is
    // the benign POSIX one (pts.h contract).
    if (!proc_pgrp_in_session(pgid, p->sid)) return -T_E_ACCES;

    s64 ret;
    struct pti_binding *wake = NULL;
    spin_lock(&g_pts_lock);
    struct pts_binding *b = NULL;
    struct pts_entry *e = pts_find_binding_locked(cn, qid, &b);
    if (!e) {
        ret = -T_E_NOENT;
    } else if (e->ct_sid == 0 || e->ct_sid != p->sid) {
        ret = -T_E_ACCES;              // not the caller's controlling terminal
    } else if (expected != 0 && e->fg_pgid != expected) {
        ret = -T_E_BUSY;
    } else {
        e->fg_pgid = pgid;
        ret = 0;
    }
    if (ret == 0) wake = pti_change_locked(e, false);
    spin_unlock(&g_pts_lock);
    pti_wake(wake);
    return ret;
}

// PTY-1f (SYS_TTY_CONT = 98, user-signed-off 2026-07-17): the shell's
// `fg`/`bg` resume -- the ONE named path by which a session member resumes a
// job-stopped group in its session (F4 keeps tty:cont kernel-synthetic-only
// on the POST axis; F8 covers only the teardown cont; ordinary kill covers
// only one's OWN group). Gated EXACTLY like SET_FG: the membership check
// runs UNLOCKED before the seat lookup (no g_pts_lock -> g_proc_table_lock
// nesting; the group-empties-in-the-window race is the benign POSIX one),
// then the binding + controlling-session gates under the registry leaf,
// then -- with g_pts_lock RELEASED -- the proc_job_cont_pgrp fan (tty:cont
// note + the per-owner job resume; a debugger-stopped member re-parks:
// StopCompatI39). The target group need NOT be the fg (bg resumes a
// background job) and need not be stopped (the cont note still posts --
// POSIX SIGCONT semantics). Works on a TORN conn (the resolve is pure
// pointer identity), so a shell whose ptyfs died can still resume its jobs
// while the registry entry lives.
s64 pts_tty_cont(struct Proc *p, struct SrvConn *cn, u64 qid, u32 pgid) {
    if (!p || !cn || qid == 0)      return -T_E_INVAL;
    if (pgid == 0 || (s32)pgid < 0) return -T_E_INVAL;
    if (!proc_pgrp_in_session(pgid, p->sid)) return -T_E_ACCES;

    s64 ret;
    spin_lock(&g_pts_lock);
    struct pts_binding *b = NULL;
    struct pts_entry *e = pts_find_binding_locked(cn, qid, &b);
    if (!e) {
        ret = -T_E_NOENT;
    } else if (e->ct_sid == 0 || e->ct_sid != p->sid) {
        ret = -T_E_ACCES;              // not the caller's controlling terminal
    } else {
        ret = 0;
    }
    spin_unlock(&g_pts_lock);
    if (ret == 0)
        ret = (s64)proc_job_cont_pgrp(pgid);
    return ret;
}

s64 pts_tty_get_fg(struct Proc *p, struct SrvConn *cn, u64 qid) {
    if (!p || !cn || qid == 0) return -T_E_INVAL;

    s64 ret;
    spin_lock(&g_pts_lock);
    struct pts_binding *b = NULL;
    struct pts_entry *e = pts_find_binding_locked(cn, qid, &b);
    if (!e) {
        ret = -T_E_NOENT;
    } else if (!b->master && (e->ct_sid == 0 || e->ct_sid != p->sid)) {
        ret = -T_E_ACCES;              // a slave read needs session membership
    } else {
        ret = (s64)e->fg_pgid;         // 0 = none seated
    }
    spin_unlock(&g_pts_lock);
    return ret;
}

// =============================================================================
// HI-1: bounded terminal ownership observations. Public definitions are in
// syscall.h; the frontend supplies only identities extracted from held Spoors.
// Everything ending in _locked below runs with g_pts_lock. The main operation
// and lifecycle hooks additionally hold g_proc_table_lock (in that order).
// =============================================================================

static struct pti_binding *pti_lookup_locked(u64 id) {
    if (!id || id > PTY_INTERACTION_ID_MAX) return NULL;
    for (u32 i = 0; i < PTS_MAX; ++i)
        if (g_pti[i].used && g_pti[i].id == id) return &g_pti[i];
    return NULL;
}

static void pti_collect_locked(struct pti_binding *b) {
    if (!b->live && !b->wake_refs &&
        !b->watches[0].reserved && !b->watches[1].reserved)
        b->used = false;
}

static struct pti_binding *pti_retire_locked(struct pti_binding *b) {
    if (!b || !b->live) return NULL;
    b->live = false;
    b->acknowledged = b->subject = 0;
    if (b->revision != ~(u64)0) ++b->revision;
    ++b->wake_refs;
    return b;
}

// The temporary reference prevents close/rebind from recycling the list between
// the pts unlock and this wake. The pool slot itself has static storage.
static void pti_wake(struct pti_binding *b) {
    if (!b) return;
    poll_waiter_list_wake(&b->pollers);
    spin_lock(&g_pts_lock);
    if (!b->wake_refs) extinction("pts interaction: unbalanced wake");
    --b->wake_refs;
    pti_collect_locked(b);
    spin_unlock(&g_pts_lock);
}

static struct pti_binding *pti_change_locked(struct pts_entry *e, bool retire) {
    if (!e) return NULL;
    if (!retire && !e->interaction_disabled) {
        if (e->interaction_epoch == ~(u64)0) e->interaction_disabled = true;
        else ++e->interaction_epoch;
    }
    u64 pts_id = pts_id_of_locked(e);
    for (u32 i = 0; i < PTS_MAX; ++i) {
        struct pti_binding *b = &g_pti[i];
        if (!b->used || !b->live || b->pts_id != pts_id) continue;
        if (retire || e->interaction_disabled || b->revision == ~(u64)0)
            return pti_retire_locked(b);
        b->acknowledged = b->subject = 0;
        ++b->revision;
        ++b->wake_refs;
        return b;
    }
    return NULL;
}

_Static_assert(PTS_MAX <= 256u, "a pts_wakes slot index is a u8");

static void pti_wake_later(struct pts_wakes *w, struct pti_binding *b) {
    if (!b) return;
    if (w->n >= PTS_MAX) extinction("pts interaction: wake batch overflow");
    w->slot[w->n++] = (u8)(b - g_pti);
}

void pts_tty_seat_fg_locked(const struct SrvConn *cn, u64 qid, u32 sid, u32 pgid,
                            struct pts_wakes *w) {
    struct pti_binding *nb = NULL;
    spin_lock(&g_pts_lock);
    struct pts_binding *b = NULL;
    struct pts_entry *e = pts_find_binding_locked(cn, qid, &b);
    if (e && e->ct_sid != 0 && e->ct_sid == sid) {
        e->fg_pgid = pgid;
        nb = pti_change_locked(e, false);
    }
    spin_unlock(&g_pts_lock);
    pti_wake_later(w, nb);
}

void pts_interaction_wake(struct pts_wakes *w) {
    for (u32 i = 0; i < w->n; ++i) pti_wake(&g_pti[w->slot[i]]);
    w->n = 0;
}

void pts_interaction_invalidate_locked(struct Proc *p, bool retire_role, struct pts_wakes *w) {
    // Called before group/exec/death publication, with lifecycle held. No
    // process-table callback or lookup while pts is held on this path.
    u64 who = proc_stripes(p);
    spin_lock(&g_pts_lock);
    for (u32 i = 0; i < PTS_MAX; ++i) {
        struct pti_binding *b = &g_pti[i], *nb = NULL;
        if (!b->used || !b->live) continue;
        if (retire_role && (b->binder == who || b->observer == who))
            nb = pti_retire_locked(b);
        else if (b->subject == who)
            nb = pti_change_locked(pts_lookup_locked(b->pts_id), false);
        pti_wake_later(w, nb);
    }
    spin_unlock(&g_pts_lock);
}

static void pti_snapshot_locked(struct pti_binding *b, struct pts_entry *e,
                                 struct t_pty_interaction_state *out) {
    *out = (struct t_pty_interaction_state){
        .version = PTY_INTERACTION_VERSION,
        .flags = PTY_INTERACTION_LIVE |
            (b->acknowledged == e->interaction_epoch ? PTY_INTERACTION_ACKNOWLEDGED : 0),
        .binding_id = b->id, .pts_id = b->pts_id,
        .foreground_epoch = e->interaction_epoch,
        .acknowledged_epoch = b->acknowledged, .revision = b->revision,
        .controlling_sid = e->ct_sid, .foreground_pgid = e->fg_pgid,
        .subject_stripes = b->subject, .binder_stripes = b->binder,
        .binder_pid = b->binder_pid,
    };
}

static void pti_watch_release(struct pti_watch *w) {
    spin_lock(&g_pts_lock);
    struct pti_binding *b = w->binding;
    if (!w->reserved) extinction("pts interaction: duplicate watch close");
    w->reserved = false;
    pti_collect_locked(b);
    spin_unlock(&g_pts_lock);
}

// Process pointers are borrowed under the lifecycle lock. Do not retain them in
// a binding or return them to userspace. Group, principal and incarnation are
// checked in the SAME lock interval as epoch/nomination state.
s64 pts_interaction_locked(struct Proc *p, u64 op, struct pts_interaction_call *c,
                           struct pts_wakes *wakes) {
    s64 result = -T_E_INVAL;
    struct pti_binding *wake = NULL, *b = NULL;
    struct pts_entry *e = NULL;
    u64 who = proc_stripes(p);
    // The image's taint, not the word's alone (votes 120 + 122): the space's
    // records and its share family's, read in O(1) and without as->lock. The
    // lifecycle lock held across both keeps it current.
    bool tainted = (op == PTY_INTERACTION_BIND) && proc_image_tainted_locked(p);
    spin_lock(&g_pts_lock);
    if (op == PTY_INTERACTION_BIND) {
        e = pts_lookup_locked(c->pts_id);
        struct Proc *observer = proc_pts_live_locked(c->observer_stripes);
        if (!e || !observer) { result = -T_E_NOENT; goto done; }
        u32 flags = __atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE);
        u32 seal = PROC_FLAG_NOTRACE | PROC_FLAG_NODUMP;
        if ((flags & seal) != seal || tainted) {
            result = -T_E_ACCES; goto done;
        }
        if (e->interaction_disabled || g_pti_next_id > PTY_INTERACTION_ID_MAX) {
            result = -T_E_NOSPC; goto done;
        }
        for (u32 i = 0; i < PTS_MAX; ++i) {
            if (g_pti[i].used && g_pti[i].live && g_pti[i].pts_id == c->pts_id) {
                result = -T_E_BUSY; goto done;
            }
            if (!g_pti[i].used && !b) b = &g_pti[i];
        }
        if (!b) { result = -T_E_NOSPC; goto done; }
        *b = (struct pti_binding){
            .used = true, .live = true, .id = g_pti_next_id++, .pts_id = c->pts_id,
            .binder = who, .observer = c->observer_stripes,
            .binder_pid = (u32)p->pid,
            .principal = __atomic_load_n(&p->principal_id, __ATOMIC_ACQUIRE), .revision = 1,
        };
        poll_waiter_list_init(&b->pollers);
        for (unsigned i = 0; i < 2; ++i) {
            b->watches[i].binding = b;
            b->watches[i].role = i;
        }
        result = (s64)b->id;
        goto done;
    }
    b = pti_lookup_locked(c->binding_id);
    if (!b) { result = -T_E_NOENT; goto done; }
    if (who != b->binder && who != b->observer) { result = -T_E_ACCES; goto done; }
    struct pti_watch *w = NULL;
    if (op == PTS_INTERACTION_READ_WATCH || op == PTS_INTERACTION_POLL_WATCH ||
        op == PTS_INTERACTION_PUBLISH_WATCH) {
        w = c->reservation;
        if (!w || (w != &b->watches[0] && w != &b->watches[1]) || !w->reserved ||
            who != (w->role ? b->observer : b->binder)) {
            result = -T_E_ACCES; goto done;
        }
        if (!b->live) {
            result = op == PTS_INTERACTION_READ_WATCH ? 0 :
                     op == PTS_INTERACTION_POLL_WATCH ? POLLHUP : -T_E_NOENT;
            goto done;
        }
    }
    e = pts_lookup_locked(b->pts_id);
    if (!b->live || !e || !proc_pts_live_locked(b->binder) ||
        !proc_pts_live_locked(b->observer)) { result = -T_E_NOENT; goto done; }
    switch (op) {
    case PTY_INTERACTION_UNBIND:
        wake = pti_retire_locked(b); result = 0; break;
    case PTY_INTERACTION_STATE:
        pti_snapshot_locked(b, e, &c->state); result = 0; break;
    case PTY_INTERACTION_ACK:
    case PTY_INTERACTION_CHECK: {
        const struct t_pty_interaction_check *r = &c->request;
        if (r->version != PTY_INTERACTION_VERSION || r->size != sizeof(*r) ||
            !r->expected_epoch || (op == PTY_INTERACTION_CHECK && !r->subject_stripes))
            break;
        if (who != b->observer) { result = -T_E_ACCES; break; }
        if (r->expected_epoch != e->interaction_epoch) { result = -T_E_AGAIN; break; }
        if (r->subject_stripes) {
            struct Proc *subject = proc_pts_live_locked(r->subject_stripes);
            if (!subject) { result = -T_E_NOENT; break; }
            if (!e->ct_sid || !e->fg_pgid || subject->sid != e->ct_sid ||
                subject->pgid != e->fg_pgid ||
                __atomic_load_n(&subject->principal_id, __ATOMIC_ACQUIRE) != b->principal) {
                result = -T_E_ACCES; break;
            }
        }
        if (op == PTY_INTERACTION_CHECK) {
            result = b->acknowledged == e->interaction_epoch &&
                     b->subject == r->subject_stripes ? 0 : -T_E_AGAIN;
            break;
        }
        if (b->acknowledged == e->interaction_epoch && b->subject == r->subject_stripes) {
            result = 0; break; // identical ACK changes no durable state
        }
        if (b->revision == ~(u64)0) {
            wake = pti_retire_locked(b); result = -T_E_NOENT; break;
        }
        b->acknowledged = e->interaction_epoch;
        b->subject = r->subject_stripes;
        ++b->revision;
        ++b->wake_refs;
        wake = b;
        result = 0;
        break;
    }
    case PTS_INTERACTION_RESERVE_WATCH:
        w = &b->watches[who == b->observer ? 1 : 0];
        if (w->reserved) { result = -T_E_BUSY; break; }
        w->reserved = true; w->seen = 0;
        c->reservation = w;
        result = 0; break;
    case PTS_INTERACTION_PUBLISH_WATCH:
        result = 0; break;
    case PTS_INTERACTION_READ_WATCH:
        if (w->seen == b->revision) { result = -T_E_AGAIN; break; }
        pti_snapshot_locked(b, e, &c->state);
        w->seen = b->revision;
        result = sizeof(c->state); break;
    case PTS_INTERACTION_POLL_WATCH:
        if (c->waiter) poll_waiter_list_register(&b->pollers, c->waiter);
        result = (w->seen != b->revision) ? (c->events & POLLIN) : 0;
        break;
    default: break;
    }
done:
    spin_unlock(&g_pts_lock);
    pti_wake_later(wakes, wake);
    return result;
}

static struct Proc *pti_caller(void) {
    struct Thread *t = current_thread();
    return t ? t->proc : NULL;
}

static long pti_read(struct Spoor *sp, void *buf, long n, s64 off) {
    (void)off;
    if (!(sp->flag & COPEN)) return -T_E_BADF;
    if (!buf || n < (long)sizeof(struct t_pty_interaction_state)) return -T_E_INVAL;
    struct pti_watch *w = sp->aux;
    struct pts_interaction_call c = { .binding_id = w->binding->id, .reservation = w };
    s64 ret = proc_pts_interaction(pti_caller(), PTS_INTERACTION_READ_WATCH, &c);
    if (ret > 0) {
        // Dev.read accepts an arbitrary byte-aligned kernel scratch buffer.
        const u8 *src = (const u8 *)&c.state;
        for (u64 i = 0; i < sizeof(c.state); ++i) ((u8 *)buf)[i] = src[i];
    }
    return (long)ret;
}

static short pti_poll(struct Spoor *sp, short events, struct poll_waiter *pw) {
    if (!(sp->flag & COPEN)) return POLLERR;
    struct pti_watch *w = sp->aux;
    struct pts_interaction_call c = {
        .binding_id = w->binding->id, .reservation = w, .events = events, .waiter = pw,
    };
    s64 ret = proc_pts_interaction(pti_caller(), PTS_INTERACTION_POLL_WATCH, &c);
    return ret < 0 ? POLLERR : (short)ret;
}

static int pti_close(struct Spoor *sp) {
    if ((sp->flag & COPEN) && sp->aux) pti_watch_release(sp->aux);
    sp->aux = NULL;
    return 0;
}

// Distinct private Dev identity; no attach/walk/register and no namespace path.
// Permission, exec-backing, write and seek all stay disabled by default.
static struct Dev pti_dev = { .dc = 'T', .name = "pts-watch",
    .read = pti_read, .poll = pti_poll, .close = pti_close };

struct Spoor *pts_interaction_watch(struct Proc *p, u64 binding_id, s64 *error) {
    struct pts_interaction_call c = { .binding_id = binding_id };
    *error = proc_pts_interaction(p, PTS_INTERACTION_RESERVE_WATCH, &c);
    if (*error < 0) return NULL;
    struct Spoor *sp = spoor_alloc(&pti_dev); // outside lifecycle and pts locks
    if (!sp) {
        pti_watch_release(c.reservation); *error = -T_E_NOMEM; return NULL;
    }
    sp->aux = c.reservation;
    sp->flag = COPEN;
    sp->qid.path = binding_id;
    *error = proc_pts_interaction(p, PTS_INTERACTION_PUBLISH_WATCH, &c);
    if (*error < 0) { spoor_clunk(sp); return NULL; }
    return sp;
}

#ifdef KERNEL_TESTS
// Boundary injection is linked only into the boot-test kernel. It neither
// extends the native operation range nor provides a production control path.
bool pts_interaction_test_counters(u64 binding_id, u64 epoch, u64 revision) {
    spin_lock(&g_pts_lock);
    struct pti_binding *b = pti_lookup_locked(binding_id);
    struct pts_entry *e = b && b->live ? pts_lookup_locked(b->pts_id) : NULL;
    bool okay = e && epoch && revision;
    if (okay) { e->interaction_epoch = epoch; b->revision = revision; }
    spin_unlock(&g_pts_lock);
    return okay;
}

// The ID that a fixture's seed has put aside, until the fixture brings it back.
static u64 g_pti_seeded_over;

// Only an EMPTY pool may be seeded/reset: no live observer or retired watcher
// can see IDs jump back when the fixture restores the boot allocator afterward.
u64 pts_interaction_test_exchange_next_id(u64 next) {
    if (!next || next > PTY_INTERACTION_ID_MAX + 1) return 0;
    spin_lock(&g_pts_lock);
    for (u32 i = 0; i < PTS_MAX; ++i) {
        if (g_pti[i].used) { spin_unlock(&g_pts_lock); return 0; }
    }
    u64 previous = g_pti_next_id;
    if (next == g_pti_seeded_over) g_pti_seeded_over = 0;
    else if (!g_pti_seeded_over && next != previous) g_pti_seeded_over = previous;
    g_pti_next_id = next;
    spin_unlock(&g_pts_lock);
    return previous;
}

u32 pts_test_release(void) {
    u32 freed = 0;
    for (u32 i = 0; i < PTS_MAX; i++) {
        struct SrvConn *drop[PTS_BINDINGS_MAX];
        struct pti_binding *wake = NULL;
        int ndrop = 0;
        spin_lock(&g_pts_lock);
        if (g_pts[i].live) {
            ndrop = pts_clear_locked(&g_pts[i], drop, NULL, NULL, &wake);
            freed++;
        }
        spin_unlock(&g_pts_lock);
        pti_wake(wake);
        for (int k = 0; k < ndrop; k++) srvconn_unref(drop[k]);
    }
    // A binding is retired by now, and keeps its place in the pool for a watch whose Spoor the test has
    // lost: nobody will close that one.
    spin_lock(&g_pts_lock);
    for (u32 i = 0; i < PTS_MAX; i++) {
        if (!g_pti[i].used) continue;
        g_pti[i] = (struct pti_binding){ 0 };
        freed++;
    }
    if (g_pti_seeded_over) {
        g_pti_next_id = g_pti_seeded_over;
        g_pti_seeded_over = 0;
        freed++;
    }
    spin_unlock(&g_pts_lock);
    return freed;
}
#endif

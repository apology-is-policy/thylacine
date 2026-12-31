// devsrv — the /srv service registry Dev + per-connection layer.
//
// Per ARCHITECTURE.md §9.4 + CORVUS-DESIGN.md §6. `/srv` is a kernel Dev
// (Plan 9's `#s`) by which a userspace 9P server registers a name with
// SYS_POST_SERVICE; the kernel mints + mediates per-connection client
// access. `devsrv` is deliberately distinct from `dev9p` so a Spoor
// walked out of `/srv` is structurally a KObj_Srv kernel object —
// non-transferable, which keeps the kernel-stamped peer identity behind
// it unforgeable.
//
// P5-corvus-srv-impl-a2 landed the service registry + the devsrv Dev's
// attach + SYS_POST_SERVICE. P5-corvus-srv-impl-a3b adds the
// per-connection layer:
//   - the accept backlog on struct SrvService;
//   - devsrv_open_connect — the open=connect path (SYS_OPEN on /srv/<name>):
//     mint a SrvConn, enqueue it, and return the connection endpoint Spoor
//     (a dev9p root for 9P-mode, a CSRVCLIENT conn Spoor for byte-mode);
//   - srv_accept_blocking — the poster's blocking accept (SYS_SRV_ACCEPT);
//   - the devsrv walk op + the connection-Spoor read/write/close ops;
//   - srv_proc_exit_notify draining a dead poster's backlog.
//
// stalk-3a (STALK-DESIGN.md §5.1) makes the registry NAMESPACE-RESIDENT:
// the single static registry becomes a heap-allocated, refcounted
// `SrvRegistry` reached THROUGH the mounted devsrv root Spoor (the root's
// `aux`), not a global. Boot mounts one immortal registry on the kproc
// `/srv` synthetic dir; D7 login mounts a fresh
// per-session registry so a second user's coordinator is structurally
// unnameable (I-1). Posting is create=post (SYS_WALK_CREATE on a /srv dir
// -> devsrv_post_listener; the DMSRVBYTE perm bit selects byte- vs 9P-mode)
// and connecting is open=connect (SYS_OPEN on /srv/<name> -> devsrv_open_
// connect); the name-only SYS_POST_SERVICE / SYS_SRV_CONNECT syscalls were
// retired in stalk-3c. Every devsrv op resolves the registry from the
// Spoor's aux. Registry-ref discipline mirrors dev9p's attached_owner:
// every devsrv Spoor instance carrying `aux = reg` holds exactly ONE
// registry ref, dropped at devsrv_close (which fires only on the Spoor's
// last clunk). The boot registry never frees (kproc's mount holds it
// forever).
//
// Spec: specs/corvus.tla — MarkMayPost / PostService / ServiceTombstone /
// SrvBind / SrvAccept / ProcExit; specs/handles.tla — KObj_Srv.

#include <thylacine/9p_attach.h>
#include <thylacine/cons.h>        // a trusted post that finds no place is told
#include <thylacine/dev.h>
#include <thylacine/devsrv.h>
#include <thylacine/errno.h>
#include <thylacine/extinction.h>
#include <thylacine/handle.h>
#include <thylacine/memaccount.h>   // who pays for a session
#include <thylacine/page.h>
#include <thylacine/poll.h>
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>
#include <thylacine/srvconn.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

#include "../mm/slub.h"
#include <thylacine/visibility.h>

// The registry. Heap-allocated by srv_registry_create (stalk-3a); was a
// single static struct pre-stalk-3a. `magic` (offset 0) discriminates a
// devsrv root Spoor's aux (SRV_REGISTRY_MAGIC) from a service-ref
// (DEVSRV_SVC_MAGIC) / connection (SRV_CONN_MAGIC). `ref` is the
// instance-scoped refcount: the mounted root, each cross-clone of it, and
// each /srv/<name> service-ref each hold one (see the file header). Each
// entry's `state` is FREE (== 0) at create (KP_ZERO); srv_registry_create
// stamps each entry's permanent magic + poll_list + reg back-pointer.
struct SrvRegistry {
    u64               magic;          // SRV_REGISTRY_MAGIC; 0 once freed
    int               ref;            // instance refcount (atomic)
    spin_lock_t       lock;
    u64               last_qid_path;  // the last service qid.path handed out
    u64               devno;          // of the listeners, which no root's walk reaches
    struct SrvService entries[SRV_MAX_SERVICES];
    struct SrvDomain *domain; // NULL for boot/internal test registries
    struct SrvRegistry *source; // owned boot reference; never exposed
    u32 route_count;
    struct srv_route routes[SRV_MAX_ROUTES];
};

_Static_assert(sizeof(struct SrvRegistry) <= 2 * PAGE_SIZE,
               "a registry is two pages: one place more takes four");

// Deduplicated Proc-owned references, detached at death before teardown.
struct SrvPostMembership {
    struct SrvRegistry *reg;
    struct SrvPostMembership *next;
};

static int srv_route_index(const struct SrvRegistry *reg, const char *name, u8 len) {
    for (u32 i = 0; i < reg->route_count; i++) {
        const struct srv_route *r = &reg->routes[i];
        if (r->name_len != len) continue;
        u32 j = 0;
        while (j < len && r->name[j] == (u8)name[j]) j++;
        if (j == len) return (int)i;
    }
    return -1;
}

_Static_assert(__builtin_offsetof(struct SrvRegistry, magic) == 0,
               "magic at offset 0 — a devsrv root Spoor's aux is its "
               "SrvRegistry; devsrv_close / devsrv_poll / devsrv_conn_of "
               "read the aux's first u64 to discriminate root (SRV_REGISTRY_"
               "MAGIC) vs service (DEVSRV_SVC_MAGIC) vs conn (SRV_CONN_MAGIC)");

// The one immortal boot registry, mounted on kproc's /srv synthetic dir.
// Created by devsrv_init; resolved through the mounted /srv root by the
// create=post / open=connect path + srv_proc_exit_notify_in + the in-kernel
// test harness. NULL before devsrv_init.
static struct SrvRegistry *g_boot_srv_registry;

static u64 g_srv_registry_created;
static u64 g_srv_registry_destroyed;

// =============================================================================
// Registry internals.
// =============================================================================

// Length-bounded name equality. Service names are NOT NUL-terminated in
// the registry — name_len is authoritative.
static bool srv_name_eq(const char *a, u8 alen, const char *b, u8 blen) {
    if (alen != blen) return false;
    for (u8 i = 0; i < alen; i++) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

// Find a non-FREE entry by name in `reg`. PRECONDITION: caller holds
// reg->lock. Returns the entry (LIVE / RESERVING / TOMBSTONED) or NULL.
static struct SrvService *srv_find_locked(struct SrvRegistry *reg,
                                          const char *name, u8 name_len) {
    for (u32 i = 0; i < SRV_MAX_SERVICES; i++) {
        struct SrvService *e = &reg->entries[i];
        if (e->state == SRV_STATE_FREE) continue;
        if (srv_name_eq(e->name, e->name_len, name, name_len)) return e;
    }
    return NULL;
}

// Wipe an entry back to FREE. PRECONDITION: caller holds the registry lock.
//
// `magic` is NOT cleared — a SrvService's magic is a permanent struct
// type tag (stamped once by srv_registry_create), never a liveness bit:
// `state` tracks FREE/RESERVING/LIVE/TOMBSTONED. A KObj_Srv service handle
// may outlive its entry's LIVE state, and handle_release_obj must still
// read SRV_SERVICE_MAGIC at offset 0 to discriminate it from a connection.
// `reg` (the back-pointer) is likewise permanent — never cleared.
//
// The backlog ARRAY is left as-is — callers (srv_abort on a RESERVING
// entry, which never reached LIVE so never enqueued a connection;
// srv_registry_drain after draining) guarantee no live SrvConn reference
// is dropped here. The accept Rendez is left untouched: sleep / wakeup
// own its `waiter` field, and clobbering it would strand a sleeper.
static void srv_clear_locked(struct SrvService *e) {
    e->state          = SRV_STATE_FREE;
    e->cap_posted     = false;
    e->cap_scope      = 0;
    e->name_len       = 0;
    for (u32 i = 0; i < SRV_NAME_MAX; i++) e->name[i] = 0;
    e->poster_stripes = 0;
    e->poster_pid     = 0;
    e->poster_principal = PRINCIPAL_INVALID;
    e->ring_msize     = 0;
    e->cape           = false;
    e->remote         = false;
    e->nowait         = false;
    e->backlog_head   = 0;
    e->backlog_tail   = 0;
    e->backlog_count  = 0;
}

// Push a connection onto an entry's accept backlog. PRECONDITION: caller
// holds the registry lock. The caller transfers ownership of one
// srvconn_ref to the backlog slot. Returns 0 on success, -1 if the entry
// is no longer LIVE (re-checked here atomically with the push) or the
// backlog is full: all of it with `last_place`, else but for one place.
static int srv_backlog_push_locked(struct SrvService *e, struct SrvConn *cn, bool last_place) {
    if (e->state != SRV_STATE_LIVE)                 return -1;
    if (e->backlog_count >= (last_place ? SRV_BACKLOG_ROOM : SRV_ACCEPT_BACKLOG)) return -1;
    e->backlog[e->backlog_head] = cn;
    e->backlog_head = (e->backlog_head + 1) % SRV_BACKLOG_ROOM;
    e->backlog_count++;
    return 0;
}

// Pop the oldest connection off an entry's accept backlog. PRECONDITION:
// caller holds the registry lock. Returns the SrvConn (ownership of its
// backlog ref passes to the caller) or NULL if the backlog is empty.
static struct SrvConn *srv_backlog_pop_locked(struct SrvService *e) {
    if (e->backlog_count == 0) return NULL;
    struct SrvConn *cn = e->backlog[e->backlog_tail];
    e->backlog[e->backlog_tail] = NULL;
    e->backlog_tail = (e->backlog_tail + 1) % SRV_BACKLOG_ROOM;
    e->backlog_count--;
    return cn;
}

// =============================================================================
// Registry lifecycle (stalk-3a).
// =============================================================================

// Everything that waits in the backlog, into `out` (SRV_BACKLOG_ROOM entries). Caller holds
// the registry lock.
static u32 srv_backlog_take_locked(struct SrvService *e, struct SrvConn **out) {
    u32 n = 0;
    for (struct SrvConn *cn; n < SRV_BACKLOG_ROOM && (cn = srv_backlog_pop_locked(e)); )
        out[n++] = cn;
    return n;
}

// The rest of an entry that is no longer LIVE, with no lock held: its waiting connections end,
// and a thread that accepts on it or polls the listener observes the state and returns.
static void srv_entry_end(struct SrvService *e, struct SrvConn **waiting, u32 n) {
    for (u32 i = 0; i < n; i++) {
        srvconn_teardown(waiting[i]);
        srvconn_unref(waiting[i]);
    }
    wakeup(&e->accept_rendez);
    poll_waiter_list_wake(&e->poll_list);
}

// srv_registry_drain — tear down every pending connection in `reg`,
// wiping each entry to FREE, then wake any accept/poll waiter. Shared by
// srv_registry_reset (test harness, on the boot registry) and
// srv_registry_unref's last-drop. The teardown (srvconn_teardown /
// srvconn_unref take the SrvConn's locks; wakeup takes a Rendez lock) runs
// OUTSIDE reg->lock — the srvconn.c teardown discipline keeps those off
// any path that re-enters the registry lock.
static void srv_registry_drain(struct SrvRegistry *reg) {
    // One entry at a time: what this holds of them lies on the kernel stack, and the end of a
    // 9P session deep in a path's resolution comes here (devsrv_again_clear).
    for (u32 i = 0; i < SRV_MAX_SERVICES; i++) {
        struct SrvService *e = &reg->entries[i];
        struct SrvConn *drained[SRV_BACKLOG_ROOM];
        irq_state_t s = spin_lock_irqsave(&reg->lock);
        u32 n = srv_backlog_take_locked(e, drained);
        srv_clear_locked(e);
        spin_unlock_irqrestore(&reg->lock, s);
        srv_entry_end(e, drained, n);
    }
}

VISIBLE_IF_KERNEL_TESTS
struct SrvRegistry *srv_registry_create(void) {
    struct SrvRegistry *reg = kmalloc(sizeof(*reg), KP_ZERO);
    if (!reg) return NULL;

    reg->magic = SRV_REGISTRY_MAGIC;
    spin_lock_init(&reg->lock);
    __atomic_store_n(&reg->ref, 1, __ATOMIC_RELAXED);
    reg->devno = spoor_next_devno();

    // Stamp each entry's permanent type tag, reg back-pointer, and
    // poll-list (the list lock is the all-zero SPIN_LOCK_INIT from
    // KP_ZERO; the explicit init is the documented contract, mirroring
    // kernel/pipe.c::pipe_create). `state` is FREE (== 0) from KP_ZERO;
    // accept_rendez is {unlocked, no waiter} from KP_ZERO.
    for (u32 i = 0; i < SRV_MAX_SERVICES; i++) {
        reg->entries[i].magic = SRV_SERVICE_MAGIC;
        reg->entries[i].reg   = reg;
        poll_waiter_list_init(&reg->entries[i].poll_list);
    }

    __atomic_fetch_add(&g_srv_registry_created, 1u, __ATOMIC_RELAXED);
    return reg;
}

void srv_registry_ref(struct SrvRegistry *reg) {
    if (!reg)                            extinction("srv_registry_ref(NULL)");
    if (reg->magic != SRV_REGISTRY_MAGIC)
        extinction("srv_registry_ref of corrupted registry");
    int pre = __atomic_fetch_add(&reg->ref, 1, __ATOMIC_ACQ_REL);
    if (pre <= 0)
        extinction("srv_registry_ref of zero-ref registry (already freed?)");
}

void srv_registry_unref(struct SrvRegistry *reg) {
    if (!reg) return;                                // NULL-safe
    if (reg->magic != SRV_REGISTRY_MAGIC)
        extinction("srv_registry_unref of corrupted registry (use-after-free?)");
    int pre = __atomic_fetch_sub(&reg->ref, 1, __ATOMIC_ACQ_REL);
    if (pre <= 0)
        extinction("srv_registry_unref of zero-ref registry");
    if (pre == 1) {
        // Last holder. Drain pending connections (the reset discipline)
        // then free. Clear magic before kfree so a stale-pointer read
        // fast-fails on the magic check (UAF defense, mirroring
        // spoor_free_internal).
        //
        // Listener handles and handle_get snapshots each hold a registry
        // ref, including poll's retained snapshot until after its waiter
        // sweep. Open/connect is covered by its service-ref Spoor. Thus no
        // syscall or registered listener poller can still borrow entries[]
        // at the last drop. Raw internal/test pointers require an explicitly
        // retained registry or root Spoor; magic is a corruption check, not
        // a substitute for that lifetime guarantee.
        srv_registry_drain(reg);
        srv_domain_unref(reg->domain);
        srv_registry_unref(reg->source);
        reg->magic = 0;
        kfree(reg);
        __atomic_fetch_add(&g_srv_registry_destroyed, 1u, __ATOMIC_RELAXED);
    }
}

struct SrvRegistry *srv_boot_registry(void) {
    return g_boot_srv_registry;
}

#ifdef KERNEL_TESTS
u64 srv_registry_total_created(void)   { return __atomic_load_n(&g_srv_registry_created, __ATOMIC_RELAXED); }
u64 srv_registry_total_destroyed(void) { return __atomic_load_n(&g_srv_registry_destroyed, __ATOMIC_RELAXED); }
#endif // KERNEL_TESTS

// =============================================================================
// Registry API — the reserve / commit / abort two-phase post.
// =============================================================================

#ifdef KERNEL_TESTS
static u32  g_srv_full_told;
static bool g_srv_full_quiet;

u32 srv_full_told_for_test(bool quiet) {
    __atomic_store_n(&g_srv_full_quiet, quiet, __ATOMIC_RELAXED);
    return __atomic_load_n(&g_srv_full_told, __ATOMIC_RELAXED);
}
#endif // KERNEL_TESTS

// A trusted service that finds no place is missing for the whole start, and its
// program knows only that the post was refused. A user's post has a quota of its
// own and is not told of here. The name is printable: devsrv_post_listener looks.
static void srv_say_full(const char *name, u8 name_len) {
#ifdef KERNEL_TESTS
    __atomic_fetch_add(&g_srv_full_told, 1u, __ATOMIC_RELAXED);
    if (__atomic_load_n(&g_srv_full_quiet, __ATOMIC_RELAXED)) return;
#endif
    char text[SRV_NAME_MAX + 1];
    for (u8 i = 0; i < name_len; i++) text[i] = name[i];
    text[name_len] = '\0';
    u8 bytes[CONS_DIAG_LINE_MAX];
    struct cons_diag_line dl;
    cons_diag_line_init(&dl, bytes, sizeof(bytes));
    cons_diag_line_puts(&dl, "devsrv: no place for the service ");
    cons_diag_line_puts(&dl, text);
    cons_diag_line_puts(&dl, ": all ");
    cons_diag_line_putdec(&dl, SRV_MAX_SERVICES);
    cons_diag_line_puts(&dl, " names are taken\n");
    cons_diag_line_emit(&dl);
}

// srv_reserve_in — phase 1 against an explicit `reg`. The public
// srv_reserve binds the boot registry (the retained syscall path).
static int srv_reserve_in(struct SrvRegistry *reg,
                          const char *name, u8 name_len, struct Proc *poster,
                          enum srv_mode mode, u32 ring_msize, bool cape,
                          bool remote,
                          struct SrvService **svc_out, enum srv_state *prior_out) {
    if (!reg)                                              return -1;
    if (!name || name_len == 0 || name_len > SRV_NAME_MAX) return -1;
    if (srv_route_index(reg, name, name_len) >= 0) return -1;
    if (!svc_out || !prior_out)                            return -1;
    if (mode != SRV_MODE_9P && mode != SRV_MODE_BYTE)      return -1;
    // CF-3 B: exactly two ring classes -- the two-point policy that keeps
    // per-conn ring memory a bounded choice, not an arbitrary demand.
    if (ring_msize != SRVCONN_MSIZE &&
        ring_msize != SRVCONN_BULK_MSIZE)                  return -1;
    /* F2 mode_change_on_rebind close (P6-pouch-sockets audit) is in the
     * TOMBSTONED branch below — see the same-mode check. */

    // proc_stripes fail-closes to 0 for a NULL / corrupted poster; a Proc
    // the kernel cannot identify cannot post a service (and 0 would alias
    // the fail-closed sentinel srv_proc_exit_notify matches against).
    u64 stripes = proc_stripes(poster);
    if (stripes == 0) return -1;

    bool cap_post = !proc_may_post_service(poster);
    u64 scope = __atomic_load_n(&poster->legate_scope_id, __ATOMIC_ACQUIRE);
    if (cap_post && (__atomic_load_n(&poster->caps, __ATOMIC_ACQUIRE) & CAP_POST_SERVICE) == 0) return -1;
    irq_state_t s = spin_lock_irqsave(&reg->lock);

    // Count reservations as well as live posts under the reservation lock.
    // Tombstones consume the global cap partition but can be recycled below.
    u32 cap_slots = 0, scope_slots = 0;
    struct SrvService *recycle = NULL;
    for (u32 i = 0; i < SRV_MAX_SERVICES; ++i) {
        struct SrvService *slot = &reg->entries[i];
        if (!slot->cap_posted || slot->state == SRV_STATE_FREE) continue;
        ++cap_slots;
        if (slot->state == SRV_STATE_TOMBSTONED && !slot->accept_active && slot->generation != ~(u64)0)
            recycle = slot;
        if ((slot->state == SRV_STATE_LIVE || slot->state == SRV_STATE_RESERVING) &&
            (scope ? slot->cap_scope == scope :
             (slot->cap_scope == 0 && slot->poster_stripes == stripes)))
            ++scope_slots;
    }
    if (cap_post && scope_slots >= SRV_CAP_SCOPE_SLOTS) {
        spin_unlock_irqrestore(&reg->lock, s);
        return -1;
    }
    struct SrvService *e = srv_find_locked(reg, name, name_len);
    if (cap_post && e && !e->cap_posted) {
        spin_unlock_irqrestore(&reg->lock, s);
        return -1; // a live OR tombstoned TCB name is not user-postable
    }
    if (!e && cap_post && recycle) {
        // Tombstoning may precede peer-thread death. Recycle only once the
        // old accepter has released its identity pin (checked above).
        // Openers hold a NAME, and generation validation guards delayed enqueue.
        e = recycle;
        e->mode = mode;
        e->ring_msize = ring_msize;
        e->cape = cape;
        e->remote = remote;
    }
    if (cap_post && !e && cap_slots >= SRV_CAP_SLOTS) {
        spin_unlock_irqrestore(&reg->lock, s);
        return -1;
    }
    if (e) {
        // The name exists. A LIVE or RESERVING entry must not be displaced
        // — no stealing a running or in-flight server. Only a TOMBSTONED
        // name (prior poster exited) is re-postable.
        if (e->state != SRV_STATE_TOMBSTONED || e->accept_active) {
            spin_unlock_irqrestore(&reg->lock, s);
            return -1;
        }
        // F2 mode_change_on_rebind close (P6-pouch-sockets audit):
        // a service's mode is part of its identity — refuse a rebind
        // that flips the mode. Without this, a client A that captured
        // service_mode under the LIVE check (alongside poster_stripes)
        // and is about to mint a byte-mode SrvConn could observe a
        // 9P-mode rebound poster on the accept side, landing a wrong-
        // mode connection in the new poster's backlog. With this
        // check, a mode change requires a different service name.
        if (e->mode != mode) {
            spin_unlock_irqrestore(&reg->lock, s);
            return -1;
        }
        // CF-3 B: the ring class is identity for the same reason -- a
        // client mid-connect captured ring_msize alongside mode; a rebind
        // that flips the class would hand the new poster a conn whose
        // geometry (and the kernel client's msize proposal) disagree with
        // its serve buffers. A class change requires a different name.
        if (e->ring_msize != ring_msize) {
            spin_unlock_irqrestore(&reg->lock, s);
            return -1;
        }
        // The cape is identity for the same reason: a client mid-connect
        // captured it alongside the mode, and its attach must be caped exactly
        // when the poster it lands with posted the service caped.
        if (e->cape != cape) {
            spin_unlock_irqrestore(&reg->lock, s);
            return -1;
        }
        // The remote declaration is identity for the same reason: an attach over
        // a conn minted before the rebind must read the declaration its poster made.
        if (e->remote != remote) {
            spin_unlock_irqrestore(&reg->lock, s);
            return -1;
        }
        *prior_out = SRV_STATE_TOMBSTONED;
    } else {
        // Fresh post — claim a FREE slot.
        for (u32 i = 0; i < SRV_MAX_SERVICES; i++) {
            if (reg->entries[i].state == SRV_STATE_FREE && !reg->entries[i].accept_active &&
                reg->entries[i].generation != ~(u64)0) {
                e = &reg->entries[i];
                break;
            }
        }
        if (!e) {
            spin_unlock_irqrestore(&reg->lock, s);
            if (!cap_post) srv_say_full(name, name_len);
            return -1;   // registry full
        }
        *prior_out = SRV_STATE_FREE;
    }

    if (e->generation == ~(u64)0 || reg->last_qid_path >= (1ULL << 63) - 1) {
        spin_unlock_irqrestore(&reg->lock, s);
        return -1;
    }
    ++e->generation;
    e->qid_path = ++reg->last_qid_path;
    e->cap_posted = cap_post;
    e->cap_scope = cap_post ? scope : 0;
    // e->magic is already SRV_SERVICE_MAGIC + e->reg is already set —
    // srv_registry_create stamped every entry once; both are permanent.
    e->state          = SRV_STATE_RESERVING;
    e->name_len       = name_len;
    for (u8 i = 0; i < name_len; i++) e->name[i] = name[i];
    e->poster_stripes = stripes;
    e->poster_pid     = poster->pid;
    e->poster_principal = __atomic_load_n(&poster->principal_id, __ATOMIC_ACQUIRE);
    e->mode           = mode;
    e->ring_msize     = ring_msize;
    e->cape           = cape;
    e->remote         = remote;
    e->nowait         = false;
    *svc_out = e;

    spin_unlock_irqrestore(&reg->lock, s);
    return 0;
}

// srv_commit — phase 2 (success). RESERVING -> LIVE. Takes the registry
// lock. `svc` must be a reservation from the reserve phase (srv_reserve_in,
// the internal slot claim devsrv_post_listener drives).
static void srv_commit(struct SrvService *svc) {
    if (!svc)                          extinction("srv_commit(NULL)");
    if (svc->magic != SRV_SERVICE_MAGIC)
        extinction("srv_commit: bad service magic (wild pointer / corruption)");
    if (!svc->reg)                     extinction("srv_commit: service has no registry");

    irq_state_t s = spin_lock_irqsave(&svc->reg->lock);
    if (svc->state != SRV_STATE_RESERVING)
        extinction("srv_commit: entry not RESERVING (double commit / lifecycle bug)");
    svc->state = SRV_STATE_LIVE;
    spin_unlock_irqrestore(&svc->reg->lock, s);
}

// srv_abort — phase 2 (failure). RESERVING -> `prior` (the value the
// reserve phase returned in *prior_out). Takes the registry lock.
static void srv_abort(struct SrvService *svc, enum srv_state prior) {
    if (!svc)                          extinction("srv_abort(NULL)");
    if (svc->magic != SRV_SERVICE_MAGIC)
        extinction("srv_abort: bad service magic (wild pointer / corruption)");
    if (!svc->reg)                     extinction("srv_abort: service has no registry");
    if (prior != SRV_STATE_FREE && prior != SRV_STATE_TOMBSTONED)
        extinction("srv_abort: prior state must be FREE or TOMBSTONED");

    irq_state_t s = spin_lock_irqsave(&svc->reg->lock);
    if (svc->state != SRV_STATE_RESERVING)
        extinction("srv_abort: entry not RESERVING (lifecycle bug)");
    if (prior == SRV_STATE_FREE) {
        // A fresh post that failed leaves no trace. A RESERVING entry never
        // reached LIVE, so it never enqueued a connection — the backlog is
        // empty and srv_clear_locked is safe.
        srv_clear_locked(svc);
    } else {
        // A rebind that failed — restore the tombstone. The name stays
        // reserved; a tombstone carries no live poster identity.
        svc->state          = SRV_STATE_TOMBSTONED;
        svc->poster_stripes = 0;
        svc->poster_pid     = 0;
        svc->poster_principal = PRINCIPAL_INVALID;
    }
    spin_unlock_irqrestore(&svc->reg->lock, s);
}

// devsrv_post_listener — the create=post path (stalk-3b, STALK-DESIGN.md
// §5.3 / D2): reserve -> install(KObj_Srv) -> commit, bound to the registry
// behind the /srv directory Spoor `root` (resolved from its aux), and reached
// through SYS_WALK_CREATE on a /srv dir. The listener handle's obj is the registry entry; the entry
// stays allocated for the registry's lifetime. Each listener and borrowed
// handle snapshot pins that registry; closing a listener does not unpost it
// or release its trusted name reservation.
int devsrv_post_listener(struct Proc *p, struct Spoor *root,
                         const char *name, size_t name_len, enum srv_mode mode,
                         bool bulk, bool cape, bool remote) {
    if (!p)                                              return -1;
    if (!name)                                           return -1;
    if (name_len == 0 || name_len > SRV_NAME_MAX)        return -1;
    if (mode != SRV_MODE_9P && mode != SRV_MODE_BYTE)    return -1;
    if (cape && mode != SRV_MODE_BYTE)                   return -1;
    u32 ring_msize = bulk ? SRVCONN_BULK_MSIZE : SRVCONN_MSIZE;

    // The parent MUST be a devsrv root Spoor whose aux is a SrvRegistry. The
    // caller (sys_walk_create_handler's devsrv branch) verified this; re-read
    // the aux defensively so a corrupt / non-root Spoor can never be coerced
    // into a registry pointer.
    if (!root || root->dc != 's' || !root->aux)          return -1;
    if (*(const u64 *)root->aux != SRV_REGISTRY_MAGIC)   return -1;
    struct SrvRegistry *reg = (struct SrvRegistry *)root->aux;

    // TCB posters retain the one-way role; scoped user services require the
    // elevation-only capability. srv_reserve_in applies their bounded quota.
    if (!proc_may_post_service(p) && (__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_POST_SERVICE) == 0) return -1;

    // Service-name hygiene: printable ASCII, no '/' (a /srv path separator),
    // no control bytes -- so the name can never be mis-parsed once it is a
    // path component.
    for (size_t i = 0; i < name_len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x21u || c > 0x7eu || c == '/')          return -1;
    }

    struct SrvPostMembership *candidate = kmalloc(sizeof(*candidate), KP_ZERO);
    if (!candidate) return -T_E_NOMEM;
    // The listener's number first: a table that has to grow allocates. Its refusal
    // is answered only after the ones below that say this post may not be made.
    hidx_t h = handle_reserve(p, 0);
    // The caller's root pins reg; neither rollback nor commit can be its last
    // reference. No heap allocation, teardown or final free under this lock.
    irq_state_t ps = spin_lock_irqsave(&p->srv_post_lock);
    if (p->srv_posts_closed) {
        spin_unlock_irqrestore(&p->srv_post_lock, ps);
        if (h >= 0) handle_unreserve(p, h);
        kfree(candidate);
        return -T_E_ACCES;
    }
    struct SrvService *svc = NULL;
    enum srv_state prior = SRV_STATE_FREE;
    if (srv_reserve_in(reg, name, (u8)name_len, p, mode, ring_msize, cape, remote,
                       &svc, &prior) != 0) {
        spin_unlock_irqrestore(&p->srv_post_lock, ps);
        if (h >= 0) handle_unreserve(p, h);
        kfree(candidate);
        return -1;
    }
    if (h < 0) {
        srv_abort(svc, prior);
        spin_unlock_irqrestore(&p->srv_post_lock, ps);
        kfree(candidate);
        return (int)h;
    }
    srv_registry_ref(reg); // the listener's
    handle_install_reserved(p, h, KOBJ_SRV, RIGHT_READ | RIGHT_WRITE, svc, false);
    srv_commit(svc);
    struct SrvPostMembership *m = p->srv_post_memberships;
    while (m && m->reg != reg) m = m->next;
    if (!m) {
        srv_registry_ref(reg);
        candidate->reg = reg;
        candidate->next = p->srv_post_memberships;
        p->srv_post_memberships = candidate;
        candidate = NULL;
    }
    spin_unlock_irqrestore(&p->srv_post_lock, ps);
    kfree(candidate);
    return (int)h;
}

// srv_lookup_in — find a service by name in `reg`. Internal to the devsrv
// open=connect / walk paths; also the in-kernel test harness's name-based
// probe against the boot registry (srv_boot_registry()).
VISIBLE_IF_KERNEL_TESTS
struct SrvService *srv_lookup_in(struct SrvRegistry *reg,
                                 const char *name, u8 name_len) {
    if (!reg)                                              return NULL;
    if (!name || name_len == 0 || name_len > SRV_NAME_MAX) return NULL;
    irq_state_t s = spin_lock_irqsave(&reg->lock);
    struct SrvService *e = srv_find_locked(reg, name, name_len);
    spin_unlock_irqrestore(&reg->lock, s);
    return e;
}

// srv_proc_exit_notify_in — tombstone every LIVE service in `reg` posted
// by `p` (matched by stripes), draining each accept backlog. The public
// exit entry point walks the Proc-owned registry ledger, never its mutable
// namespace. Membership holds each registry through the complete drain.
static void srv_proc_exit_notify_in(struct SrvRegistry *reg, struct Proc *p) {
    if (!reg) return;
    // proc_stripes fail-closes to 0; a LIVE poster always carries a
    // non-zero stripes tag, so a 0 here matches nothing.
    u64 stripes = proc_stripes(p);
    if (stripes == 0) return;

    // A Proc may post more than one service, so every matching entry is tombstoned. One at a
    // time, as in srv_registry_drain; the Proc posts nothing more (srv_posts_closed).
    for (u32 i = 0; i < SRV_MAX_SERVICES; i++) {
        struct SrvService *e = &reg->entries[i];
        struct SrvConn *drained[SRV_BACKLOG_ROOM];
        u32 n = 0;
        irq_state_t s = spin_lock_irqsave(&reg->lock);
        bool mine = e->state == SRV_STATE_LIVE && e->poster_stripes == stripes;
        if (mine) {
            // Tombstone: the name stays reserved (re-postable only by a
            // joey-marked Proc — CORVUS-DESIGN.md §6.1), the dead poster
            // identity is cleared so a tombstone carries no live poster.
            e->state          = SRV_STATE_TOMBSTONED;
            e->poster_stripes = 0;
            e->poster_pid     = 0;
            e->poster_principal = PRINCIPAL_INVALID;
            n = srv_backlog_take_locked(e, drained);
        }
        spin_unlock_irqrestore(&reg->lock, s);
        // No live server remains to accept these connections: each client wakes with EOF
        // rather than hanging on a dead server, a poller of the listener with POLLHUP
        // (specs/poll.tla MakeReady).
        if (mine) srv_entry_end(e, drained, n);
    }
}

void srv_proc_exit_notify(struct Proc *p) {
    if (!p) return;
    irq_state_t ps = spin_lock_irqsave(&p->srv_post_lock);
    p->srv_posts_closed = true;
    struct SrvPostMembership *m = p->srv_post_memberships;
    p->srv_post_memberships = NULL;
    spin_unlock_irqrestore(&p->srv_post_lock, ps);
    while (m) {
        struct SrvPostMembership *next = m->next;
        srv_proc_exit_notify_in(m->reg, p);
        srv_registry_unref(m->reg);
        kfree(m);
        m = next;
    }
}

#ifdef KERNEL_TESTS
static int srv_registry_count_in(struct SrvRegistry *reg) {
    if (!reg) return 0;
    int n = 0;
    irq_state_t s = spin_lock_irqsave(&reg->lock);
    for (u32 i = 0; i < SRV_MAX_SERVICES; i++) {
        if (reg->entries[i].state != SRV_STATE_FREE) n++;
    }
    spin_unlock_irqrestore(&reg->lock, s);
    return n;
}

int srv_registry_count(void) {
    return srv_registry_count_in(g_boot_srv_registry);
}

int srv_backlog_depth(struct SrvService *svc) {
    if (!svc || svc->magic != SRV_SERVICE_MAGIC || !svc->reg) return -1;
    irq_state_t s = spin_lock_irqsave(&svc->reg->lock);
    int n = (int)svc->backlog_count;
    spin_unlock_irqrestore(&svc->reg->lock, s);
    return n;
}
#endif // KERNEL_TESTS

// srv_registry_reset — TEST SUPPORT ONLY. Drain the BOOT registry to
// all-FREE, tearing down every pending connection first. No production
// caller exists; devsrv.h declares it under KERNEL_TESTS so each devsrv test
// starts from an empty boot registry (the registry its public-API calls
// resolve).
#ifdef KERNEL_TESTS
void srv_registry_reset(void) {
    if (!g_boot_srv_registry) return;
    srv_registry_drain(g_boot_srv_registry);
}
#endif

#ifdef KERNEL_TESTS
// Test-only observation/injection for the accepter identity-pin window.
// Keep the registry representation private, and exercise the same lock as
// production reservation. mode < 0 observes; otherwise it sets the pin.
bool srv_test_accept_pin(struct SrvService *svc, int mode) {
    irq_state_t irq = spin_lock_irqsave(&svc->reg->lock);
    if (mode >= 0) svc->accept_active = mode != 0;
    bool active = svc->accept_active;
    spin_unlock_irqrestore(&svc->reg->lock, irq);
    return active;
}
#endif

// =============================================================================
// Per-connection layer (P5-corvus-srv-impl-a3b).
// =============================================================================

// accept_cond_is_ready — sleep()'s wait predicate for srv_accept_blocking.
// Reads backlog_count / state WITHOUT the registry lock: sleep evaluates
// it under the accept Rendez lock, and every producer (devsrv_open_connect's
// backlog push, srv_proc_exit_notify_in's tombstone) mutates these fields under
// the registry lock (svc->reg->lock) and then calls wakeup(), whose
// Rendez-lock acquisition provides the happens-before. The discipline
// matches srvconn.c's chan_cond_readable.
static int accept_cond_is_ready(void *arg) {
    struct SrvService *svc = (struct SrvService *)arg;
    return (svc->backlog_count > 0) || (svc->state != SRV_STATE_LIVE);
}

// An accept is an identity pin, not merely a waiter. The tombstone comes only
// from the poster's last live thread out, after every accepter (a thread of
// the poster) has unwound; the pin keeps that true without relying on the
// order. Under reg->lock, validate the caller, exclude a second waiter on the
// single-waiter Rendez, and prevent rebind/recycle until this call unwinds.
// Sleep returns on death; every exit below releases the pin before the
// EL0-return die check. With `noted`, a caught note ends the wait too, and sets it
// with nothing taken (ARCH 8.8.3).
//
// A listener that does not wait looks once, in one hold of the lock: there is no sleep
// to pin, so it answers beside an accepter that waits. `empty` says that is what
// NULL means.
static struct SrvConn *srv_accept_wait(struct SrvService *svc, u64 poster_stripes,
                                       bool *noted, bool *empty) {
    if (!svc || svc->magic != SRV_SERVICE_MAGIC || !svc->reg || !poster_stripes)
        return NULL;
    irq_state_t s = spin_lock_irqsave(&svc->reg->lock);
    if (svc->state != SRV_STATE_LIVE || svc->poster_stripes != poster_stripes) {
        spin_unlock_irqrestore(&svc->reg->lock, s);
        return NULL;
    }
    struct SrvConn *cn = NULL;
    if (empty && svc->nowait) {
        cn = srv_backlog_pop_locked(svc);
        *empty = cn == NULL;
        spin_unlock_irqrestore(&svc->reg->lock, s);
        return cn;
    }
    if (svc->accept_active) {
        spin_unlock_irqrestore(&svc->reg->lock, s);
        return NULL;
    }
    svc->accept_active = true;
    spin_unlock_irqrestore(&svc->reg->lock, s);

    for (;;) {
        s = spin_lock_irqsave(&svc->reg->lock);
        enum srv_state st = svc->state;
        if (st == SRV_STATE_LIVE) cn = srv_backlog_pop_locked(svc);
        spin_unlock_irqrestore(&svc->reg->lock, s);
        if (cn || st != SRV_STATE_LIVE) break;

        // Register/recheck under the Rendez lock pairs with enqueue/tombstone
        // wakeup. The identity pin prevents a new LIVE lifetime hiding EOF.
        int sr = noted ? sleep_noteintr(&svc->accept_rendez, accept_cond_is_ready, svc)
                       : sleep(&svc->accept_rendez, accept_cond_is_ready, svc);
        if (sr == SLEEP_INTR) break;
        if (sr == SLEEP_NOTEINTR) {
            *noted = true;
            break;
        }
    }
    s = spin_lock_irqsave(&svc->reg->lock);
    svc->accept_active = false;
    spin_unlock_irqrestore(&svc->reg->lock, s);
    return cn;
}

struct SrvConn *srv_accept_blocking(struct SrvService *svc, u64 poster_stripes) {
    return srv_accept_wait(svc, poster_stripes, NULL, NULL);
}

struct SrvConn *srv_accept_interruptible(struct SrvService *svc, u64 poster_stripes,
                                         bool *noted, bool *empty) {
    return srv_accept_wait(svc, poster_stripes, noted, empty);
}

// The caller's own live post, under reg->lock?
static bool srv_is_posted_by_locked(const struct SrvService *svc, u64 poster_stripes) {
    return poster_stripes && svc->state == SRV_STATE_LIVE &&
           svc->poster_stripes == poster_stripes;
}

bool srv_listener_nowait(struct SrvService *svc, u64 poster_stripes) {
    irq_state_t s = spin_lock_irqsave(&svc->reg->lock);
    bool on = srv_is_posted_by_locked(svc, poster_stripes) && svc->nowait;
    spin_unlock_irqrestore(&svc->reg->lock, s);
    return on;
}

void srv_listener_set_nowait(struct SrvService *svc, u64 poster_stripes, bool on) {
    irq_state_t s = spin_lock_irqsave(&svc->reg->lock);
    if (srv_is_posted_by_locked(svc, poster_stripes)) svc->nowait = on;
    spin_unlock_irqrestore(&svc->reg->lock, s);
}

// A listener is a socket and not the file /srv/<name>: the registry's listeners have a
// device number of their own, and in it the post's path. A handle whose post is gone
// has path 0, which is no post's.
void srv_listener_stat(struct SrvService *svc, u64 poster_stripes, struct t_stat *out) {
    for (size_t i = 0; i < sizeof(*out); i++) ((u8 *)out)[i] = 0;
    irq_state_t s = spin_lock_irqsave(&svc->reg->lock);
    if (srv_is_posted_by_locked(svc, poster_stripes)) out->qid_path = svc->qid_path;
    spin_unlock_irqrestore(&svc->reg->lock, s);
    out->mode     = T_S_IFSOCK | 0666u;
    out->nlink    = 1;
    out->devno    = svc->reg->devno;
    out->blksize  = 4096;
    out->uid      = PRINCIPAL_SYSTEM;
    out->gid      = GID_SYSTEM;
}

struct Spoor *devsrv_make_conn_spoor(struct SrvConn *cn) {
    if (!cn) return NULL;
    struct Spoor *c = spoor_alloc(&devsrv);
    if (!c) return NULL;
    // The SrvConn itself is the Spoor's aux — SRV_CONN_MAGIC at its
    // offset 0 self-identifies it (devsrv_close discriminates on it). The
    // caller's SrvConn reference becomes the Spoor's; devsrv_close drops
    // it. An accepted connection is pre-opened — corvus reads Tmsg / writes
    // Rmsg on it directly through SYS_READ / SYS_WRITE.
    c->aux      = cn;
    c->qid.type = QTFILE;
    c->qid.path = 0;
    c->qid.vers = 0;
    c->flag    |= COPEN;
    c->mode     = 2;            // ORDWR
    c->offset   = 0;
    return c;
}

// =============================================================================
// The devsrv Dev.
// =============================================================================

static void devsrv_reset(void)    { /* no-op */ }

// init — create the one immortal boot registry (stalk-3a). srv_registry_
// create stamps every entry's permanent magic + reg back-pointer +
// poll_list. dev_init calls this once at boot, before joey's kproc bringup
// mounts the boot registry's devsrv root on /srv.
static void devsrv_init(void) {
    if (g_boot_srv_registry) extinction("devsrv_init called twice");
    g_boot_srv_registry = srv_registry_create();
    if (!g_boot_srv_registry)
        extinction("devsrv_init: srv_registry_create(boot) failed");
}

static void devsrv_shutdown(void) { /* no-op */ }

// attach — produce a /srv root directory Spoor over the BOOT registry. A
// direct `#s` attach (vs. the mount, which uses devsrv_attach_registry
// with an explicit registry) yields the one namespace-resident registry at
// v1.0. `spec` is unused. NULL before devsrv_init (no boot registry yet).
static struct Spoor *devsrv_attach(const char *spec) {
    (void)spec;
    return devsrv_attach_registry(g_boot_srv_registry);
}

// devsrv_attach_registry — mint a /srv root directory Spoor whose aux is
// `reg` (taking one registry ref). The mount source at boot + per session
// (A-5b-body). spoor_clunk of the returned root (on its last holder) runs
// devsrv_close, which drops the registry ref.
struct Spoor *devsrv_attach_registry(struct SrvRegistry *reg) {
    if (!reg) return NULL;
    struct Spoor *c = spoor_alloc(&devsrv);
    if (!c) return NULL;
    c->aux      = reg;
    c->qid.type = QTDIR;
    c->qid.path = 0;
    c->qid.vers = 0;
    // stalk-3a is the point devsrv becomes a MULTI-instance Dev: each
    // registry is a distinct instance (the boot registry; a future per-
    // session login registry). Stamp a per-instance devno (Plan 9
    // Chan.dev) like dev9p_attach_client, so two registry roots have
    // distinct mount-key identity (dc, devno, qid.path) -- without it both
    // are (s,0,0) and stalk-2's (dc,devno,qid.path) keying / the mount
    // cycle check could not tell them apart (audit F1). A walk/clone of
    // this root inherits the devno (spoor_clone copies it).
    c->devno    = spoor_next_devno();
    srv_registry_ref(reg);     // the root Spoor instance holds one registry ref
    return c;
}

// Factory input is kernel-owned scratch, copied before any publication.
// Each allocation has a single owner until the returned Spoor is installed.
struct Spoor *devsrv_session_root(struct Proc *p, struct Spoor *source,
    const struct srv_route *routes, u32 count, int *err) {
    *err = -T_E_ACCES;
    if (!proc_may_create_srv_registry(p)) return NULL;
    *err = -T_E_INVAL;
    if (!source || source->dc != 's' || !source->aux ||
        *(const u64 *)source->aux != SRV_REGISTRY_MAGIC ||
        !(source->flag & CWALKONLY) || !(source->qid.type & QTDIR)) return NULL;
    *err = -T_E_ACCES;
    if (source->aux != g_boot_srv_registry) return NULL;
    *err = -T_E_INVAL;
    if (count > SRV_MAX_ROUTES || (count && !routes)) return NULL;
    for (u32 i = 0; i < count; i++) {
        const struct srv_route *r = &routes[i];
        if (!r->name_len || r->name_len > SRV_NAME_MAX || r->reserved) return NULL;
        if ((r->name_len == 1 && r->name[0] == '.') ||
            (r->name_len == 2 && r->name[0] == '.' && r->name[1] == '.')) return NULL;
        for (u32 j = 0; j < SRV_NAME_MAX; j++) {
            u8 c = r->name[j];
            if (j < r->name_len ? (c < 0x21 || c > 0x7e || c == '/') : c != 0)
                return NULL;
        }
        for (u32 j = 0; j < i; j++)
            if (srv_name_eq((const char *)r->name, r->name_len,
                            (const char *)routes[j].name, routes[j].name_len)) return NULL;
    }
    struct SrvDomain *d = srv_domain_create(err);
    if (!d) return NULL;
    struct SrvRegistry *reg = srv_registry_create();
    if (!reg) { srv_domain_unref(d); *err = -T_E_NOMEM; return NULL; }
    reg->domain = d;
    reg->source = g_boot_srv_registry;
    srv_registry_ref(reg->source);
    reg->route_count = count;
    for (u32 i = 0; i < count; i++) reg->routes[i] = routes[i];
    struct Spoor *root = devsrv_attach_registry(reg);
    srv_registry_unref(reg);
    if (!root) { *err = -T_E_NOMEM; return NULL; }
    root->flag |= CWALKONLY;
    *err = 0;
    return root;
}

// devsrv_conn_of — the SrvConn behind a connection Spoor, or NULL if `c`
// is not one. A devsrv Spoor's aux discriminates its flavor: a SrvRegistry
// (SRV_REGISTRY_MAGIC) for a /srv root, a devsrv_svc_ref (DEVSRV_SVC_MAGIC)
// for a service Spoor, or a SrvConn (SRV_CONN_MAGIC) for an accepted
// connection. Non-static — SYS_SRV_PEER (kernel/syscall.c) resolves a
// connection endpoint handle through here; declared in <thylacine/devsrv.h>.
struct SrvConn *devsrv_conn_of(struct Spoor *c) {
    if (!c || c->dc != 's' || !c->aux)          return NULL;
    if (*(const u64 *)c->aux != SRV_CONN_MAGIC) return NULL;
    return (struct SrvConn *)c->aux;
}

// walk — only a /srv root walks (aux = the SrvRegistry, SRV_REGISTRY_MAGIC),
// and only one component deep: a walk of /srv/<name> yields a service Spoor
// naming a LIVE posted service in THIS root's registry. The service Spoor
// is structurally KObj_Srv (it carries devsrv's dc='s'). Walking out of a
// service or connection Spoor is rejected.
//
// Registry-ref discipline (stalk-3a): `nc` is a spoor_clone of the root, so
// spoor_clone copied nc->aux = reg — but a clone holds NO registry ref.
// We NORMALIZE nc->aux = NULL on entry, then take the registry ref + set
// nc->aux only on the success path. A walk failure therefore leaves
// nc->aux == NULL, and devsrv_close(nc) is a clean no-op — no phantom
// srv_registry_unref of a ref nc never took. (clone_walk_zero's failure
// path does `nc->aux = NULL; spoor_unref` — no Dev close — so a ref taken
// on a failing nname==0 path would leak; we drop it ourselves below.)
static struct Walkqid *devsrv_walk(struct Spoor *c, struct Spoor *nc,
                                   const char **name, int nname) {
    if (!c || c->dc != 's' || !c->aux)                 return NULL;
    if (*(const u64 *)c->aux != SRV_REGISTRY_MAGIC)    return NULL;   // root only
    if (!nc || nname < 0)                              return NULL;

    struct SrvRegistry *reg = (struct SrvRegistry *)c->aux;
    nc->aux = NULL;            // normalize the clone-copied reg (see header)

    if (nname == 0) {
        // Clone — nc is the caller's shallow copy of the root. It becomes a
        // NEW root instance naming the same registry, so it takes its OWN
        // registry ref (mirroring dev9p's attached_owner clone-bump);
        // devsrv_close(nc) drops it.
        srv_registry_ref(reg);
        struct Walkqid *w = walkqid_alloc(1);
        if (!w) {
            srv_registry_unref(reg);   // drop the ref we just took (no leak)
            return NULL;               // nc->aux == NULL -> clean clone_walk_zero unref
        }
        nc->aux  = reg;                // commit: nc is a live root instance
        w->nqid  = 0;
        w->spoor = nc;
        return w;
    }
    if (nname != 1) return NULL;        // no /srv/<name>/<path> nesting yet

    // name[i] is NUL-terminated (the Dev walk contract); the explicit cap
    // bounds the scan.
    const char *s = name[0];
    if (!s) return NULL;
    u32 len = 0;
    while (len < SRV_NAME_MAX && s[len] != '\0') len++;
    if (len == 0 || s[len] != '\0') return NULL;   // empty or over-long

    // One hold for the name, the state and the path: a tombstoned slot can be
    // recycled under another name, and a path read in a later hold would key
    // this node as that post.
    u64 qpath = 0;
    int route = srv_route_index(reg, s, (u8)len);
    if (route >= 0) {
        // An offline resident still has a reserved, stable name. Opening it
        // fails until a trusted posting is live in the retained boot source.
        qpath = (1ULL << 63) | ((u64)route + 1);
    } else {
        irq_state_t st = spin_lock_irqsave(&reg->lock);
        struct SrvService *svc = srv_find_locked(reg, s, (u8)len);
        bool live = svc && svc->state == SRV_STATE_LIVE;
        if (live) qpath = svc->qid_path;
        spin_unlock_irqrestore(&reg->lock, st);
        if (!live) return NULL;
    }

    struct devsrv_svc_ref *ref = kmalloc(sizeof(*ref), KP_ZERO);
    if (!ref) { dev_walk_failed(-T_E_NOMEM); return NULL; }
    ref->magic    = DEVSRV_SVC_MAGIC;
    ref->name_len = (u8)len;
    for (u32 i = 0; i < len; i++) ref->name[i] = s[i];
    ref->reg      = reg;
    srv_registry_ref(reg);             // the service-ref carries one registry ref

    struct Walkqid *w = walkqid_alloc(1);
    if (!w) {
        srv_registry_unref(reg);       // drop the svc-ref's ref (no leak)
        kfree(ref);
        return NULL;                   // nc->aux == NULL -> clean
    }

    nc->aux      = ref;        // commit: nc is a service-ref Spoor
    nc->qid.type = QTFILE;
    nc->qid.path = qpath;      // never the root's 0: the mount key is (dc, devno, qid.path)
    nc->qid.vers = 0;
    w->nqid    = 1;
    w->qid[0]  = nc->qid;
    w->spoor   = nc;
    return w;
}

static int devsrv_stat(struct Spoor *c, u8 *dp, int n) {
    (void)c; (void)dp; (void)n;
    return -1;
}

// stat_native — the Thylacine-native fstat surface (#957). Crossing into /srv
// (stalk / SYS_WALK_OPEN domount) yields the registry root, which `cd` / `ls` /
// `fs::is_dir` stat via SYS_FSTAT; without a stat_native slot the fstat fails
// and a navigating shell sees /srv as "not a directory". The registry root
// presents as a directory; a /srv/<name> service node as a file (derived from
// the Spoor's own qid.type, set by devsrv_walk). devsrv is system-owned +
// world-r/x (0555/0444); the per-territory /srv visibility (the mount table),
// not rwx, is the isolation boundary (I-1) -- devsrv is NOT perm_enforced.
//
// An open connection is a socket: its reads and writes wait for a peer, and its
// type is how file_is_slow knows that (ARCH 8.8.3).
static int devsrv_stat_native(struct Spoor *c, struct t_stat *out) {
    if (!c || c->dc != 's' || !out) return -1;
    for (size_t i = 0; i < sizeof(*out); i++) ((u8 *)out)[i] = 0;
    bool is_dir   = (c->qid.type & QTDIR) != 0;
    out->mode     = is_dir ? (T_S_IFDIR | 0555u)
                           : devsrv_conn_of(c) ? (T_S_IFSOCK | 0666u) : (T_S_IFREG | 0444u);
    out->nlink    = 1;
    out->qid_path = c->qid.path;
    out->qid_vers = c->qid.vers;
    out->qid_type = c->qid.type;
    out->blksize  = 4096;
    out->uid      = PRINCIPAL_SYSTEM;
    out->gid      = GID_SYSTEM;
    return 0;
}

// devsrv_open_connect — the connect core (stalk-3b-β; STALK-DESIGN.md §5.2 / D5).
// Testable with an explicit Proc; the Dev.open vtable slot (devsrv_open) calls it
// with current_thread()->proc. `c` is a /srv/<name> service-ref Spoor
// (devsrv_walk's product, DEVSRV_SVC_MAGIC aux). Resolve the service in c's
// registry, mint a SrvConn bound to `p`'s kernel-stamped identity, enqueue it on
// the poster's accept backlog (waking the poster), and return the connection
// ENDPOINT as a KOBJ_SPOOR Spoor:
//   - 9p-mode (corvus): wrap the SrvConn's CLIENT side into a dev9p root Spoor
//     (Tversion + Tattach via srvconn_attach_dev9p_root) -- the two-step attach
//     (the client then opens "ctl" relative to this root). The client gets no
//     conn Spoor, so the create ref is dropped here (the dev9p root + the
//     poster's backlog ref own the SrvConn).
//   - byte-mode (stratum-fs / pouch socket): return a CLIENT-direction byte-conn
//     Spoor (CSRVCLIENT). The create ref becomes the Spoor's ref.
// devsrv (dc='s') is NOT perm_enforced, so stalk runs no rwx gate on the service
// node; the per-territory /srv visibility (the mount table) is the isolation
// boundary (I-1).
// (U) The connect gate's DECISION, pure so every arm is assertable without
// building a Proc, a registry or a Spoor. STALK-DESIGN.md section 5.2 / D8;
// contract in <thylacine/devsrv.h>.
//
// Default-DENY is the shape that matters: the last line is the only `true` that
// consults a capability, so a byte-mode TCB service that nobody thought about is
// refused rather than admitted. The three earlier exits are each a reason the
// connect cannot convey authority the caller lacks:
//   - 9P-mode: the kernel performs the Tattach itself and every later message
//     passes through its own client, where its rules apply. Only a byte connect
//     hands over the raw transport.
//   - cap_posted: the service was posted under CAP_POST_SERVICE inside an
//     imperium scope -- a user's own scoped post (haul --post), whose reach is
//     already bounded by that scope, not a TCB surface.
//   - self_post: the connector posted this service, so it IS the server. It
//     already holds the listener and serves every request; dialling itself adds
//     nothing. `stripes` is a fresh per-Proc tag, so this is exactly "the same
//     Proc" -- not its children, not its Proc group.
VISIBLE_IF_KERNEL_TESTS
bool devsrv_srv_connect_authorized(bool byte_mode, bool cap_posted,
                                   bool self_post, caps_t caps) {
    if (!byte_mode) return true;
    if (cap_posted) return true;
    if (self_post)  return true;
    return (caps & CAP_TCB_DIAL) != 0;
}

s64 devsrv_open_errno(struct Spoor *c) {
    if (!c || c->dc != 's' || !c->aux)            return -1;
    if (*(const u64 *)c->aux != DEVSRV_SVC_MAGIC) return -1;
    int e = ((struct devsrv_svc_ref *)c->aux)->open_errno;
    return (e <= -2 && e >= -4095) ? (s64)e : -1;
}

// Shared native connection admission. Ordinary synchronous opens and private
// service targets use this ONE route/mode/identity/credit/publication path.
// No Proc or unretained registry pointer outlives preparation. Parser/scope/CQE
// storage remains the private caller's pre-publication reservation obligation.
struct srv_post_snapshot {
    struct SrvService *service;
    u64 generation, poster_stripes;
    u32 poster_principal;
    enum srv_mode mode;
    u32 msize;
    bool cape, remote, cap_posted;
};
static int srv_capture_post(struct SrvRegistry *view, const char *name, u8 len,
                            u64 generation, const struct SrvService *expected, bool strict,
                            struct srv_post_snapshot *out) {
    bool routed = srv_route_index(view, name, len) >= 0;
    struct SrvRegistry *reg = routed ? view->source : view;
    if (!reg) return -T_E_NOENT;
    struct SrvService *svc = srv_lookup_in(reg, name, len);
    if (!svc || (expected && svc != expected)) return -T_E_NOENT;
    irq_state_t s = spin_lock_irqsave(&reg->lock);
    bool live = svc->state == SRV_STATE_LIVE &&
                srv_name_eq(svc->name, svc->name_len, name, len) &&
                (!generation || svc->generation == generation) &&
                !(routed && svc->cap_posted);
    *out = (struct srv_post_snapshot) {
        .service = svc, .generation = svc->generation,
        .poster_stripes = svc->poster_stripes,
        .poster_principal = svc->poster_principal, .mode = svc->mode,
        .msize = svc->ring_msize, .cape = svc->cape,
        .remote = svc->remote, .cap_posted = svc->cap_posted,
    };
    spin_unlock_irqrestore(&reg->lock, s);
    if (!live) return -T_E_NOENT;
    if (strict && (out->mode != SRV_MODE_9P || out->cape || out->remote))
        return -T_E_OPNOTSUPP;
    return 0;
}

int devsrv_service_target_init(struct Spoor *root, const char *name, u32 len,
                               struct SrvServiceTarget *out) {
    if (!out) return -T_E_INVAL;
    *out = (struct SrvServiceTarget){0};
    if (!root || root->dc != 's' || !root->aux ||
        *(const u64 *)root->aux != SRV_REGISTRY_MAGIC ||
        !(root->flag & CWALKONLY) || !(root->qid.type & QTDIR))
        return -T_E_OPNOTSUPP;
    if (!name || !len || len > 255 ||
        (len == 1 && name[0] == '.') ||
        (len == 2 && name[0] == '.' && name[1] == '.')) return -T_E_INVAL;
    for (u32 i = 0; i < len; i++)
        if (!name[i] || name[i] == '/') return -T_E_INVAL;
    // The versioned record permits 255 bytes; the native registry stores at
    // most 32. A longer valid component cannot resolve, never truncates.
    if (len > SRV_NAME_MAX) return -T_E_NOENT;
    struct SrvRegistry *view = root->aux;
    struct srv_post_snapshot post;
    int rc = srv_capture_post(view, name, (u8)len, 0, NULL, true, &post);
    if (rc) return rc;
    srv_registry_ref(view);
    out->view = view;
    out->service = post.service;
    out->generation = post.generation;
    out->name_len = (u8)len;
    for (u32 i = 0; i < len; i++) out->name[i] = name[i];
    return 0;
}
void devsrv_service_target_clear(struct SrvServiceTarget *target) {
    if (!target) return;
    struct SrvRegistry *view = target->view;
    *target = (struct SrvServiceTarget){0};
    if (view) srv_registry_unref(view);
}

static int srv_connect_prepare(struct SrvRegistry *view, const char *name, u8 len,
                               u64 generation, const struct SrvService *expected, bool strict,
                               const struct ProcServiceIdentity *id,
                               struct SrvConnectAdmission *out) {
    if (!out) return -T_E_INVAL;
    *out = (struct SrvConnectAdmission){0};
    if (!view || !name || !len || len > SRV_NAME_MAX || !id || !id->stripes)
        return -T_E_INVAL;
    struct srv_post_snapshot post;
    int rc = srv_capture_post(view, name, len, generation, expected, strict, &post);
    if (rc) return rc;
    // The same byte TCB/self-post gate as ordinary open, before allocation or
    // publication. Strict private targets have already refused byte/cape/remote.
    if (!devsrv_srv_connect_authorized(post.mode == SRV_MODE_BYTE,
            post.cap_posted, id->stripes == post.poster_stripes, id->access.caps))
        return -T_E_ACCES;
    int err = 0;
    // Peer and server identity captured BY VALUE, as the connection keeps them.
    struct SrvConn *cn = srvconn_create_in(view->domain, &err, id->stripes, id->pid,
                                         id->access.principal_id,
                                         id->console_attached, post.poster_stripes,
                                         post.poster_principal, post.msize);
    if (!cn) return err ? err : -T_E_NOMEM;
    if (post.mode == SRV_MODE_BYTE) srvconn_set_byte_mode(cn);
    if (post.cape) srvconn_set_cape(cn);
    if (post.remote) srvconn_set_remote(cn);
    srv_registry_ref(view);
    *out = (struct SrvConnectAdmission) {
        .view = view, .service = post.service, .conn = cn,
        .generation = post.generation, .cap_posted = post.cap_posted,
    };
    return 0;
}
int devsrv_service_prepare(const struct SrvServiceTarget *target,
                           const struct ProcServiceIdentity *identity,
                           struct SrvConnectAdmission *out) {
    if (!target || !target->generation || !target->service) {
        if (out) *out = (struct SrvConnectAdmission){0};
        return -T_E_INVAL;
    }
    return srv_connect_prepare(target->view, target->name, target->name_len,
                               target->generation, target->service, true, identity, out);
}
int devsrv_connect_publish(struct SrvConnectAdmission *a) {
    if (!a || !a->conn || !a->view || !a->service || a->published)
        return -T_E_INVAL;
    struct SrvService *svc = a->service;
    struct SrvRegistry *reg = svc->reg; // retained by view (possibly via source)
    // Taking this ref cannot destroy or allocate. On failure retain it until
    // after unlocking; no deallocation or wake under a registry/scope lock.
    srvconn_ref(a->conn);
    irq_state_t s = spin_lock_irqsave(&reg->lock);
    int rc = -T_E_NOENT;
    if (svc->generation == a->generation && svc->state == SRV_STATE_LIVE) {
        rc = srv_backlog_push_locked(svc, a->conn, a->last_place) == 0 ? 0 : -T_E_NOSPC;
        if (!rc) a->published = true;
    }
    spin_unlock_irqrestore(&reg->lock, s);
    if (rc) srvconn_unref(a->conn); // create ref still held: cannot be final
    return rc;
}
void devsrv_connect_wake(struct SrvConnectAdmission *a) {
    if (!a || !a->published) return;
    wakeup(&a->service->accept_rendez);
    poll_waiter_list_wake(&a->service->poll_list);
}
void devsrv_connect_release(struct SrvConnectAdmission *a) {
    if (!a) return;
    if (a->conn) {
        if (!a->published) srvconn_teardown(a->conn);
        srvconn_unref(a->conn);
    }
    if (a->view) srv_registry_unref(a->view);
    *a = (struct SrvConnectAdmission){0};
}

// Take the connection to its server once the session on it is paid for: one that its payer has
// no room for never stands in the queue. 0 with *charge taken, or -errno with nothing held.
static int srv_publish_paid(struct SrvConnectAdmission *a, struct MemoryAccount *payer,
                            bool exempt, struct p9_session_charge *charge) {
    const u32 msize = srvconn_msize(a->conn);
    int rc = p9_session_charge_to(payer, exempt, msize, msize, charge) ? devsrv_connect_publish(a)
                                                                      : -T_E_NOMEM;
    if (rc) {
        p9_session_refund(charge);
        devsrv_connect_release(a);
        return rc;
    }
    devsrv_connect_wake(a);
    return 0;
}

// Make the published connection of a 9P-mode service a session: its root, or NULL with *err the
// reason (0: a conn that carries a session already) and the conn torn down. Runs the handshake,
// with no lock held. Drops the admission either way, and `charge` is the session's or returned.
static struct Spoor *srv_session_of(struct SrvConnectAdmission *a, u32 principal, u32 gid,
                                    struct p9_session_charge *charge, int *err) {
    // Strict and uncaped: the cape's no-escalation argument rests on the
    // attacher holding the raw transport, which a 9P-mode opener never does
    // (a DMSRVCAPE post is byte-mode only, so none reaches here).
    *err = 0;
    struct Spoor *root = srvconn_attach_dev9p_root_for(a->conn, NULL, 0, principal, gid,
                                                       charge, /*flags=*/0, err);
    // A refused take answers no errno (vote M68): that conn carries another
    // mount's session. Unreachable for the conn this open just minted, which
    // it takes first, but the helper's contract binds every caller.
    if (!root && *err != 0) srvconn_teardown(a->conn);   // idempotent (the helper may already have torn it)
    devsrv_connect_release(a);      // the root owns the session, the poster the backlog ref
    return root;
}

bool devsrv_again_is_mine(const struct SrvAgain *of, u64 walker) {
    struct srv_post_snapshot post;
    return srv_capture_post(of->view, of->name, of->name_len, 0, NULL, false, &post) == 0 &&
           post.poster_stripes == walker;
}

struct Spoor *devsrv_open_again(const struct SrvAgain *of, u64 walker, int *why) {
    *why = T_E_NOENT;
    struct srv_post_snapshot post;
    int rc = srv_capture_post(of->view, of->name, of->name_len, 0, NULL, false, &post);
    if (rc) { *why = -rc; return NULL; }
    // The name of a user's own post may be taken by another user once its poster is dead; a
    // trusted one's may not (srv_reserve_in). A mount goes on with the server it was made for.
    if (post.mode != SRV_MODE_9P || post.cap_posted != of->server_cap_posted ||
        post.poster_principal != of->server_principal) { *why = T_E_ACCES; return NULL; }
    // The server itself on a path through its own mount: it would wait for its own answer.
    if (post.poster_stripes == walker) { *why = T_E_IO; return NULL; }

    // For the one the first session was made for, never for the walker, whose path only
    // happens to be the first over a dead session that others share. Without the console:
    // that is something a Proc has now, not something its mount keeps.
    struct ProcServiceIdentity id = {
        .access  = { .principal_id = of->peer_principal, .primary_gid = of->peer_gid },
        .stripes = of->peer_stripes, .pid = of->peer_pid, .console_attached = false,
    };
    struct SrvConnectAdmission a;
    rc = srv_connect_prepare(of->view, of->name, of->name_len, post.generation, post.service,
                             false, &id, &a);
    if (rc) { *why = -rc; return NULL; }
    // Everybody's paths wait for the system's mount, so nobody's connections keep it out.
    a.last_place = of->peer_principal == PRINCIPAL_SYSTEM;
    struct p9_session_charge charge;
    rc = srv_publish_paid(&a, of->payer, of->peer_principal == PRINCIPAL_SYSTEM, &charge);
    if (rc) { *why = -rc; return NULL; }
    int err = 0;
    struct Spoor *root = srv_session_of(&a, of->peer_principal, of->peer_gid, &charge, &err);
    *why = root ? 0 : err ? -err : T_E_IO;
    return root;
}

void devsrv_again_clear(struct SrvAgain *of) {
    struct SrvRegistry *view = of->view;
    struct MemoryAccount *payer = of->payer;
    *of = (struct SrvAgain){0};
    if (view) srv_registry_unref(view);
    if (payer) account_unref(payer);
}

VISIBLE_IF_KERNEL_TESTS
struct Spoor *devsrv_open_connect(struct Proc *p, struct Spoor *c, int omode) {
    (void)omode;
    if (!p || !c || c->dc != 's' || !c->aux ||
        *(const u64 *)c->aux != DEVSRV_SVC_MAGIC) return NULL;
    struct devsrv_svc_ref *ref = c->aux;
    ref->open_errno = 0; // never leave a previous attempt's cause behind
    struct ProcServiceIdentity id;
    if (!proc_service_identity_snapshot(p, &id)) return NULL;
    struct SrvConnectAdmission admission;
    int rc = srv_connect_prepare(ref->reg, ref->name, ref->name_len, 0, NULL, false,
                                 &id, &admission);
    if (rc) {
        // Preserve the legacy error channel: explicit permission/allocator/
        // quota causes, otherwise its ordinary generic open failure.
        if (rc != -T_E_NOENT && rc != -T_E_INVAL) ref->open_errno = rc;
        return NULL;
    }
    struct SrvConn *cn = admission.conn;

    if (cn->byte_mode) {
        rc = devsrv_connect_publish(&admission);
        if (rc) { devsrv_connect_release(&admission); return NULL; }
        devsrv_connect_wake(&admission);
        // Byte-mode endpoint: a CLIENT-direction conn Spoor. devsrv_make_conn_spoor
        // takes a dedicated ref (devsrv_close drops it).
        // The only v1.0 byte client (joey -> stratum-fs) immediately SYS_ATTACH_
        // 9P_SRV-wraps this Spoor; the direct client read/write path is first used
        // by pouch (3c) -- the CSRVCLIENT direction is set now regardless.
        srvconn_ref(cn);  // dedicated endpoint ref, consumed only on success
        struct Spoor *cs = devsrv_make_conn_spoor(cn);
        if (!cs) {
            srvconn_unref(cn); // make_conn_spoor did not consume endpoint ref
            srvconn_teardown(cn);  // the poster's accept sees EOF
            devsrv_connect_release(&admission);     // drop admission refs; the poster drains the backlog ref
            return NULL;
        }
        devsrv_connect_release(&admission);
        cs->flag |= CSRVCLIENT;    // client endpoint: read s2c / write c2s
        return cs;
    }

    // 9p-mode endpoint: wrap the SrvConn's CLIENT side into a dev9p root Spoor.
    // The blocking handshake runs lock-free here; the poster (corvus), woken
    // by the publication, accepts + responds concurrently. On any failure the conn
    // is torn down so the poster's accept sees a dead conn.
    // A confined Proc starts no session (docs/BROWSER-IPC-DESIGN.md 10.2), by this
    // name no more than by SYS_ATTACH_9P. The conn is not published: its poster never
    // hears of it.
    if (proc_confined(p)) {
        devsrv_connect_release(&admission);
        ref->open_errno = -T_E_ACCES;
        return NULL;
    }
    const bool exempt = proc_resource_exempt(p);
    struct p9_session_charge charge;
    rc = srv_publish_paid(&admission, p->account, exempt, &charge);
    if (rc) {
        if (rc == -T_E_NOMEM) ref->open_errno = rc;
        return NULL;
    }
    struct SrvAgain of = {
        .view = ref->reg, .payer = exempt ? NULL : p->account,
        .peer_stripes = id.stripes, .peer_pid = id.pid,
        .peer_principal = id.access.principal_id, .peer_gid = id.access.primary_gid,
        .server_principal = cn->server_principal, .server_cap_posted = admission.cap_posted,
        .name_len = ref->name_len,
    };
    for (u32 i = 0; i < ref->name_len; i++) of.name[i] = ref->name[i];
    int err = 0;
    struct Spoor *root = srv_session_of(&admission, id.access.principal_id,
                                        id.access.primary_gid, &charge, &err);
    if (!root) {
        // A handshake a caught note cancelled reports that, or the call reads EIO and
        // no restart follows (ARCH 8.8.3), and so does one that the kernel had no memory
        // for. Any other failure keeps the generic open error above.
        if (err == -T_E_INTR || err == -T_E_NOMEM) ref->open_errno = err;
        return NULL;
    }
    // A mount made of this root finds the service again by its name. Without the memory for
    // that it is an ordinary one, which its server's death ends.
    srv_registry_ref(of.view);
    if (of.payer) account_ref(of.payer);
    if (!p9_attached_remember(root, &of)) devsrv_again_clear(&of);
    return root;
}

// open — the Dev.open vtable slot. A Dev.open takes no Proc, so resolve the
// connecting Proc from the running Thread (stalk runs in syscall context on the
// caller's Thread). stalk-3b-β; STALK-DESIGN.md §5.2.
static struct Spoor *devsrv_open(struct Spoor *c, int omode) {
    // #957: opening the registry ROOT (a directory) is a plain dir open -- the
    // navigation / readdir / metadata base -- NOT a connect. Crossing into /srv
    // (stalk OR the single-hop SYS_WALK_OPEN domount) lands here on the root, so
    // `cd /srv`, `ls /srv`, and `fs::is_dir("/srv")` need it to open as a dir
    // (paired with devsrv_stat_native reporting QTDIR). Only a /srv/<name>
    // service leaf (DEVSRV_SVC_MAGIC) connects (devsrv_open_connect). The clone-
    // walk that crossing produced (devsrv_walk nname==0) carries aux=registry.
    if (c && c->dc == 's' && c->aux &&
        *(const u64 *)c->aux == SRV_REGISTRY_MAGIC) {
        c->flag  |= COPEN;
        c->offset = 0;
        return c;
    }
    struct Thread *t = current_thread();
    if (!t || !t->proc) return NULL;
    return devsrv_open_connect(t->proc, c, omode);
}

// create — a graceful-fail stub. create=post does NOT ride this Spoor-
// returning vtable slot: a post yields a KObj_Srv listener handle (not a
// Spoor), so sys_walk_create_handler's devsrv branch calls devsrv_post_
// listener directly (perm & DMSRVBYTE selects byte- vs 9P-mode) and never
// reaches here. stalk-3c retired the name-only SYS_POST_SERVICE; posting is
// SYS_WALK_CREATE on a /srv dir (STALK-DESIGN.md §5.3).
static struct Spoor *devsrv_create(struct Spoor *c, const char *name, int omode, u32 perm, u32 gid) {
    (void)c; (void)name; (void)omode; (void)perm; (void)gid;
    return NULL;
}

// close — release per-Spoor state. A /srv root holds a SrvRegistry ref; a
// service Spoor holds a kmalloc'd devsrv_svc_ref (carrying a registry ref);
// a connection Spoor holds a SrvConn reference. Closing a connection Spoor
// is a connection close (CORVUS-DESIGN.md §6.2): tear the connection down
// so the peer wakes, then release the reference. A Spoor with aux == NULL
// (a failed/transient walk clone normalized in devsrv_walk) is a clean
// no-op.
static int devsrv_close(struct Spoor *c) {
    if (!c || c->dc != 's' || !c->aux) return 0;   // root sans-reg / transient — no-op
    u64 m = *(const u64 *)c->aux;
    if (m == SRV_REGISTRY_MAGIC) {
        // A /srv root instance: drop its registry ref (the last drop drains
        // + frees the registry; the boot registry never reaches that — its
        // mount holds a ref forever).
        srv_registry_unref((struct SrvRegistry *)c->aux);
    } else if (m == SRV_CONN_MAGIC) {
        // Closing a connection Spoor is a connection close (CORVUS-DESIGN §6.2):
        // tear the connection down so the peer wakes, then drop the reference.
        //
        // The kernel-attached SKIP is for the CLIENT endpoint ONLY. When the
        // kernel wraps a conn's rings in a 9P client (SYS_ATTACH_9P_SRV, or
        // devsrv_open's 9p-mode path), those c2s/s2c rings are LOAD-BEARING for
        // that client, so a userspace t_close of the now-redundant CLIENT conn
        // endpoint must NOT EOF them -- teardown migrates to the adapter's
        // transport.close at p9_attached_destroy (the last holder). Mirrors
        // handle.c's KOBJ_SRV release arm (16c-integration); stalk-3b-β makes the
        // CLIENT endpoint a CSRVCLIENT conn Spoor that releases through HERE.
        //
        // #841: the SERVER endpoint (corvus's accepted Spoor -- NO CSRVCLIENT)
        // is the OTHER side of the same shared SrvConn, and its kernel_attached
        // flag was set by the CLIENT's attach. But the server closing means the
        // 9P server is GONE -- it MUST EOF the rings so the kernel client's
        // blocked recv wakes with EOF. A no-timeout client (ARCH §21.10) observes
        // connection death via EOF, never a per-op timeout; honoring
        // kernel_attached on the server side suppressed the EOF and hung the
        // client's Tclunk forever (the 30s per-op deadline the #841 restoration
        // removed had been masking exactly this -- corvus's post-BadFormat Q11
        // teardown). So skip teardown ONLY for the kernel-attached CLIENT side.
        struct SrvConn *cn = (struct SrvConn *)c->aux;
        bool client_ep = (c->flag & CSRVCLIENT) != 0;
        if (!(client_ep && srvconn_is_kernel_attached(cn))) srvconn_teardown(cn);
        srvconn_unref(cn);
    } else if (m == DEVSRV_SVC_MAGIC) {
        struct devsrv_svc_ref *ref = (struct devsrv_svc_ref *)c->aux;
        struct SrvRegistry    *r   = ref->reg;
        ref->magic = 0;
        kfree(ref);
        srv_registry_unref(r);     // drop the svc-ref's registry ref
    } else {
        extinction("devsrv_close: Spoor aux has unknown magic (corruption)");
    }
    c->aux = NULL;
    return 0;
}

#ifdef KERNEL_TESTS
void (*volatile g_devsrv_poll_test_hook)(struct SrvConn *cn);

bool devsrv_test_poll_hook_release(void) {
    bool left = g_devsrv_poll_test_hook != NULL;
    g_devsrv_poll_test_hook = NULL;
    return left;
}
#endif // KERNEL_TESTS

// read — a connection Spoor's read drains the c2s ring (the bytes the
// kernel 9P client sent toward corvus, or that the pouch AF_UNIX
// SOCK_STREAM client sent toward its peer).
//
// 9P mode (corvus / stratumd): NON-BLOCKING — returns 0 on empty-but-
// live. corvus polls-then-reads (t_poll on the listener + per-conn
// POLLIN before pulling 9P frames off c2s).
//
// Byte mode (pouch AF_UNIX SOCK_STREAM, P6-pouch-sockets sub-chunk 12):
// BLOCKING — POSIX stream-socket read semantics. F1 close of the
// pouch-sockets audit: the non-blocking variant returned 0 to a POSIX
// server racing the client's first write across SMP CPUs, which the
// userspace test interpreted as EOF and failed. Routed through
// srvconn_server_recv_blocking for byte-mode SrvConns.
//
// EOF (return 0 on torn-down conn) is identical in both modes; -1 is
// bad args / wrong magic. `off` is ignored — a connection is a byte
// stream. The /srv root and service Spoors are not readable.
static long devsrv_read(struct Spoor *c, void *buf, long n, s64 off) {
    (void)off;
    struct SrvConn *cn = devsrv_conn_of(c);
    if (!cn) return -1;
    if (c->flag & CSRVCLIENT) {
        // stalk-3b-E F1: refuse direct I/O on a kernel-attached conn endpoint.
        // After SYS_ATTACH_9P_SRV wraps this byte-conn Spoor, the c2s/s2c rings
        // are load-bearing for the kernel 9P client's Twalk/Tread/Twrite stream;
        // a userspace read here would drain Rread/Rwalk bytes meant for that
        // client and corrupt the session. This is the same hazard the KOBJ_SRV
        // r/w arms close (syscall.c R1 F3); the endpoint moved KObj_Srv ->
        // KOBJ_SPOOR (CSRVCLIENT) in stalk-3b-β-C1, so the I/O guard must too.
        // A read already past this check when the attach takes the conn ends
        // there, unread: the srvconn calls re-check under the ring lock (M67).
        if (srvconn_is_kernel_attached(cn)) return -1;
        // CLIENT endpoint (a byte-mode connect's Spoor, stalk-3b-β): read the
        // server's replies off s2c. POSIX blocking-read semantics (deadline 0 =
        // block until data or EOF). First exercised by the pouch AF_UNIX client
        // (3c) -- the only v1.0 byte client (joey -> stratum-fs) attach-wraps its
        // conn Spoor, so the kernel 9P client drives s2c via srvconn_client_recv
        // directly. The CSRVCLIENT direction is the mirror of the server arm.
        if (spoor_flag_get(c) & CNONBLOCK)
            return srvconn_io_nonblock_user(cn, false, false, buf, n);
        // ARCH 8.8.3: this is a call's own wait, not the kernel 9P client's frame
        // pump, so a caught note may end it. The recv answers -1 for that as it
        // does for a death, for the 9P classifier that reads its own mark. This one
        // reads the call's: it is set only by the unwind this wait just took.
        struct Thread *self = current_thread();
        self->recv_caught_ok = true;
        long got = srvconn_client_recv_user(cn, (u8 *)buf, n);
        self->recv_caught_ok = false;
        if (got < 0 && self->note_call_unwound) return -(long)T_E_INTR;
        return got;
    }
    // SERVER endpoint (the poster's accepted Spoor): read c2s. Atomic acquire on
    // byte_mode (F5 close): pair the setter's ATOMIC_RELEASE in
    // srvconn_set_byte_mode so a multi-thread Proc reading this endpoint sees
    // the mode that was propagated at SrvConn mint.
    if (spoor_flag_get(c) & CNONBLOCK)
        return srvconn_io_nonblock_user(cn, true, false, buf, n);
    bool bm = __atomic_load_n(&cn->byte_mode, __ATOMIC_ACQUIRE);
    if (bm) {
        return srvconn_server_recv_blocking(cn, (u8 *)buf, n);
    }
    return srvconn_server_recv(cn, (u8 *)buf, n);
}

static struct Block *devsrv_bread(struct Spoor *c, long n, s64 off) {
    (void)c; (void)n; (void)off;
    return NULL;
}

// write — a connection Spoor's write fills the s2c ring (corvus's Rmsg
// bytes toward the kernel 9P client). Returns bytes accepted or -1 if the
// connection is torn down. The /srv root and service Spoors are not
// writable.
static long devsrv_write(struct Spoor *c, const void *buf, long n, s64 off) {
    (void)off;
    struct SrvConn *cn = devsrv_conn_of(c);
    if (!cn) return -1;
    if (c->flag & CSRVCLIENT) {
        // stalk-3b-E F1: refuse direct I/O on a kernel-attached conn endpoint
        // (see devsrv_read) -- a userspace write would interleave bytes into the
        // c2s ring out-of-band with the kernel 9P client's request stream. A
        // write already past this check when the attach takes the conn ends
        // there: the srvconn calls re-check under the ring lock (vote M67).
        if (srvconn_is_kernel_attached(cn)) return -1;
        // CLIENT endpoint: write toward the server via c2s. BLOCKING (CF-3 B,
        // the third producer of the #348/#349 family): a POSIX byte client
        // whose write() gets 0 from a transiently-full c2s ring treats it as
        // EPIPE and closes -- the per-user stratumd proxy's write_full
        // forwarding a Tmsg upstream is exactly that caller. Parks until the
        // server drains c2s or teardown; role-parked vs a concurrent
        // peer-thread writer (#354).
        if (spoor_flag_get(c) & CNONBLOCK)
            return srvconn_io_nonblock_user(cn, false, true, (void *)buf, n);
        return srvconn_client_send_blocking(cn, (const u8 *)buf, n);
    }
    // SERVER endpoint: write replies toward the client via s2c. BLOCKING
    // (#348): a 9P-server Proc (stratumd) writing reply frames must not get
    // a 0 from a full s2c ring -- its write_full treats 0 as EPIPE and
    // CLOSES the kernel-attached mount mid-build. srvconn_server_send_
    // blocking parks the writer until the kernel client drains s2c (the s2c
    // twin of #349's wait for room in c2s). A 2nd concurrent blocking writer
    // PARKS until the first releases the role (#354 close -- pre-fix it was
    // refused -1, sound only while stratumd's own write_mu serialized its
    // CF-2 worker threads' replies; the kernel no longer leans on that).
    if (spoor_flag_get(c) & CNONBLOCK)
        return srvconn_io_nonblock_user(cn, true, true, (void *)buf, n);
    return srvconn_server_send_blocking(cn, (const u8 *)buf, n);
}

static long devsrv_bwrite(struct Spoor *c, struct Block *bp, s64 off) {
    (void)c; (void)bp; (void)off;
    return -1;
}

static void devsrv_remove(struct Spoor *c) {
    (void)c;
    // no-op
}

static int devsrv_wstat(struct Spoor *c, u8 *dp, int n) {
    (void)c; (void)dp; (void)n;
    return -1;
}

static struct Spoor *devsrv_power(struct Spoor *c, int on) {
    (void)c; (void)on;
    return NULL;
}

// =============================================================================
// poll — readiness probe (P5-poll-b).
// =============================================================================
//
// devsrv_poll (the Dev vtable slot) routes a connection Spoor's poll to
// srvconn_poll; the root / service-ref Spoors are not readable directly,
// so they report no readiness state (return 0 — POSIX-equivalent to "this
// fd never has data" so a poller with timeout will block until timeout).
// The corvus listener-poll path goes through srv_handle_poll, NOT here:
// the listener is a KObj_Srv handle whose obj is a SrvService, not a
// Spoor — poll.c's KObj_Srv branch resolves it through srv_handle_poll.

// svc_listener_poll — listener-readiness probe on a SrvService. POLLIN
// when the accept backlog has one or more waiting connections (corvus
// has something to accept); POLLHUP when the service is no longer LIVE
// (tombstoned by srv_proc_exit_notify or wiped by srv_registry_drain).
//
// The sample-and-register are both atomic under the registry lock
// (svc->reg->lock); the producer side (devsrv_open_connect →
// srv_backlog_push_locked under the registry lock, then poll_waiter_list_
// wake after release; srv_proc_exit_notify_in under the registry lock,
// then poll_waiter_list_wake after release) commits the readiness change
// under the same lock.
static short svc_listener_poll(struct SrvService *svc, short events,
                               struct poll_waiter *pw) {
    if (!svc) return POLLERR;
    if (svc->magic != SRV_SERVICE_MAGIC) {
        extinction("svc_listener_poll: bad service magic (UAF / wild ptr?)");
    }
    if (!svc->reg) {
        extinction("svc_listener_poll: service has no registry");
    }

    short revents = 0;

    irq_state_t s = spin_lock_irqsave(&svc->reg->lock);
    if (svc->backlog_count > 0)        revents |= POLLIN;
    if (svc->state != SRV_STATE_LIVE)  revents |= POLLHUP;
    if (pw) {
        poll_waiter_list_register(&svc->poll_list, pw);
    }
    spin_unlock_irqrestore(&svc->reg->lock, s);

    // POSIX: POLLIN/POLLOUT only when requested; POLLHUP always. POLLOUT
    // is undefined for a listener — never set.
    return (short)(revents & (events | POLL_OUTPUT_ONLY));
}

short srv_handle_poll(void *obj, short events, struct poll_waiter *pw) {
    (void)events; (void)pw;
    if (!obj) return POLLNVAL;
    // The first u64 of a KObj_Srv obj is its struct's magic word — see
    // SRV_SERVICE_MAGIC / SRV_CONN_MAGIC. Read once: a torn UAF would
    // observe 0 here (the freed-object scrubs clear magic before kfree).
    u64 magic = *(const u64 *)obj;
    if (magic == SRV_SERVICE_MAGIC) {
        return svc_listener_poll((struct SrvService *)obj, events, pw);
    }
    if (magic == SRV_CONN_MAGIC) {
        // A connection held as a KObj_Srv. No path has minted one since
        // stalk-3b moved the client endpoint to a CSRVCLIENT Spoor, which is
        // where client-side poll lives (devsrv_poll -> srvconn_poll(client)).
        // Fail closed rather than guess which endpoint a handle nobody can
        // hold would be.
        return POLLNVAL;
    }
    // Unknown magic — corruption, or a future KObj_Srv flavor.
    return POLLNVAL;
}

// devsrv_poll — the Dev `.poll` slot. Dispatches by Spoor flavor (root /
// service-ref / connection — discriminated by the aux's first u64; see
// devsrv_conn_of's comment).
static short devsrv_poll(struct Spoor *c, short events,
                         struct poll_waiter *pw) {
    if (!c || c->dc != 's') return POLLERR;
    if (!c->aux) {
        // A transient/failed walk clone (aux normalized to NULL). No
        // readiness state; the caller's poll blocks until timeout.
        return 0;
    }
    u64 m = *(const u64 *)c->aux;
    if (m == SRV_CONN_MAGIC) {
        struct SrvConn *cn = (struct SrvConn *)c->aux;
        bool client = (c->flag & CSRVCLIENT) != 0;
        // A kernel-attached conn's rings belong to the kernel 9P client; its
        // client endpoint is no more pollable than it is readable
        // (devsrv_read / devsrv_write refuse it for the same reason). Nothing
        // is registered, so the poller holds no hook here.
        if (client && srvconn_is_kernel_attached(cn)) return POLLNVAL;
#ifdef KERNEL_TESTS
        void (*hook)(struct SrvConn *) = g_devsrv_poll_test_hook;
        if (hook) hook(cn);
#endif
        short rev = srvconn_poll(cn, client, events, pw);
        // Register, then observe: a take after the check above walked the poll
        // list before this hook went on, and srvconn_poll's ring locks order the
        // take's store before this load. The answer is the same POLLNVAL, with
        // nothing left registered.
        if (client && srvconn_is_kernel_attached(cn)) {
            if (pw && pw->list) poll_waiter_list_unregister(pw);
            return POLLNVAL;
        }
        return rev;
    }
    if (m == SRV_REGISTRY_MAGIC) {
        // /srv root Spoor — no readiness state. The caller is asking about
        // a directory; a poll on a directory has no real meaning here.
        // Report no events (the caller's poll blocks until timeout).
        return 0;
    }
    if (m == DEVSRV_SVC_MAGIC) {
        // Service-ref Spoor — the result of walking /srv/<name>. Used by
        // the client-open path (stalk-3b) to mint a SrvConn; not a pollable
        // transport itself. No events.
        return 0;
    }
    extinction("devsrv_poll: Spoor aux has unknown magic (corruption)");
    return POLLERR;   // unreachable
}

struct Dev devsrv = {
    .dc       = 's',          // Plan 9 #s
    .name     = "srv",

    .reset    = devsrv_reset,
    .init     = devsrv_init,
    .shutdown = devsrv_shutdown,

    .attach   = devsrv_attach,
    .walk     = devsrv_walk,
    .stat     = devsrv_stat,
    .stat_native = devsrv_stat_native,

    .open     = devsrv_open,
    .create   = devsrv_create,
    .close    = devsrv_close,

    .read     = devsrv_read,
    .bread    = devsrv_bread,
    .write    = devsrv_write,
    .bwrite   = devsrv_bwrite,

    .poll     = devsrv_poll,        // P5-poll-b

    .remove   = devsrv_remove,
    .wstat    = devsrv_wstat,
    .power    = devsrv_power,
};
